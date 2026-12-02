#pragma once

#include "common.h"
#include "store.h"

class NoteWindow {
 public:
  static constexpr wchar_t kClass[] = L"ESN.Note";

  explicit NoteWindow(Note* note);
  ~NoteWindow();

  bool create();
  HWND hwnd() const { return hwnd_; }
  Note& note() { return *note_; }
  const Note& note() const { return *note_; }

  void invalidate();
  void begin_rename();
  void finish_edit();
  void sync_topmost();
  void show(bool visible);
  void ensure_visible();
  void refresh_theme();
  void refresh_visibility();
  void delete_item(int item_index);
  void set_item_expanded(int item_index, bool expanded);

 private:
  friend struct NoteWindowTestAccess;
  enum class EditKind { None, Item, Name };

  struct TextCache {
    std::wstring text;
    float width = 0;
    float height = 0;
    ComPtr<IDWriteTextLayout> layout;
  };

  struct RowCache {
    std::wstring text;
    bool done = false;
    bool expanded = false;
    float width = 0;
    float height = 0;
    ComPtr<IDWriteTextLayout> layout;
    std::wstring clock_text;
    ComPtr<IDWriteTextLayout> clock_layout;
  };

  static LRESULT CALLBACK s_wnd_proc(HWND, UINT, WPARAM, LPARAM);
  static LRESULT CALLBACK s_edit_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

  LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
  void on_create();
  void on_paint();
  void on_size(int w, int h);
  void on_dpi_changed(int dpi, const RECT* suggested);
  void on_mouse_move(int x, int y);
  void on_mouse_leave();
  void start_hover_scroll(int row);
  void stop_hover_scroll();
  void advance_hover_scroll(ULONGLONG now);
  void on_hover_scroll_timer();
  void on_lbutton_down(int x, int y);
  void on_lbutton_up();
  void on_lbutton_dblclk(int x, int y);
  void on_rbutton_up(int x, int y);
  void on_wheel(int delta);
  void on_key_down(WPARAM key);
  void on_ctl_color_edit(HDC dc);

  void ensure_edit();
  void ensure_rt();
  void discard_rt();
  HRESULT paint_region(HDC dc, const RECT& dirty);
  void paint_card(const RECT* dirty = nullptr);
  void paint_header(ID2D1RenderTarget* rt);
  void paint_rows(ID2D1RenderTarget* rt, const RECT* dirty = nullptr);
  void paint_footer(ID2D1RenderTarget* rt);
  IDWriteTextLayout* text_layout(TextCache& cache, std::wstring_view text,
                                IDWriteTextFormat* format, float width, float height,
                                DWRITE_TEXT_ALIGNMENT alignment = DWRITE_TEXT_ALIGNMENT_LEADING);
  void clear_text_caches();
  ID2D1SolidColorBrush* brush(int index);

  int S(int v) const;
  int header_h() const;
  int footer_h() const;
  int row_h() const;
  int row_h(int visible_row) const;
  int row_offset(int visible_row) const;
  int row_from_offset(int offset) const;
  void ensure_row_geometry() const;
  float item_text_left(const Item& item) const;
  float item_text_width(const Item& item) const;
  ComPtr<IDWriteTextLayout> make_row_layout(const Item& item, float height,
                                            bool untrimmed = false) const;
  int pad() const;
  int list_top() const;
  int list_bottom() const;

  const std::vector<int>& visible_items() const;
  void mark_items_changed();
  int visible_row_at_y(int y) const;
  void invalidate_row(int row);
  int item_at_y(int y) const;
  int edge_at(int x, int y) const;
  void on_resize_move(int x, int y);
  RECT item_rect(int visible_row) const;
  RECT check_rect(int visible_row) const;
  RECT clock_rect(int visible_row) const;
  RECT header_button_rect(int index) const;  // 0 = 置顶, 1 = 收起
  RowCache* row_cache(const std::wstring& id);
  bool in_footer(int y) const;
  int max_scroll() const;
  void clamp_scroll();
  void scroll_into_view(int item_index);

  struct UndoOp {
    enum class Kind { Toggle, EditText, Delete, Add, Move, Rename } kind = Kind::Toggle;
    std::wstring item_id;
    int index = 0;
    int to_index = 0;
    std::wstring before;
    std::wstring after;
    bool before_done = false;
    bool after_done = false;
    Item removed;
  };
  void push_undo(UndoOp op);
  void undo();
  void redo();
  int item_index_of(const std::wstring& id) const;
  void move_item(int from, int to);
  int drop_index_at(int y) const;

  void toggle_item(int item_index);
  void remove_item(int item_index);
  void add_item_and_edit(int after_item);
  void begin_edit_item(int item_index);
  void move_edit();
  void commit_edit(bool chain_new);
  void cancel_edit();
  void end_edit();

  Note* note_ = nullptr;
  HWND hwnd_ = nullptr;
  HWND edit_ = nullptr;
  HBRUSH edit_brush_ = nullptr;

  int dpi_ = 96;
  int width_ = 0;
  int height_ = 0;
  int scroll_ = 0;
  int hover_row_ = -1;
  int hover_scroll_row_ = -1;
  float hover_scroll_offset_ = 0;
  float hover_scroll_limit_ = 0;
  ULONGLONG hover_scroll_started_ = 0;
  ComPtr<IDWriteTextLayout> hover_scroll_layout_;
  int selected_ = -1;
  bool tracking_leave_ = false;
  bool dragging_ = false;
  POINT drag_origin_{};
  RECT drag_window_{};
  int drag_item_ = -1;
  int drag_start_y_ = 0;
  bool drag_active_ = false;
  int drop_index_ = -1;
  int drop_y_ = 0;
  std::vector<UndoOp> undo_, redo_;
  bool edit_new_item_ = false;
  bool resizing_ = false;
  int resize_edge_ = 0;
  RECT resize_start_{};
  POINT resize_origin_{};
  bool committing_ = false;

  EditKind edit_kind_ = EditKind::None;
  int edit_item_ = -1;

  ComPtr<ID2D1StrokeStyle> stroke_round_;
  ComPtr<ID2D1PathGeometry> pin_geo_;
  std::vector<std::pair<std::wstring, RowCache>> cache_;
  mutable std::vector<int> visible_cache_;
  mutable bool visible_cache_valid_ = false;
  mutable std::vector<int> row_offsets_;
  mutable bool row_geometry_valid_ = false;
  TextCache title_cache_, hint_cache_, add_cache_, count_cache_;
  bool dark_frame_applied_ = false;
};
