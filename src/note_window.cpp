#include "note_window.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cwchar>
#include <cwctype>
#include <dwmapi.h>
#include <windowsx.h>

#include "app.h"

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

namespace {

constexpr int kDwmCornerRound = 2;
constexpr UINT_PTR kHoverScrollTimer = 1;
constexpr UINT kHoverScrollInterval = 30;
constexpr double kHoverScrollStartPause = 800;
constexpr double kHoverScrollEndPause = 1200;
constexpr float kHoverScrollSpeed = 32;  // 96 DPI 下每秒像素

std::wstring single_line_text(std::wstring_view text) {
  std::wstring result;
  result.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    const wchar_t ch = text[i];
    if (ch == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;
    result += (ch == L'\r' || ch == L'\n' || ch == L'\t' || ch == L'\v' ||
               ch == L'\f' || ch == 0x2028 || ch == 0x2029) ? L' ' : ch;
  }
  return result;
}

std::wstring trim(std::wstring text) {
  size_t begin = 0;
  while (begin < text.size() && iswspace(text[begin])) ++begin;
  size_t end = text.size();
  while (end > begin && iswspace(text[end - 1])) --end;
  return text.substr(begin, end - begin);
}

std::wstring clamp_text(std::wstring text, size_t max_chars) {
  if (text.size() > max_chars) {
    text.resize(max_chars);
    if (!text.empty() && text.back() >= 0xD800 && text.back() <= 0xDBFF) text.pop_back();
  }
  return text;
}

}  // namespace

NoteWindow::NoteWindow(Note* note) : note_(note) {}

NoteWindow::~NoteWindow() {
  if (edit_brush_) DeleteObject(edit_brush_);
}

bool NoteWindow::create() {
  static bool class_registered = false;
  if (!class_registered) {
    WNDCLASSW wc{};
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS | CS_DROPSHADOW;
    wc.lpfnWndProc = s_wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = reinterpret_cast<HICON>(
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON, 32, 32,
                   LR_DEFAULTCOLOR));
    wc.lpszClassName = kClass;
    class_registered = RegisterClassW(&wc) != 0;
    if (!class_registered) {
      logf(L"[note] RegisterClass failed err=%lu", GetLastError());
      return false;
    }
  }
  RECT rc = note_->rect;
  hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, note_->name.c_str(),
                          WS_POPUP | WS_CLIPCHILDREN,
                          rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                          nullptr, nullptr, GetModuleHandleW(nullptr), this);
  if (!hwnd_) {
    logf(L"[note] CreateWindow failed err=%lu", GetLastError());
    return false;
  }
  ensure_visible();
  sync_topmost();
  ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  return true;
}

void NoteWindow::invalidate() {
  if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::show(bool visible) {
  if (!hwnd_) return;
  if (visible) {
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    sync_topmost();
  } else {
    ShowWindow(hwnd_, SW_HIDE);
  }
}

void NoteWindow::refresh_theme() {
  if (edit_brush_) {
    DeleteObject(edit_brush_);
    edit_brush_ = nullptr;
  }
  clear_text_caches();
  dark_frame_applied_ = false;
  sync_topmost();
  invalidate();
}

void NoteWindow::refresh_visibility() {
  mark_items_changed();
  clamp_scroll();
  if (edit_kind_ != EditKind::None) move_edit();
}

void NoteWindow::sync_topmost() {
  if (!hwnd_) return;
  BOOL dark = App::get().palette().dark ? TRUE : FALSE;
  DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
  int corner = kDwmCornerRound;
  DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
  SetWindowPos(hwnd_, note_->pinned ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  dark_frame_applied_ = true;
}

void NoteWindow::ensure_visible() {
  if (!hwnd_) return;
  RECT rc;
  GetWindowRect(hwnd_, &rc);
  HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{sizeof(mi)};
  if (!GetMonitorInfoW(mon, &mi)) return;
  int w = rc.right - rc.left;
  int h = rc.bottom - rc.top;
  int x = rc.left;
  int y = rc.top;
  const RECT& work = mi.rcWork;
  const int work_width = int(work.right - work.left);
  const int work_height = int(work.bottom - work.top);
  if (work_width <= 0 || work_height <= 0) return;
  w = std::clamp(w, std::min(S(240), work_width), work_width);
  h = std::clamp(h, std::min(S(180), work_height), work_height);
  if (x + w > work.right) x = work.right - w;
  if (y + h > work.bottom) y = work.bottom - h;
  if (x < work.left) x = work.left;
  if (y < work.top) y = work.top;
  if (x != rc.left || y != rc.top || w != rc.right - rc.left || h != rc.bottom - rc.top) {
    SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
  }
}

void NoteWindow::finish_edit() { commit_edit(false); }

void NoteWindow::begin_rename() {
  if (!hwnd_) return;
  on_mouse_leave();
  ensure_edit();
  if (!edit_) return;
  if (edit_kind_ != EditKind::None) commit_edit(false);
  edit_kind_ = EditKind::Name;
  edit_item_ = -1;
  MoveWindow(edit_, pad(), S(4), width_ - 2 * pad(), header_h() - S(8), TRUE);
  SetWindowTextW(edit_, note_->name.c_str());
  ShowWindow(edit_, SW_SHOW);
  SetFocus(edit_);
  SendMessageW(edit_, EM_SETSEL, 0, -1);
}

LRESULT CALLBACK NoteWindow::s_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
  }
  auto* self = reinterpret_cast<NoteWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
  self->hwnd_ = hwnd;  // WM_NCCREATE 起就要可用
  return self->handle(msg, wp, lp);
}

LRESULT CALLBACK NoteWindow::s_edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                         UINT_PTR, DWORD_PTR ref) {
  auto* self = reinterpret_cast<NoteWindow*>(ref);
  switch (msg) {
    case WM_GETDLGCODE:
      if (wp == VK_RETURN || wp == VK_ESCAPE) return DLGC_WANTALLKEYS;
      break;
    case WM_KEYDOWN:
      if (wp == VK_RETURN) {
        self->commit_edit(true);
        return 0;
      }
      if (wp == VK_ESCAPE) {
        self->cancel_edit();
        return 0;
      }
      break;
    case WM_CHAR:
      if (wp == VK_RETURN || wp == VK_ESCAPE) return 0;
      break;
    case WM_KILLFOCUS:
      if (!self->committing_ && self->edit_kind_ != EditKind::None) self->commit_edit(false);
      break;
    default:
      break;
  }
  return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT NoteWindow::handle(UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE:
      on_create();
      return 0;
    case WM_PAINT:
      on_paint();
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_SIZE:
      on_size(LOWORD(lp), HIWORD(lp));
      return 0;
    case WM_DPICHANGED:
      on_dpi_changed(HIWORD(wp), reinterpret_cast<const RECT*>(lp));
      return 0;

    case WM_NCHITTEST: {
      POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      ScreenToClient(hwnd_, &pt);
      if (edge_at(pt.x, pt.y) != 0) return HTCLIENT;  // 缩放自己处理，不走系统边框
      return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
      mmi->ptMinTrackSize.x = S(240);
      mmi->ptMinTrackSize.y = S(180);
      return 0;
    }
    case WM_MOUSEMOVE:
      on_mouse_move(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
      return 0;
    case WM_MOUSELEAVE:
      on_mouse_leave();
      return 0;
    case WM_LBUTTONDOWN:
      SetFocus(hwnd_);
      on_lbutton_down(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
      return 0;
    case WM_LBUTTONUP:
      on_lbutton_up();
      return 0;
    case WM_LBUTTONDBLCLK:
      on_lbutton_dblclk(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
      return 0;
    case WM_RBUTTONUP:
      on_rbutton_up(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
      return 0;
    case WM_MOUSEWHEEL:
      on_wheel(GET_WHEEL_DELTA_WPARAM(wp));
      return 0;
    case WM_TIMER:
      if (wp == kHoverScrollTimer) {
        on_hover_scroll_timer();
        return 0;
      }
      break;
    case WM_KEYDOWN:
      on_key_down(wp);
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT) {
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(hwnd_, &p);
        const int edge = edge_at(p.x, p.y);
        LPCWSTR id = IDC_ARROW;
        switch (edge) {
          case 1:
          case 2: id = IDC_SIZEWE; break;
          case 4:
          case 8: id = IDC_SIZENS; break;
          case 1 | 4:
          case 2 | 8: id = IDC_SIZENWSE; break;
          case 2 | 4:
          case 1 | 8: id = IDC_SIZENESW; break;
          default: break;
        }
        SetCursor(LoadCursorW(nullptr, id));
        return TRUE;
      }
      break;
    case WM_SETTINGCHANGE:
      // 主窗口统一处理系统主题广播；这里不重复重建共享渲染资源。
      return 0;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
      on_ctl_color_edit(reinterpret_cast<HDC>(wp));
      return reinterpret_cast<LRESULT>(edit_brush_);
    case WM_EXITSIZEMOVE: {
      RECT rc;
      GetWindowRect(hwnd_, &rc);
      note_->rect = rc;
      App::get().schedule_save();
      return 0;
    }
    case WM_SHOWWINDOW:
      if (!wp) {
        clear_text_caches();
        discard_rt();
      }
      return 0;
    case WM_CLOSE:
      App::get().remove_note(this);
      return 0;
    case WM_DESTROY:
      stop_hover_scroll();
      discard_rt();
      hwnd_ = nullptr;
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wp, lp);
}

void NoteWindow::on_create() {
  dpi_ = int(GetDpiForWindow(hwnd_));
  if (dpi_ <= 0) dpi_ = 96;
  RECT rc;
  GetClientRect(hwnd_, &rc);
  width_ = rc.right;
  height_ = rc.bottom;

  if (App::get().d2d()->CreatePathGeometry(&pin_geo_) == S_OK) {
    ComPtr<ID2D1GeometrySink> sink;
    if (pin_geo_->Open(&sink) == S_OK) {
      sink->BeginFigure(D2D1::Point2F(-2.2f, -3.0f), D2D1_FIGURE_BEGIN_FILLED);
      sink->AddLine(D2D1::Point2F(2.2f, -3.0f));
      sink->AddLine(D2D1::Point2F(1.0f, 1.4f));
      sink->AddLine(D2D1::Point2F(0.5f, 1.4f));
      sink->AddLine(D2D1::Point2F(0.5f, 4.8f));
      sink->AddLine(D2D1::Point2F(0.0f, 5.6f));
      sink->AddLine(D2D1::Point2F(-0.5f, 4.8f));
      sink->AddLine(D2D1::Point2F(-0.5f, 1.4f));
      sink->AddLine(D2D1::Point2F(-1.0f, 1.4f));
      sink->EndFigure(D2D1_FIGURE_END_CLOSED);
      sink->Close();
    }
  }
  stroke_round_.Reset();
  App::get().d2d()->CreateStrokeStyle(
      D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                  D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
      nullptr, 0, &stroke_round_);
  sync_topmost();
}

void NoteWindow::ensure_edit() {
  if (edit_) return;
  edit_ = CreateWindowExW(0, L"EDIT", L"",
                          WS_CHILD | ES_LEFT | ES_AUTOHSCROLL | ES_NOHIDESEL, 0, 0, 10, 10,
                          hwnd_, reinterpret_cast<HMENU>(1), GetModuleHandleW(nullptr), nullptr);
  if (!edit_) return;
  SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(App::get().formats(dpi_).font), TRUE);
  SendMessageW(edit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(S(2), S(2)));
  SetWindowSubclass(edit_, s_edit_proc, 1, reinterpret_cast<DWORD_PTR>(this));
}

void NoteWindow::on_size(int w, int h) {
  width_ = w;
  height_ = h;
  stop_hover_scroll();
  hover_row_ = -1;
  row_geometry_valid_ = false;
  // DC 渲染目标无需 Resize：每次绘制都会 BindDC 到当前客户区
  clamp_scroll();
  if (edit_kind_ != EditKind::None) move_edit();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::on_dpi_changed(int dpi, const RECT* suggested) {
  if (dpi > 0) dpi_ = dpi;
  // 尺寸一律按物理像素自己管：不采用系统建议矩形，避免跨屏时被缩放两次
  (void)suggested;
  clear_text_caches();
  if (edit_) {
    SendMessageW(edit_, WM_SETFONT,
                 reinterpret_cast<WPARAM>(App::get().formats(dpi_).font), TRUE);
  }
  clamp_scroll();
  if (edit_kind_ != EditKind::None) move_edit();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

int NoteWindow::S(int v) const { return MulDiv(v, dpi_, 96); }
int NoteWindow::header_h() const { return S(40); }
int NoteWindow::footer_h() const { return S(38); }
int NoteWindow::row_h() const { return S(32); }
int NoteWindow::pad() const { return S(14); }
int NoteWindow::list_top() const { return header_h(); }
int NoteWindow::list_bottom() const { return height_ - footer_h(); }

float NoteWindow::item_text_left(const Item& item) const {
  return float(pad() + S(2) + S(15) + S(10) + S(14) * item.indent);
}

float NoteWindow::item_text_width(const Item& item) const {
  const int badge = S(30) + (item.remind > 0 ? S(44) : 0);
  return std::max(1.0f, float(width_ - pad() - badge) - item_text_left(item));
}

ComPtr<IDWriteTextLayout> NoteWindow::make_row_layout(const Item& item, float height,
                                                       bool untrimmed) const {
  ComPtr<IDWriteTextLayout> layout;
  auto& app = App::get();
  auto* format = app.formats(dpi_).body.Get();
  if (!format || item.text.empty()) return layout;
  const std::wstring text = item.expanded ? item.text : single_line_text(item.text);
  if (FAILED(app.dwrite()->CreateTextLayout(text.c_str(), UINT32(text.size()), format,
                                            item_text_width(item), height, &layout))) return layout;
  layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  if (item.expanded || untrimmed) {
    DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0};
    layout->SetTrimming(&trimming, nullptr);
  }
  if (item.expanded) layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  if (item.done && !app.checked_hidden()) {
    layout->SetStrikethrough(TRUE, DWRITE_TEXT_RANGE{0, UINT32(text.size())});
  }
  return layout;
}

void NoteWindow::ensure_row_geometry() const {
  if (row_geometry_valid_) return;
  const auto& rows = visible_items();
  row_offsets_.clear();
  row_offsets_.reserve(rows.size() + 1);
  row_offsets_.push_back(0);
  for (const int index : rows) {
    const auto& item = note_->items[size_t(index)];
    int height = row_h();
    if (item.expanded) {
      auto layout = make_row_layout(item, 1000000.0f);
      DWRITE_TEXT_METRICS metrics{};
      if (layout && SUCCEEDED(layout->GetMetrics(&metrics))) {
        height = std::max(height, int(std::ceil(metrics.height)) + S(12));
      }
    }
    row_offsets_.push_back(row_offsets_.back() + height);
  }
  row_geometry_valid_ = true;
}

int NoteWindow::row_offset(int visible_row) const {
  ensure_row_geometry();
  return row_offsets_[size_t(std::clamp(visible_row, 0, int(row_offsets_.size()) - 1))];
}

int NoteWindow::row_h(int visible_row) const {
  const int count = int(visible_items().size());
  if (visible_row < 0 || visible_row >= count) return row_h();
  return row_offset(visible_row + 1) - row_offset(visible_row);
}

int NoteWindow::row_from_offset(int offset) const {
  ensure_row_geometry();
  return int(std::upper_bound(row_offsets_.begin(), row_offsets_.end(), offset) -
             row_offsets_.begin()) - 1;
}

const std::vector<int>& NoteWindow::visible_items() const {
  if (visible_cache_valid_) return visible_cache_;
  visible_cache_.clear();
  visible_cache_.reserve(note_->items.size());
  const bool hide_done = App::get().checked_hidden();
  for (int i = 0; i < int(note_->items.size()); ++i) {
    if (hide_done && note_->items[size_t(i)].done) continue;
    visible_cache_.push_back(i);
  }
  visible_cache_valid_ = true;
  return visible_cache_;
}

void NoteWindow::mark_items_changed() {
  stop_hover_scroll();
  hover_row_ = -1;
  visible_cache_valid_ = false;
  row_geometry_valid_ = false;
}

int NoteWindow::max_scroll() const {
  const int content = row_offset(int(visible_items().size())) + S(12);
  const int view = list_bottom() - list_top();
  return std::max(0, content - view);
}

void NoteWindow::clamp_scroll() { scroll_ = std::clamp(scroll_, 0, max_scroll()); }

RECT NoteWindow::item_rect(int visible_row) const {
  RECT r;
  r.left = pad();
  r.right = width_ - pad();
  r.top = list_top() + S(6) + row_offset(visible_row) - scroll_;
  r.bottom = r.top + row_h(visible_row);
  return r;
}

RECT NoteWindow::check_rect(int visible_row) const {
  RECT row = item_rect(visible_row);
  const int box = S(15);
  RECT r;
  r.left = row.left + S(2);
  r.top = row.top + (row_h() - box) / 2;
  r.right = r.left + box;
  r.bottom = r.top + box;
  return r;
}

NoteWindow::RowCache* NoteWindow::row_cache(const std::wstring& id) {
  for (auto& entry : cache_) {
    if (entry.first == id) return &entry.second;
  }
  cache_.emplace_back(id, RowCache{});
  return &cache_.back().second;
}

int NoteWindow::edge_at(int x, int y) const {
  const int b = S(6);
  int edge = 0;
  if (x < b) edge |= 1;
  if (x >= width_ - b) edge |= 2;
  if (y < b) edge |= 4;
  if (y >= height_ - b) edge |= 8;
  return edge;
}

RECT NoteWindow::clock_rect(int visible_row) const {
  RECT row = item_rect(visible_row);
  const int box = S(24);
  RECT r;
  r.right = row.right;
  r.left = r.right - box;
  r.top = row.top + (row_h() - box) / 2;
  r.bottom = r.top + box;
  return r;
}

RECT NoteWindow::header_button_rect(int index) const {
  const int box = S(24);
  RECT r;
  r.right = width_ - pad() - (1 - index) * S(28);  // 0 = 置顶（左）, 1 = 收起（右）
  r.left = r.right - box;
  r.top = (header_h() - box) / 2;
  r.bottom = r.top + box;
  return r;
}

int NoteWindow::visible_row_at_y(int y) const {
  if (y < list_top() || y >= list_bottom()) return -1;
  const auto& rows = visible_items();
  if (rows.empty()) return -1;
  const int index = row_from_offset(y - list_top() - S(6) + scroll_);
  if (index < 0 || index >= int(rows.size())) return -1;
  return index;
}

int NoteWindow::item_at_y(int y) const {
  const int row = visible_row_at_y(y);
  return row < 0 ? -1 : visible_items()[size_t(row)];
}

void NoteWindow::invalidate_row(int row) {
  if (row < 0 || row >= int(visible_items().size()) || !hwnd_) return;
  const RECT box = item_rect(row);
  const RECT dirty{0, std::max(int(box.top), list_top()), width_,
                   std::min(int(box.bottom), list_bottom())};
  if (dirty.bottom > dirty.top) InvalidateRect(hwnd_, &dirty, FALSE);
}

bool NoteWindow::in_footer(int y) const { return y >= height_ - footer_h(); }

void NoteWindow::on_mouse_move(int x, int y) {
  if (resizing_) {
    on_resize_move(x, y);
    return;
  }
  if (dragging_) {
    POINT pt;
    GetCursorPos(&pt);
    SetWindowPos(hwnd_, nullptr, drag_window_.left + (pt.x - drag_origin_.x),
                 drag_window_.top + (pt.y - drag_origin_.y), 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return;
  }
  if (drag_item_ >= 0) {
    if (!(GetKeyState(VK_LBUTTON) & 0x8000)) {
      drag_item_ = -1;
      drag_active_ = false;
      drop_index_ = -1;
    } else {
      const int dy = y > drag_start_y_ ? y - drag_start_y_ : drag_start_y_ - y;
      if (!drag_active_ && dy > S(5)) drag_active_ = true;
      if (drag_active_) {
        const auto& rows = visible_items();
        if (rows.empty()) {
          drop_index_ = int(note_->items.size());
          drop_y_ = list_top();
        } else {
          const int row = std::clamp(row_from_offset(y - list_top() - S(6) + scroll_),
                                     0, int(rows.size()) - 1);
          const RECT box = item_rect(row);
          const bool after = y > (box.top + box.bottom) / 2;
          drop_index_ = rows[size_t(row)] + (after ? 1 : 0);
          drop_y_ = after ? box.bottom : box.top;
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
      }
    }
  }
  if (!tracking_leave_) {
    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
    TrackMouseEvent(&tme);
    tracking_leave_ = true;
  }
  const int row = x >= pad() - S(4) && x < width_ - pad() + S(4)
                      ? visible_row_at_y(y) : -1;
  if (row != hover_row_) {
    stop_hover_scroll();
    invalidate_row(hover_row_);
    hover_row_ = row;
    invalidate_row(hover_row_);
    start_hover_scroll(row);
  }
}

void NoteWindow::on_mouse_leave() {
  tracking_leave_ = false;
  stop_hover_scroll();
  if (hover_row_ != -1) {
    invalidate_row(hover_row_);
    hover_row_ = -1;
  }
}

void NoteWindow::start_hover_scroll(int row) {
  if (row < 0 || row >= int(visible_items().size()) || edit_kind_ != EditKind::None ||
      dragging_ || resizing_ || drag_item_ >= 0) return;
  const auto& item = note_->items[size_t(visible_items()[size_t(row)])];
  if (item.expanded) return;
  auto layout = make_row_layout(item, float(row_h()), true);
  DWRITE_TEXT_METRICS metrics{};
  if (!layout || FAILED(layout->GetMetrics(&metrics))) return;
  const float overflow = metrics.widthIncludingTrailingWhitespace - item_text_width(item);
  if (overflow <= 1.0f) return;
  hover_scroll_layout_ = std::move(layout);
  hover_scroll_row_ = row;
  hover_scroll_limit_ = std::ceil(overflow);
  hover_scroll_offset_ = 0;
  hover_scroll_started_ = GetTickCount64();
  if (hwnd_) SetTimer(hwnd_, kHoverScrollTimer, kHoverScrollInterval, nullptr);
}

void NoteWindow::stop_hover_scroll() {
  if (hwnd_) KillTimer(hwnd_, kHoverScrollTimer);
  hover_scroll_row_ = -1;
  hover_scroll_offset_ = 0;
  hover_scroll_limit_ = 0;
  hover_scroll_layout_.Reset();
}

void NoteWindow::advance_hover_scroll(ULONGLONG now) {
  if (hover_scroll_row_ < 0 || now < hover_scroll_started_) return;
  const double speed = fpx(kHoverScrollSpeed, dpi_) / 1000.0;
  const double duration = hover_scroll_limit_ / speed;
  const double phase = std::fmod(double(now - hover_scroll_started_),
                                 kHoverScrollStartPause + duration + kHoverScrollEndPause);
  const float offset = float(std::clamp((phase - kHoverScrollStartPause) * speed,
                                       0.0, double(hover_scroll_limit_)));
  if (offset != hover_scroll_offset_) {
    hover_scroll_offset_ = offset;
    invalidate_row(hover_scroll_row_);
  }
}

void NoteWindow::on_hover_scroll_timer() {
  POINT point{};
  if (!GetCursorPos(&point) || WindowFromPoint(point) != hwnd_ || !IsWindowVisible(hwnd_)) {
    on_mouse_leave();
    return;
  }
  ScreenToClient(hwnd_, &point);
  on_mouse_move(point.x, point.y);
  advance_hover_scroll(GetTickCount64());
}

void NoteWindow::on_lbutton_down(int x, int y) {
  on_mouse_leave();
  const int edge = edge_at(x, y);
  if (edge != 0) {
    resizing_ = true;
    resize_edge_ = edge;
    GetCursorPos(&resize_origin_);
    GetWindowRect(hwnd_, &resize_start_);
    SetCapture(hwnd_);
    return;
  }
  if (y < header_h()) {
    POINT hp{x, y};
    RECT pin = header_button_rect(0);
    RECT hide = header_button_rect(1);
    if (PtInRect(&pin, hp)) {
      App::get().toggle_pin(this);
      return;
    }
    if (PtInRect(&hide, hp)) {
      App::get().hide_note(this);
      return;
    }
    dragging_ = true;
    SetCapture(hwnd_);
    POINT pt;
    GetCursorPos(&pt);
    drag_origin_ = pt;
    GetWindowRect(hwnd_, &drag_window_);
    return;
  }
  if (in_footer(y)) {
    add_item_and_edit(int(note_->items.size()) - 1);
    return;
  }
  const int index = item_at_y(y);
  if (index < 0) {
    if (visible_items().empty()) add_item_and_edit(-1);
    return;
  }
  const auto& rows = visible_items();
  int row = 0;
  for (int i = 0; i < int(rows.size()); ++i) {
    if (rows[size_t(i)] == index) {
      row = i;
      break;
    }
  }
  RECT box = check_rect(row);
  RECT clock = clock_rect(row);
  POINT pt{x, y};
  selected_ = index;
  if (PtInRect(&clock, pt)) {
    POINT screen = pt;
    ClientToScreen(hwnd_, &screen);
    App::get().show_remind_menu(this, index, screen);
    return;
  }
  if (PtInRect(&box, pt)) {
    toggle_item(index);
  } else {
    drag_item_ = index;
    drag_start_y_ = y;
    drag_active_ = false;
    drop_index_ = -1;
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
}

void NoteWindow::on_resize_move(int x, int y) {
  (void)x;
  (void)y;
  POINT pt;
  GetCursorPos(&pt);
  const int dx = pt.x - resize_origin_.x;
  const int dy = pt.y - resize_origin_.y;
  RECT r = resize_start_;
  const int min_w = S(240);
  const int min_h = S(180);

  if (resize_edge_ & 1) {
    r.left += dx;
    if (r.right - r.left < min_w) r.left = r.right - min_w;
  }
  if (resize_edge_ & 2) {
    r.right += dx;
    if (r.right - r.left < min_w) r.right = r.left + min_w;
  }
  if (resize_edge_ & 4) {
    r.top += dy;
    if (r.bottom - r.top < min_h) r.top = r.bottom - min_h;
  }
  if (resize_edge_ & 8) {
    r.bottom += dy;
    if (r.bottom - r.top < min_h) r.bottom = r.top + min_h;
  }
  SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
               SWP_NOZORDER | SWP_NOACTIVATE);
}

void NoteWindow::on_lbutton_up() {
  on_mouse_leave();
  if (drag_active_) {
    const int from = drag_item_;
    const int to = drop_index_;
    drag_item_ = -1;
    drag_active_ = false;
    drop_index_ = -1;
    if (from >= 0 && to >= 0) move_item(from, to);
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  drag_item_ = -1;
  if (resizing_) {
    resizing_ = false;
    ReleaseCapture();
    RECT rc;
    GetWindowRect(hwnd_, &rc);
    note_->rect = rc;
    App::get().schedule_save();
    return;
  }
  if (!dragging_) {
    POINT point{};
    if (GetCursorPos(&point) && WindowFromPoint(point) == hwnd_) {
      ScreenToClient(hwnd_, &point);
      on_mouse_move(point.x, point.y);
    }
    return;
  }
  dragging_ = false;
  ReleaseCapture();
  RECT rc;
  GetWindowRect(hwnd_, &rc);
  note_->rect = rc;
  App::get().schedule_save();
}

void NoteWindow::on_lbutton_dblclk(int x, int y) {
  (void)x;
  if (y < header_h()) {
    begin_rename();
    return;
  }
  const int index = item_at_y(y);
  if (index >= 0) begin_edit_item(index);
}

void NoteWindow::on_rbutton_up(int x, int y) {
  on_mouse_leave();
  POINT pt{x, y};
  ClientToScreen(hwnd_, &pt);
  const int index = item_at_y(y);
  if (index >= 0) {
    selected_ = index;
    App::get().show_item_menu(this, index, pt);
  } else {
    App::get().show_note_menu(this, pt);
  }
}

void NoteWindow::on_wheel(int delta) {
  on_mouse_leave();
  scroll_ -= delta / WHEEL_DELTA * row_h() * 2;
  clamp_scroll();
  if (edit_kind_ != EditKind::None) move_edit();
  InvalidateRect(hwnd_, nullptr, FALSE);
  POINT point{};
  if (GetCursorPos(&point) && WindowFromPoint(point) == hwnd_) {
    ScreenToClient(hwnd_, &point);
    on_mouse_move(point.x, point.y);
  }
}

void NoteWindow::on_key_down(WPARAM key) {
  const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  if (ctrl && (key == 'Z' || key == 'Y')) {
    if (key == 'Z') undo();
    else redo();
    return;
  }
  if (key == VK_F2) {
    begin_rename();
    return;
  }
  if (key == 'R' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000)) {
    if (selected_ >= 0 && selected_ < int(note_->items.size())) {
      App::get().open_custom_reminder(this, selected_);
    }
    return;
  }
  if (key == 'H' && (GetKeyState(VK_CONTROL) & 0x8000)) {
    App::get().hide_note(this);
    return;
  }
  if (key == VK_RETURN) {
    if (selected_ >= 0 && selected_ < int(note_->items.size())) begin_edit_item(selected_);
    else add_item_and_edit(int(note_->items.size()) - 1);
    return;
  }
  if (key == VK_DELETE && selected_ >= 0 && selected_ < int(note_->items.size())) {
    remove_item(selected_);
    return;
  }
  if (key == VK_SPACE && selected_ >= 0 && selected_ < int(note_->items.size())) {
    toggle_item(selected_);
    return;
  }
  if (key == VK_DOWN || key == VK_UP) {
    const auto& rows = visible_items();
    if (rows.empty()) return;
    int pos = -1;
    for (int i = 0; i < int(rows.size()); ++i) {
      if (rows[size_t(i)] == selected_) pos = i;
    }
    int next = (key == VK_DOWN) ? pos + 1 : pos - 1;
    if (pos < 0) next = 0;
    next = std::clamp(next, 0, int(rows.size()) - 1);
    selected_ = rows[size_t(next)];
    scroll_into_view(selected_);
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
}

void NoteWindow::on_ctl_color_edit(HDC dc) {
  const auto& p = App::get().palette();
  SetTextColor(dc, RGB(int(p.text.r * 255), int(p.text.g * 255), int(p.text.b * 255)));
  SetBkColor(dc, RGB(int(p.raised.r * 255), int(p.raised.g * 255), int(p.raised.b * 255)));
  if (!edit_brush_) {
    edit_brush_ = CreateSolidBrush(
        RGB(int(p.raised.r * 255), int(p.raised.g * 255), int(p.raised.b * 255)));
  }
}

void NoteWindow::ensure_rt() { App::get().render_target(); }

void NoteWindow::discard_rt() {}

ID2D1SolidColorBrush* NoteWindow::brush(int index) { return App::get().brush(index); }

void NoteWindow::on_paint() {
  PAINTSTRUCT ps;
  HDC dc = BeginPaint(hwnd_, &ps);
  ID2D1DCRenderTarget* rt = App::get().render_target();
  if (!rt) {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    FillRect(dc, &rc, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
    EndPaint(hwnd_, &ps);
    return;
  }

  const HRESULT hr = paint_region(dc, ps.rcPaint);
  if (FAILED(hr)) {
    if (hr == D2DERR_RECREATE_TARGET) App::get().discard_render_target();
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
  EndPaint(hwnd_, &ps);
}

HRESULT NoteWindow::paint_region(HDC dc, const RECT& dirty) {
  if (IsRectEmpty(&dirty)) return S_OK;
  auto* rt = App::get().render_target();
  if (!rt) return E_FAIL;
  RECT client{};
  GetClientRect(hwnd_, &client);
  const HRESULT bind = rt->BindDC(dc, &client);
  if (FAILED(bind)) return bind;
  rt->BeginDraw();
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
  rt->PushAxisAlignedClip(
      D2D1::RectF(float(dirty.left), float(dirty.top), float(dirty.right), float(dirty.bottom)),
      D2D1_ANTIALIAS_MODE_ALIASED);
  paint_card(&dirty);
  rt->PopAxisAlignedClip();
  return rt->EndDraw();
}

void NoteWindow::paint_card(const RECT* dirty) {
  ID2D1DCRenderTarget* rt = App::get().render_target();
  if (!rt) return;
  if (dirty) {
    rt->FillRectangle(D2D1::RectF(float(dirty->left), float(dirty->top),
                                  float(dirty->right), float(dirty->bottom)),
                      brush(0));
  } else {
    rt->Clear(App::get().palette().bg);
  }
  if (!dirty || dirty->top < list_top()) paint_header(rt);
  if (!dirty || (dirty->bottom > list_top() && dirty->top < list_bottom())) paint_rows(rt, dirty);
  if (!dirty || dirty->bottom > list_bottom()) paint_footer(rt);

  const float inset = 0.5f;
  D2D1_ROUNDED_RECT border{
      D2D1::RectF(inset, inset, float(width_) - inset, float(height_) - inset),
      float(S(12)), float(S(12))};
  rt->DrawRoundedRectangle(border, brush(5), 1.0f);
}

static bool skip_text() {
  static const bool skip = GetEnvironmentVariableW(L"ESN_SKIP_TEXT", nullptr, 0) > 0;
  return skip;
}

void NoteWindow::paint_header(ID2D1RenderTarget* rt) {
  const int hh = header_h();
  rt->FillRectangle(D2D1::RectF(0, 0, float(width_), float(hh)), brush(1));
  rt->DrawLine(D2D1::Point2F(0, float(hh) - 0.5f),
               D2D1::Point2F(float(width_), float(hh) - 0.5f), brush(5), 1.0f);

  const float stroke_w = 1.6f * float(dpi_) / 96.0f;
  // 置顶按钮：斜置图钉（矢量，不依赖 emoji 字体），置顶时用强调色
  {
    RECT pr = header_button_rect(0);
    const float cx = float(pr.left + pr.right) / 2.0f;
    const float cy = float(pr.top + pr.bottom) / 2.0f;
    const float k = float(S(12)) / 12.0f;  // 图钉本体约 12px
    ID2D1SolidColorBrush* b = brush(note_->pinned ? 6 : 3);
    D2D1_MATRIX_3X2_F original;
    rt->GetTransform(&original);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(k, k) *
                     D2D1::Matrix3x2F::Translation(cx, cy) * original);
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(-3.8f, -6.0f, 3.8f, -2.8f), 1.1f, 1.1f), b);
    if (pin_geo_) rt->FillGeometry(pin_geo_.Get(), b);
    rt->SetTransform(original);
  }
  // 收起按钮
  {
    RECT hr = header_button_rect(1);
    const float cx = float(hr.left + hr.right) / 2.0f;
    const float cy = float(hr.top + hr.bottom) / 2.0f;
    rt->DrawLine(D2D1::Point2F(cx - float(S(6)), cy), D2D1::Point2F(cx + float(S(6)), cy),
                 brush(3), stroke_w);
  }

  const auto& fmts = App::get().formats(dpi_);
  if (!fmts.title || edit_kind_ == EditKind::Name || skip_text()) return;
  const std::wstring_view title = note_->name.empty() ? L"便签" : std::wstring_view(note_->name);
  if (auto* layout = text_layout(title_cache_, title, fmts.title.Get(),
                                 float(width_ - 2 * pad() - S(60)), float(hh))) {
    rt->DrawTextLayout(D2D1::Point2F(float(pad()), 0), layout, brush(2));
  }
}

void NoteWindow::paint_rows(ID2D1RenderTarget* rt, const RECT* dirty) {
  const int top = list_top();
  const int bottom = list_bottom();
  const auto& rows = visible_items();
  const auto& fmts = App::get().formats(dpi_);
  if (rows.empty() || skip_text()) {
    if (!fmts.body) return;
    const wchar_t* hint = L"写下一件事，回车确认";
    if (auto* layout = text_layout(hint_cache_, hint, fmts.body.Get(), float(width_ - 2 * pad()),
                                   float(bottom - top), DWRITE_TEXT_ALIGNMENT_CENTER)) {
      rt->DrawTextLayout(D2D1::Point2F(float(pad()), float(top)), layout, brush(3));
    }
    return;
  }

  rt->PushAxisAlignedClip(D2D1::RectF(0, float(top), float(width_), float(bottom)),
                          D2D1_ANTIALIAS_MODE_ALIASED);
  const long long now = now_ms();
  const int first_row = std::clamp(row_from_offset(scroll_ - S(6)), 0, int(rows.size()));
  const int end_row = std::clamp(row_from_offset(scroll_ + bottom - top - S(6) - 1) + 1,
                                 0, int(rows.size()));
  const int paint_first = dirty ? std::max(first_row, row_from_offset(scroll_ + int(dirty->top) - top - S(6)))
                               : first_row;
  const int paint_end = dirty ? std::min(end_row, row_from_offset(scroll_ + int(dirty->bottom) - top - S(6) - 1) + 1)
                             : end_row;

  for (int row = paint_first; row < paint_end; ++row) {
    const int index = rows[size_t(row)];
    const Item& item = note_->items[size_t(index)];
    RECT box = item_rect(row);
    if (box.bottom < top || box.top > bottom) continue;

    if (row == hover_row_ || index == selected_) {
      D2D1_ROUNDED_RECT rr{D2D1::RectF(float(box.left - S(4)), float(box.top + S(2)),
                                       float(box.right + S(4)), float(box.bottom - S(2))),
                           float(S(6)), float(S(6))};
      rt->FillRoundedRectangle(rr, brush(8));
    }

    RECT cr = check_rect(row);
    D2D1_ROUNDED_RECT rr{
        D2D1::RectF(float(cr.left), float(cr.top), float(cr.right), float(cr.bottom)),
        float(S(4)), float(S(4))};
    if (item.done) {
      rt->FillRoundedRectangle(rr, brush(6));
      const float s = float(cr.right - cr.left);
      const float x = float(cr.left);
      const float y = float(cr.top);
      const float w = float(S(2));
      rt->DrawLine(D2D1::Point2F(x + s * 0.26f, y + s * 0.54f),
                   D2D1::Point2F(x + s * 0.44f, y + s * 0.72f), brush(9), w, stroke_round_.Get());
      rt->DrawLine(D2D1::Point2F(x + s * 0.44f, y + s * 0.72f),
                   D2D1::Point2F(x + s * 0.76f, y + s * 0.30f), brush(9), w, stroke_round_.Get());
    } else {
      rt->DrawRoundedRectangle(rr, brush(5), 1.4f);
    }

    if (!fmts.body) continue;
    const float text_left = item_text_left(item);
    const float text_width = item_text_width(item);
    const float text_height = float(row_h(row) - (item.expanded ? S(12) : 0));

    RowCache& cache = *row_cache(item.id);
    if (!cache.layout || cache.text != item.text || cache.done != item.done ||
        cache.expanded != item.expanded || cache.width != text_width || cache.height != text_height) {
      cache.text = item.text;
      cache.done = item.done;
      cache.expanded = item.expanded;
      cache.width = text_width;
      cache.height = text_height;
      cache.layout = make_row_layout(item, text_height);
    }
    if (cache.layout && !(edit_kind_ == EditKind::Item && edit_item_ == index)) {
      const bool scrolling = row == hover_scroll_row_ && hover_scroll_layout_ && hover_scroll_offset_ > 0;
      rt->PushAxisAlignedClip(D2D1::RectF(text_left, float(box.top),
                                         text_left + text_width, float(box.bottom)),
                              D2D1_ANTIALIAS_MODE_ALIASED);
      rt->DrawTextLayout(D2D1::Point2F(text_left - (scrolling ? hover_scroll_offset_ : 0),
                                       float(box.top + (item.expanded ? S(6) : 0))),
                         scrolling ? hover_scroll_layout_.Get() : cache.layout.Get(),
                         brush(item.done ? 4 : 2));
      rt->PopAxisAlignedClip();
    }
    if (fmts.small_fmt) {
      RECT cr2 = clock_rect(row);
      const float ccx = float(cr2.left + cr2.right) / 2.0f;
      const float ccy = float(cr2.top + cr2.bottom) / 2.0f;
      const float radius = float(S(6));
      const bool overdue = item.remind > 0 && item.remind <= now;
      ID2D1SolidColorBrush* cb = brush(overdue ? 7 : (item.remind > 0 ? 6 : 3));
      const float clock_w = 1.3f * float(dpi_) / 96.0f;
      rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ccx, ccy), radius, radius), cb, clock_w);
      rt->DrawLine(D2D1::Point2F(ccx, ccy), D2D1::Point2F(ccx, ccy - radius * 0.55f), cb,
                   clock_w, stroke_round_.Get());
      rt->DrawLine(D2D1::Point2F(ccx, ccy),
                   D2D1::Point2F(ccx + radius * 0.5f, ccy + radius * 0.25f), cb, clock_w,
                   stroke_round_.Get());

      if (item.remind > 0) {
        const std::wstring clock = format_clock(item.remind);
        if (!cache.clock_layout || cache.clock_text != clock) {
          cache.clock_text = clock;
          cache.clock_layout.Reset();
          ComPtr<IDWriteTextLayout> layout;
          if (SUCCEEDED(App::get().dwrite()->CreateTextLayout(
                  clock.c_str(), UINT32(clock.size()), fmts.small_fmt.Get(), float(S(44)),
                  float(row_h()), &layout))) {
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            cache.clock_layout = std::move(layout);
          }
        }
        if (cache.clock_layout) {
          rt->DrawTextLayout(D2D1::Point2F(float(cr2.left - S(46)), float(box.top)),
                             cache.clock_layout.Get(), cb);
        }
      }
    }
  }
  if (drag_active_ && drop_index_ >= 0) {
    const float y = float(drop_y_);
    rt->DrawLine(D2D1::Point2F(float(pad()), y), D2D1::Point2F(float(width_ - pad()), y),
                 brush(6), 2.2f * float(dpi_) / 96.0f, stroke_round_.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(float(pad()), y), float(S(3)), float(S(3))),
                    brush(6));
  }
  rt->PopAxisAlignedClip();

  // 限制 layout 缓存：滚动过大量条目后，把不在视口内的布局丢掉，避免缓存无上限增长
  if (cache_.size() > 16) {
    for (auto it = cache_.begin(); it != cache_.end();) {
      bool keep = false;
      for (int row = first_row; row < end_row; ++row) {
        if (note_->items[size_t(rows[size_t(row)])].id == it->first) {
          keep = true;
          break;
        }
      }
      it = keep ? std::next(it) : cache_.erase(it);
    }
  }
}

void NoteWindow::paint_footer(ID2D1RenderTarget* rt) {
  const int top = height_ - footer_h();
  rt->DrawLine(D2D1::Point2F(0, float(top) + 0.5f),
               D2D1::Point2F(float(width_), float(top) + 0.5f), brush(5), 1.0f);

  if (!App::get().formats(dpi_).body) return;
  if (skip_text()) return;
  const wchar_t* label = L"+ 添加待办";
  if (auto* layout = text_layout(add_cache_, label, App::get().formats(dpi_).body.Get(),
                                 float(width_ - 2 * pad()), float(footer_h()))) {
    rt->DrawTextLayout(D2D1::Point2F(float(pad()), float(top)), layout, brush(3));
  }

  int done = 0;
  for (const auto& item : note_->items) done += item.done ? 1 : 0;
  if (!App::get().formats(dpi_).small_fmt || done == 0) return;
  std::wstring count = L"已完成 " + format_uint(done);
  if (auto* counter = text_layout(count_cache_, count, App::get().formats(dpi_).small_fmt.Get(),
                                  float(width_ - 2 * pad()), float(footer_h()),
                                  DWRITE_TEXT_ALIGNMENT_TRAILING)) {
    rt->DrawTextLayout(D2D1::Point2F(float(pad()), float(top)), counter, brush(3));
  }
}

IDWriteTextLayout* NoteWindow::text_layout(TextCache& cache, std::wstring_view text,
                                          IDWriteTextFormat* format, float width, float height,
                                          DWRITE_TEXT_ALIGNMENT alignment) {
  if (!format || width <= 0 || height <= 0) return nullptr;
  if (!cache.layout || cache.text != text || cache.width != width || cache.height != height) {
    cache.text = text;
    cache.width = width;
    cache.height = height;
    cache.layout.Reset();
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(App::get().dwrite()->CreateTextLayout(
            text.data(), UINT32(text.size()), format, width, height, &layout))) {
      layout->SetTextAlignment(alignment);
      layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      cache.layout = std::move(layout);
    }
  }
  return cache.layout.Get();
}

void NoteWindow::clear_text_caches() {
  stop_hover_scroll();
  hover_row_ = -1;
  row_geometry_valid_ = false;
  cache_.clear();
  title_cache_ = {};
  hint_cache_ = {};
  add_cache_ = {};
  count_cache_ = {};
}

int NoteWindow::item_index_of(const std::wstring& id) const {
  for (int i = 0; i < int(note_->items.size()); ++i) {
    if (note_->items[size_t(i)].id == id) return i;
  }
  return -1;
}

void NoteWindow::push_undo(UndoOp op) {
  undo_.push_back(std::move(op));
  if (undo_.size() > 50) undo_.erase(undo_.begin());
  redo_.clear();
}

void NoteWindow::move_item(int from, int to) {
  if (from < 0 || from >= int(note_->items.size())) return;
  const int insert = std::clamp(to > from ? to - 1 : to, 0, int(note_->items.size()) - 1);
  if (insert == from) return;
  Item item = std::move(note_->items[size_t(from)]);
  note_->items.erase(note_->items.begin() + from);
  note_->items.insert(note_->items.begin() + insert, std::move(item));
  mark_items_changed();
  UndoOp op;
  op.kind = UndoOp::Kind::Move;
  op.item_id = note_->items[size_t(insert)].id;
  op.index = from;
  op.to_index = insert;
  push_undo(std::move(op));
  selected_ = insert;
  App::get().schedule_save();
}

void NoteWindow::undo() {
  if (undo_.empty()) return;
  UndoOp op = std::move(undo_.back());
  undo_.pop_back();
  switch (op.kind) {
    case UndoOp::Kind::Toggle: {
      const int i = item_index_of(op.item_id);
      if (i >= 0) note_->items[size_t(i)].done = op.before_done;
      break;
    }
    case UndoOp::Kind::EditText: {
      const int i = item_index_of(op.item_id);
      if (i >= 0) note_->items[size_t(i)].text = op.before;
      break;
    }
    case UndoOp::Kind::Delete:
      note_->items.insert(note_->items.begin() + std::clamp(op.index, 0, int(note_->items.size())),
                          op.removed);
      break;
    case UndoOp::Kind::Add: {
      const int i = item_index_of(op.item_id);
      if (i >= 0) note_->items.erase(note_->items.begin() + i);
      break;
    }
    case UndoOp::Kind::Move: {
      const int from = item_index_of(op.item_id);
      if (from >= 0) {
        Item item = std::move(note_->items[size_t(from)]);
        note_->items.erase(note_->items.begin() + from);
        const int insert = std::clamp(op.index, 0, int(note_->items.size()));
        note_->items.insert(note_->items.begin() + insert, std::move(item));
        selected_ = insert;
      }
      break;
    }
    case UndoOp::Kind::Rename:
      note_->name = op.before;
      SetWindowTextW(hwnd_, note_->name.c_str());
      break;
  }
  redo_.push_back(op);
  mark_items_changed();
  clamp_scroll();
  App::get().schedule_save();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::redo() {
  if (redo_.empty()) return;
  UndoOp op = std::move(redo_.back());
  redo_.pop_back();
  switch (op.kind) {
    case UndoOp::Kind::Toggle: {
      const int i = item_index_of(op.item_id);
      if (i >= 0) note_->items[size_t(i)].done = op.after_done;
      break;
    }
    case UndoOp::Kind::EditText: {
      const int i = item_index_of(op.item_id);
      if (i >= 0) note_->items[size_t(i)].text = op.after;
      break;
    }
    case UndoOp::Kind::Delete: {
      const int i = item_index_of(op.item_id);
      if (i >= 0) note_->items.erase(note_->items.begin() + i);
      break;
    }
    case UndoOp::Kind::Add: {
      Item item = op.removed;
      item.text = op.after;
      note_->items.insert(note_->items.begin() + std::clamp(op.index, 0, int(note_->items.size())),
                          std::move(item));
      break;
    }
    case UndoOp::Kind::Move: {
      const int from = item_index_of(op.item_id);
      if (from >= 0) {
        Item item = std::move(note_->items[size_t(from)]);
        note_->items.erase(note_->items.begin() + from);
        const int insert = std::clamp(op.to_index, 0, int(note_->items.size()));
        note_->items.insert(note_->items.begin() + insert, std::move(item));
        selected_ = insert;
      }
      break;
    }
    case UndoOp::Kind::Rename:
      note_->name = op.after;
      SetWindowTextW(hwnd_, note_->name.c_str());
      break;
  }
  undo_.push_back(op);
  mark_items_changed();
  clamp_scroll();
  App::get().schedule_save();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::toggle_item(int item_index) {
  if (item_index < 0 || item_index >= int(note_->items.size())) return;
  auto& item = note_->items[size_t(item_index)];
  UndoOp op;
  op.kind = UndoOp::Kind::Toggle;
  op.item_id = item.id;
  op.before_done = item.done;
  item.done = !item.done;
  op.after_done = item.done;
  if (item.done) item.remind = 0;  // 完成即取消提醒
  push_undo(std::move(op));
  selected_ = item_index;
  mark_items_changed();
  clamp_scroll();
  App::get().schedule_save();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::remove_item(int item_index) {
  if (item_index < 0 || item_index >= int(note_->items.size())) return;
  UndoOp op;
  op.kind = UndoOp::Kind::Delete;
  op.index = item_index;
  op.removed = note_->items[size_t(item_index)];
  op.item_id = op.removed.id;
  push_undo(std::move(op));
  note_->items.erase(note_->items.begin() + item_index);
  selected_ = std::min(selected_, int(note_->items.size()) - 1);
  mark_items_changed();
  clamp_scroll();
  App::get().schedule_save();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::delete_item(int item_index) { remove_item(item_index); }

void NoteWindow::set_item_expanded(int item_index, bool expanded) {
  if (item_index < 0 || item_index >= int(note_->items.size())) return;
  const auto id = note_->items[size_t(item_index)].id;
  if (edit_kind_ != EditKind::None) commit_edit(false);
  item_index = item_index_of(id);
  if (item_index < 0 || note_->items[size_t(item_index)].expanded == expanded) return;
  note_->items[size_t(item_index)].expanded = expanded;
  mark_items_changed();
  clamp_scroll();
  scroll_into_view(item_index);
  App::get().schedule_save();
  invalidate();
}

void NoteWindow::add_item_and_edit(int after_item) {
  if (int(note_->items.size()) >= Store::kMaxItems) {
    MessageBeep(MB_ICONWARNING);
    return;
  }
  Item item;
  item.id = App::get().store().new_id(L"i");
  const int pos = std::clamp(after_item + 1, 0, int(note_->items.size()));
  note_->items.insert(note_->items.begin() + pos, std::move(item));
  mark_items_changed();
  begin_edit_item(pos);
  edit_new_item_ = true;
}

void NoteWindow::begin_edit_item(int item_index) {
  if (item_index < 0 || item_index >= int(note_->items.size())) return;
  on_mouse_leave();
  edit_new_item_ = false;
  ensure_edit();
  if (!edit_) return;
  if (edit_kind_ != EditKind::None) commit_edit(false);

  edit_kind_ = EditKind::Item;
  edit_item_ = item_index;
  scroll_into_view(item_index);
  move_edit();
  SetWindowTextW(edit_, note_->items[size_t(item_index)].text.c_str());
  ShowWindow(edit_, SW_SHOW);
  SetFocus(edit_);
  SendMessageW(edit_, EM_SETSEL, 0, -1);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void NoteWindow::move_edit() {
  if (!edit_) return;
  if (edit_kind_ == EditKind::Name) {
    MoveWindow(edit_, pad(), S(4), width_ - 2 * pad(), header_h() - S(8), TRUE);
    return;
  }
  const auto& rows = visible_items();
  int visible = -1;
  for (int i = 0; i < int(rows.size()); ++i) {
    if (rows[size_t(i)] == edit_item_) {
      visible = i;
      break;
    }
  }
  if (visible < 0) visible = 0;
  RECT box = item_rect(visible);
  if (edit_item_ < 0 || edit_item_ >= int(note_->items.size())) return;
  const auto& item = note_->items[size_t(edit_item_)];
  MoveWindow(edit_, int(item_text_left(item)), box.top + S(3),
             int(item_text_width(item)), row_h() - S(6), TRUE);
}

void NoteWindow::commit_edit(bool chain_new) {
  if (edit_kind_ == EditKind::None) return;
  committing_ = true;

  wchar_t buffer[2048]{};
  GetWindowTextW(edit_, buffer, 2048);
  std::wstring text = trim(buffer);
  const EditKind kind = edit_kind_;
  const int index = edit_item_;
  const bool was_new = edit_new_item_;
  edit_new_item_ = false;
  end_edit();

  int next_edit = -1;
  bool changed = false;
  if (kind == EditKind::Name) {
    if (!text.empty() && text != note_->name) {
      UndoOp op;
      op.kind = UndoOp::Kind::Rename;
      op.before = note_->name;
      op.after = clamp_text(text, Store::kMaxNameChars);
      note_->name = op.after;
      push_undo(std::move(op));
      SetWindowTextW(hwnd_, note_->name.c_str());
      changed = true;
    }
  } else if (kind == EditKind::Item) {
    const bool existed = index >= 0 && index < int(note_->items.size());
    if (text.empty()) {
      if (existed) {
        UndoOp op;
        op.kind = UndoOp::Kind::Delete;
        op.index = index;
        op.removed = note_->items[size_t(index)];
        op.item_id = op.removed.id;
        push_undo(std::move(op));
        note_->items.erase(note_->items.begin() + index);
        changed = true;
      }
    } else if (existed) {
      auto& target = note_->items[size_t(index)];
      const std::wstring clamped = clamp_text(text, Store::kMaxItemChars);
      if (was_new) {
        UndoOp op;
        op.kind = UndoOp::Kind::Add;
        op.index = index;
        op.item_id = target.id;
        op.after = clamped;
        op.removed = target;
        push_undo(std::move(op));
        target.text = clamped;
        changed = true;
      } else if (target.text != clamped) {
        UndoOp op;
        op.kind = UndoOp::Kind::EditText;
        op.item_id = target.id;
        op.before = target.text;
        op.after = clamped;
        push_undo(std::move(op));
        target.text = clamped;
        changed = true;
      }
      if (chain_new && int(note_->items.size()) < Store::kMaxItems) {
        Item item;
        item.id = App::get().store().new_id(L"i");
        note_->items.insert(note_->items.begin() + index + 1, std::move(item));
        next_edit = index + 1;
        changed = true;
      }
    }
  }

  mark_items_changed();
  if (changed) App::get().schedule_save();
  clamp_scroll();
  InvalidateRect(hwnd_, nullptr, FALSE);
  committing_ = false;
  SetFocus(hwnd_);
  if (next_edit >= 0) {
    begin_edit_item(next_edit);
    edit_new_item_ = true;
  }
}

void NoteWindow::cancel_edit() {
  if (edit_kind_ == EditKind::None) return;
  const EditKind kind = edit_kind_;
  const int index = edit_item_;
  end_edit();
  if (kind == EditKind::Item && index >= 0 && index < int(note_->items.size()) &&
      note_->items[size_t(index)].text.empty()) {
    note_->items.erase(note_->items.begin() + index);
    mark_items_changed();
  }
  clamp_scroll();
  InvalidateRect(hwnd_, nullptr, FALSE);
  SetFocus(hwnd_);
}

void NoteWindow::end_edit() {
  edit_kind_ = EditKind::None;
  edit_item_ = -1;
  if (edit_) ShowWindow(edit_, SW_HIDE);
}

void NoteWindow::scroll_into_view(int item_index) {
  const auto& rows = visible_items();
  int visible = -1;
  for (int i = 0; i < int(rows.size()); ++i) {
    if (rows[size_t(i)] == item_index) {
      visible = i;
      break;
    }
  }
  if (visible < 0) return;
  const int view = list_bottom() - list_top();
  const int top = S(6) + row_offset(visible);
  const int height = row_h(visible);
  if (height >= view || top < scroll_) scroll_ = top;
  else if (top + height - scroll_ > view) scroll_ = top + height - view;
  clamp_scroll();
}
