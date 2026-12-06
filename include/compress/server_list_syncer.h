// 实例列表同步线程（票 02 CP2 填肉）：周期向 master 拉取 compress_server 实例列表，
// 整体替换进 ServerListCache，供压缩线程 random 选点；master 不可达时沿用本地缓存
// （设计文档 §7.2、§3.2.4）。线程形态镜像 server 侧 HeartbeatReporter（票 06 CP5）。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include <brpc/channel.h>

#include "compress/server_list_cache.h"

namespace compress {

class ServerListSyncer {
 public:
  /// cache：组合根 ClientCore 持有的共享缓存，本类是其唯一写者（发现与消费解耦）。
  /// client_id：datanode 稳定标识，随请求携带（master 当前不消费，proto 前向字段）。
  /// interval：同步周期，组合根自 Options::list_sync_interval_sec 换算注入；
  ///           测试直接传毫秒，绕过 Options 的秒粒度。
  ServerListSyncer(std::string master_addr, std::string client_id,
                   ServerListCache& cache, std::chrono::milliseconds interval);
  ~ServerListSyncer() { Stop(); }

  ServerListSyncer(const ServerListSyncer&) = delete;
  ServerListSyncer& operator=(const ServerListSyncer&) = delete;

  /// 起线程，首拍立即发生（冷启动不等首个周期，HeartbeatReporter::Start 同型）。
  /// @return false = 已在运行（重复 Start）；与 executor/scanner 的 Start 对齐，
  ///         让组合根能做统一三查回滚（票 04 台账 CP3-C1）
  bool Start();

  /// 幂等停机：置 stop → 唤醒等待中的同步线程 → join。
  void Stop() noexcept;

  /// 单拍同步：成功（含空列表 = 实例全灭的合法答案）整体替换缓存；
  /// RPC 失败/超时沿用旧缓存（§3.2.4）。公开供测试/烟测探针逐拍驱动
  /// （ColdScanner::ScanOnce 先例）——channel 在构造期 Init（brpc 连接惰性建立，
  /// Init 不发起连接），故单拍与线程生命周期解耦：不 Start 也能 SyncOnce。
  /// @return true = 本拍采纳（含空表）；false = 失败沿用
  ///         （票 02 CP3：探针据此区分「同步恢复」与「失败吃旧缓存」）
  bool SyncOnce();

 private:
  // 节拍语义（reviewer Challenge-2 答疑）：beat = RPC 耗时 + interval（wait_for 从
  // SyncOnce 返回后起算）。master 半死时每拍退化为 2s 超时 + interval——显式接受
  // 「劣化期同步变慢」而非静默漂移：同步只是缓存新鲜度优化，正确性由 executor
  // §5.3 重选点兜底，TTL 判死在 master 侧不受影响。不做 interval−elapsed 补偿：
  // 收益仅 2s/27s，且 HeartbeatReporter 同形，要补须成对（YAGNI）。
  void Loop();

  const std::string master_addr_;
  const std::string client_id_;
  ServerListCache& cache_;
  const std::chrono::milliseconds interval_;

  brpc::Channel channel_;
  bool channel_ready_ = false;

  std::mutex mu_;
  std::condition_variable cv_;
  std::atomic<bool> stop_{false};  // 循环条件锁外可见 → atomic（stop 三形态第二形态）
  std::thread thread_;
};

}  // namespace compress
