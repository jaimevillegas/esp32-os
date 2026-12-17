#pragma once
// Background part of the Light logger: samples the external ADC (PCF8591) and, while a session is
// active, appends one CSV row per window to the microSD. It runs in the `svc` task, so logging
// continues while the app's screen is closed, and it resumes the session after a restart.
//
// Channels: AIN1 = light sensor (YL-40 jumper P5), AIN2 = battery through a 100k / 220k divider.
//
// Phase 4 adds:
//  * calibration (persisted): dark / normal / eco light levels and a multimeter correction for the
//    battery voltage;
//  * stage detection of the hard hat (normal -> eco -> lateral off, plus "cut" when the pack
//    voltage collapses), confirmed over 3 windows with hysteresis, written to the CSV;
//  * a session history for the chart (one point per window, halved when full: any duration fits),
//    reloaded from the CSV when a session resumes after a restart.
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "os/app.h"

namespace apps::lightlog {

constexpr int kLightCh = 1;
// The YL-40 light sensor reads LOWER with more light (LDR in a divider). Everything from the
// service on (CSV, screen, chart) uses light = 255 - raw, so higher means brighter.
inline uint8_t lightLevel(uint8_t raw) { return (uint8_t)(255 - raw); }
constexpr int kBatCh = 2;
constexpr uint32_t kSampleMs = 50;          // 20 Hz per channel
constexpr uint32_t kWindowMs = 10000;       // one CSV row every 10 s
constexpr uint32_t kSyncMs = 60000;         // fsync (and save progress) every minute
constexpr uint32_t kVrefMv = 3300;          // PCF8591 VREF = board 3.3 V on the YL-40
// Nominal divider: V_bat = V_pin * (100k + 220k) / 220k, then the multimeter correction.
constexpr uint32_t kDivNum = 320, kDivDen = 220;
constexpr int kConfirmWindows = 3;          // a new stage must hold for 30 s
constexpr float kHysteresisPct = 5.0f;      // margin around the stage thresholds
constexpr uint32_t kCutMv = 1500;           // calibrated pack voltage below this = pack cut off
constexpr int kMaxEvents = 6;               // stage changes kept for the screen
constexpr int kHistoryPts = 4096;           // chart history capacity (halved when full)

// Battery voltage (mV) from a raw ADC value. factor_e4 = multimeter correction x 10000 (0 = none).
inline uint32_t batMv(float raw, uint32_t factor_e4) {
  const float nominal = raw * kVrefMv / 255.0f * kDivNum / kDivDen;
  return (uint32_t)(nominal * (factor_e4 ? factor_e4 / 10000.0f : 1.0f) + 0.5f);
}

enum class Stage : uint8_t { Unknown = 0, Normal, Eco, LateralOff, Cut };
const char* stageName(Stage s);             // CSV names: "normal", "eco", "lateral_off", "cut", ""

struct Calibration {
  int16_t dark = -1, normal = -1, eco = -1; // light levels (0..255, inverted), -1 = not set
  uint32_t bat_factor_e4 = 0;               // 0 = battery not calibrated (and "cut" not detected)
  bool lightOk() const { return dark >= 0 && normal > dark + 4; }
  // Light in % between dark (0) and normal (100); < 0 when not calibrated.
  float pct(float level) const { return lightOk() ? (level - dark) * 100.0f / (normal - dark) : -1.0f; }
};

struct Window {                             // statistics of one finished window
  uint16_t samples;                         // valid reads (0 = sensor not answering)
  uint16_t errors;                          // failed reads
  float light_avg;
  uint8_t light_min, light_max;
  float bat_raw_avg;
  uint8_t bat_raw_min, bat_raw_max;
};

struct StageEvent {
  int64_t utc_ms;                           // 0 = clock not set
  uint32_t t_s;
  Stage from, to;
  uint32_t bat_mv;
};

struct Status {
  bool logging;                             // a session is active (possibly waiting for the card)
  bool sd;                                  // card mounted
  bool file_open;                           // rows are being written
  bool sensor_ok;                           // last read answered
  bool clock_ok;                            // wall clock set (SNTP)
  bool have_window;                         // `last` is valid
  uint8_t light_now, bat_raw_now;           // latest sample
  float light_1s, bat_raw_1s;               // mean of the last second (used for calibration)
  Window last;                              // last finished window
  Stage stage;
  Calibration cal;
  StageEvent events[kMaxEvents];            // newest first
  uint8_t n_events;
  uint32_t rows;                            // rows written in this session (since boot)
  uint32_t t_s;                             // session time
  char file[64];                            // path of the session file
  char error[48];                           // last problem, empty when none
};

class LightLogService final : public os::Service {
 public:
  void onCreate(os::Context& ctx) override;
  void onEvent(const os::Msg& m) override;
  uint32_t onTick(uint32_t now_ms) override;

  // ---- UI side (ui task). Commands run on the next tick of the svc task. ----
  void setLive(bool on);                    // sample while the screen is visible, even when idle
  void requestStart();
  void requestStop();
  Status status();
  // Calibration from the mean of the last second. Persisted, applies at once (chart included).
  enum class CalPoint : uint8_t { Dark, Normal, Eco };
  bool calibrateLight(CalPoint p);           // false when the sensor is not answering
  // Multimeter reading of the pack. False when no battery is seen on the input. 0 clears it.
  bool calibrateBattery(uint32_t measured_mv);
  void clearLightCalibration();
  // Session history resampled to `n` points: light level and battery raw value, both averages;
  // NaN = no data. Returns the number of points written and the seconds they cover.
  int chart(float* light, float* bat_raw, int n, uint32_t& span_s);

 private:
  struct Acc {
    uint32_t n = 0, err = 0;
    uint32_t light_sum = 0, bat_sum = 0;
    uint8_t light_min = 255, light_max = 0, bat_min = 255, bat_max = 0;
  };
  struct Pt {                               // one history point; 0xFFFF = no data
    uint16_t light_x100, bat_x100;
  };

  // svc task only (mu_ not held unless stated).
  void sample();
  void closeWindow();
  void startSession();
  void stopSession();
  void resumeSession();
  bool openFile(const char* note);
  void closeFile();
  void writeRow(const Window& w, float pct, Stage stage, uint32_t bat_mv);
  void syncFile();
  uint32_t sessionSeconds() const;
  void setError(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
  Stage classify(const Window& w, const Calibration& cal) const;
  void updateStage(const Window& w, const Calibration& cal);
  void loadCalibration();
  void saveCalibration();                   // mu_ held by the caller is fine (NVS only)
  void calNote(char* out, size_t cap, const Calibration& c) const;
  // History (mu_ held, except historyReload).
  void historyClear();
  void historyAdd(float light, float bat_raw, bool valid);
  void historyReload(const char* path);     // svc task, takes mu_ itself

  os::Context* ctx_ = nullptr;
  os::Analog* adc_ = nullptr;
  os::Fs* fs_ = nullptr;
  std::mutex mu_;                           // guards st_, cal changes, history and the requests

  Status st_{};
  bool live_ = false, want_start_ = false, want_stop_ = false;
  bool resume_pending_ = false;
  bool cal_changed_ = false;                // write a calibration note into the file

  Acc acc_;
  uint8_t ring_light_[20] = {}, ring_bat_[20] = {};   // last second of samples
  uint8_t ring_n_ = 0, ring_pos_ = 0;
  uint32_t win_start_ = 0;                  // nowMs() at the start of the current window
  uint32_t t_base_ms_ = 0;                  // nowMs() when t_off_s_ applied
  uint32_t t_off_s_ = 0;                    // session seconds at t_base_ms_
  int64_t start_utc_ms_ = 0;                // 0 = clock was not set at the start
  uint32_t last_sync_ = 0, last_reopen_ = 0;
  bool was_sampling_ = false;
  bool dirty_ = false;                      // rows written since the last fsync
  FILE* f_ = nullptr;
  char* iobuf_ = nullptr;                   // stdio buffer (arena), one flush per minute

  Stage pending_ = Stage::Unknown;          // candidate stage and how many windows it held
  int pending_n_ = 0;

  Pt* hist_ = nullptr;                      // kHistoryPts points (arena)
  int hist_n_ = 0;
  uint32_t hist_stride_ = 1;                // windows per point
  uint32_t hacc_n_ = 0, hacc_valid_ = 0;
  float hacc_light_ = 0, hacc_bat_ = 0;
};

// Valid after the service was created (null before).
LightLogService* service();

}  // namespace apps::lightlog
