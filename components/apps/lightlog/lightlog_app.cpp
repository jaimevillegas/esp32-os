// Light logger UI. The service (lightlog_svc.cpp) is the source of truth: this screen only shows
// its status and history and forwards commands, so closing the app never interrupts a session.
//
// Main view, inside the 456 x 264 content area:
//   y   0.. 26  state chip, stage badge, session clock
//   y  30..170  chart of the session: light (amber, 0..255, left) and battery (blue, auto range),
//               with the calibrated dark / eco / normal levels as thin reference lines
//   y 174..192  live values and the chart span
//   y 194..212  stage changes (or the last error, in red)
//   y 216..264  Calibrate | file and rows | Start / hold-to-stop
//
// Calibration view (covers the main view): set the dark / normal / eco light levels from the
// live reading, and enter the pack voltage read with a multimeter.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "lightlog_svc.h"
#include "os/app.h"

namespace apps::lightlog {

namespace {

constexpr uint32_t kBg = 0x0E1116, kCard = 0x1C2128;
constexpr uint32_t kText = 0xE6EDF3, kDim = 0x8B949E, kFaint = 0x484F58;
constexpr uint32_t kGreen = 0x3FB950, kAmber = 0xD29922, kRed = 0xF85149, kBlue = 0x58A6FF;
constexpr int kW = 456, kH = 264;
constexpr uint32_t kRefreshMs = 250;
constexpr int kChartEvery = 8;              // chart redraw every 2 s (the data changes every 10 s)
constexpr int kChartPts = 228;              // 2 px per point
constexpr int kChartH = 140;

void fmtDuration(char* out, size_t cap, uint32_t s) {
  snprintf(out, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
}

const char* baseName(const char* path) {
  const char* s = strrchr(path, '/');
  return s ? s + 1 : path;
}

void fmtVolts(char* out, size_t cap, uint32_t mv) {
  snprintf(out, cap, "%u.%02u V", (unsigned)(mv / 1000), (unsigned)(mv % 1000 / 10));
}

const char* stageLabel(Stage s) {
  switch (s) {
    case Stage::Normal: return "NORMAL";
    case Stage::Eco: return "ECO";
    case Stage::LateralOff: return "LATERAL OFF";
    case Stage::Cut: return "PACK CUT";
    default: return "";
  }
}

uint32_t stageColor(Stage s) {
  switch (s) {
    case Stage::Normal: return kGreen;
    case Stage::Eco: return kAmber;
    default: return kRed;
  }
}

}  // namespace

class LightLogApp final : public os::App {
 public:
  void onCreate(os::Context& ctx) override { ctx_ = &ctx; }

  void onStart(lv_obj_t* root) override {
    root_ = root;
    lv_obj_set_style_bg_color(root, lv_color_hex(kBg), 0);

    chip_ = label(root, &lv_font_montserrat_20, kDim);
    lv_obj_set_pos(chip_, 0, 0);
    stage_ = label(root, &lv_font_montserrat_20, kDim);
    lv_obj_set_pos(stage_, 190, 0);
    clock_ = label(root, &lv_font_montserrat_20, kText);
    lv_obj_align(clock_, LV_ALIGN_TOP_RIGHT, 0, 0);

    buildChart(root);

    values_ = label(root, &lv_font_montserrat_14, kText);
    lv_obj_set_pos(values_, 0, 174);
    events_ = label(root, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(events_, 0, 194);
    lv_obj_set_width(events_, kW);
    lv_label_set_long_mode(events_, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_t* cal = button(root, LV_SYMBOL_SETTINGS "  Calibrate", 0, 216, 128, 48, onOpenCal);
    (void)cal;
    file_ = label(root, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(file_, 136, 222);
    lv_obj_set_width(file_, 152);
    lv_label_set_long_mode(file_, LV_LABEL_LONG_MODE_DOTS);
    rows_ = label(root, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(rows_, 136, 242);

    btn_ = lv_button_create(root);
    lv_obj_set_size(btn_, 160, 48);
    lv_obj_align(btn_, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    btn_lbl_ = lv_label_create(btn_);
    lv_obj_center(btn_lbl_);
    // SHORT_CLICKED, not CLICKED: LVGL also sends CLICKED on the release that ends a long press,
    // which would restart the session right after "hold to stop".
    lv_obj_add_event_cb(btn_, onClick, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_add_event_cb(btn_, onLongPress, LV_EVENT_LONG_PRESSED, this);

    refresh();
    refreshChart();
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
  // ---- widgets ------------------------------------------------------------------------------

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

  lv_obj_t* button(lv_obj_t* parent, const char* text, int x, int y, int w, int h, lv_event_cb_t cb) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_t* l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
    return b;
  }

  void buildChart(lv_obj_t* root) {
    chart_ = lv_chart_create(root);
    lv_obj_set_pos(chart_, 0, 30);
    lv_obj_set_size(chart_, kW, kChartH);
    lv_chart_set_type(chart_, LV_CHART_TYPE_LINE);
    lv_chart_set_update_mode(chart_, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_div_line_count(chart_, 5, 0);
    lv_chart_set_axis_range(chart_, LV_CHART_AXIS_PRIMARY_Y, 0, 255);
    lv_chart_set_axis_range(chart_, LV_CHART_AXIS_SECONDARY_Y, 0, 5000);
    lv_obj_set_style_bg_color(chart_, lv_color_hex(kCard), 0);
    lv_obj_set_style_border_width(chart_, 0, 0);
    lv_obj_set_style_radius(chart_, 8, 0);
    lv_obj_set_style_pad_all(chart_, 6, 0);
    lv_obj_set_style_line_color(chart_, lv_color_hex(0x2A313A), LV_PART_MAIN);
    lv_obj_set_style_line_width(chart_, 2, LV_PART_ITEMS);
    lv_obj_set_style_width(chart_, 0, LV_PART_INDICATOR);     // no point markers
    lv_obj_set_style_height(chart_, 0, LV_PART_INDICATOR);
    // Reference lines first, so the data is drawn over them.
    ref_dark_ = lv_chart_add_series(chart_, lv_color_hex(kFaint), LV_CHART_AXIS_PRIMARY_Y);
    ref_eco_ = lv_chart_add_series(chart_, lv_color_hex(0x6B5414), LV_CHART_AXIS_PRIMARY_Y);
    ref_normal_ = lv_chart_add_series(chart_, lv_color_hex(0x1F5C2A), LV_CHART_AXIS_PRIMARY_Y);
    ser_bat_ = lv_chart_add_series(chart_, lv_color_hex(kBlue), LV_CHART_AXIS_SECONDARY_Y);
    ser_light_ = lv_chart_add_series(chart_, lv_color_hex(kAmber), LV_CHART_AXIS_PRIMARY_Y);
    lv_chart_set_point_count(chart_, 2);
    for (lv_chart_series_t* s : {ref_dark_, ref_eco_, ref_normal_, ser_bat_, ser_light_})
      lv_chart_set_all_values(chart_, s, LV_CHART_POINT_NONE);

    empty_ = label(chart_, &lv_font_montserrat_14, kDim);
    lv_label_set_text(empty_, "No history yet: the chart fills while a session runs\n(one point every 10 s).");
    lv_obj_set_style_text_align(empty_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(empty_);
    legend_ = label(chart_, &lv_font_montserrat_14, kDim);
    lv_obj_align(legend_, LV_ALIGN_TOP_RIGHT, -2, 0);
  }

  // ---- refresh ------------------------------------------------------------------------------

  void refresh() {
    LightLogService* s = service();
    if (!s) {
      lv_label_set_text(chip_, "Service not running");
      return;
    }
    const Status st = s->status();
    char buf[128];

    const char* state;
    uint32_t color;
    if (!st.logging) { state = LV_SYMBOL_STOP "  Stopped"; color = kDim; }
    else if (!st.file_open) { state = LV_SYMBOL_WARNING "  No card"; color = kAmber; }
    else if (!st.sensor_ok) { state = LV_SYMBOL_WARNING "  No sensor"; color = kAmber; }
    else { state = LV_SYMBOL_PLAY "  Logging"; color = kGreen; }
    lv_label_set_text(chip_, state);
    lv_obj_set_style_text_color(chip_, lv_color_hex(color), 0);

    if (st.stage != Stage::Unknown) {
      lv_label_set_text(stage_, stageLabel(st.stage));
      lv_obj_set_style_text_color(stage_, lv_color_hex(stageColor(st.stage)), 0);
    } else {
      lv_label_set_text(stage_, st.cal.lightOk() ? "..." : "not calibrated");
      lv_obj_set_style_text_color(stage_, lv_color_hex(kDim), 0);
    }
    if (st.logging) fmtDuration(buf, sizeof buf, st.t_s);
    else buf[0] = 0;
    lv_label_set_text(clock_, buf);

    // Live values.
    if (st.sensor_ok) {
      char v[16], pct[16] = "";
      fmtVolts(v, sizeof v, batMv(st.bat_raw_now, st.cal.bat_factor_e4));
      const float p = st.cal.pct(st.light_now);
      if (p >= -50.0f) snprintf(pct, sizeof pct, " (%.0f%%)", p);
      snprintf(buf, sizeof buf, "Light %u%s    Battery %s%s", st.light_now, pct, v,
               st.cal.bat_factor_e4 ? "" : " (not calibrated)");
    } else {
      snprintf(buf, sizeof buf, LV_SYMBOL_WARNING " PCF8591 not answering");
    }
    lv_label_set_text(values_, buf);

    // Stage changes, newest first; an error takes the line while it lasts.
    if (st.error[0]) {
      lv_label_set_text(events_, st.error);
      lv_obj_set_style_text_color(events_, lv_color_hex(kRed), 0);
    } else {
      size_t n = 0;
      buf[0] = 0;
      for (int i = 0; i < st.n_events && n < sizeof buf - 40; i++) {
        const StageEvent& e = st.events[i];
        char when[16];
        if (e.utc_ms) {
          const time_t t = (time_t)(e.utc_ms / 1000);
          struct tm lt;
          localtime_r(&t, &lt);
          strftime(when, sizeof when, "%H:%M", &lt);
        } else {
          fmtDuration(when, sizeof when, e.t_s);
        }
        n += snprintf(buf + n, sizeof buf - n, "%s%s %s", i ? "   " : "", when, stageName(e.to));
      }
      if (!st.n_events) {
        snprintf(buf, sizeof buf, "%s", st.clock_ok ? "No stage changes yet" : "Clock not set: Wi-Fi gives the time");
      }
      lv_label_set_text(events_, buf);
      lv_obj_set_style_text_color(events_, lv_color_hex(kDim), 0);
    }

    // File and rows.
    if (st.file[0]) {
      lv_label_set_text_fmt(file_, LV_SYMBOL_SD_CARD " %s", baseName(st.file));
      lv_label_set_text_fmt(rows_, "%u rows", (unsigned)st.rows);
    } else {
      lv_label_set_text_fmt(file_, LV_SYMBOL_SD_CARD " %s", st.sd ? "card ready" : "no card");
      lv_label_set_text(rows_, "");
    }
    lv_label_set_text(btn_lbl_, st.logging ? "Hold to stop" : LV_SYMBOL_PLAY "  Start");
    lv_obj_set_style_bg_color(btn_, lv_color_hex(st.logging ? kRed : kBlue), 0);
    logging_ = st.logging;
    cal_ = st.cal;

    if (++chart_tick_ >= kChartEvery) {
      chart_tick_ = 0;
      refreshChart();
    }
    if (cal_panel_) refreshCal(st);
  }

  void refreshChart() {
    LightLogService* s = service();
    if (!s) return;
    uint32_t span_s = 0;
    const int n = s->chart(light_pts_, bat_pts_, kChartPts, span_s);
    lv_obj_add_flag(empty_, LV_OBJ_FLAG_HIDDEN);
    if (n == 0) lv_obj_remove_flag(empty_, LV_OBJ_FLAG_HIDDEN);
    const int pts = n < 2 ? 2 : n;
    lv_chart_set_point_count(chart_, (uint32_t)pts);

    // Battery in mV on its own axis, scaled to the data with a little margin.
    int32_t lo = INT32_MAX, hi = INT32_MIN;
    for (int i = 0; i < pts; i++) {
      const bool ok = i < n && !std::isnan(light_pts_[i]);
      lv_chart_set_series_value_by_id(chart_, ser_light_, (uint32_t)i, ok ? lroundf(light_pts_[i]) : LV_CHART_POINT_NONE);
      int32_t mv = LV_CHART_POINT_NONE;
      if (ok && bat_pts_[i] > 1.0f) {
        mv = (int32_t)batMv(bat_pts_[i], cal_.bat_factor_e4);
        if (mv < lo) lo = mv;
        if (mv > hi) hi = mv;
      }
      lv_chart_set_series_value_by_id(chart_, ser_bat_, (uint32_t)i, mv);
    }
    if (lo <= hi) {
      const int32_t margin = (hi - lo) / 10 + 50;
      lv_chart_set_axis_range(chart_, LV_CHART_AXIS_SECONDARY_Y, lo - margin, hi + margin);
    }
    lv_chart_set_all_values(chart_, ref_dark_, cal_.dark >= 0 ? cal_.dark : LV_CHART_POINT_NONE);
    lv_chart_set_all_values(chart_, ref_eco_, cal_.eco >= 0 ? cal_.eco : LV_CHART_POINT_NONE);
    lv_chart_set_all_values(chart_, ref_normal_, cal_.normal >= 0 ? cal_.normal : LV_CHART_POINT_NONE);
    lv_chart_refresh(chart_);

    char span[16], buf[80];
    fmtDuration(span, sizeof span, span_s);
    if (lo <= hi) {
      char a[12], b[12];
      fmtVolts(a, sizeof a, (uint32_t)lo);
      fmtVolts(b, sizeof b, (uint32_t)hi);
      snprintf(buf, sizeof buf, "%s   bat %s..%s", span, a, b);
    } else {
      snprintf(buf, sizeof buf, "%s", n ? span : "");
    }
    lv_label_set_text(legend_, buf);
  }

  // ---- calibration view ---------------------------------------------------------------------

  void openCal() {
    if (cal_panel_) return;
    cal_panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(cal_panel_);
    lv_obj_set_size(cal_panel_, kW, kH);
    lv_obj_set_style_bg_color(cal_panel_, lv_color_hex(kBg), 0);
    lv_obj_set_style_bg_opa(cal_panel_, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(cal_panel_, false);
    lv_obj_set_clickable(cal_panel_, true);

    lv_obj_t* t = label(cal_panel_, &lv_font_montserrat_20, kText);
    lv_label_set_text(t, "Calibration");
    lv_obj_set_pos(t, 0, 4);
    button(cal_panel_, LV_SYMBOL_CLOSE, kW - 52, 0, 52, 36, onCloseCal);

    // Light: each button stores the mean of the last second for that level.
    lv_obj_t* lc = card(cal_panel_, 0, 40, kW, 110);
    cal_light_ = label(lc, &lv_font_montserrat_14, kText);
    lv_obj_set_pos(cal_light_, 0, 0);
    lv_obj_t* hint = label(lc, &lv_font_montserrat_14, kDim);
    lv_label_set_text(hint, "Put the hard hat in each mode, wait 2 s, tap its button.");
    lv_obj_set_pos(hint, 0, 20);
    cal_dark_ = button(lc, "", 0, 46, 104, 46, onCalDark);
    cal_normal_ = button(lc, "", 110, 46, 104, 46, onCalNormal);
    cal_eco_ = button(lc, "", 220, 46, 104, 46, onCalEco);
    lv_obj_t* clr = button(lc, "Clear", 330, 46, 110, 46, onCalClearLight);
    lv_obj_set_style_bg_color(clr, lv_color_hex(0x30363D), 0);

    // Battery: enter the multimeter reading, the service derives the correction factor.
    lv_obj_t* bc = card(cal_panel_, 0, 156, kW, 108);
    cal_bat_ = label(bc, &lv_font_montserrat_14, kText);
    lv_obj_set_pos(cal_bat_, 0, 0);
    button(bc, "-0.1", 0, 22, 52, 40, onMinus100);
    button(bc, "-.01", 56, 22, 52, 40, onMinus10);
    cal_entry_ = label(bc, &lv_font_montserrat_20, kAmber);
    lv_obj_set_width(cal_entry_, 92);
    lv_obj_set_style_text_align(cal_entry_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(cal_entry_, 112, 31);
    button(bc, "+.01", 208, 22, 52, 40, onPlus10);
    button(bc, "+0.1", 264, 22, 52, 40, onPlus100);
    button(bc, "Apply", 330, 22, 110, 40, onCalApplyBat);
    cal_msg_ = label(bc, &lv_font_montserrat_14, kDim);
    lv_obj_set_pos(cal_msg_, 0, 70);
    lv_obj_set_width(cal_msg_, 322);
    lv_label_set_long_mode(cal_msg_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t* bclr = button(bc, "Clear", 330, 66, 110, 26, onCalClearBat);
    lv_obj_set_style_bg_color(bclr, lv_color_hex(0x30363D), 0);

    // Start the entry at what the screen shows now, so a small correction is a few taps.
    entry_mv_ = 0;
    if (LightLogService* s = service()) {
      const Status st = s->status();
      if (st.sensor_ok) entry_mv_ = (int32_t)(batMv(st.bat_raw_1s, st.cal.bat_factor_e4) + 5) / 10 * 10;
      lv_label_set_text(cal_msg_, "Measure the pack with a multimeter, enter it, Apply.");
      refreshCal(st);
    }
  }

  void closeCal() {
    if (cal_panel_) lv_obj_delete(cal_panel_);
    cal_panel_ = nullptr;
    refreshChart();                          // reference lines may have moved
  }

  void refreshCal(const Status& st) {
    char buf[96];
    if (st.sensor_ok) snprintf(buf, sizeof buf, "LIGHT now %.0f  (mean of the last second)", st.light_1s);
    else snprintf(buf, sizeof buf, "LIGHT now --  (PCF8591 not answering)");
    lv_label_set_text(cal_light_, buf);
    calButton(cal_dark_, "Dark", st.cal.dark);
    calButton(cal_normal_, "Normal", st.cal.normal);
    calButton(cal_eco_, "Eco", st.cal.eco);

    char now[12], nom[12], f[24] = "none";
    fmtVolts(now, sizeof now, batMv(st.bat_raw_1s, st.cal.bat_factor_e4));
    fmtVolts(nom, sizeof nom, batMv(st.bat_raw_1s, 0));
    if (st.cal.bat_factor_e4)
      snprintf(f, sizeof f, "%u.%04u", (unsigned)(st.cal.bat_factor_e4 / 10000), (unsigned)(st.cal.bat_factor_e4 % 10000));
    snprintf(buf, sizeof buf, "BATTERY now %s  (nominal %s, raw %.0f, factor %s)", now, nom, st.bat_raw_1s, f);
    lv_label_set_text(cal_bat_, buf);
    lv_label_set_text_fmt(cal_entry_, "%d.%02d V", (int)(entry_mv_ / 1000), (int)(entry_mv_ % 1000 / 10));
  }

  static void calButton(lv_obj_t* b, const char* name, int16_t v) {
    lv_obj_t* l = lv_obj_get_child(b, 0);
    if (v >= 0) lv_label_set_text_fmt(l, "%s\n%d", name, v);
    else lv_label_set_text_fmt(l, "%s\nnot set", name);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  }

  void calLight(LightLogService::CalPoint p) {
    LightLogService* s = service();
    if (!s) return;
    if (!s->calibrateLight(p)) {
      lv_label_set_text(cal_msg_, LV_SYMBOL_WARNING " Light sensor not answering");
      return;
    }
    const Status st = s->status();
    if (st.cal.dark >= 0 && st.cal.normal >= 0 && !st.cal.lightOk())
      lv_label_set_text(cal_msg_, LV_SYMBOL_WARNING " Normal must be brighter than dark");
    else
      lv_label_set_text(cal_msg_, LV_SYMBOL_OK " Light level saved");
    refreshCal(st);
  }

  void calBattery(uint32_t mv) {
    LightLogService* s = service();
    if (!s) return;
    if (!s->calibrateBattery(mv)) {
      lv_label_set_text(cal_msg_, LV_SYMBOL_WARNING " No battery on AIN2: nothing to correct");
      return;
    }
    lv_label_set_text(cal_msg_, mv ? LV_SYMBOL_OK " Battery correction saved" : "Battery correction cleared");
    refreshCal(s->status());
  }

  void step(int32_t d) {
    entry_mv_ += d;
    if (entry_mv_ < 0) entry_mv_ = 0;
    if (entry_mv_ > 9990) entry_mv_ = 9990;
    lv_label_set_text_fmt(cal_entry_, "%d.%02d V", (int)(entry_mv_ / 1000), (int)(entry_mv_ % 1000 / 10));
  }

  // ---- session control ----------------------------------------------------------------------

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
  static void onOpenCal(lv_event_t* e) { self(e)->openCal(); }
  static void onCloseCal(lv_event_t* e) { self(e)->closeCal(); }
  static void onCalDark(lv_event_t* e) { self(e)->calLight(LightLogService::CalPoint::Dark); }
  static void onCalNormal(lv_event_t* e) { self(e)->calLight(LightLogService::CalPoint::Normal); }
  static void onCalEco(lv_event_t* e) { self(e)->calLight(LightLogService::CalPoint::Eco); }
  static void onCalClearLight(lv_event_t* e) {
    if (LightLogService* s = service()) s->clearLightCalibration();
    lv_label_set_text(self(e)->cal_msg_, "Light levels cleared");
  }
  static void onCalApplyBat(lv_event_t* e) { self(e)->calBattery((uint32_t)self(e)->entry_mv_); }
  static void onCalClearBat(lv_event_t* e) { self(e)->calBattery(0); }
  static void onMinus100(lv_event_t* e) { self(e)->step(-100); }
  static void onMinus10(lv_event_t* e) { self(e)->step(-10); }
  static void onPlus10(lv_event_t* e) { self(e)->step(10); }
  static void onPlus100(lv_event_t* e) { self(e)->step(100); }
  static void onTimer(lv_timer_t* t) { static_cast<LightLogApp*>(lv_timer_get_user_data(t))->refresh(); }

  os::Context* ctx_ = nullptr;
  lv_obj_t* root_ = nullptr;
  bool logging_ = false;
  Calibration cal_;
  int chart_tick_ = 0;
  int32_t entry_mv_ = 0;
  lv_timer_t* timer_ = nullptr;
  lv_obj_t *chip_ = nullptr, *stage_ = nullptr, *clock_ = nullptr, *values_ = nullptr, *events_ = nullptr,
           *file_ = nullptr, *rows_ = nullptr, *btn_ = nullptr, *btn_lbl_ = nullptr;
  lv_obj_t *chart_ = nullptr, *empty_ = nullptr, *legend_ = nullptr;
  lv_chart_series_t *ser_light_ = nullptr, *ser_bat_ = nullptr, *ref_dark_ = nullptr, *ref_eco_ = nullptr,
                    *ref_normal_ = nullptr;
  lv_obj_t *cal_panel_ = nullptr, *cal_light_ = nullptr, *cal_dark_ = nullptr, *cal_normal_ = nullptr,
           *cal_eco_ = nullptr, *cal_bat_ = nullptr, *cal_entry_ = nullptr, *cal_msg_ = nullptr;
  float light_pts_[kChartPts] = {}, bat_pts_[kChartPts] = {};
};

extern const os::Manifest kManifest;
const os::Manifest kManifest = {
    .id = "lightlog",
    .name = "Light logger",
    .icon = nullptr,
    .glyph = LV_SYMBOL_EYE_OPEN,
    .perms = os::IO | os::SD,
    .psram_arena = 128 * 1024,     // stdio buffer (1 KB) + chart history (16 KB) + UI
    .sram_budget = 0,
    .background = true,
    .make = os::makeApp<LightLogApp>,
    .make_service = os::makeService<LightLogService>,
};

}  // namespace apps::lightlog
