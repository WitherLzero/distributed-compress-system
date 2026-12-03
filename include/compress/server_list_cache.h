// client 侧实例列表缓存：列表同步线程周期全量替换、压缩工作线程随机选点
// （设计文档 §3.1.3 压缩流程 2、§3.2.4）。压缩线程不得为每个块单独请求 master——
// 发现（秒级低频写）与消费（每块一次高频读）经本缓存解耦。
// 归属：与 CompressTaskQueue 同构——被 syncer/executor 两个平级组件共享，
// 所有权上移组合根 ClientCore，构造注入两侧（票 02 CP1 决策②）。
// 并发形态：mutex 保护 vector。写者秒级一次、读者默认 1 worker，锁零竞争；
// worker 数 >1 时评估换 atomic<shared_ptr<const vector>> 快照（读侧无锁），
// 同步机制封在接口内，届时替换不波及调用方（票 02 CP1 决策①）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <random>
#include <string>
#include <vector>

namespace compress {

// 选点所需的最小实例信息：proto WorkerInfo 在 RPC 边界（syncer）裁剪至此（防腐层）。
// 负载字段 cpu/mem/queue_len/last_hb_ms 不存：经 server→master→client 两跳已陈旧，
// 存了会误导读者拿僵尸数据做负载感知；策略演进需要时按加法扩展本结构（票 02 CP1 决策③）。
struct ServerEndpoint {
  std::string server_id;
  std::string ip;
  std::uint32_t port = 0;
};

class ServerListCache {
 public:
  ServerListCache() = default;

  ServerListCache(const ServerListCache&) = delete;
  ServerListCache& operator=(const ServerListCache&) = delete;

  /**
   * @brief 全量替换实例列表（唯一写者 = 列表同步线程）。
   * @param endpoints 新列表，所有权移交缓存；旧列表整体丢弃——master 全量下发语义，
   *                  不排序不合并（设计定稿：选点策略 = client 侧 random）
   */
  void Replace(std::vector<ServerEndpoint> endpoints) {
    std::lock_guard<std::mutex> lock(mu_);
    endpoints_ = std::move(endpoints);
  }

  /**
   * @brief 随机选点（读者 = 压缩工作线程，每块任务一次）。
   * @param out 实例输出参数，不得为 nullptr（防呆：nullptr 返回 false，不解引用）
   * @return true = 选中（*out 被拷贝）；false = 空缓存（master 未就绪/实例全灭），不崩溃
   */
  bool Pick(ServerEndpoint* out) const noexcept {
    if (out == nullptr) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (endpoints_.empty()) {
      return false;
    }
    // 每线程独立 RNG：避免共享 RNG 的内部锁成为读者竞争点
    thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<std::size_t> dist(0, endpoints_.size() - 1);
    *out = endpoints_[dist(rng)];
    return true;
  }

  std::size_t Size() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return endpoints_.size();
  }

 private:
  mutable std::mutex mu_;
  std::vector<ServerEndpoint> endpoints_;
};

}  // namespace compress
