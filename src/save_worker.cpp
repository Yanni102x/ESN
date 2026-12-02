#include "save_worker.h"

#include <malloc.h>

SaveWorker::~SaveWorker() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  ready_.notify_one();
  if (thread_.joinable()) thread_.join();
}

bool SaveWorker::submit(Store::SaveData data, HWND window, UINT message, UINT_PTR token) {
  std::lock_guard lock(mutex_);
  if (stopping_) return false;
  if (!thread_.joinable()) {
    try {
      thread_ = std::thread([this] { run(); });
    } catch (const std::system_error&) {
      return false;
    }
  }
  pending_ = Job{std::move(data), window, message, token};
  ready_.notify_one();
  return true;
}

bool SaveWorker::flush() {
  std::unique_lock lock(mutex_);
  finished_.wait(lock, [this] { return !busy_ && !pending_; });
  return last_result_;
}

void SaveWorker::run() {
  std::unique_lock lock(mutex_);
  for (;;) {
    ready_.wait(lock, [this] { return stopping_ || pending_.has_value(); });
    if (!pending_) return;
    Job job = std::move(*pending_);
    pending_.reset();
    busy_ = true;
    lock.unlock();
    bool ok = false;
    try {
      ok = writer_(job.data);
    } catch (...) {
      // 写入失败与资源异常均交回 UI 汇报，不能让后台异常终止进程。
    }
    if (job.window && job.message) PostMessageW(job.window, job.message, WPARAM(ok), LPARAM(job.token));
    // 在通知 flush 完成之前释放快照，避免退出时叠加序列化内存。
    job.data = {};
    _heapmin();  // 堆回收放在后台线程，避免长文本保存卡住 UI。
    lock.lock();
    busy_ = false;
    last_result_ = ok;
    finished_.notify_all();
  }
}
