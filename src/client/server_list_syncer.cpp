// 实例列表同步线程实现（票 02 CP2）：形态镜像 server 侧 HeartbeatReporter（票 06 CP5）。
// 失败语义二分：RPC 失败/超时 = 没答案 → 沿用旧缓存（§3.2.4）；
// RPC 成功 = 有答案 → 采纳，哪怕是空列表（实例全灭的合法答案，沿用会掩盖全灭）。
#include "compress/server_list_syncer.h"

#include <butil/logging.h>

#include "compress_service.pb.h"

namespace {

// 同步 RPC 超时（毫秒）：master 半死（TCP 挂起）时本拍失败封顶，
// 否则同步线程可卡在一次 RPC 里，Stop 跟着等（HeartbeatReporter 同型纪律）。
constexpr int kSyncRpcTimeoutMs = 2000;

}  // namespace

namespace compress {

ServerListSyncer::ServerListSyncer(std::string master_addr, std::string client_id,
                                   ServerListCache& cache, std::chrono::milliseconds interval)
    : master_addr_(std::move(master_addr)),
      client_id_(std::move(client_id)),
      cache_(cache),
      interval_(interval) {
  // brpc Channel 连接惰性建立，Init 只校验地址形态、不发起连接——放构造期，
  // SyncOnce 与线程生命周期解耦（测试不启线程即可逐拍驱动）。
  channel_ready_ = channel_.Init(master_addr_.c_str(), nullptr) == 0;
  if (!channel_ready_) {
    LOG(WARNING) << "server-list sync channel init failed for " << master_addr_;
  }
}

bool ServerListSyncer::Start() {
  if (thread_.joinable()) {
    return false;  // 重复 Start：原线程仍持有，直接换 thread_ 会 std::terminate
  }
  thread_ = std::thread([this] { Loop(); });
  return true;
}

void ServerListSyncer::Stop() noexcept {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_.load()) return;  // 幂等
    stop_.store(true);
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void ServerListSyncer::Loop() {
  if (!channel_ready_) {
    // 通道不可用：同步无意义，线程驻车等 Stop 收尸（HeartbeatReporter 同型）。
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return stop_.load(); });
    return;
  }
  for (;;) {
    SyncOnce();  // 首拍立即发生：冷启动不等首个周期
    std::unique_lock<std::mutex> lock(mu_);
    if (cv_.wait_for(lock, interval_, [this] { return stop_.load(); })) {
      return;  // 被 Stop 叫醒：谓词为真
    }
  }
}

bool ServerListSyncer::SyncOnce() {
  if (!channel_ready_) {
    return false;  // 通道不可用：沿用旧缓存
  }
  system::MasterService_Stub stub(&channel_);
  brpc::Controller cntl;
  cntl.set_timeout_ms(kSyncRpcTimeoutMs);
  system::WorkersInfoRequest req;
  req.set_client_id(client_id_);
  system::WorkersInfoResponse resp;
  stub.GetWorkersInfo(&cntl, &req, &resp, nullptr);  // 同步拍（done=nullptr）
  if (cntl.Failed()) {
    LOG(WARNING) << "GetWorkersInfo from " << master_addr_ << " failed: " << cntl.ErrorText();
    return false;  // 没答案：沿用旧缓存
  }
  std::vector<ServerEndpoint> endpoints;
  endpoints.reserve(static_cast<std::size_t>(resp.workers_size()));
  for (const auto& w : resp.workers()) {
    endpoints.push_back(
        ServerEndpoint{w.server_id(), w.ip(), static_cast<std::uint32_t>(w.port())});
  }
  cache_.Replace(std::move(endpoints));  // 有答案采纳，哪怕是空
  return true;
}

}  // namespace compress
