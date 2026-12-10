// 压缩工作线程包装（票 04 CP3）：Start 自持 N 线程跑「Pop → ProcessOne → Done」循环，
// 把纯逻辑管线接进线程模型（设计文档 §7.2、§3.1.3）。
// 循环单出口纪律（票 04 台账 CP2-C1）：循环体两行直线，Done 与 Pop 配对，
// 禁止在两者之间插入 continue/return——回归由「Done 后可重入」用例把守。
// 重试不在此层：管线内部已含退避重选（§5.3），骨架期 OnRpcFail 声明随之移除。
#pragma once

#include <thread>
#include <vector>

namespace compress {

class CompressPipeline;
class CompressTaskQueue;

class CompressExecutor {
 public:
  CompressExecutor() = default;
  ~CompressExecutor() { Shutdown(); }

  CompressExecutor(const CompressExecutor&) = delete;
  CompressExecutor& operator=(const CompressExecutor&) = delete;

  /// 装配依赖（不拥有）：queue 为任务来源，pipeline 为工序本体。
  void Init(CompressTaskQueue* queue, CompressPipeline* pipeline) {
    queue_ = queue;
    pipeline_ = pipeline;
  }

  /// 起 worker_count 个线程（默认 1：HDD 节点随机 IO 预算，§7.3）。
  /// @return false = 未 Init / 已 Start / 线程数非法
  bool Start(int worker_count = 1);

  /// 幂等停机：Close 队列（Pop 排干后返 false，线程自退）+ join。
  /// 一次性语义：队列 Close 不可重开，Shutdown 后不可再 Start（进程级生命周期）。
  void Shutdown() noexcept;

 private:
  void WorkerLoop();

  CompressTaskQueue* queue_ = nullptr;
  CompressPipeline* pipeline_ = nullptr;
  std::vector<std::thread> workers_;
  bool started_ = false;
};

}  // namespace compress