// server_manager.h —— Master 实例管理器：注册表 + 判死扫描线程（第5课反馈 D：scanner 并入）。
// 内存态，不持久化（设计文档 §3.2）。
// 查询 = 快照语义：锁内整体拷贝（线性化点），锁外过滤/转换——写者（心跳 upsert）
// 不再被 O(n) 扫描堵在锁外（第5课反馈 B）。判死"事实"谓词（now+ttl）与"时机"
// （内部扫描线程）同驻一处；查询路径惰性过滤，不依赖摘除时机（双轨）。
#pragma once

#include <bvar/bvar.h>
#include <bvar/passive_status.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace compress {

// 事件时间源（毫秒）。生产传真实时钟；测试传假时钟——时间即测试输入数据。
using Clock = std::function<std::int64_t()>;

struct WorkerInfo {
  std::string server_id;               // 实例标识（第5课反馈 A：endpoint→server_id，与 proto 字段同名）；注册 = 首次心跳 upsert
  std::string ip;                      // 心跳连接的来源地址（remote_side），观测用
  std::int32_t port = 0;               // 实例自身服务端口（心跳上报）
  std::uint32_t cpu_percent = 0;       // 负载字段：随心跳入表、随列表下发（策略演进备用）
  std::uint32_t mem_percent = 0;
  std::uint32_t queue_len = 0;
  std::int64_t last_heartbeat_ms = 0;  // 最近心跳时间戳：判死的唯一依据
};

class ServerManager {
 public:
  ServerManager(Clock clock, std::chrono::milliseconds ttl_ms,
                std::chrono::milliseconds scan_interval_ms);
  ~ServerManager();  // RAII：析构兜底 Stop()

  ServerManager(const ServerManager&) = delete;
  ServerManager& operator=(const ServerManager&) = delete;

  // 注册/续期：按 server_id upsert，同址心跳刷新时间戳不产生重复条目。
  // WorkerInfo 的 last_heartbeat_ms 由调用方（心跳 handler）填当前时间。
  void Upsert(const WorkerInfo& w);

  // 判死"事实"谓词：返回 last_heartbeat_ms > now - ttl 的全部条目（无序）。
  // 快照语义：线性化点在锁内拷贝一瞬；锁外过滤与旧版锁内扫描数学等价
  // （同一 floor、同一份冻结时间戳），但写者不再被扫描全程阻塞。
  std::vector<WorkerInfo> GetLiveWorkers(std::int64_t now_ms, std::int64_t ttl_ms);

  // 显式清扫：两阶段——锁内拷快照、锁外判定、再进锁先复核后删除。
  // 复核是正确性补丁：快照到再进锁之间条目可能已被心跳刷新（TOCTOU），
  // 不复核会把刚上报的活实例误摘（查询的滞后能自愈，删除不能）。
  void RemoveExpired(std::int64_t now_ms, std::int64_t ttl_ms);

  void Start();  // 起判死扫描线程进入循环
  void Stop();   // 唤醒等待并 join；幂等

 private:
  // 手动触发一轮清扫：Loop 专用，不对外暴露——运行中无合法的手动清扫调用方
  // （启动清扫归宿主进程一次性执行；查询路径本身惰性过滤，不依赖摘除时机）。
  void SweepOnce();
  void Loop();

  // /vars 导出回调（第5课反馈 C：瞬态值导出时计算，不再在变更点 set_value）
  static std::int64_t AliveSizeFn(void* arg);

  Clock clock_;
  std::chrono::milliseconds ttl_;
  std::chrono::milliseconds interval_;

  mutable std::shared_mutex mtx_;
  std::unordered_map<std::string, WorkerInfo> workers_;

  std::thread thread_;
  std::atomic<bool> stop_{false};
  // 只为可中断等待服务：wait_for(interval) 中 Stop 需要 notify 立即醒来。
  std::mutex wake_mtx_;
  std::condition_variable wake_;

  // /vars 导出：风暴观测曲线的数据源（issue 07 storm 格）。
  // alive_size 是瞬态值：PassiveStatus 导出时经 AliveSizeFn 现算（shared_lock 读 size）；
  // upsert_total_ 是真累加量，用 Adder。名字带 compress_master_ 前缀便于 /vars 过滤。
  bvar::PassiveStatus<std::int64_t> alive_size_;
  bvar::Adder<std::int64_t> upsert_total_{"compress_master_upsert_total"};
};

}  // namespace compress
