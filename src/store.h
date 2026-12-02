#pragma once

#include "common.h"

#include <cstdlib>

struct Item {
  std::wstring id;
  std::wstring text;
  bool done = false;
  int indent = 0;
  long long remind = 0;  // Unix 毫秒；0 = 无提醒
  bool expanded = false;  // true = 自动换行完整展示，false = 单行
};

struct Note {
  std::wstring id;
  std::wstring name;
  RECT rect{0, 0, 320, 420};
  bool pinned = false;
  std::vector<Item> items;
};

struct Settings {
  std::wstring skin = L"paper";
  bool checked_hidden = false;  // false = 删除线，true = 隐藏
  bool autostart = false;
  std::wstring hotkey_new = L"Ctrl+Alt+N";
  std::wstring hotkey_toggle = L"Ctrl+Alt+H";
};

class Store {
 public:
  struct SaveData {
    struct FreeJson {
      void operator()(char* data) const { std::free(data); }
    };
    std::wstring path, backup, temp;
    std::unique_ptr<char, FreeJson> json;
    size_t size = 0;
  };
  static constexpr int kMaxNotes = 12;
  static constexpr int kMaxItems = 200;
  static constexpr int kMaxItemChars = 512;
  static constexpr int kMaxNameChars = 48;

  bool load();
  bool save();
  bool prepare_save(SaveData* data);
  static bool write_save(const SaveData& data);
  std::wstring new_id(const wchar_t* prefix);
  void seed_first_run();
  const std::wstring& data_dir() const { return dir_; }

  Settings settings;
  std::vector<std::unique_ptr<Note>> notes;

 private:
  std::wstring path() const;
  std::wstring backup_path() const;
  std::wstring temp_path() const;
  bool parse(const char* json, size_t size);
  bool restore_backup();

  std::wstring dir_;
  unsigned long long counter_ = 1;
  bool backup_recovery_failed_ = false;
  bool unsupported_schema_ = false;
};
