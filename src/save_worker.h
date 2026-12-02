#pragma once

#include "store.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

// 后台任务只持有不可变 JSON 快照，从不访问窗口或可变的 Store 模型。
// 最多保留一个待写快照；连续提交时以最新版本替换尚未开始的旧版本。
class SaveWorker {
 public:
  using Writer = bool (*)(const Store::SaveData&);

  explicit SaveWorker(Writer writer = Store::write_save) : writer_(writer) {}
  ~SaveWorker();
  bool submit(Store::SaveData data, HWND window = nullptr, UINT message = 0, UINT_PTR token = 0);
  bool flush();

 private:
  struct Job {
    Store::SaveData data;
    HWND window;
    UINT message;
    UINT_PTR token;
  };
  void run();

  Writer writer_;
  std::mutex mutex_;
  std::condition_variable ready_, finished_;
  std::optional<Job> pending_;
  std::thread thread_;
  bool busy_ = false;
  bool stopping_ = false;
  bool last_result_ = true;
};
