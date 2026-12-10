// compress_server 侧（票 06 / CP4）：压缩工作线程池。
// RPC 线程生产、worker 消费；有界队列满即拒绝（ELIMIT 背压源，§5.5）。
// CPU 并发被线程数封顶。出队两道闸（第5课反馈 E）：先判停止标志（停止中出队
// 直接 ELOGOFF 快败，不再压完存量），再判请求年龄（超 max_task_age_ms 判超龄跳过）。
// Stop 排干语义随之收窄：在压的压完、未压的快败——残余由 Stop 补 Run(FAILED)。
#pragma once

#include <butil/iobuf.h>
#include <brpc/controller.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "compress/codec.h"

namespace google::protobuf {
class Closure;
}

namespace compress::system {
class CompressResponse;
}

namespace compress {

// 堆上任务对象：生命周期必须超过 Compress handler 的 return——
// done 触发之前，cntl/resp/attachment 归 brpc 框架所有（票 06 验收第 4 条的代码落点）。
// 本对象是它们在 worker 侧的唯一合法持有者；done 必须恰好一次 Run：
// 压缩成功 / 压缩失败 / 停机丢弃，三条路径一条都不能漏。
struct RpcCompressTask {
  google::protobuf::Closure* done = nullptr;
  brpc::Controller* cntl = nullptr;
  system::CompressResponse* resp = nullptr;
  butil::IOBuf payload;  // attachment 零拷贝转存（IOBuf 移动只换块链所有权）
  CompressLevel level = CompressLevel::kShallow;
  std::int64_t enqueue_ms = 0;  // 入队时刻（server 本地 steady_clock，handler 打戳）：
                                // 出队超龄判断的唯一依据（第5课反馈 E9）
};
using RpcCompressTaskPtr = std::unique_ptr<RpcCompressTask>;

// server 本地单调时钟（毫秒）：入队打戳与出队判龄共用一时间源。
std::int64_t SteadyNowMs();

class WorkerPool {
 public:
  WorkerPool(std::size_t worker_count, std::size_t queue_capacity,
             std::int64_t max_task_age_ms);
  ~WorkerPool() { Stop(); }

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;

  /// 入队结果三分态：kOk 成功；kFull 队列满（调用方回 ELIMIT）；kClosed 已停机
  /// （调用方回 ELOGOFF，§5.5：退出中拒绝与队列满在可观测性上区分，client 可据此
  /// 对该实例短期降权）。
  enum class EnqueueResult { kOk, kFull, kClosed };

  /// 非阻塞入队：满或已关闭立即拒绝。成功后所有权移交池；拒绝时 task 原样交还。
  EnqueueResult TryPush(RpcCompressTaskPtr task);

  /// 幂等停机：置停止标志 → 关队列入口 → 唤醒 → worker 出队即 ELOGOFF 快败退出
  /// → 残余逐个补 Run(FAILED)。
  void Stop() noexcept;

  /// 排队快照（心跳上报 queue_len 用）：mu_ 内读 size，O(1)。
  std::size_t PendingTasks();

 private:
  void WorkerLoop();
  static void FailTask(RpcCompressTaskPtr task, const char* msg) noexcept;

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<RpcCompressTaskPtr> queue_;
  std::size_t capacity_;
  const std::int64_t max_task_age_ms_;  // 出队超龄阈值（反馈 E9；默认/标定见 Options）
  bool closed_ = false;  // 锁内裸 bool：所有读写都在 mu_ 临界区内（stop 三形态之第一形态）
  // 停止标志第二形态：worker 出队后在锁外读，必须原子（与 closed_ 的分工：
  // closed_ 守入队闸，stopping_ 守出队闸）
  std::atomic<bool> stopping_{false};
  std::vector<std::thread> workers_;
};

}  // namespace compress
