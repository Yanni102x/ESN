#include "app.h"
#include "note_window.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <commctrl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <set>
#include <stdexcept>

namespace {

void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

struct OnExit {
  std::function<void()> fn;
  ~OnExit() { fn(); }
};

struct TestDirectory {
  std::filesystem::path path;
  std::wstring previous_dir;

  TestDirectory() {
    static int sequence = 0;
    path = std::filesystem::temp_directory_path() /
           (L"ESN-tests-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++sequence));
    check(std::filesystem::create_directory(path), "create isolated test directory");
    const DWORD length = GetEnvironmentVariableW(L"ESN_DATA_DIR", nullptr, 0);
    if (length) {
      previous_dir.resize(length);
      const DWORD written = GetEnvironmentVariableW(L"ESN_DATA_DIR", previous_dir.data(), length);
      previous_dir.resize(written);
    }
    check(SetEnvironmentVariableW(L"ESN_DATA_DIR", path.c_str()) != FALSE, "set test data directory");
  }

  ~TestDirectory() {
    SetEnvironmentVariableW(L"ESN_DATA_DIR", previous_dir.empty() ? nullptr : previous_dir.c_str());
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
};

std::string read(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  check(bool(stream), "read test file");
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void write(const std::filesystem::path& path, const std::string& text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(text.data(), std::streamsize(text.size()));
  check(bool(stream), "write test file");
}

std::string fixture(const std::string& text) {
  return "{\"schema\":1,\"notes\":[{\"id\":\"n1\",\"name\":\"test\",\"rect\":[-400,20,340,440],"
         "\"items\":[{\"id\":\"i1\",\"text\":\"" + text + "\",\"indent\":1}]}]}";
}

void storage_roundtrip() {
  TestDirectory dir;
  Store store;
  check(!store.load(), "first run has no stored data");
  check(store.save(), "first save");
  check(std::filesystem::exists(dir.path / "data.json"), "first save creates primary");
  store.settings.skin = L"dark";
  store.settings.checked_hidden = true;
  store.settings.hotkey_new = L"Ctrl+Shift+N";
  auto& note = *store.notes.front();
  note.name = L"中文 \"标题\" 😀";
  note.pinned = true;
  note.rect = RECT{-400, 20, -60, 460};
  auto& item = note.items.front();
  item.text = L"换行\n引号\" 与 emoji 😀";
  item.indent = 2;
  item.remind = 1900000000000LL;
  check(store.save(), "save unicode data");
  Store loaded;
  check(loaded.load(), "load saved data");
  check(loaded.settings.skin == L"dark" && loaded.settings.checked_hidden &&
        loaded.settings.hotkey_new == L"Ctrl+Shift+N", "roundtrip settings");
  const auto& result = *loaded.notes.front();
  check(result.name == note.name && result.pinned && result.rect.left == -400 &&
        result.rect.right == -60, "roundtrip note and negative coordinates");
  check(result.items[0].id == item.id && result.items[0].text == item.text &&
        result.items[0].indent == 2 && result.items[0].remind == item.remind,
        "roundtrip escaped unicode and reminder");
}

void backup_recovery() {
  TestDirectory dir;
  write(dir.path / "data.json", fixture("A"));
  Store store;
  check(store.load(), "load initial primary");
  store.notes[0]->items[0].text = L"B";
  check(store.save(), "replace primary and create backup");
  const auto backup_a = read(dir.path / "data.json.bak");
  check(backup_a == fixture("A"), "backup is previous primary");
  store.notes[0]->items[0].text = L"C";
  check(store.save(), "replace existing backup");
  const auto backup_b = read(dir.path / "data.json.bak");
  write(dir.path / "data.json", "{broken");
  Store recovered;
  check(recovered.load(), "recover corrupt primary");
  check(recovered.notes[0]->items[0].text == L"B", "recover backup content");
  check(read(dir.path / "data.json.bak") == backup_b, "recovery preserves valid backup");
  check(recovered.save(), "save recovered state");
  Store reloaded;
  check(reloaded.load() && reloaded.notes[0]->items[0].text == L"B", "recovered data survives reload");
  std::filesystem::remove(dir.path / "data.json");
  Store missing;
  check(missing.load() && missing.notes[0]->items[0].text == L"B", "recover missing primary");
}

void save_failures() {
  TestDirectory dir;
  write(dir.path / "data.json", fixture("original"));
  Store store;
  check(store.load() && store.save(), "initialize failure fixture");
  const auto primary = read(dir.path / "data.json");
  const auto backup = read(dir.path / "data.json.bak");
  const auto temp = dir.path / "data.json.tmp";
  std::filesystem::create_directory(temp);
  store.notes[0]->items[0].text = L"unsaved";
  check(!store.save(), "unwritable temp fails visibly to caller");
  check(read(dir.path / "data.json") == primary && read(dir.path / "data.json.bak") == backup,
        "failed save preserves primary and backup");
  std::filesystem::remove(temp);
  check(store.save(), "save retries after failure is removed");

  write(dir.path / "data.json", "{broken");
  const auto saved_backup = read(dir.path / "data.json.bak");
  HANDLE lock = CreateFileW((dir.path / "data.json").c_str(), GENERIC_READ, FILE_SHARE_READ,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  check(lock != INVALID_HANDLE_VALUE, "lock primary against replacement");
  OnExit close_lock{[&] { if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock); }};
  Store recovered;
  check(recovered.load(), "load backup even when restoration is blocked");
  check(!recovered.save(), "blocked restoration refuses destructive backup rotation");
  check(read(dir.path / "data.json.bak") == saved_backup, "blocked recovery keeps valid backup");
  CloseHandle(lock);
  lock = INVALID_HANDLE_VALUE;
  check(recovered.save(), "retry backup restoration after lock release");
  Store reloaded;
  check(reloaded.load() && reloaded.notes[0]->items[0].text == L"original", "retry preserves backup data");
}

void identifiers() {
  TestDirectory dir;
  std::string json = "{\"schema\":1,\"notes\":[";
  for (int n = 0; n < Store::kMaxNotes; ++n) {
    if (n) json += ',';
    json += "{\"id\":\"duplicate\",\"items\":[";
    for (int i = 0; i < Store::kMaxItems; ++i) {
      if (i) json += ',';
      json += i % 2 ? "{\"id\":\"duplicate\",\"text\":\"item\"}" : "{\"text\":\"item\"}";
    }
    json += "]}";
  }
  json += "]}";
  write(dir.path / "data.json", json);
  Store store;
  check(store.load() && store.notes.size() == Store::kMaxNotes, "load maximum ID fixture");
  std::set<std::wstring> note_ids;
  for (const auto& note : store.notes) {
    check(!note->id.empty() && note_ids.insert(note->id).second, "unique note IDs");
    std::set<std::wstring> item_ids;
    for (const auto& item : note->items) {
      check(!item.id.empty() && item_ids.insert(item.id).second, "unique item IDs per note");
    }
  }
  std::set<std::wstring> generated;
  for (int i = 0; i < 10000; ++i) check(generated.insert(store.new_id(L"i")).second, "rapid IDs do not wrap");
  check(store.save(), "persist repaired IDs");
  Store loaded;
  check(loaded.load() && loaded.notes[11]->items[199].id == store.notes[11]->items[199].id,
        "repaired IDs remain stable after reload");
}

void numeric_validation() {
  TestDirectory dir;
  write(dir.path / "data.json", R"({"schema":1,"notes":[
    {"rect":[9223372036854775807,-9223372036854775808,18446744073709551615,-1],"items":[
      {"indent":18446744073709551615,"remind":18446744073709551615},
      {"indent":-9223372036854775808,"remind":-1},
      {"indent":"bad","remind":"bad"},
      {"indent":2,"remind":253402300799999},
      {"indent":0,"remind":253402300800000}]},
    {"rect":["bad",2,340,440]},
    {"rect":[-400,20,340,440]}]})");
  Store store;
  check(store.load(), "load out-of-range numeric fixture");
  const auto& rect = store.notes[0]->rect;
  check(rect.left == 1000000 && rect.top == -1000000 && rect.right - rect.left == 32768 &&
        rect.bottom - rect.top == 90, "clamp geometry before narrowing or addition");
  const auto& items = store.notes[0]->items;
  check(items[0].indent == 4 && items[1].indent == 0 && items[2].indent == 0, "indent boundaries");
  check(items[0].remind == 0 && items[1].remind == 0 && items[2].remind == 0 &&
        items[3].remind == 253402300799999LL && items[4].remind == 0, "reminder range and type checks");
  check(store.notes[1]->rect.right == 320 && store.notes[1]->rect.bottom == 420,
        "invalid geometry types retain default rectangle");
  check(store.notes[2]->rect.left == -400 && store.notes[2]->rect.right == -60,
        "negative monitor coordinates are preserved");
}

void future_schema() {
  TestDirectory dir;
  const std::string future = R"({"schema":18446744073709551615,"notes":[],"future":"keep"})";
  write(dir.path / "data.json", future);
  write(dir.path / "data.json.bak", fixture("old"));
  Store store;
  check(!store.load() && !store.save(), "future schema is read-only instead of downgrading");
  check(read(dir.path / "data.json") == future && read(dir.path / "data.json.bak") == fixture("old"),
        "future schema preserves both files");
}

void capacity_and_unicode_bounds() {
  TestDirectory dir;
  const std::string text = narrow(std::wstring(511, L'x') + L"😀");
  const std::string name(60, 'n');
  std::string json = "{\"schema\":1,\"notes\":[{\"name\":\"" + name + "\",\"items\":[";
  for (int i = 0; i < Store::kMaxItems + 5; ++i) {
    if (i) json += ',';
    json += "{\"text\":\"" + text + "\"}";
  }
  json += "]}";
  for (int i = 0; i < Store::kMaxNotes; ++i) json += ",{\"items\":[]}";
  json += "]}";
  write(dir.path / "data.json", json);
  Store store;
  check(store.load() && store.notes.size() == Store::kMaxNotes, "enforce note count limit");
  const auto& note = *store.notes[0];
  check(note.items.size() == Store::kMaxItems && note.name.size() == Store::kMaxNameChars,
        "enforce item and name limits");
  check(note.items[0].text.size() == 511 && note.items[0].text.back() == L'x',
        "UTF-16 truncation does not split an emoji surrogate pair");
}

SYSTEMTIME date(WORD y, WORD m, WORD d, WORD hour = 0) {
  SYSTEMTIME result{};
  result.wYear = y;
  result.wMonth = m;
  result.wDay = d;
  result.wHour = hour;
  return result;
}

long long utc_ms(SYSTEMTIME st) {
  FILETIME ft{};
  check(SystemTimeToFileTime(&st, &ft) != FALSE, "convert expected UTC date");
  ULARGE_INTEGER value{};
  value.LowPart = ft.dwLowDateTime;
  value.HighPart = ft.dwHighDateTime;
  return static_cast<long long>((value.QuadPart - 116444736000000000ULL) / 10000ULL);
}

void reminder_dates() {
  TIME_ZONE_INFORMATION utc{};
  struct Case { SYSTEMTIME input; SYSTEMTIME expected; };
  const Case cases[] = {
      {date(2026, 1, 31), date(2026, 2, 1, 9)},
      {date(2026, 2, 28), date(2026, 3, 1, 9)},
      {date(2028, 2, 28), date(2028, 2, 29, 9)},
      {date(2028, 2, 29), date(2028, 3, 1, 9)},
      {date(2000, 2, 28), date(2000, 2, 29, 9)},
      {date(2100, 2, 28), date(2100, 3, 1, 9)},
      {date(2026, 4, 30), date(2026, 5, 1, 9)},
      {date(2026, 12, 31, 23), date(2027, 1, 1, 9)}};
  for (const auto& test : cases) {
    check(tomorrow_nine_ms(test.input, &utc) == utc_ms(test.expected), "month/leap/year rollover at 09:00");
  }
  check(tomorrow_nine_ms(date(2026, 2, 30), &utc) == 0, "reject invalid calendar day");
  check(tomorrow_nine_ms(date(9999, 12, 31), &utc) == 0, "reject calendar overflow");
  check(!advance_calendar_day(nullptr), "reject null calendar");
  TIME_ZONE_INFORMATION eastern{};
  eastern.Bias = 300;
  eastern.DaylightBias = -60;
  eastern.DaylightDate.wMonth = 3;
  eastern.DaylightDate.wDay = 2;
  eastern.DaylightDate.wHour = 2;
  eastern.StandardDate.wMonth = 11;
  eastern.StandardDate.wDay = 1;
  eastern.StandardDate.wHour = 2;
  check(tomorrow_nine_ms(date(2026, 3, 7), &eastern) == utc_ms(date(2026, 3, 8, 13)),
        "spring DST uses tomorrow's offset");
  check(tomorrow_nine_ms(date(2026, 10, 31), &eastern) == utc_ms(date(2026, 11, 1, 14)),
        "fall DST uses tomorrow's offset");
}

HANDLE writer_started = nullptr;
HANDLE writer_release = nullptr;
std::atomic<int> writer_calls = 0;

bool gated_write(const Store::SaveData& data) {
  if (writer_calls.fetch_add(1) == 0) {
    SetEvent(writer_started);
    if (WaitForSingleObject(writer_release, 5000) != WAIT_OBJECT_0) return false;
  }
  return Store::write_save(data);
}

void background_saves() {
  TestDirectory dir;
  write(dir.path / "data.json", fixture("original"));
  Store store;
  check(store.load(), "load asynchronous save fixture");
  writer_started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  writer_release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  check(writer_started && writer_release, "create deterministic writer gates");
  OnExit close_events{[] { CloseHandle(writer_started); CloseHandle(writer_release); }};
  writer_calls = 0;
  SaveWorker worker(gated_write);
  OnExit unblock{[] { SetEvent(writer_release); }};
  auto submit = [&](SaveWorker& target, const wchar_t* text) {
    store.notes[0]->items[0].text = text;
    Store::SaveData data;
    check(store.prepare_save(&data) && target.submit(std::move(data)), "queue immutable save snapshot");
  };
  submit(worker, L"A");
  check(WaitForSingleObject(writer_started, 5000) == WAIT_OBJECT_0, "writer starts in background");
  submit(worker, L"B");
  submit(worker, L"C");
  store.notes[0]->items[0].text = L"not submitted";
  SetEvent(writer_release);
  check(worker.flush(), "flush waits for the latest snapshot");
  check(writer_calls == 2, "coalesce pending B into latest C");
  Store loaded;
  check(loaded.load() && loaded.notes[0]->items[0].text == L"C", "latest snapshot wins without model races");
  check(read(dir.path / "data.json.bak").find("\"A\"") != std::string::npos,
        "asynchronous writes preserve backup order");
  {
    SaveWorker on_exit;
    submit(on_exit, L"shutdown");
  }
  Store shutdown;
  check(shutdown.load() && shutdown.notes[0]->items[0].text == L"shutdown", "destructor drains pending saves");
  std::filesystem::create_directory(dir.path / "data.json.tmp");
  submit(worker, L"retry");
  check(!worker.flush(), "background write failures reach caller");
  std::filesystem::remove(dir.path / "data.json.tmp");
  submit(worker, L"retry");
  check(worker.flush(), "background writes recover after failure");
}

void benchmark_save() {
  for (int chars : {32, Store::kMaxItemChars}) {
    TestDirectory dir;
    Store store;
    store.load();
    store.notes.clear();
    for (int n = 0; n < Store::kMaxNotes; ++n) {
      auto note = std::make_unique<Note>();
      note->id = L"note_" + std::to_wstring(n);
      note->name = L"保存耗时测试";
      for (int i = 0; i < Store::kMaxItems; ++i) {
        Item item;
        item.id = L"item_" + std::to_wstring(i);
        item.text = std::wstring(size_t(chars), L'测');
        note->items.push_back(std::move(item));
      }
      store.notes.push_back(std::move(note));
    }
    check(store.save(), "warm up benchmark save");
    std::vector<double> times;
    for (int i = 0; i < 40; ++i) {
      store.notes[0]->items[0].text[0] = wchar_t(L'A' + i % 26);
      const auto start = std::chrono::steady_clock::now();
      check(store.save(), "benchmark save");
      const auto end = std::chrono::steady_clock::now();
      times.push_back(std::chrono::duration<double, std::milli>(end - start).count());
    }
    std::sort(times.begin(), times.end());
    SaveWorker worker;
    std::vector<double> ui_times;
    std::vector<double> completed_times;
    for (int i = 0; i < 40; ++i) {
      store.notes[0]->items[0].text[0] = wchar_t(L'A' + i % 26);
      const auto start = std::chrono::steady_clock::now();
      Store::SaveData data;
      check(store.prepare_save(&data) && worker.submit(std::move(data)), "benchmark background submit");
      const auto submitted = std::chrono::steady_clock::now();
      check(worker.flush(), "benchmark background completion");
      const auto end = std::chrono::steady_clock::now();
      ui_times.push_back(std::chrono::duration<double, std::milli>(submitted - start).count());
      completed_times.push_back(std::chrono::duration<double, std::milli>(end - start).count());
    }
    std::sort(ui_times.begin(), ui_times.end());
    std::sort(completed_times.begin(), completed_times.end());
    std::cout << "SAVE notes=12 items=200 chars=" << chars
              << " bytes=" << std::filesystem::file_size(dir.path / "data.json")
              << " samples=" << times.size() << " p50_ms=" << times[20]
              << " p95_ms=" << times[37] << " max_ms=" << times.back()
              << " background_ui_p95_ms=" << ui_times[37]
              << " background_total_p95_ms=" << completed_times[37] << '\n';
  }
}

}  // namespace

struct NoteWindowTestAccess {
  static void run() {
    TestDirectory dir;
    App& app = App::get();
    app.store_.load();
    app.store_.notes.clear();
    check(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                      app.d2d_.ReleaseAndGetAddressOf())), "test D2D factory");
    check(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(app.dwrite_.GetAddressOf()))), "test DWrite factory");
    app.palette_ = palette_for(Skin::Paper);
    auto note = std::make_unique<Note>();
    note->id = L"test_note";
    note->name = L"缓存回归测试";
    note->rect = RECT{0, 0, 340, 440};
    note->items = {{L"a", L"first", false}, {L"b", L"done", true}, {L"c", L"third", false}};
    auto window = std::make_unique<NoteWindow>(note.get());
    app.store_.notes.push_back(std::move(note));
    app.windows_.push_back(std::move(window));
    OnExit cleanup{[&] {
      app.save_worker_.flush();
      for (auto& w : app.windows_) if (w->hwnd()) DestroyWindow(w->hwnd());
      app.windows_.clear();
      app.store_.notes.clear();
    }};
    auto& w = *app.windows_.front();
    check(w.create(), "create isolated native note without App::init or system integrations");
    w.show(false);
    check(w.visible_items().size() == 3, "initial visible rows");
    const int* data = w.visible_items().data();
    check(w.visible_items().data() == data && w.visible_cache_valid_, "reuse visible row storage");
    app.set_checked_hidden(true);
    check(w.visible_items() == std::vector<int>({0, 2}), "hide completed invalidates visibility");
    w.toggle_item(0);
    check(w.visible_items() == std::vector<int>({2}), "toggle updates cached rows");
    w.undo();
    check(w.visible_items() == std::vector<int>({0, 2}), "undo updates cached rows");
    w.redo();
    check(w.visible_items() == std::vector<int>({2}), "redo updates cached rows");
    w.remove_item(2);
    check(w.visible_items().empty(), "delete updates cached rows");
    w.undo();
    w.move_item(2, 0);
    check(w.visible_items() == std::vector<int>({0}), "reorder updates cached indices");
    w.undo();
    check(w.visible_items() == std::vector<int>({2}), "undo reorder updates indices");
    app.set_checked_hidden(false);
    w.add_item_and_edit(2);
    check(w.visible_items().size() == 4, "new edit row is visible");
    SetWindowTextW(w.edit_, L"新增事项 😀");
    w.commit_edit(false);
    const auto added_id = w.note().items.back().id;
    w.undo();
    check(w.visible_items().size() == 3, "undo add updates visibility");
    w.redo();
    check(w.visible_items().size() == 4 && w.note().items.back().id == added_id,
          "redo add preserves ID and visibility");
    w.add_item_and_edit(3);
    w.cancel_edit();
    check(w.visible_items().size() == 4, "cancel empty row updates visibility");
    app.save_in_background();
    w.note().name = L"latest shutdown state";
    app.save_now();
    Store saved;
    check(saved.load() && saved.notes[0]->name == L"latest shutdown state",
          "synchronous flush cannot be overwritten by an older background snapshot");
    app.save_error_notified_ = true;
    app.handle(WM_APP + 8, TRUE, LPARAM(app.save_generation_ - 1));
    check(app.save_error_notified_, "ignore stale save completion");
    app.handle(WM_APP + 8, TRUE, LPARAM(app.save_generation_));
    check(!app.save_error_notified_, "report current save completion");

    HDC dc = CreateCompatibleDC(nullptr);
    check(dc != nullptr, "create memory DC");
    OnExit delete_dc{[&] { DeleteDC(dc); }};
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = 640;
    info.bmiHeader.biHeight = -800;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    check(bitmap != nullptr && pixels, "create render surface");
    HGDIOBJ old = SelectObject(dc, bitmap);
    OnExit delete_bitmap{[&] { SelectObject(dc, old); DeleteObject(bitmap); }};
    auto paint = [&] {
      auto* rt = app.render_target();
      RECT client{0, 0, w.width_, w.height_};
      check(rt && SUCCEEDED(rt->BindDC(dc, &client)), "bind isolated renderer");
      rt->BeginDraw();
      rt->SetTransform(D2D1::Matrix3x2F::Identity());
      w.paint_card();
      check(SUCCEEDED(rt->EndDraw()), "render cached layout");
      GdiFlush();
    };
    paint();
    ComPtr<IDWriteTextLayout> title = w.title_cache_.layout;
    ComPtr<IDWriteTextLayout> footer = w.add_cache_.layout;
    check(title && footer && w.count_cache_.layout, "create static text caches");
    const auto* bytes = static_cast<unsigned char*>(pixels);
    std::vector<unsigned char> first_frame(bytes, bytes + 640 * w.height_ * 4);
    paint();
    check(title.Get() == w.title_cache_.layout.Get() && footer.Get() == w.add_cache_.layout.Get(),
          "repeated paints reuse title and footer layouts");
    check(std::equal(first_frame.begin(), first_frame.end(), bytes), "cached frame matches original pixels");
    const float title_width = w.title_cache_.width;
    w.on_size(480, 440);
    paint();
    check(w.title_cache_.width != title_width, "resize rebuilds static layout");
    w.on_dpi_changed(144, nullptr);
    check(!w.title_cache_.layout && w.cache_.empty(), "DPI change clears text and row caches");
    paint();
    w.refresh_theme();
    check(!w.add_cache_.layout && w.cache_.empty(), "theme change clears caches");
    w.note().items.clear();
    w.mark_items_changed();
    paint();
    check(w.hint_cache_.layout != nullptr, "empty list caches hint");
    for (int i = 0; i < Store::kMaxItems; ++i) {
      w.note().items.push_back({L"i" + std::to_wstring(i), L"scroll test", false});
    }
    w.mark_items_changed();
    for (w.scroll_ = 0; w.scroll_ < w.max_scroll(); w.scroll_ += w.row_h() * 3) paint();
    check(w.cache_.size() <= 16, "scrolling does not retain all 200 row layouts");
    w.handle(WM_SHOWWINDOW, FALSE, 0);
    check(w.cache_.empty() && !w.title_cache_.layout && !w.hint_cache_.layout && !w.add_cache_.layout,
          "hidden window releases layouts");
    SetWindowPos(w.hwnd(), nullptr, 1000000, 1000000, 32768, 32768, SWP_NOZORDER | SWP_NOACTIVATE);
    w.ensure_visible();
    RECT actual{};
    GetWindowRect(w.hwnd(), &actual);
    MONITORINFO monitor{sizeof(monitor)};
    check(GetMonitorInfoW(MonitorFromRect(&actual, MONITOR_DEFAULTTONEAREST), &monitor) != FALSE,
          "query actual work area");
    check(actual.left >= monitor.rcWork.left && actual.top >= monitor.rcWork.top &&
          actual.right <= monitor.rcWork.right && actual.bottom <= monitor.rcWork.bottom,
          "oversized persisted windows fit the monitor work area");
  }
};

int wmain(int argc, wchar_t** argv) {
  std::cout << std::unitbuf;
  std::cerr << std::unitbuf;
  _set_invalid_parameter_handler([](const wchar_t* expression, const wchar_t* function,
                                    const wchar_t* file, unsigned line, uintptr_t) {
    fwprintf(stderr, L"INVALID PARAMETER: %ls %ls %ls:%u\n", expression ? expression : L"",
              function ? function : L"", file ? file : L"", line);
  });
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  OnExit uninitialize{[&] { if (SUCCEEDED(com)) CoUninitialize(); }};
  try {
    if (argc > 1 && std::wstring_view(argv[1]) == L"--benchmark-save") {
      benchmark_save();
      return 0;
    }
    if (argc > 1 && std::wstring_view(argv[1]) == L"--worker-only") {
      background_saves();
      return 0;
    }
    const std::pair<const char*, void (*)()> cases[] = {
        {"storage roundtrip", storage_roundtrip}, {"backup creation and recovery", backup_recovery},
        {"save and recovery failures", save_failures}, {"missing and duplicate IDs", identifiers},
        {"numeric validation", numeric_validation}, {"future schema protection", future_schema},
        {"capacity and Unicode bounds", capacity_and_unicode_bounds},
        {"calendar and DST reminders", reminder_dates},
        {"ordered background saves", background_saves},
        {"native view and text caches", NoteWindowTestAccess::run}};
    int failed = 0;
    for (const auto& [name, test] : cases) {
      try {
        test();
        std::cout << "PASS " << name << '\n';
      } catch (const std::exception& error) {
        ++failed;
        std::cerr << "FAIL " << name << ": " << error.what() << '\n';
      }
    }
    return failed ? 1 : 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
