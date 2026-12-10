#pragma once
// Background part of the Light logger: samples the external ADC (PCF8591) and, while a session is
// active, appends one CSV row per window to the microSD. It runs in the `svc` task, so logging
// continues while the app's screen is closed, and it resumes the session after a restart.
//
// Channels: AIN1 = light sensor (YL-40 jumper P5), AIN2 = battery through a 100k / 220k divider.
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "os/app.h"

namespace apps::lightlog {

constexpr int kLightCh = 1;
constexpr int kBatCh = 2;
constexpr uint32_t kSampleMs = 50;          // 20 Hz per channel
constexpr uint32_t kWindowMs = 10000;       // one CSV row every 10 s
constexpr uint32_t kSyncMs = 60000;         // fsync (and save progress) every minute
constexpr uint32_t kVrefMv = 3300;          // PCF8591 VREF = board 3.3 V on the YL-40
// Nominal divider: V_bat = V_pin * (100k + 220k) / 220k. Phase 4 adds a multimeter correction.
constexpr uint32_t kDivNum = 320, kDivDen = 220;

struct Window {                             // statistics of one finished window
  uint16_t samples;                         // valid reads (0 = sensor not answering)
  uint16_t errors;                          // failed reads
  float light_avg;
  uint8_t light_min, light_max;
  float bat_raw_avg;
  uint8_t bat_raw_min, bat_raw_max;
};

struct Status {
  bool logging;                             // a session is active (possibly waiting for the card)
  bool sd;                                  // card mounted
  bool file_open;                           // rows are being written
  bool sensor_ok;                           // last read answered
  bool clock_ok;                            // wall clock set (SNTP)
  bool have_window;                         // `last` is valid
  uint8_t light_now, bat_raw_now;           // latest sample
  Window last;                              // last finished window
  uint32_t rows;                            // rows written in this session (since boot)
  uint32_t t_s;                             // session time
  char file[64];                            // path of the session file
  char error[48];                           // last problem, empty when none
};

// Battery voltage (mV) from a raw ADC value, with the nominal divider.
inline uint32_t batMv(float raw) { return (uint32_t)(raw * kVrefMv / 255.0f * kDivNum / kDivDen + 0.5f); }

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

 private:
  struct Acc {
    uint32_t n = 0, err = 0;
    uint32_t light_sum = 0, bat_sum = 0;
    uint8_t light_min = 255, light_max = 0, bat_min = 255, bat_max = 0;
  };

  // svc task only (mu_ not held unless stated).
  void sample();
  void closeWindow();
  void startSession();
  void stopSession();
  void resumeSession();
  bool openFile(const char* note);
  void closeFile();
  void writeRow(const Window& w);
  void syncFile();
  uint32_t sessionSeconds() const;
  void setError(const char* fmt, ...) __attribute__((format(printf, 2, 3)));

  os::Context* ctx_ = nullptr;
  os::Analog* adc_ = nullptr;
  os::Fs* fs_ = nullptr;
  std::mutex mu_;                           // guards st_ and the request flags

  Status st_{};
  bool live_ = false, want_start_ = false, want_stop_ = false;
  bool resume_pending_ = false;

  Acc acc_;
  uint32_t win_start_ = 0;                  // nowMs() at the start of the current window
  uint32_t t_base_ms_ = 0;                  // nowMs() when t_off_s_ applied
  uint32_t t_off_s_ = 0;                    // session seconds at t_base_ms_
  int64_t start_utc_ms_ = 0;                // 0 = clock was not set at the start
  uint32_t last_sync_ = 0;
  bool dirty_ = false;                      // rows written since the last fsync
  FILE* f_ = nullptr;
  char* iobuf_ = nullptr;                   // stdio buffer (arena), one flush per minute
};

// Valid after the service was created (null before).
LightLogService* service();

}  // namespace apps::lightlog
