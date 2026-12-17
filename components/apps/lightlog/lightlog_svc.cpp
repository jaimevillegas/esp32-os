#include "lightlog_svc.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace apps::lightlog {

namespace {

LightLogService* g_service = nullptr;
constexpr size_t kIoBuf = 1024;            // ~8 rows: the card is written about once a minute
constexpr uint32_t kReopenMs = 5000;       // retry period after a write error / card removal
constexpr uint16_t kNoData = 0xFFFF;
const char* const kTag = "lightlog";

// NVS keys (app namespace, <= 15 chars).
const char* const kKeyActive = "active";
const char* const kKeyPath = "path";
const char* const kKeyStart = "start";     // session start, UTC ms as decimal text ("0" = unknown)
const char* const kKeyTlast = "tlast";     // session seconds at the last fsync
const char* const kKeyRun = "run";         // counter for file names when the clock is not set
const char* const kKeyDark = "c_dark";     // light calibration (0xFFFFFFFF = not set)
const char* const kKeyNormal = "c_norm";
const char* const kKeyEco = "c_eco";
const char* const kKeyBatF = "c_batf";     // battery factor x 10000 (0 = not set)
constexpr uint32_t kUnset = 0xFFFFFFFFu;

void isoUtc(int64_t utc_ms, char* out, size_t cap) {
  const time_t t = (time_t)(utc_ms / 1000);
  struct tm g;
  gmtime_r(&t, &g);
  strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &g);
}

int stageLevel(Stage s) {
  switch (s) {
    case Stage::Normal: return 3;
    case Stage::Eco: return 2;
    case Stage::LateralOff: return 1;
    default: return 0;
  }
}

// Index of `name` in a CSV header line, -1 when absent.
int columnOf(const char* header, const char* name) {
  const size_t n = strlen(name);
  int col = 0;
  for (const char* p = header; p && *p;) {
    const char* comma = strchr(p, ',');
    const size_t len = comma ? (size_t)(comma - p) : strlen(p);
    if (len == n && strncmp(p, name, n) == 0) return col;
    col++;
    p = comma ? comma + 1 : nullptr;
  }
  return -1;
}

// Field `col` of a CSV line (no quotes) copied into out; false when missing or empty.
bool fieldOf(const char* line, int col, char* out, size_t cap) {
  const char* p = line;
  for (int c = 0; c < col && p; c++) {
    p = strchr(p, ',');
    if (p) p++;
  }
  if (!p) return false;
  size_t len = strcspn(p, ",\r\n");
  if (len == 0 || len >= cap) return false;
  memcpy(out, p, len);
  out[len] = '\0';
  return true;
}

}  // namespace

const char* stageName(Stage s) {
  switch (s) {
    case Stage::Normal: return "normal";
    case Stage::Eco: return "eco";
    case Stage::LateralOff: return "lateral_off";
    case Stage::Cut: return "cut";
    default: return "";
  }
}

LightLogService* service() { return g_service; }

// ---- lifecycle --------------------------------------------------------------------------------

void LightLogService::onCreate(os::Context& ctx) {
  ctx_ = &ctx;
  adc_ = ctx.analog();
  fs_ = ctx.sd();
  iobuf_ = static_cast<char*>(ctx.mem().allocate(kIoBuf, 4));
  hist_ = static_cast<Pt*>(ctx.mem().allocate(kHistoryPts * sizeof(Pt), alignof(Pt)));
  g_service = this;
  loadCalibration();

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
  if (logging && !resume_pending_ && !f_ && mounted && now - last_reopen_ >= kReopenMs) {
    last_reopen_ = now;
    openFile("# file reopened (card removed or write error before this line)");
  }

  const bool sampling = logging || live;
  if (!sampling) {
    was_sampling_ = false;
    std::lock_guard<std::mutex> lk(mu_);
    st_.sd = mounted;
    return 1000;
  }
  if (!was_sampling_) {                      // fresh start: drop stale partial windows
    acc_ = Acc{};
    ring_n_ = ring_pos_ = 0;
    win_start_ = now;
    was_sampling_ = true;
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
  if (ring_n_) {
    uint32_t sl = 0, sb = 0;
    for (int i = 0; i < ring_n_; i++) {
      sl += ring_light_[i];
      sb += ring_bat_[i];
    }
    st_.light_1s = (float)sl / ring_n_;
    st_.bat_raw_1s = (float)sb / ring_n_;
  }
  return kSampleMs;
}

// ---- sampling ---------------------------------------------------------------------------------

void LightLogService::sample() {
  uint8_t v[os::Analog::kChannels];
  const bool ok = adc_ && adc_->read(v);
  if (!ok) {
    acc_.err++;
    ring_n_ = 0;
    std::lock_guard<std::mutex> lk(mu_);
    st_.sensor_ok = false;
    return;
  }
  const uint8_t light = lightLevel(v[kLightCh]), bat = v[kBatCh];
  acc_.n++;
  acc_.light_sum += light;
  acc_.bat_sum += bat;
  if (light < acc_.light_min) acc_.light_min = light;
  if (light > acc_.light_max) acc_.light_max = light;
  if (bat < acc_.bat_min) acc_.bat_min = bat;
  if (bat > acc_.bat_max) acc_.bat_max = bat;
  ring_light_[ring_pos_] = light;
  ring_bat_[ring_pos_] = bat;
  ring_pos_ = (uint8_t)((ring_pos_ + 1) % sizeof ring_light_);
  if (ring_n_ < sizeof ring_light_) ring_n_++;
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

  Calibration cal;
  bool cal_note, logging;
  {
    std::lock_guard<std::mutex> lk(mu_);
    cal = st_.cal;
    cal_note = cal_changed_;
    cal_changed_ = false;
    logging = st_.logging;
  }
  if (cal_note && f_) {
    char note[112];
    calNote(note, sizeof note, cal);
    fprintf(f_, "# calibration changed: %s\n", note);
  }
  updateStage(w, cal);

  if (f_) {
    const float pct = w.samples ? cal.pct(w.light_avg) : -1.0f;
    writeRow(w, pct, st_.stage, w.samples ? batMv(w.bat_raw_avg, cal.bat_factor_e4) : 0);
  }
  std::lock_guard<std::mutex> lk(mu_);
  st_.last = w;
  st_.have_window = true;
  if (logging) historyAdd(w.light_avg, w.bat_raw_avg, w.samples > 0);
}

// ---- stages -----------------------------------------------------------------------------------

// Normal / eco / lateral off from the calibrated light, with a hysteresis band around the
// thresholds that favours the current stage. "Cut" when the calibrated pack voltage collapses.
Stage LightLogService::classify(const Window& w, const Calibration& cal) const {
  if (cal.bat_factor_e4 && batMv(w.bat_raw_avg, cal.bat_factor_e4) < kCutMv) return Stage::Cut;
  if (!cal.lightOk()) return Stage::Unknown;
  const float pct = cal.pct(w.light_avg);
  const float eco = cal.eco >= 0 ? cal.pct(cal.eco) : -1.0f;
  auto byPct = [eco](float p) {
    if (eco > 5.0f && eco < 95.0f) {
      if (p >= (100.0f + eco) / 2) return Stage::Normal;
      if (p >= eco / 2) return Stage::Eco;
      return Stage::LateralOff;
    }
    return p >= 50.0f ? Stage::Normal : Stage::LateralOff;
  };
  const Stage s = byPct(pct);
  const Stage cur = st_.stage;               // written only by this (svc) task
  const int lc = stageLevel(cur), ls = stageLevel(s);
  if (lc > 0 && ls != lc) {
    if (ls < lc && stageLevel(byPct(pct + kHysteresisPct)) >= lc) return cur;   // not clearly lower
    if (ls > lc && stageLevel(byPct(pct - kHysteresisPct)) <= lc) return cur;   // not clearly higher
  }
  return s;
}

void LightLogService::updateStage(const Window& w, const Calibration& cal) {
  if (!w.samples) {                          // sensor not answering: keep the stage, no evidence
    pending_n_ = 0;
    return;
  }
  const Stage c = classify(w, cal);
  if (c == pending_) pending_n_++;
  else {
    pending_ = c;
    pending_n_ = 1;
  }
  const Stage cur = st_.stage;
  if (c == cur) return;
  if (c == Stage::Unknown) {                 // calibration missing or cleared
    std::lock_guard<std::mutex> lk(mu_);
    st_.stage = Stage::Unknown;
    return;
  }
  if (cur != Stage::Unknown && pending_n_ < kConfirmWindows) return;

  // The change started when the candidate first appeared, (pending_n_ - 1) windows ago.
  const uint32_t back_s = (uint32_t)(pending_n_ - 1) * (kWindowMs / 1000);
  StageEvent ev{};
  ev.from = cur;
  ev.to = c;
  const uint32_t t = sessionSeconds();
  ev.t_s = t > back_s ? t - back_s : 0;
  int64_t utc;
  if (ctx_->device().wallTimeMs(utc)) ev.utc_ms = utc - (int64_t)back_s * 1000;
  ev.bat_mv = batMv(w.bat_raw_avg, cal.bat_factor_e4);

  if (f_) {
    char iso[24] = "";
    if (ev.utc_ms) isoUtc(ev.utc_ms, iso, sizeof iso);
    if (cur == Stage::Unknown) {
      fprintf(f_, "# stage: %s (t_s=%u %s)\n", stageName(c), (unsigned)ev.t_s, iso);
    } else {
      fprintf(f_, "# stage change: %s -> %s since t_s=%u %s, bat_mv=%u%s\n", stageName(cur), stageName(c),
              (unsigned)ev.t_s, iso, (unsigned)ev.bat_mv, cal.bat_factor_e4 ? "" : " (not calibrated)");
    }
  }
  os::logf(kTag, "stage %s -> %s", stageName(cur), stageName(c));

  std::lock_guard<std::mutex> lk(mu_);
  st_.stage = c;
  if (cur != Stage::Unknown) {
    memmove(&st_.events[1], &st_.events[0], sizeof(StageEvent) * (kMaxEvents - 1));
    st_.events[0] = ev;
    if (st_.n_events < kMaxEvents) st_.n_events++;
  }
}

// ---- calibration ------------------------------------------------------------------------------

void LightLogService::loadCalibration() {
  Calibration c;
  uint32_t v;
  if (ctx_->kv().getU32(kKeyDark, v) && v != kUnset) c.dark = (int16_t)v;
  if (ctx_->kv().getU32(kKeyNormal, v) && v != kUnset) c.normal = (int16_t)v;
  if (ctx_->kv().getU32(kKeyEco, v) && v != kUnset) c.eco = (int16_t)v;
  if (ctx_->kv().getU32(kKeyBatF, v)) c.bat_factor_e4 = v;
  std::lock_guard<std::mutex> lk(mu_);
  st_.cal = c;
}

void LightLogService::saveCalibration() {
  const Calibration& c = st_.cal;
  ctx_->kv().setU32(kKeyDark, c.dark >= 0 ? (uint32_t)c.dark : kUnset);
  ctx_->kv().setU32(kKeyNormal, c.normal >= 0 ? (uint32_t)c.normal : kUnset);
  ctx_->kv().setU32(kKeyEco, c.eco >= 0 ? (uint32_t)c.eco : kUnset);
  ctx_->kv().setU32(kKeyBatF, c.bat_factor_e4);
}

void LightLogService::calNote(char* out, size_t cap, const Calibration& c) const {
  char bf[24] = "none";
  if (c.bat_factor_e4) snprintf(bf, sizeof bf, "%u.%04u", (unsigned)(c.bat_factor_e4 / 10000), (unsigned)(c.bat_factor_e4 % 10000));
  snprintf(out, cap, "light dark=%d normal=%d eco=%d (-1 = not set), battery factor=%s", c.dark, c.normal, c.eco, bf);
}

bool LightLogService::calibrateLight(CalPoint p) {
  std::lock_guard<std::mutex> lk(mu_);
  if (!st_.sensor_ok) return false;
  const int16_t v = (int16_t)lroundf(st_.light_1s);
  switch (p) {
    case CalPoint::Dark: st_.cal.dark = v; break;
    case CalPoint::Normal: st_.cal.normal = v; break;
    case CalPoint::Eco: st_.cal.eco = v; break;
  }
  saveCalibration();
  cal_changed_ = true;
  st_.stage = Stage::Unknown;               // reclassify from the next window, without an event
  return true;
}

void LightLogService::clearLightCalibration() {
  std::lock_guard<std::mutex> lk(mu_);
  st_.cal.dark = st_.cal.normal = st_.cal.eco = -1;
  saveCalibration();
  cal_changed_ = true;
  st_.stage = Stage::Unknown;
}

bool LightLogService::calibrateBattery(uint32_t measured_mv) {
  std::lock_guard<std::mutex> lk(mu_);
  if (measured_mv == 0) {
    st_.cal.bat_factor_e4 = 0;
  } else {
    const uint32_t nominal = batMv(st_.bat_raw_1s, 0);
    if (!st_.sensor_ok || nominal < 500) return false;   // nothing on the battery input
    st_.cal.bat_factor_e4 = (uint32_t)((uint64_t)measured_mv * 10000 / nominal);
  }
  saveCalibration();
  cal_changed_ = true;
  return true;
}

// ---- history ----------------------------------------------------------------------------------

void LightLogService::historyClear() {
  hist_n_ = 0;
  hist_stride_ = 1;
  hacc_n_ = hacc_valid_ = 0;
  hacc_light_ = hacc_bat_ = 0;
}

// One window in; one point out every hist_stride_ windows. When full, pairs are merged and the
// stride doubles, so the history always spans the whole session.
void LightLogService::historyAdd(float light, float bat_raw, bool valid) {
  if (!hist_) return;
  hacc_n_++;
  if (valid) {
    hacc_valid_++;
    hacc_light_ += light;
    hacc_bat_ += bat_raw;
  }
  if (hacc_n_ < hist_stride_) return;
  Pt p{kNoData, kNoData};
  if (hacc_valid_) {
    p.light_x100 = (uint16_t)lroundf(hacc_light_ / hacc_valid_ * 100);
    p.bat_x100 = (uint16_t)lroundf(hacc_bat_ / hacc_valid_ * 100);
  }
  hacc_n_ = hacc_valid_ = 0;
  hacc_light_ = hacc_bat_ = 0;
  if (hist_n_ == kHistoryPts) {
    for (int i = 0; i < kHistoryPts / 2; i++) {
      const Pt a = hist_[2 * i], b = hist_[2 * i + 1];
      Pt m{kNoData, kNoData};
      if (a.light_x100 != kNoData && b.light_x100 != kNoData) {
        m.light_x100 = (uint16_t)((a.light_x100 + b.light_x100) / 2);
        m.bat_x100 = (uint16_t)((a.bat_x100 + b.bat_x100) / 2);
      } else if (a.light_x100 != kNoData) {
        m = a;
      } else {
        m = b;
      }
      hist_[i] = m;
    }
    hist_n_ = kHistoryPts / 2;
    hist_stride_ *= 2;
  }
  hist_[hist_n_++] = p;
}

// Rebuilds the history from the session file (after a restart). Columns are found by name, so
// files written by earlier versions of the logger load as well.
void LightLogService::historyReload(const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) return;
  char line[256], val[24];
  int c_light = -1, c_bat = -1;
  uint32_t rows = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    historyClear();
  }
  while (fgets(line, sizeof line, f)) {
    if (line[0] == '#' || line[0] == '\n') continue;
    if (c_light < 0) {                       // first data line = column header
      c_light = columnOf(line, "light_avg");
      c_bat = columnOf(line, "bat_raw_avg");
      if (c_light < 0 || c_bat < 0) break;
      continue;
    }
    rows++;
    float light = 0, bat = 0;
    bool ok = fieldOf(line, c_light, val, sizeof val);
    if (ok) light = strtof(val, nullptr);
    ok = ok && fieldOf(line, c_bat, val, sizeof val);
    if (ok) bat = strtof(val, nullptr);
    std::lock_guard<std::mutex> lk(mu_);    // per row: the screen keeps refreshing meanwhile
    historyAdd(light, bat, ok);
  }
  fclose(f);
  std::lock_guard<std::mutex> lk(mu_);
  st_.rows = rows;
  os::logf(kTag, "history reloaded: %u rows", (unsigned)rows);
}

int LightLogService::chart(float* light, float* bat_raw, int n, uint32_t& span_s) {
  std::lock_guard<std::mutex> lk(mu_);
  span_s = (uint32_t)hist_n_ * hist_stride_ * (kWindowMs / 1000);
  if (!hist_ || hist_n_ == 0 || n <= 0) return 0;
  const int out = hist_n_ < n ? hist_n_ : n;
  for (int i = 0; i < out; i++) {
    const int a = (int)((int64_t)i * hist_n_ / out), b = (int)((int64_t)(i + 1) * hist_n_ / out);
    uint32_t sl = 0, sb = 0, k = 0;
    for (int j = a; j < b; j++) {
      if (hist_[j].light_x100 == kNoData) continue;
      sl += hist_[j].light_x100;
      sb += hist_[j].bat_x100;
      k++;
    }
    light[i] = k ? sl / 100.0f / k : NAN;
    bat_raw[i] = k ? sb / 100.0f / k : NAN;
  }
  return out;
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
  pending_ = Stage::Unknown;
  pending_n_ = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    snprintf(st_.file, sizeof st_.file, "%s", path);
    st_.rows = 0;
    st_.error[0] = 0;
    st_.have_window = false;
    st_.stage = Stage::Unknown;
    st_.n_events = 0;
    cal_changed_ = false;                    // the header carries the calibration
    historyClear();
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
  historyReload(path);
  t_base_ms_ = ctx_->device().nowMs();
  acc_ = Acc{};
  win_start_ = t_base_ms_;
  last_sync_ = t_base_ms_;
  pending_ = Stage::Unknown;
  pending_n_ = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    snprintf(st_.file, sizeof st_.file, "%s", path);
    st_.logging = true;
    st_.stage = Stage::Unknown;
  }
  char note[112];
  snprintf(note, sizeof note, "# restart: session resumed at t_s=%u (%s)", (unsigned)t_off_s_,
           exact ? "time from the wall clock" : "clock not set: t_s continues from the last save, gap unknown");
  if (openFile(note)) os::logf(kTag, "session resumed: %s", path);
}

// ---- file -------------------------------------------------------------------------------------

bool LightLogService::openFile(const char* note) {
  char path[64];
  Calibration cal;
  {
    std::lock_guard<std::mutex> lk(mu_);
    snprintf(path, sizeof path, "%s", st_.file);
    cal = st_.cal;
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
    char calbuf[112];
    calNote(calbuf, sizeof calbuf, cal);
    fprintf(f_,
            "# Light logger v3 - ES3C35P + PCF8591\n"
            "# started: %s\n"
            "# light = 255 - AIN%d raw, 0..255, higher = more light (the sensor itself reads lower with light)\n"
            "# light_pct = (light - dark) / (normal - dark) * 100, empty when not calibrated\n"
            "# battery = AIN%d raw 0..255; bat_mv = raw * %u / 255 * %u / %u * battery factor\n"
            "# calibration: %s\n"
            "# stage = normal / eco / lateral_off / cut (pack below %u mV), confirmed over %d windows\n"
            "# window %u s, one sample every %u ms; samples = valid reads, errors = failed reads\n"
            "utc_iso,utc_ms,t_s,light_avg,light_min,light_max,light_pct,bat_raw_avg,bat_raw_min,"
            "bat_raw_max,bat_mv,stage,samples,errors\n",
            when, kLightCh, kBatCh, (unsigned)kVrefMv, (unsigned)kDivNum, (unsigned)kDivDen, calbuf,
            (unsigned)kCutMv, kConfirmWindows, (unsigned)(kWindowMs / 1000), (unsigned)kSampleMs);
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

void LightLogService::writeRow(const Window& w, float pct, Stage stage, uint32_t bat_mv) {
  int64_t utc = 0;
  char iso[24] = "", ms[24] = "", p[16] = "";
  if (ctx_->device().wallTimeMs(utc)) {
    isoUtc(utc, iso, sizeof iso);
    snprintf(ms, sizeof ms, "%" PRId64, utc);
  }
  int n;
  if (w.samples) {
    if (pct >= -50.0f) snprintf(p, sizeof p, "%.1f", pct);
    n = fprintf(f_, "%s,%s,%u,%.2f,%u,%u,%s,%.2f,%u,%u,%u,%s,%u,%u\n", iso, ms, (unsigned)sessionSeconds(),
                w.light_avg, w.light_min, w.light_max, p, w.bat_raw_avg, w.bat_raw_min, w.bat_raw_max,
                (unsigned)bat_mv, stageName(stage), w.samples, w.errors);
  } else {                                   // sensor not answering: keep the time line, empty values
    n = fprintf(f_, "%s,%s,%u,,,,,,,,,%s,0,%u\n", iso, ms, (unsigned)sessionSeconds(), stageName(stage), w.errors);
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
