// Light logger UI (phase 3: live values and session control; the chart comes in phase 4).
// The service (lightlog_svc.cpp) is the source of truth: this screen only shows its status and
// forwards Start / Stop, so closing the app never interrupts a session.
//
// Layout inside the 456 x 264 content area:
//   y   0.. 28  state chip (left), session clock (right)
//   y  36..112  two cards: light (raw + bar) | battery (raw + approximate volts)
//   y 120..200  session details: file, rows, last window, clock
//   y 212..264  error line (left), Start / hold-to-stop button (right)
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>

#include "lightlog_svc.h"
#include "os/app.h"

namespace apps::lightlog {

namespace {

constexpr uint32_t kBg = 0x0E1116, kCard = 0x1C2128;
constexpr uint32_t kText = 0xE6EDF3, kDim = 0x8B949E;
constexpr uint32_t kGreen = 0x3FB950, kAmber = 0xD29922, kRed = 0xF85149, kBlue = 0x58A6FF;
constexpr int kW = 456;
constexpr uint32_t kRefreshMs = 250;

void fmtDuration(char* out, size_t cap, uint32_t s) {
  snprintf(out, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
}

const char* baseName(const char* path) {
  const char* s = strrchr(path, '/');
  return s ? s + 1 : path;
}

}  // namespace

class LightLogApp final : public os::App {
 public:
  void onCreate(os::Context& ctx) override { ctx_ = &ctx; }

  void onStart(lv_obj_t* root) override {
    lv_obj_set_style_bg_color(root, lv_color_hex(kBg), 0);

    chip_ = label(root, &lv_font_montserrat_20, kDim);
    lv_obj_set_pos(chip_, 0, 0);
    clock_ = label(root, &lv_font_montserrat_20, kText);
    lv_obj_align(clock_, LV_ALIGN_TOP_RIGHT, 0, 0);

    lv_obj_t* lc = card(root, 0, 36, 222, 76);
    title(lc, "LIGHT  (AIN1)");
    light_ = label(lc, &lv_font_montserrat_28, kText);
    lv_obj_set_pos(light_, 0, 18);
    light_bar_ = lv_bar_create(lc);
    lv_obj_set_size(light_bar_, 110, 10);
    lv_obj_set_pos(light_bar_, 92, 32);
    lv_bar_set_range(light_bar_, 0, 255);
    lv_obj_set_style_bg_color(light_bar_, lv_color_hex(kAmber), LV_PART_INDICATOR);

    lv_obj_t* bc = card(root, 234, 36, 222, 76);
    title(bc, "BATTERY  (AIN2)");
    bat_ = label(bc, &lv_font_montserrat_28, kText);
    lv_obj_set_pos(bat_, 0, 18);
    bat_raw_ = label(bc, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(bat_raw_, 120, 30);

    lv_obj_t* sc = card(root, 0, 120, kW, 82);
    file_ = label(sc, &lv_font_montserrat_14, kText);
    lv_obj_set_pos(file_, 0, 0);
    window_ = label(sc, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(window_, 0, 22);
    info_ = label(sc, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(info_, 0, 44);

    error_ = label(root, &lv_font_montserrat_14, kRed);
    lv_obj_set_pos(error_, 0, 226);
    lv_obj_set_width(error_, 280);
    lv_label_set_long_mode(error_, LV_LABEL_LONG_MODE_DOTS);

    btn_ = lv_button_create(root);
    lv_obj_set_size(btn_, 160, 48);
    lv_obj_align(btn_, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    btn_lbl_ = lv_label_create(btn_);
    lv_obj_center(btn_lbl_);
    lv_obj_add_event_cb(btn_, onClick, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(btn_, onLongPress, LV_EVENT_LONG_PRESSED, this);

    refresh();
  }

  void onResume() override {
    if (LightLogService* s = service()) s->setLive(true);
    if (!timer_) timer_ = lv_timer_create(onTimer, kRefreshMs, this);
  }

  void onPause() override {
    if (LightLogService* s = service()) s->setLive(false);
    if (timer_) {
      lv_timer_delete(timer_);
      timer_ = nullptr;
    }
  }

 private:
  static lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, "");
    return l;
  }

  static lv_obj_t* card(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(kCard), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 8, 0);
    lv_obj_set_style_pad_all(c, 8, 0);
    lv_obj_set_scrollable(c, false);
    return c;
  }

  static void title(lv_obj_t* parent, const char* text) {
    lv_obj_t* t = label(parent, &lv_font_montserrat_14, kDim);
    lv_label_set_text(t, text);
    lv_obj_set_pos(t, 0, 0);
  }

  void refresh() {
    LightLogService* s = service();
    if (!s) {
      lv_label_set_text(chip_, "Service not running");
      return;
    }
    const Status st = s->status();
    char buf[96];

    // State chip and session clock.
    const char* state;
    uint32_t color;
    if (!st.logging) { state = LV_SYMBOL_STOP "  Stopped"; color = kDim; }
    else if (!st.file_open) { state = LV_SYMBOL_WARNING "  Waiting for the card"; color = kAmber; }
    else if (!st.sensor_ok) { state = LV_SYMBOL_WARNING "  Logging, no sensor"; color = kAmber; }
    else { state = LV_SYMBOL_PLAY "  Logging"; color = kGreen; }
    lv_label_set_text(chip_, state);
    lv_obj_set_style_text_color(chip_, lv_color_hex(color), 0);
    if (st.logging) fmtDuration(buf, sizeof buf, st.t_s);
    else buf[0] = 0;
    lv_label_set_text(clock_, buf);

    // Live values.
    if (st.sensor_ok) {
      lv_label_set_text_fmt(light_, "%u", st.light_now);
      lv_bar_set_value(light_bar_, st.light_now, LV_ANIM_OFF);
      const uint32_t mv = batMv(st.bat_raw_now);
      lv_label_set_text_fmt(bat_, "%u.%02u V", (unsigned)(mv / 1000), (unsigned)(mv % 1000 / 10));
      lv_label_set_text_fmt(bat_raw_, "raw %u\nnot calibrated", st.bat_raw_now);
    } else {
      lv_label_set_text(light_, "--");
      lv_bar_set_value(light_bar_, 0, LV_ANIM_OFF);
      lv_label_set_text(bat_, "--");
      lv_label_set_text(bat_raw_, "PCF8591 not\nanswering");
    }

    // Session details.
    if (st.file[0]) snprintf(buf, sizeof buf, LV_SYMBOL_SD_CARD "  %s   %u rows", baseName(st.file), (unsigned)st.rows);
    else snprintf(buf, sizeof buf, LV_SYMBOL_SD_CARD "  %s", st.sd ? "card ready" : "no card");
    lv_label_set_text(file_, buf);
    if (st.have_window && st.last.samples) {
      snprintf(buf, sizeof buf, "Last 10 s: light %.1f (%u..%u)   battery %u mV", st.last.light_avg,
               st.last.light_min, st.last.light_max, (unsigned)batMv(st.last.bat_raw_avg));
    } else {
      snprintf(buf, sizeof buf, "Last 10 s: --");
    }
    lv_label_set_text(window_, buf);
    int64_t utc;
    if (ctx_->device().wallTimeMs(utc)) {
      const time_t t = (time_t)(utc / 1000);
      struct tm lt;
      localtime_r(&t, &lt);
      strftime(buf, sizeof buf, "Clock %H:%M:%S (UTC%z), rows stamped in UTC", &lt);
    } else {
      snprintf(buf, sizeof buf, "Clock not set yet: rows get UTC once Wi-Fi syncs it");
    }
    lv_label_set_text(info_, buf);

    lv_label_set_text(error_, st.error);
    lv_label_set_text(btn_lbl_, st.logging ? "Hold to stop" : LV_SYMBOL_PLAY "  Start");
    lv_obj_set_style_bg_color(btn_, lv_color_hex(st.logging ? kRed : kBlue), 0);
    logging_ = st.logging;
  }

  // Start on a tap; stopping needs a long press, so a stray touch at night cannot end the test.
  void click() {
    if (!logging_ && service()) service()->requestStart();
  }
  void longPress() {
    if (logging_ && service()) service()->requestStop();
  }

  static LightLogApp* self(lv_event_t* e) { return static_cast<LightLogApp*>(lv_event_get_user_data(e)); }
  static void onClick(lv_event_t* e) { self(e)->click(); }
  static void onLongPress(lv_event_t* e) { self(e)->longPress(); }
  static void onTimer(lv_timer_t* t) { static_cast<LightLogApp*>(lv_timer_get_user_data(t))->refresh(); }

  os::Context* ctx_ = nullptr;
  bool logging_ = false;
  lv_timer_t* timer_ = nullptr;
  lv_obj_t *chip_ = nullptr, *clock_ = nullptr, *light_ = nullptr, *light_bar_ = nullptr, *bat_ = nullptr,
           *bat_raw_ = nullptr, *file_ = nullptr, *window_ = nullptr, *info_ = nullptr, *error_ = nullptr,
           *btn_ = nullptr, *btn_lbl_ = nullptr;
};

extern const os::Manifest kManifest;
const os::Manifest kManifest = {
    .id = "lightlog",
    .name = "Light logger",
    .icon = nullptr,
    .glyph = LV_SYMBOL_EYE_OPEN,
    .perms = os::IO | os::SD,
    .psram_arena = 128 * 1024,     // stdio buffer now; the chart history (phase 4) goes here too
    .sram_budget = 0,
    .background = true,
    .make = os::makeApp<LightLogApp>,
    .make_service = os::makeService<LightLogService>,
};

}  // namespace apps::lightlog
