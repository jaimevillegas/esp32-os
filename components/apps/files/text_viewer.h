#pragma once
// Read-only pager for text files on the microSD card.
//
// One page of lines is shown at a time; the file is opened, read and closed for every page, so no
// handle survives a card removal. CSV files are shown as a table whose first row is always the
// column header (the first line that does not start with '#'); comment lines span the whole row.
// Other text files are shown as wrapped text.
//
// A file that is still being written (the Light logger session) shows the data up to the last
// flush to the card (at most one minute old).
#include <cstddef>
#include <cstdint>

#include "os/app.h"

namespace apps::files {

class TextViewer {
 public:
  // Builds the viewer as a child of `parent` covering it (456 x 264). False when the file cannot
  // be read; nothing is created then.
  bool open(lv_obj_t* parent, const char* path, const char* name, bool csv);
  void close();
  bool isOpen() const { return panel_ != nullptr; }

 private:
  static constexpr int kCsvLines = 24;       // data/comment rows per page (+ the header row)
  static constexpr int kTextLines = 40;
  static constexpr size_t kLineCap = 512;    // longer lines are cut
  static constexpr size_t kTextCap = 6144;   // bytes of a text page
  static constexpr int kMaxCols = 16;
  static constexpr size_t kPathCap = 800;

  int pageLines() const { return csv_ ? kCsvLines : kTextLines; }
  bool show(long offset);
  long linesBefore(long from, int n);
  void findHeader();
  void addCsvRow(int row, char* line, bool comment);
  void updateStatus();

  static void onDraw(lv_event_t* e);
  static void onFirst(lv_event_t* e);
  static void onPrev(lv_event_t* e);
  static void onNext(lv_event_t* e);
  static void onLast(lv_event_t* e);
  static void onClose(lv_event_t* e);

  char path_[kPathCap] = {};
  char line_[kLineCap] = {};
  char text_[kTextCap] = {};
  char header_[kLineCap] = {};
  bool csv_ = false;
  long size_ = 0;
  long header_off_ = -1;                     // offset of the CSV header line, -1 = none
  long page_start_ = 0, next_off_ = 0;
  int cols_ = 1;
  int col_chars_[kMaxCols] = {};             // widest text per column on this page
  uint32_t comment_rows_ = 0;                // bit per table row: a comment line

  lv_obj_t *panel_ = nullptr, *title_ = nullptr, *status_ = nullptr, *table_ = nullptr,
           *text_box_ = nullptr, *text_lbl_ = nullptr;
};

}  // namespace apps::files
