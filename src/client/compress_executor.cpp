#include "compress/compress_executor.h"

#include "compress/compress_pipeline.h"
#include "compress/compress_task_queue.h"

#include <butil/logging.h>  // 与 brpc 同体日志（同 compress_pipeline.cpp 的欠账注记）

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

namespace {
const char* PipelineResultName(CompressPipeline::Result r) {
  switch (r) {
    case CompressPipeline::Result::kReplaced: return "replaced";
    case CompressPipeline::Result::kNoGain: return "no-gain";
    case CompressPipeline::Result::kNoServer: return "no-server";
    case CompressPipeline::Result::kRpcFailed: return "rpc-failed";
    case CompressPipeline::Result::kCancelled: return "cancelled";
    case CompressPipeline::Result::kIoError: return "io-error";
    case CompressPipeline::Result::kVerifyFailed: return "verify-failed";
    case CompressPipeline::Result::kInternal: return "internal";
  }
  return "unknown";
}
}  // namespace

void CompressExecutor::WorkerLoop() {
  CompressTask task;
  while (queue_->Pop(&task)) {
    // PR#4 review S4：ProcessOne 结果不再静默（issue 09 指标化之前的先行观测面）。
    // 校验失败/IO/内部错误为 error 级；其余非 replaced 结果 warning 级。Done 与 Pop 仍严格配对。
    const CompressPipeline::Result r = pipeline_->ProcessOne(task.block_path, task.level);
    if (r == CompressPipeline::Result::kVerifyFailed || r == CompressPipeline::Result::kIoError ||
        r == CompressPipeline::Result::kInternal) {
      LOG(ERROR) << "compress failed permanently, block=" << task.block_path
                 << " result=" << PipelineResultName(r);
    } else if (r != CompressPipeline::Result::kReplaced) {
      LOG(WARNING) << "compress not applied, block=" << task.block_path
                   << " result=" << PipelineResultName(r);
    }
    queue_->Done(task.block_path);  // 与 Pop 配对，循环单出口（票 04 台账 CP2-C1）
  }
}

}  // namespace compress