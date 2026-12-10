#include "lightlog_svc.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace apps::lightlog {

namespace {

LightLogService* g_service = nullptr;
constexpr size_t kIoBuf = 1024;            // ~8 rows: the card is written about once a minute
constexpr uint32_t kReopenMs = 5000;       // retry period after a write error / card removal
const char* const kTag = "lightlog";

// NVS keys (app namespace).
const char* const kKeyActive = "active";
const char* const kKeyPath = "path";
const char* const kKeyStart = "start";     // session start, UTC ms as decimal text ("0" = unknown)
const char* const kKeyTlast = "tlast";     // session seconds at the last fsync
const char* const kKeyRun = "run";         // counter for file names when the clock is not set

void isoUtc(int64_t utc_ms, char* out, size_t cap) {
  const time_t t = (time_t)(utc_ms / 1000);
  struct tm g;
  gmtime_r(&t, &g);
  strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &g);
}

}  // namespace

LightLogService* service() { return g_service; }

// ---- lifecycle --------------------------------------------------------------------------------

void LightLogService::onCreate(os::Context& ctx) {
  ctx_ = &ctx;
  adc_ = ctx.analog();
  fs_ = ctx.sd();
  iobuf_ = static_cast<char*>(ctx.mem().allocate(kIoBuf, 4));
  g_service = this;

  uint32_t active = 0;
  if (ctx.kv().getU32(kKeyActive, active) && active) {
    std::lock_guard<std::mutex> lk(mu_);
    resume_pending_ = true;                 // done on a tick once the card is mounted
    st_.logging = true;
    ctx.kv().getStr(kKeyPath, st_.file, sizeof st_.file);
  }
  win_start_ = ctx.device().nowMs();
  os::logf(kTag, "service up%s", active ? ", resuming the session" : "");
}

void LightLogService::onEvent(const os::Msg& m) {
  if (m.topic != os::Topic::Storage) return;
  if (m.arg == 0 && f_) {                    // card removed: the handle is dead
    closeFile();
    setError("microSD removed");
  }
  // Mount: the tick reopens the file (or resumes the session).
}

uint32_t LightLogService::onTick(uint32_t now) {
  bool start, stop, live, logging;
  {
    std::lock_guard<std::mutex> lk(mu_);
    start = want_start_;
    stop = want_stop_;
    want_start_ = want_stop_ = false;
    live = live_;
    logging = st_.logging;
  }
  const bool mounted = fs_ && fs_->mounted();

  if (stop && logging) stopSession();
  else if (start && !logging) startSession();
  if (resume_pending_ && mounted) resumeSession();
  {
    std::lock_guard<std::mutex> lk(mu_);
    logging = st_.logging;
  }

  // Reopen after a card removal or a write error.
  static uint32_t last_try = 0;
  if (logging && !resume_pending_ && !f_ && mounted && now - last_try >= kReopenMs) {
    last_try = now;
    openFile("# file reopened (card removed or write error before this line)");
  }

  static bool was_sampling = false;
  const bool sampling = logging || live;
  if (!sampling) {
    was_sampling = false;
    std::lock_guard<std::mutex> lk(mu_);
    st_.sd = mounted;
    return 1000;
  }
  if (!was_sampling) {                       // fresh start: drop stale partial windows
    acc_ = Acc{};
    win_start_ = now;
    was_sampling = true;
  }

  sample();
  if (now - win_start_ >= kWindowMs) closeWindow();
  if (f_ && dirty_ && now - last_sync_ >= kSyncMs) syncFile();

  int64_t utc;
  const bool clock = ctx_->device().wallTimeMs(utc);
  std::lock_guard<std::mutex> lk(mu_);
  st_.sd = mounted;
  st_.clock_ok = clock;
  st_.file_open = f_ != nullptr;
  st_.t_s = st_.logging ? sessionSeconds() : 0;
  return kSampleMs;
}

// ---- sampling ---------------------------------------------------------------------------------

void LightLogService::sample() {
  uint8_t v[os::Analog::kChannels];
  const bool ok = adc_ && adc_->read(v);
  if (!ok) {
    acc_.err++;
    std::lock_guard<std::mutex> lk(mu_);
    st_.sensor_ok = false;
    return;
  }
  const uint8_t light = v[kLightCh], bat = v[kBatCh];
  acc_.n++;
  acc_.light_sum += light;
  acc_.bat_sum += bat;
  if (light < acc_.light_min) acc_.light_min = light;
  if (light > acc_.light_max) acc_.light_max = light;
  if (bat < acc_.bat_min) acc_.bat_min = bat;
  if (bat > acc_.bat_max) acc_.bat_max = bat;
  std::lock_guard<std::mutex> lk(mu_);
  st_.sensor_ok = true;
  st_.light_now = light;
  st_.bat_raw_now = bat;
}

void LightLogService::closeWindow() {
  Window w{};
  w.samples = (uint16_t)acc_.n;
  w.errors = (uint16_t)acc_.err;
  if (acc_.n) {
    w.light_avg = (float)acc_.light_sum / acc_.n;
    w.light_min = acc_.light_min;
    w.light_max = acc_.light_max;
    w.bat_raw_avg = (float)acc_.bat_sum / acc_.n;
    w.bat_raw_min = acc_.bat_min;
    w.bat_raw_max = acc_.bat_max;
  }
  acc_ = Acc{};
  const uint32_t now = ctx_->device().nowMs();
  win_start_ += kWindowMs;                   // fixed grid, no drift
  if (now - win_start_ >= kWindowMs) win_start_ = now;   // fell behind (long stall): restart grid

  if (f_) writeRow(w);
  std::lock_guard<std::mutex> lk(mu_);
  st_.last = w;
  st_.have_window = true;
}

// ---- session ----------------------------------------------------------------------------------

uint32_t LightLogService::sessionSeconds() const {
  return t_off_s_ + (ctx_->device().nowMs() - t_base_ms_) / 1000;
}

void LightLogService::startSession() {
  if (!fs_ || !fs_->mounted()) {
    setError("no microSD card");
    return;
  }
  if (!adc_) {
    setError("no analog input permission");
    return;
  }
  char dir[48];
  snprintf(dir, sizeof dir, "%s/lightlog", fs_->mountPoint());
  if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
    setError("cannot create %s", dir);
    return;
  }

  int64_t utc = 0;
  const bool clock = ctx_->device().wallTimeMs(utc);
  char path[64];
  if (clock) {
    const time_t t = (time_t)(utc / 1000);
    struct tm lt;
    localtime_r(&t, &lt);
    char name[24];
    strftime(name, sizeof name, "%Y-%m-%d_%H%M%S", &lt);
    snprintf(path, sizeof path, "%s/%s.csv", dir, name);
  } else {
    uint32_t run = 0;
    ctx_->kv().getU32(kKeyRun, run);
    ctx_->kv().setU32(kKeyRun, ++run);
    snprintf(path, sizeof path, "%s/run_%04u.csv", dir, (unsigned)run);
  }

  start_utc_ms_ = clock ? utc : 0;
  t_off_s_ = 0;
  t_base_ms_ = ctx_->device().nowMs();
  acc_ = Acc{};
  win_start_ = t_base_ms_;
  last_sync_ = t_base_ms_;
  {
    std::lock_guard<std::mutex> lk(mu_);
    snprintf(st_.file, sizeof st_.file, "%s", path);
    st_.rows = 0;
    st_.error[0] = 0;
    st_.have_window = false;
  }
  if (!openFile(nullptr)) return;

  char start[24];
  snprintf(start, sizeof start, "%" PRId64, start_utc_ms_);
  ctx_->kv().setStr(kKeyPath, path);
  ctx_->kv().setStr(kKeyStart, start);
  ctx_->kv().setU32(kKeyTlast, 0);
  ctx_->kv().setU32(kKeyActive, 1);
  {
    std::lock_guard<std::mutex> lk(mu_);
    st_.logging = true;
  }
  os::logf(kTag, "session started: %s", path);
}

void LightLogService::stopSession() {
  if (f_) {
    int64_t utc;
    char iso[24] = "";
    if (ctx_->device().wallTimeMs(utc)) isoUtc(utc, iso, sizeof iso);
    fprintf(f_, "# stopped by the user at t_s=%u %s\n", (unsigned)sessionSeconds(), iso);
    dirty_ = true;
    syncFile();
    closeFile();
  }
  ctx_->kv().setU32(kKeyActive, 0);
  resume_pending_ = false;
  std::lock_guard<std::mutex> lk(mu_);
  st_.logging = false;
  os::logf(kTag, "session stopped after %u rows", (unsigned)st_.rows);
}

// After a restart: continue the same file. Session time continues from the wall clock when both
// ends are known, otherwise from the last saved progress (the gap is then unknown).
void LightLogService::resumeSession() {
  resume_pending_ = false;
  char path[64] = "", start[24] = "0";
  uint32_t tlast = 0;
  ctx_->kv().getStr(kKeyPath, path, sizeof path);
  ctx_->kv().getStr(kKeyStart, start, sizeof start);
  ctx_->kv().getU32(kKeyTlast, tlast);
  start_utc_ms_ = strtoll(start, nullptr, 10);

  int64_t utc = 0;
  const bool clock = ctx_->device().wallTimeMs(utc);
  const bool exact = clock && start_utc_ms_ > 0 && utc > start_utc_ms_;
  t_off_s_ = exact ? (uint32_t)((utc - start_utc_ms_) / 1000) : tlast;
  t_base_ms_ = ctx_->device().nowMs();
  acc_ = Acc{};
  win_start_ = t_base_ms_;
  last_sync_ = t_base_ms_;
  {
    std::lock_guard<std::mutex> lk(mu_);
    snprintf(st_.file, sizeof st_.file, "%s", path);
    st_.rows = 0;
    st_.logging = true;
  }
  char note[112];
  snprintf(note, sizeof note, "# restart: session resumed at t_s=%u (%s)", (unsigned)t_off_s_,
           exact ? "time from the wall clock" : "clock not set: t_s continues from the last save, gap unknown");
  if (openFile(note)) os::logf(kTag, "session resumed: %s", path);
}

// ---- file -------------------------------------------------------------------------------------

bool LightLogService::openFile(const char* note) {
  char path[64];
  {
    std::lock_guard<std::mutex> lk(mu_);
    snprintf(path, sizeof path, "%s", st_.file);
  }
  f_ = fopen(path, "a");
  if (!f_) {
    setError("cannot open the file (errno %d)", errno);
    return false;
  }
  setvbuf(f_, iobuf_, _IOFBF, kIoBuf);
  fseek(f_, 0, SEEK_END);
  if (ftell(f_) == 0) {                      // new file: header
    int64_t utc;
    char when[64] = "clock not set yet (rows get utc once SNTP sets it)";
    if (ctx_->device().wallTimeMs(utc)) {
      const time_t t = (time_t)(utc / 1000);
      struct tm lt;
      localtime_r(&t, &lt);
      strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S (UTC%z)", &lt);
    }
    fprintf(f_,
            "# Light logger v1 - ES3C35P + PCF8591\n"
            "# started: %s\n"
            "# light = AIN%d raw 0..255, higher = more light\n"
            "# battery = AIN%d raw 0..255; bat_mv = raw * %u / 255 * %u / %u (nominal divider, not calibrated)\n"
            "# window %u s, one sample every %u ms; samples = valid reads, errors = failed reads\n"
            "utc_iso,utc_ms,t_s,light_avg,light_min,light_max,bat_raw_avg,bat_raw_min,bat_raw_max,"
            "bat_mv,samples,errors\n",
            when, kLightCh, kBatCh, (unsigned)kVrefMv, (unsigned)kDivNum, (unsigned)kDivDen,
            (unsigned)(kWindowMs / 1000), (unsigned)kSampleMs);
  }
  if (note) fprintf(f_, "%s\n", note);
  dirty_ = true;
  syncFile();
  if (!f_) return false;
  std::lock_guard<std::mutex> lk(mu_);
  st_.error[0] = 0;
  return true;
}

void LightLogService::closeFile() {
  if (!f_) return;
  fclose(f_);
  f_ = nullptr;
  dirty_ = false;
}

void LightLogService::writeRow(const Window& w) {
  int64_t utc = 0;
  char iso[24] = "", ms[24] = "";
  if (ctx_->device().wallTimeMs(utc)) {
    isoUtc(utc, iso, sizeof iso);
    snprintf(ms, sizeof ms, "%" PRId64, utc);
  }
  int n;
  if (w.samples) {
    n = fprintf(f_, "%s,%s,%u,%.2f,%u,%u,%.2f,%u,%u,%u,%u,%u\n", iso, ms, (unsigned)sessionSeconds(),
                w.light_avg, w.light_min, w.light_max, w.bat_raw_avg, w.bat_raw_min, w.bat_raw_max,
                (unsigned)batMv(w.bat_raw_avg), w.samples, w.errors);
  } else {                                   // sensor not answering: keep the time line, empty values
    n = fprintf(f_, "%s,%s,%u,,,,,,,,0,%u\n", iso, ms, (unsigned)sessionSeconds(), w.errors);
  }
  if (n < 0) {
    setError("write failed");
    closeFile();
    return;
  }
  dirty_ = true;
  std::lock_guard<std::mutex> lk(mu_);
  st_.rows++;
}

void LightLogService::syncFile() {
  if (!f_) return;
  const bool ok = fflush(f_) == 0 && fsync(fileno(f_)) == 0;
  last_sync_ = ctx_->device().nowMs();
  dirty_ = false;
  if (!ok) {
    setError("write to the card failed (errno %d)", errno);
    closeFile();
    return;
  }
  ctx_->kv().setU32(kKeyTlast, sessionSeconds());
}

void LightLogService::setError(const char* fmt, ...) {
  char buf[48];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  os::logf(kTag, "%s", buf);
  std::lock_guard<std::mutex> lk(mu_);
  snprintf(st_.error, sizeof st_.error, "%s", buf);
}

// ---- UI side ----------------------------------------------------------------------------------

void LightLogService::setLive(bool on) {
  std::lock_guard<std::mutex> lk(mu_);
  live_ = on;
}

void LightLogService::requestStart() {
  std::lock_guard<std::mutex> lk(mu_);
  want_start_ = true;
}

void LightLogService::requestStop() {
  std::lock_guard<std::mutex> lk(mu_);
  want_stop_ = true;
}

Status LightLogService::status() {
  std::lock_guard<std::mutex> lk(mu_);
  return st_;
}

}  // namespace apps::lightlog
