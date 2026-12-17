#include "text_viewer.h"

#include <cstdio>
#include <cstring>

namespace apps::files {

namespace {

constexpr int kW = 456, kH = 264;
constexpr int kBarH = 40;
constexpr int kBtnW = 44, kBtnH = 36, kBtnGap = 4;
constexpr uint32_t kBg = 0x0E1116, kCell = 0x161B24, kBorder = 0x2A313A;
constexpr uint32_t kText = 0xE6EDF3, kDim = 0x8B949E, kHeadBg = 0x1F3047, kHeadText = 0x8FC1FF;

void stripEol(char* s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

// Reads one line into buf (cut at cap - 1 bytes, the rest of a long line is skipped).
// Returns false at the end of the file.
bool readLine(FILE* f, char* buf, size_t cap) {
  if (!fgets(buf, (int)cap, f)) return false;
  const size_t n = strlen(buf);
  if ((n == 0 || buf[n - 1] != '\n') && !feof(f)) {
    int c;
    while ((c = fgetc(f)) != EOF && c != '\n') {
    }
  }
  stripEol(buf);
  return true;
}

void humanSize(long b, char* out, size_t cap) {
  if (b < 1024) snprintf(out, cap, "%ld B", b);
  else if (b < 1024 * 1024) snprintf(out, cap, "%ld.%ld KB", b / 1024, b % 1024 * 10 / 1024);
  else snprintf(out, cap, "%ld.%ld MB", b / (1024 * 1024), b % (1024 * 1024) * 10 / (1024 * 1024));
}

lv_obj_t* barButton(lv_obj_t* parent, int slot, const char* text, lv_event_cb_t cb, void* user) {
  lv_obj_t* b = lv_button_create(parent);
  lv_obj_set_size(b, kBtnW, kBtnH);
  lv_obj_set_pos(b, kW - (5 - slot) * (kBtnW + kBtnGap) + kBtnGap, 0);
  lv_obj_t* l = lv_label_create(b);
  lv_label_set_text(l, text);
  lv_obj_center(l);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
  return b;
}

}  // namespace

// ---- open / close ---------------------------------------------------------------------------

bool TextViewer::open(lv_obj_t* parent, const char* path, const char* name, bool csv) {
  close();
  if (snprintf(path_, sizeof path_, "%s", path) >= (int)sizeof path_) return false;
  FILE* f = fopen(path_, "rb");
  if (!f) return false;
  fclose(f);
  csv_ = csv;
  header_off_ = -1;
  header_[0] = '\0';
  cols_ = 1;
  if (csv_) findHeader();
  if (csv_ && header_off_ < 0) csv_ = false;      // no data line: show it as plain text

  panel_ = lv_obj_create(parent);
  lv_obj_remove_style_all(panel_);
  lv_obj_set_size(panel_, kW, kH);
  lv_obj_set_style_bg_color(panel_, lv_color_hex(kBg), 0);
  lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
  lv_obj_set_scrollable(panel_, false);
  lv_obj_set_clickable(panel_, true);              // swallow taps meant for the list below

  const int text_w = kW - 5 * (kBtnW + kBtnGap) - 4;
  title_ = lv_label_create(panel_);
  lv_obj_set_style_text_color(title_, lv_color_hex(kText), 0);
  lv_obj_set_width(title_, text_w);
  lv_label_set_long_mode(title_, LV_LABEL_LONG_MODE_DOTS);
  lv_label_set_text(title_, name);
  lv_obj_set_pos(title_, 0, 0);
  status_ = lv_label_create(panel_);
  lv_obj_set_style_text_color(status_, lv_color_hex(kDim), 0);
  lv_obj_set_width(status_, text_w);
  lv_label_set_long_mode(status_, LV_LABEL_LONG_MODE_DOTS);
  lv_label_set_text(status_, "");
  lv_obj_set_pos(status_, 0, 20);

  barButton(panel_, 0, LV_SYMBOL_PREV, onFirst, this);
  barButton(panel_, 1, LV_SYMBOL_LEFT, onPrev, this);
  barButton(panel_, 2, LV_SYMBOL_RIGHT, onNext, this);
  barButton(panel_, 3, LV_SYMBOL_NEXT, onLast, this);
  barButton(panel_, 4, LV_SYMBOL_CLOSE, onClose, this);

  if (csv_) {
    table_ = lv_table_create(panel_);
    lv_obj_set_pos(table_, 0, kBarH + 4);
    lv_obj_set_size(table_, kW, kH - kBarH - 4);
    lv_obj_set_style_bg_color(table_, lv_color_hex(kBg), LV_PART_MAIN);
    lv_obj_set_style_border_width(table_, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(table_, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(table_, lv_color_hex(kCell), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(table_, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(table_, lv_color_hex(kText), LV_PART_ITEMS);
    lv_obj_set_style_text_font(table_, &lv_font_montserrat_14, LV_PART_ITEMS);
    lv_obj_set_style_border_color(table_, lv_color_hex(kBorder), LV_PART_ITEMS);
    lv_obj_set_style_border_width(table_, 1, LV_PART_ITEMS);
    lv_obj_set_style_pad_hor(table_, 6, LV_PART_ITEMS);
    lv_obj_set_style_pad_ver(table_, 3, LV_PART_ITEMS);
    lv_table_set_column_count(table_, (uint32_t)cols_);
    lv_obj_set_send_draw_task_events(table_, true);
    lv_obj_add_event_cb(table_, onDraw, LV_EVENT_DRAW_TASK_ADDED, this);
  } else {
    text_box_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(text_box_);
    lv_obj_set_pos(text_box_, 0, kBarH + 4);
    lv_obj_set_size(text_box_, kW, kH - kBarH - 4);
    lv_obj_set_style_bg_color(text_box_, lv_color_hex(kCell), 0);
    lv_obj_set_style_bg_opa(text_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(text_box_, 6, 0);
    lv_obj_set_scroll_dir(text_box_, LV_DIR_VER);
    text_lbl_ = lv_label_create(text_box_);
    lv_obj_set_style_text_color(text_lbl_, lv_color_hex(kText), 0);
    lv_obj_set_width(text_lbl_, kW - 12);
    lv_label_set_long_mode(text_lbl_, LV_LABEL_LONG_MODE_WRAP);
  }

  if (!show(0)) {
    close();
    return false;
  }
  return true;
}

void TextViewer::close() {
  if (panel_) lv_obj_delete(panel_);
  panel_ = title_ = status_ = table_ = text_box_ = text_lbl_ = nullptr;
}

// ---- reading --------------------------------------------------------------------------------

// The column header is the first line that is neither empty nor a '#' comment.
void TextViewer::findHeader() {
  FILE* f = fopen(path_, "rb");
  if (!f) return;
  for (int i = 0; i < 64; i++) {
    const long off = ftell(f);
    if (!readLine(f, line_, sizeof line_)) break;
    if (!line_[0] || line_[0] == '#') continue;
    header_off_ = off;
    snprintf(header_, sizeof header_, "%s", line_);
    cols_ = 1;
    for (const char* p = header_; *p; p++)
      if (*p == ',' && cols_ < kMaxCols) cols_++;
    break;
  }
  fclose(f);
}

// Offset of the line that starts `n` lines before `from` (`from` is a line start or the end).
long TextViewer::linesBefore(long from, int n) {
  if (from <= 0) return 0;
  FILE* f = fopen(path_, "rb");
  if (!f) return 0;
  long pos = from, result = 0;
  int count = 0;
  bool first = true, found = false;
  while (pos > 0 && !found) {
    const long chunk = pos > (long)sizeof text_ ? (long)sizeof text_ : pos;
    pos -= chunk;
    fseek(f, pos, SEEK_SET);
    const long got = (long)fread(text_, 1, (size_t)chunk, f);   // text_ as scratch
    for (long i = got - 1; i >= 0; i--) {
      if (first) {                          // the newline that ends the line just before `from`
        first = false;
        if (text_[i] == '\n') continue;
      }
      if (text_[i] == '\n' && ++count == n) {
        result = pos + i + 1;
        found = true;
        break;
      }
    }
  }
  fclose(f);
  return found ? result : 0;
}

bool TextViewer::show(long offset) {
  FILE* f = fopen(path_, "rb");
  if (!f) {
    lv_label_set_text(status_, LV_SYMBOL_WARNING " Cannot read the file");
    return false;
  }
  fseek(f, 0, SEEK_END);
  size_ = ftell(f);
  if (offset < 0) offset = 0;
  if (offset > size_) offset = size_;
  fseek(f, offset, SEEK_SET);
  page_start_ = offset;
  next_off_ = offset;

  int row = 0;
  size_t tlen = 0;
  text_[0] = '\0';
  if (csv_) {
    comment_rows_ = 0;
    memset(col_chars_, 0, sizeof col_chars_);
    lv_table_set_row_count(table_, 1);
    snprintf(line_, sizeof line_, "%s", header_);
    addCsvRow(row++, line_, false);         // the header is row 0 on every page
  }
  for (int i = 0; i < pageLines(); i++) {
    const long line_off = ftell(f);
    if (!readLine(f, line_, sizeof line_)) break;
    if (csv_) {
      if (line_off == header_off_) {        // already shown as row 0
        i--;
        next_off_ = ftell(f);
        continue;
      }
      addCsvRow(row++, line_, line_[0] == '#');
    } else {
      const size_t n = strlen(line_);
      if (tlen + n + 2 > sizeof text_) {    // page full: this line starts the next page
        next_off_ = line_off;
        break;
      }
      memcpy(text_ + tlen, line_, n);
      tlen += n;
      text_[tlen++] = '\n';
      text_[tlen] = '\0';
    }
    next_off_ = ftell(f);
  }
  fclose(f);

  if (csv_) {
    lv_table_set_row_count(table_, (uint32_t)row);
    for (int c = 0; c < cols_; c++) {
      int w = col_chars_[c] * 8 + 14;
      if (w < 44) w = 44;
      if (w > 240) w = 240;
      lv_table_set_column_width(table_, (uint32_t)c, w);
    }
    lv_obj_scroll_to_y(table_, 0, LV_ANIM_OFF);
  } else {
    if (tlen) text_[tlen - 1] = '\0';       // drop the last newline
    lv_label_set_text(text_lbl_, tlen ? text_ : "(empty)");
    lv_obj_scroll_to_y(text_box_, 0, LV_ANIM_OFF);
  }
  updateStatus();
  return true;
}

// Splits a simple CSV line (no quoted fields) into the table row. Comment lines span the row.
void TextViewer::addCsvRow(int row, char* line, bool comment) {
  if (comment) {
    lv_table_set_cell_value(table_, (uint32_t)row, 0, line);
    for (int c = 1; c < cols_; c++) lv_table_set_cell_value(table_, (uint32_t)row, (uint32_t)c, "");
    for (int c = 0; c + 1 < cols_; c++)
      lv_table_set_cell_ctrl(table_, (uint32_t)row, (uint32_t)c, LV_TABLE_CELL_CTRL_MERGE_RIGHT);
    if (row < 32) comment_rows_ |= 1u << row;
    return;
  }
  char* p = line;
  for (int c = 0; c < cols_; c++) {
    char* field = p;
    if (p) {
      char* comma = (c + 1 < cols_) ? strchr(p, ',') : nullptr;   // the last column keeps the rest
      if (comma) {
        *comma = '\0';
        p = comma + 1;
      } else {
        p = nullptr;
      }
    }
    const char* v = field ? field : "";
    lv_table_set_cell_value(table_, (uint32_t)row, (uint32_t)c, v);
    const int len = (int)strlen(v);
    if (len > col_chars_[c]) col_chars_[c] = len;
  }
}

void TextViewer::updateStatus() {
  char sz[24];
  humanSize(size_, sz, sizeof sz);
  const long from = size_ ? page_start_ * 100 / size_ : 0;
  const long to = size_ ? next_off_ * 100 / size_ : 100;
  lv_label_set_text_fmt(status_, "%ld-%ld%% of %s%s", from, to, sz, next_off_ >= size_ ? "  (end)" : "");
}

// ---- callbacks ------------------------------------------------------------------------------

// Header row: highlighted background and text; comment rows: dimmed text.
void TextViewer::onDraw(lv_event_t* e) {
  auto* self = static_cast<TextViewer*>(lv_event_get_user_data(e));
  lv_draw_task_t* t = lv_event_get_draw_task(e);
  auto* base = static_cast<lv_draw_dsc_base_t*>(lv_draw_task_get_draw_dsc(t));
  if (!base || base->part != LV_PART_ITEMS) return;
  const uint32_t row = base->id1;
  if (row == 0) {
    if (lv_draw_fill_dsc_t* fill = lv_draw_task_get_fill_dsc(t)) fill->color = lv_color_hex(kHeadBg);
    if (lv_draw_label_dsc_t* lbl = lv_draw_task_get_label_dsc(t)) lbl->color = lv_color_hex(kHeadText);
  } else if (row < 32 && (self->comment_rows_ >> row & 1u)) {
    if (lv_draw_label_dsc_t* lbl = lv_draw_task_get_label_dsc(t)) lbl->color = lv_color_hex(kDim);
  }
}

static TextViewer* viewerOf(lv_event_t* e) { return static_cast<TextViewer*>(lv_event_get_user_data(e)); }

void TextViewer::onFirst(lv_event_t* e) { viewerOf(e)->show(0); }

void TextViewer::onPrev(lv_event_t* e) {
  TextViewer* v = viewerOf(e);
  if (v->page_start_ > 0) v->show(v->linesBefore(v->page_start_, v->pageLines()));
}

void TextViewer::onNext(lv_event_t* e) {
  TextViewer* v = viewerOf(e);
  if (v->next_off_ < v->size_) v->show(v->next_off_);
}

void TextViewer::onLast(lv_event_t* e) {
  TextViewer* v = viewerOf(e);
  // Re-read the size first: a log being written keeps growing.
  if (FILE* f = fopen(v->path_, "rb")) {
    fseek(f, 0, SEEK_END);
    v->size_ = ftell(f);
    fclose(f);
  }
  v->show(v->linesBefore(v->size_, v->pageLines()));
}

void TextViewer::onClose(lv_event_t* e) { viewerOf(e)->close(); }

}  // namespace apps::files
