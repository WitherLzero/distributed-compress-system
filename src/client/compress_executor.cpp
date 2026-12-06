#include "compress/compress_executor.h"

#include "compress/compress_pipeline.h"
#include "compress/compress_task_queue.h"

namespace compress {

bool CompressExecutor::Start(int worker_count) {
  if (started_ || queue_ == nullptr || pipeline_ == nullptr || worker_count < 1) {
    return false;
  }
  started_ = true;
  workers_.reserve(static_cast<std::size_t>(worker_count));
  for (int i = 0; i < worker_count; ++i) {
    workers_.emplace_back([this] { WorkerLoop(); });
  }
  return true;
}

void CompressExecutor::Shutdown() noexcept {
  if (!started_) {
    return;
  }
  queue_->Close();  // Pop 排干后返 false，WorkerLoop 自然退出
  for (std::thread& t : workers_) {
    if (t.joinable()) {
      t.join();
    }
  }
  workers_.clear();
  started_ = false;
}

void CompressExecutor::WorkerLoop() {
  CompressTask task;
  while (queue_->Pop(&task)) {
    pipeline_->ProcessOne(task.block_path, task.level);  // noexcept 铁壳；结果只影响日志
    queue_->Done(task.block_path);  // 与 Pop 配对，循环单出口（票 04 台账 CP2-C1）
  }
}

}  // namespace compress