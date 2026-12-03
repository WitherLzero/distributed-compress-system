#include "server_manager.h"

namespace compress {

// 锁纪律（第5课反馈 B）：shared_mutex 只护 map 本体；临界区 = 一次整体拷贝，
// O(n) 的过滤/转换全部在锁外私有快照上做。拷贝必须在锁内——unordered_map
// 并发读写是 UB（rehash 使迭代器失效），"先放锁再拷"这条路不存在。

ServerManager::ServerManager(Clock clock, std::chrono::milliseconds ttl_ms,
                             std::chrono::milliseconds scan_interval_ms)
    : clock_(std::move(clock)),
      ttl_(ttl_ms),
      interval_(scan_interval_ms),
      alive_size_("compress_master_registry_size", &AliveSizeFn, this) {}

ServerManager::~ServerManager() { Stop(); }

void ServerManager::Upsert(const WorkerInfo& w) {
  {
    std::unique_lock<std::shared_mutex> lk(mtx_);
    workers_[w.server_id] = w;  // 同址心跳 = 刷新时间戳，不产生重复条目
  }
  upsert_total_ << 1;
}

std::vector<WorkerInfo> ServerManager::GetLiveWorkers(std::int64_t now_ms,
                                                      std::int64_t ttl_ms) {
  const std::int64_t floor = now_ms - ttl_ms;  // hb <= floor 判死（严格：hb > floor 才活）
  std::unordered_map<std::string, WorkerInfo> snapshot;
  {
    std::shared_lock<std::shared_mutex> lk(mtx_);
    snapshot = workers_;  // 线性化点：这一刻注册表什么样，返回的就是什么样
  }
  std::vector<WorkerInfo> out;
  out.reserve(snapshot.size());
  for (const auto& [id, w] : snapshot) {
    if (w.last_heartbeat_ms > floor) {
      out.push_back(w);
    }
  }
  return out;
}

void ServerManager::RemoveExpired(std::int64_t now_ms, std::int64_t ttl_ms) {
  const std::int64_t floor = now_ms - ttl_ms;
  std::unordered_map<std::string, WorkerInfo> snapshot;
  {
    std::shared_lock<std::shared_mutex> lk(mtx_);
    snapshot = workers_;
  }
  // 锁外判定：哪些条目已过期
  std::vector<std::string> expired;
  for (const auto& [id, w] : snapshot) {
    if (w.last_heartbeat_ms <= floor) {
      expired.push_back(id);
    }
  }
  if (expired.empty()) {
    return;
  }
  // 再进锁删除：先复核仍过期才删——快照之后条目可能已被心跳刷新（TOCTOU）。
  std::unique_lock<std::shared_mutex> lk(mtx_);
  for (const auto& id : expired) {
    auto it = workers_.find(id);
    if (it != workers_.end() && it->second.last_heartbeat_ms <= floor) {
      workers_.erase(it);
    }
  }
}

std::int64_t ServerManager::AliveSizeFn(void* arg) {
  auto* self = static_cast<ServerManager*>(arg);
  std::shared_lock<std::shared_mutex> lk(self->mtx_);
  return static_cast<std::int64_t>(self->workers_.size());
}

void ServerManager::Start() {
  if (thread_.joinable()) return;  // 已在跑
  thread_ = std::thread([this] { Loop(); });
}

void ServerManager::Stop() {
  {
    // 置位必须持锁：wait_for 在持锁状态下检查谓词后才挂起；若置位不持锁，
    // 它可能落在"谓词已查完（false）、线程尚未挂起"的窗口内，notify 随之丢失
    //（lost wakeup），扫描线程将继续睡满整个 interval 后才返回。
    std::lock_guard<std::mutex> lk(wake_mtx_);
    stop_.store(true);
  }
  wake_.notify_one();  // 只有一个等待者（扫描线程）；将来加等待者须改 notify_all
  if (thread_.joinable()) thread_.join();
}

void ServerManager::SweepOnce() { RemoveExpired(clock_(), ttl_.count()); }

void ServerManager::Loop() {
  while (!stop_.load()) {
    SweepOnce();  // 扫描不持 wake_mtx_：锁只守等待，Stop 不必等整轮扫完
    // 可中断睡眠：不等满一个 interval，Stop 的 notify 立刻唤醒。
    // wait_for 在持锁状态下检查谓词并入睡，Stop 的置位也持锁——无丢唤醒窗口。
    std::unique_lock<std::mutex> lk(wake_mtx_);
    wake_.wait_for(lk, interval_, [this] { return stop_.load(); });
  }
}

}  // namespace compress
