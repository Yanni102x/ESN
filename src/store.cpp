#include "store.h"

#include <shlobj.h>

#include <algorithm>
#include <limits>
#include <malloc.h>
#include <unordered_set>

#include "yyjson.h"

namespace {

constexpr int kSchema = 1;
constexpr int kMaxIndent = 4;
constexpr long long kMaxUnixMs = 253402300799999LL;  // 9999-12-31 23:59:59.999 UTC
constexpr long long kMinWindowCoordinate = -1000000;
constexpr long long kMaxWindowCoordinate = 1000000;
constexpr long long kMinWindowWidth = 120;
constexpr long long kMinWindowHeight = 90;
constexpr long long kMaxWindowDimension = 32768;

std::wstring exe_directory() {
  wchar_t path[MAX_PATH * 2]{};
  const DWORD n = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
  std::wstring full(path, n);
  const size_t slash = full.find_last_of(L'\\');
  return slash == std::wstring::npos ? std::wstring() : full.substr(0, slash);
}

bool portable_mode() {
  const std::wstring dir = exe_directory();
  if (dir.empty()) return false;
  const std::wstring flag = dir + L"\\ESN.portable";
  const DWORD attrs = GetFileAttributesW(flag.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring local_app_data() {
  PWSTR raw = nullptr;
  std::wstring out;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw) {
    out = raw;
    CoTaskMemFree(raw);
  }
  if (out.empty()) {
    wchar_t buf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) out = buf;
  }
  return out;
}

bool read_file(const std::wstring& path, std::string* out) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > (32 << 20)) {
    CloseHandle(file);
    return false;
  }
  out->resize(size_t(size.QuadPart));
  DWORD read = 0;
  BOOL ok = ReadFile(file, out->data(), DWORD(out->size()), &read, nullptr);
  CloseHandle(file);
  if (!ok || read != out->size()) return false;
  return true;
}

bool write_file_atomic(const std::wstring& path, const std::wstring& backup,
                       const std::wstring& tmp, const char* data, size_t size) {
  HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    logf(L"[store] open temp failed err=%lu", GetLastError());
    return false;
  }
  DWORD written = 0;
  BOOL ok = WriteFile(file, data, DWORD(size), &written, nullptr);
  if (ok) ok = FlushFileBuffers(file);
  const DWORD write_error = ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(file);
  if (!ok || written != size) {
    logf(L"[store] write/flush failed err=%lu bytes=%lu/%zu", write_error, written, size);
    DeleteFileW(tmp.c_str());
    return false;
  }
  DWORD error = ERROR_SUCCESS;
  // 高频保存时文件可能短暂被索引器等进程占用。只重试原文件和临时文件
  // 名称均保持不变的错误；绝不对部分完成的替换执行破坏性回退。
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (ReplaceFileW(path.c_str(), tmp.c_str(), backup.c_str(),
                      REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) return true;
    error = GetLastError();
    if (attempt == 4 || (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION &&
                         error != ERROR_UNABLE_TO_REMOVE_REPLACED)) break;
    Sleep(DWORD(10 << attempt));
  }
  // 仅首次保存允许回退。移动时不覆盖已有目标，避免绕过备份轮换。
  if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
    logf(L"[store] replace failed err=%lu", error);
    DeleteFileW(tmp.c_str());
    return false;
  }
  if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
    logf(L"[store] initial move failed err=%lu", GetLastError());
    DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}

std::wstring get_str(yyjson_val* obj, const char* key, const wchar_t* fallback = L"") {
  yyjson_val* val = yyjson_obj_get(obj, key);
  if (!val || !yyjson_is_str(val)) return fallback;
  return widen(yyjson_get_str(val));
}

bool get_bool(yyjson_val* obj, const char* key, bool fallback = false) {
  yyjson_val* val = yyjson_obj_get(obj, key);
  if (!val || !yyjson_is_bool(val)) return fallback;
  return yyjson_get_bool(val);
}

long long read_i64(yyjson_val* val, long long fallback = 0) {
  if (!val || !yyjson_is_int(val)) return fallback;
  constexpr auto max = std::numeric_limits<long long>::max();
  if (yyjson_is_uint(val) && yyjson_get_uint(val) > static_cast<unsigned long long>(max)) return max;
  return yyjson_get_sint(val);
}

long long get_i64(yyjson_val* obj, const char* key, long long fallback = 0) {
  return read_i64(yyjson_obj_get(obj, key), fallback);
}

int get_int(yyjson_val* obj, const char* key, int fallback = 0) {
  yyjson_val* val = yyjson_obj_get(obj, key);
  if (!val || !yyjson_is_int(val)) return fallback;
  const long long value = read_i64(val);
  if (value < std::numeric_limits<int>::min()) return std::numeric_limits<int>::min();
  if (value > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
  return int(value);
}

std::wstring clamp_text(std::wstring text, size_t max_chars) {
  if (text.size() > max_chars) {
    text.resize(max_chars);
    // 避免截断在代理对中间
    if (!text.empty() && text.back() >= 0xD800 && text.back() <= 0xDBFF) text.pop_back();
  }
  return text;
}

std::string_view narrow_into(std::wstring_view wide, std::string* buffer) {
  if (!buffer || wide.empty() || wide.size() > size_t(std::numeric_limits<int>::max())) {
    if (buffer) buffer->clear();
    return {};
  }
  const int chars = int(wide.size());
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), chars, nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) {
    buffer->clear();
    return {};
  }
  buffer->resize(size_t(bytes));
  if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), chars, buffer->data(), bytes, nullptr, nullptr) != bytes) {
    buffer->clear();
  }
  return *buffer;
}

size_t json_string_size(std::string_view value) {
  size_t size = 2;  // quotes
  for (unsigned char ch : value) {
    if (ch == 0x22 || ch == 0x5C || ch == 0x08 || ch == 0x0C || ch == 0x0A ||
        ch == 0x0D || ch == 0x09) {
      size += 2;
    } else if (ch < 0x20) {
      size += 6;  // \u00XX
    } else {
      ++size;
    }
  }
  return size;
}

size_t json_string_size(std::wstring_view value, size_t utf8_bytes) {
  size_t size = utf8_bytes + 2;
  for (wchar_t ch : value) {
    if (ch == L'\"' || ch == L'\\' || ch == L'\b' || ch == L'\f' || ch == L'\n' ||
        ch == L'\r' || ch == L'\t') {
      ++size;  // two-byte JSON escape replaces a one-byte UTF-8 character
    } else if (ch < 0x20) {
      size += 5;  // six-byte \u00XX escape replaces one byte
    }
  }
  return size;
}

size_t json_integer_size(long long value) {
  unsigned long long magnitude = static_cast<unsigned long long>(value);
  size_t size = value < 0 ? 1 : 0;
  if (value < 0) magnitude = 0 - magnitude;
  do {
    ++size;
    magnitude /= 10;
  } while (magnitude);
  return size;
}

struct JsonObjectSize {
  size_t size = 2;  // braces
  bool first = true;

  void add(const char* key, size_t value_size) {
    if (!first) ++size;
    first = false;
    size += std::char_traits<char>::length(key) + 3 + value_size;  // quoted key + colon
  }
};

struct JsonArraySize {
  size_t size = 2;  // brackets
  bool first = true;

  void add(size_t value_size) {
    if (!first) ++size;
    first = false;
    size += value_size;
  }
};

void add_wide_string(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
                     std::wstring_view value, std::string* scratch, size_t* json_size,
                     size_t* max_string_bytes) {
  const std::string_view utf8 = narrow_into(value, scratch);
  yyjson_mut_obj_add_strncpy(doc, obj, key, utf8.data(), utf8.size());
  if (max_string_bytes) *max_string_bytes = std::max(*max_string_bytes, utf8.size());
  if (json_size) *json_size = json_string_size(value, utf8.size());
}

}  // namespace

std::wstring Store::path() const { return dir_ + L"\\data.json"; }
std::wstring Store::backup_path() const { return dir_ + L"\\data.json.bak"; }
std::wstring Store::temp_path() const { return dir_ + L"\\data.json.tmp"; }

void Store::seed_first_run() {
  auto note = std::make_unique<Note>();
  note->id = new_id(L"n");
  note->name = L"今天";
  const int dpi = int(GetDpiForSystem());
  const int w = MulDiv(340, dpi, 96);
  const int h = MulDiv(440, dpi, 96);
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int x = std::max(int(work.left), int(work.right) - w - MulDiv(80, dpi, 96));
  const int y = std::max(int(work.top), int(work.top) + MulDiv(80, dpi, 96));
  note->rect = RECT{x, y, x + w, y + h};
  const wchar_t* demos[] = {
      L"双击这一行修改文字",
      L"点方框勾掉，默认加删除线",
      L"右键改皮肤，托盘里新建便签",
  };
  for (const wchar_t* text : demos) {
    Item item;
    item.id = new_id(L"i");
    item.text = text;
    note->items.push_back(std::move(item));
  }
  notes.push_back(std::move(note));
}

std::wstring Store::new_id(const wchar_t* prefix) {
  while (true) {
    wchar_t buf[48];
    swprintf_s(buf, L"%s_%llx_%llx", prefix, GetTickCount64(), counter_++);
    const std::wstring id = buf;
    bool used = false;
    for (const auto& note : notes) {
      if (note->id == id) {
        used = true;
        break;
      }
      for (const auto& item : note->items) {
        if (item.id == id) {
          used = true;
          break;
        }
      }
      if (used) break;
    }
    if (!used) return id;
  }
}

bool Store::load() {
  wchar_t override_dir[MAX_PATH]{};
  if (GetEnvironmentVariableW(L"ESN_DATA_DIR", override_dir, MAX_PATH) > 0) {
    dir_ = override_dir;
  } else if (portable_mode()) {
    dir_ = exe_directory() + L"\\data";  // 便携模式：数据跟着 exe 走
  } else {
    dir_ = local_app_data() + L"\\ESN";
  }
  if (SHCreateDirectoryExW(nullptr, dir_.c_str(), nullptr) != ERROR_SUCCESS &&
      GetLastError() != ERROR_ALREADY_EXISTS) {
    logf(L"[store] CreateDirectory failed dir=%s err=%lu", dir_.c_str(), GetLastError());
  }
  logf(L"[store] dir=%s", dir_.c_str());

  std::string raw;
  bool parsed = false;
  bool recovered_from_backup = false;
  backup_recovery_failed_ = false;
  unsupported_schema_ = false;
  if (read_file(path(), &raw) && parse(raw.data(), raw.size())) {
    parsed = true;
  } else if (!unsupported_schema_ && read_file(backup_path(), &raw) && parse(raw.data(), raw.size())) {
    parsed = true;
    recovered_from_backup = true;
  }

  if (!parsed) {
    settings = Settings{};
    notes.clear();
  }
  if (notes.empty()) seed_first_run();

  // 从备份恢复时先把备份原样恢复到主文件。若恢复失败，不要用损坏的
  // 主文件覆盖唯一可用的 .bak。
  if (recovered_from_backup) {
    backup_recovery_failed_ = !restore_backup();
  }
  // 首次运行或恢复后由 App 在托盘就绪时保存，这样失败能通知用户。
  return parsed;
}

bool Store::restore_backup() {
  const std::wstring tmp = temp_path();
  if (CopyFileW(backup_path().c_str(), tmp.c_str(), FALSE) &&
      MoveFileExW(tmp.c_str(), path().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  logf(L"[store] backup recovery failed dir=%s err=%lu", dir_.c_str(), GetLastError());
  DeleteFileW(tmp.c_str());
  return false;
}

bool Store::parse(const char* json, size_t size) {
  yyjson_doc* doc = yyjson_read(json, size, YYJSON_READ_NOFLAG);
  if (!doc) return false;

  bool ok = false;
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_is_obj(root)) {
    ok = true;
    if (int schema = get_int(root, "schema", 0); schema > kSchema) {
      unsupported_schema_ = true;
      yyjson_doc_free(doc);
      return false;  // 不回退旧备份，也不覆盖未来版本的数据
    }
    yyjson_val* s = yyjson_obj_get(root, "settings");
    Settings loaded;
    if (yyjson_is_obj(s)) {
      loaded.skin = get_str(s, "skin", L"paper");
      if (loaded.skin != L"light" && loaded.skin != L"dark" &&
          loaded.skin != L"system" && loaded.skin != L"paper") {
        loaded.skin = L"paper";
      }
      loaded.checked_hidden = get_str(s, "checked", L"strike") == L"hide";
      loaded.autostart = get_bool(s, "autostart", false);
      loaded.hotkey_new = get_str(s, "hotkeyNew", L"Ctrl+Alt+N");
      loaded.hotkey_toggle = get_str(s, "hotkeyToggle", L"Ctrl+Alt+H");
    }
    settings = loaded;

    notes.clear();
    yyjson_val* arr = yyjson_obj_get(root, "notes");
    if (yyjson_is_arr(arr)) {
      std::unordered_set<std::wstring> note_ids;
      yyjson_val* nv;
      size_t idx, max;
      yyjson_arr_foreach(arr, idx, max, nv) {
        if (int(notes.size()) >= kMaxNotes) break;
        if (!yyjson_is_obj(nv)) continue;
        auto note = std::make_unique<Note>();
        note->id = get_str(nv, "id");
        if (note->id.empty() || !note_ids.insert(note->id).second) {
          do {
            note->id = new_id(L"n");
          } while (!note_ids.insert(note->id).second);
        }
        note->name = clamp_text(get_str(nv, "name", L"便签"), kMaxNameChars);
        note->pinned = get_bool(nv, "pinned", false);
        yyjson_val* rect = yyjson_obj_get(nv, "rect");
        if (yyjson_is_arr(rect) && yyjson_arr_size(rect) == 4) {
          LONG v[4]{};
          bool valid = true;
          for (size_t i = 0; i < 4; ++i) {
            yyjson_val* e = yyjson_arr_get(rect, i);
            if (!yyjson_is_int(e)) {
              valid = false;
              break;
            }
            const long long value = read_i64(e);
            const long long minimum = i < 2 ? kMinWindowCoordinate
                                  : i == 2 ? kMinWindowWidth
                                           : kMinWindowHeight;
            const long long maximum = i < 2 ? kMaxWindowCoordinate : kMaxWindowDimension;
            v[i] = LONG(std::clamp(value, minimum, maximum));
          }
          if (valid) {
            note->rect = RECT{v[0], v[1], LONG(v[0] + v[2]), LONG(v[1] + v[3])};
          }
        }
        yyjson_val* items = yyjson_obj_get(nv, "items");
        if (yyjson_is_arr(items)) {
          std::unordered_set<std::wstring> item_ids;
          yyjson_val* iv;
          size_t j, jmax;
          yyjson_arr_foreach(items, j, jmax, iv) {
            if (int(note->items.size()) >= kMaxItems) break;
            if (!yyjson_is_obj(iv)) continue;
            Item item;
            item.id = get_str(iv, "id");
            if (item.id.empty() || !item_ids.insert(item.id).second) {
              do {
                item.id = new_id(L"i");
              } while (!item_ids.insert(item.id).second);
            }
            item.text = clamp_text(get_str(iv, "text"), kMaxItemChars);
            item.done = get_bool(iv, "done", false);
            item.expanded = get_bool(iv, "expanded", false);
            item.indent = std::clamp(get_int(iv, "indent", 0), 0, kMaxIndent);
            const long long remind = get_i64(iv, "remind", 0);
            item.remind = remind > 0 && remind <= kMaxUnixMs ? remind : 0;
            note->items.push_back(std::move(item));
          }
        }
        notes.push_back(std::move(note));
      }
    }
  }

  yyjson_doc_free(doc);
  return ok;
}

bool Store::save() {
  SaveData data;
  if (!prepare_save(&data)) return false;
  const bool ok = write_save(data);
  data = {};
  _heapmin();
  return ok;
}

bool Store::prepare_save(SaveData* data) {
  if (!data) return false;
  if (unsupported_schema_) return false;
  // 唯一有效数据仍在 .bak 且恢复副本失败时，避免把它覆盖为损坏主文件。
  if (backup_recovery_failed_) {
    if (!restore_backup()) return false;
    backup_recovery_failed_ = false;
  }
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  if (!doc) return false;

  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_int(doc, root, "schema", kSchema);

  yyjson_mut_val* s = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_val(doc, root, "settings", s);
  std::string utf8;
  size_t json_size = 0;
  size_t max_string_bytes = 16;  // includes the longest fixed JSON key
  JsonObjectSize settings_size;
  size_t value_size = 0;
  add_wide_string(doc, s, "skin", settings.skin, &utf8, &value_size, &max_string_bytes);
  settings_size.add("skin", value_size);
  yyjson_mut_obj_add_strcpy(doc, s, "checked", settings.checked_hidden ? "hide" : "strike");
  settings_size.add("checked", json_string_size(settings.checked_hidden ? "hide" : "strike"));
  yyjson_mut_obj_add_bool(doc, s, "autostart", settings.autostart);
  settings_size.add("autostart", settings.autostart ? 4 : 5);
  add_wide_string(doc, s, "hotkeyNew", settings.hotkey_new, &utf8, &value_size, &max_string_bytes);
  settings_size.add("hotkeyNew", value_size);
  add_wide_string(doc, s, "hotkeyToggle", settings.hotkey_toggle, &utf8, &value_size, &max_string_bytes);
  settings_size.add("hotkeyToggle", value_size);
  JsonObjectSize root_size;
  root_size.add("schema", json_integer_size(kSchema));
  root_size.add("settings", settings_size.size);

  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  yyjson_mut_obj_add_val(doc, root, "notes", arr);
  JsonArraySize notes_size;
  for (const auto& note : notes) {
    yyjson_mut_val* nv = yyjson_mut_obj(doc);
    yyjson_mut_arr_append(arr, nv);
    JsonObjectSize note_size;
    add_wide_string(doc, nv, "id", note->id, &utf8, &value_size, &max_string_bytes);
    note_size.add("id", value_size);
    add_wide_string(doc, nv, "name", note->name, &utf8, &value_size, &max_string_bytes);
    note_size.add("name", value_size);
    yyjson_mut_obj_add_bool(doc, nv, "pinned", note->pinned);
    note_size.add("pinned", note->pinned ? 4 : 5);

    yyjson_mut_val* rect = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_int(doc, rect, note->rect.left);
    yyjson_mut_arr_add_int(doc, rect, note->rect.top);
    yyjson_mut_arr_add_int(doc, rect, note->rect.right - note->rect.left);
    yyjson_mut_arr_add_int(doc, rect, note->rect.bottom - note->rect.top);
    yyjson_mut_obj_add_val(doc, nv, "rect", rect);
    JsonArraySize rect_size;
    rect_size.add(json_integer_size(note->rect.left));
    rect_size.add(json_integer_size(note->rect.top));
    rect_size.add(json_integer_size(note->rect.right - note->rect.left));
    rect_size.add(json_integer_size(note->rect.bottom - note->rect.top));
    note_size.add("rect", rect_size.size);

    yyjson_mut_val* items = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, nv, "items", items);
    JsonArraySize items_size;
    for (const auto& item : note->items) {
      yyjson_mut_val* iv = yyjson_mut_obj(doc);
      yyjson_mut_arr_append(items, iv);
      JsonObjectSize item_size;
      add_wide_string(doc, iv, "id", item.id, &utf8, &value_size, &max_string_bytes);
      item_size.add("id", value_size);
      add_wide_string(doc, iv, "text", item.text, &utf8, &value_size, &max_string_bytes);
      item_size.add("text", value_size);
      yyjson_mut_obj_add_bool(doc, iv, "done", item.done);
      item_size.add("done", item.done ? 4 : 5);
      if (item.expanded) {
        yyjson_mut_obj_add_bool(doc, iv, "expanded", true);
        item_size.add("expanded", 4);
      }
      yyjson_mut_obj_add_int(doc, iv, "indent", item.indent);
      item_size.add("indent", json_integer_size(item.indent));
      if (item.remind > 0) {
        yyjson_mut_obj_add_int(doc, iv, "remind", item.remind);
        item_size.add("remind", json_integer_size(item.remind));
      }
      items_size.add(item_size.size);
    }
    note_size.add("items", items_size.size);
    notes_size.add(note_size.size);
  }
  root_size.add("notes", notes_size.size);
  json_size = root_size.size;

  constexpr size_t kWriterContextSlack = 4096;
  if (max_string_bytes > (std::numeric_limits<size_t>::max() - kWriterContextSlack - 16) / 6) {
    yyjson_mut_doc_free(doc);
    return false;
  }
  const size_t writer_slack = max_string_bytes * 6 + 16 + kWriterContextSlack;
  if (json_size > std::numeric_limits<size_t>::max() - writer_slack) {
    yyjson_mut_doc_free(doc);
    return false;
  }
  char* text = static_cast<char*>(std::malloc(json_size + writer_slack));
  if (!text) {
    yyjson_mut_doc_free(doc);
    return false;
  }
  size_t len = yyjson_mut_write_buf(text, json_size + writer_slack, doc,
                                    YYJSON_WRITE_NOFLAG, nullptr);
  if (!len) {
    std::free(text);
    text = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  }
  if (len) {
    data->json.reset(text);
    data->size = len;
    data->path = path();
    data->backup = backup_path();
    data->temp = temp_path();
  } else {
    std::free(text);
  }
  yyjson_mut_doc_free(doc);
  return len != 0;
}

bool Store::write_save(const SaveData& data) {
  if (!data.json || data.size == 0) return false;
  return write_file_atomic(data.path, data.backup, data.temp, data.json.get(), data.size);
}
