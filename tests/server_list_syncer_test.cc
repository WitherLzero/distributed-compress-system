// server_list_syncer_test —— 票 02 CP2：列表同步线程对进程内真 master 的集成测试。
// 装配镜像 MasterFlowTest（假时钟注入：时间即测试输入）。
// 被测语义二分：同步成功（含空列表 = 实例全灭的合法答案）整体替换缓存；
// RPC 失败沿用旧缓存（§3.2.4）。
#include <atomic>
#include <brpc/channel.h>
#include <gtest/gtest.h>

#include "compress/master_options.h"
#include "compress/server_list_cache.h"
#include "compress/server_list_syncer.h"
#include "master_runtime.h"

namespace {

using namespace std::chrono;
using namespace compress;

class ServerListSyncerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    MasterOptions opts;  // 默认：ttl=20s，扫描 2s
    runtime_ = std::make_unique<MasterRuntime>(opts, [this] { return now_.load(); });
    ASSERT_GT(runtime_->Start(0), 0);  // 返回实际监听端口
    port_ = runtime_->listen_port();
    addr_ = "127.0.0.1:" + std::to_string(port_);

    brpc::ChannelOptions chan_opts;
    chan_opts.timeout_ms = 2000;
    ASSERT_EQ(channel_.Init(addr_.c_str(), &chan_opts), 0);
  }
  void TearDown() override {
    if (runtime2_) runtime2_->Stop();
    if (runtime_) runtime_->Stop();
  }

  // 以 server 身份向 master 上报心跳（首报即注册）——未来 server 注册路径的同构体。
  void RegisterServer(const std::string& server_id, int port) {
    system::MasterService_Stub stub(&channel_);
    brpc::Controller c;
    system::HeartbeatRequest hb;
    hb.set_server_id(server_id);
    hb.set_port(port);
    system::HeartbeatResponse resp;
    stub.Heartbeat(&c, &hb, &resp, nullptr);
    ASSERT_FALSE(c.Failed()) << c.ErrorText();
    ASSERT_TRUE(resp.accepted());
  }

  // 轮询 master 侧列表大小直到收敛（查询惰性过滤即时生效，扫描线程摘除兜底；deadline 2s）。
  int PollMasterSize(int want) {
    system::MasterService_Stub stub(&channel_);
    int size = -1;
    for (int i = 0; i < 100; ++i) {
      brpc::Controller c;
      system::WorkersInfoRequest q;
      system::WorkersInfoResponse resp;
      stub.GetWorkersInfo(&c, &q, &resp, nullptr);
      if (!c.Failed()) {
        size = resp.workers_size();
        if (size == want) return size;
      }
      std::this_thread::sleep_for(milliseconds(20));
    }
    return size;
  }

  std::unique_ptr<MasterRuntime> runtime_;
  std::unique_ptr<MasterRuntime> runtime2_;  // 重启场景的第二任 master
  std::atomic<int64_t> now_{1000};           // 假时钟：扫描线程读 / 主线程写
  int port_ = 0;
  std::string addr_;
  brpc::Channel channel_;
  ServerListCache cache_;
};

// 1) 收敛：注册两个实例后单拍同步，缓存整体替换为 master 全量列表
TEST_F(ServerListSyncerTest, ConvergesToRegisteredServers) {
  RegisterServer("srv-1", 8002);
  RegisterServer("srv-2", 8003);

  ServerListSyncer syncer(addr_, "test-client", cache_, milliseconds{50});
  syncer.SyncOnce();

  ASSERT_EQ(cache_.Size(), 2u);
  ServerEndpoint ep;
  ASSERT_TRUE(cache_.Pick(&ep));
  EXPECT_TRUE(ep.server_id == "srv-1" || ep.server_id == "srv-2");
}

// 2) 空列表采纳：实例全灭后 master 返回空表是合法答案，必须替换而非沿用——
//    若误沿用，全灭故障会被旧缓存掩盖（与用例 3 的失败沿用互证语义二分）。
TEST_F(ServerListSyncerTest, AdoptsEmptyListOnSuccess) {
  RegisterServer("srv-1", 8002);
  ServerListSyncer syncer(addr_, "test-client", cache_, milliseconds{50});
  syncer.SyncOnce();
  ASSERT_EQ(cache_.Size(), 1u);

  now_.store(1000 + 20000 + 1);  // 快进越过 ttl=20s：srv-1 判死
  ASSERT_EQ(PollMasterSize(0), 0);

  syncer.SyncOnce();
  EXPECT_EQ(cache_.Size(), 0u) << "empty list is a legitimate answer and must be adopted";
  ServerEndpoint ep;
  EXPECT_FALSE(cache_.Pick(&ep));
}

// 3) 不可达沿用：master 挂死时同步失败，旧缓存原样保留且仍可选点（§3.2.4）
TEST_F(ServerListSyncerTest, KeepsCacheWhenMasterUnreachable) {
  cache_.Replace(std::vector<ServerEndpoint>{ServerEndpoint{"srv-old", "10.0.0.1", 8002}});
  ServerListSyncer syncer("127.0.0.1:1", "test-client", cache_, milliseconds{50});  // 死地址
  syncer.SyncOnce();

  ASSERT_EQ(cache_.Size(), 1u);
  ServerEndpoint ep;
  ASSERT_TRUE(cache_.Pick(&ep));
  EXPECT_EQ(ep.server_id, "srv-old");
}

// 4) 收缩：一台实例判死后，缓存随同步收缩到存活子集
TEST_F(ServerListSyncerTest, ShrinksToSurvivingSubset) {
  RegisterServer("srv-1", 8002);
  RegisterServer("srv-2", 8003);
  ServerListSyncer syncer(addr_, "test-client", cache_, milliseconds{50});
  syncer.SyncOnce();
  ASSERT_EQ(cache_.Size(), 2u);

  now_.store(1000 + 20000 + 1);   // 两台同时越线
  RegisterServer("srv-1", 8002);  // 只有 srv-1 补跳回新鲜
  ASSERT_EQ(PollMasterSize(1), 1);

  syncer.SyncOnce();
  ASSERT_EQ(cache_.Size(), 1u);
  ServerEndpoint ep;
  ASSERT_TRUE(cache_.Pick(&ep));
  EXPECT_EQ(ep.server_id, "srv-1");
}

// 5) 重启恢复：master 无状态重启（ADR-0002），同端口复活 + server 重心跳 + 再同步 = 缓存恢复。
//    死亡期间同步失败沿用旧缓存（§3.2.4 沿用语义在重启场景钉死）。
TEST_F(ServerListSyncerTest, RecoversAfterMasterRestart) {
  RegisterServer("srv-1", 8002);
  RegisterServer("srv-2", 8003);
  ServerListSyncer syncer(addr_, "test-client", cache_, milliseconds{50});
  syncer.SyncOnce();
  ASSERT_EQ(cache_.Size(), 2u);

  runtime_->Stop();  // master 死亡：注册表随进程消失（无持久化）
  runtime_.reset();
  syncer.SyncOnce();  // 同步失败 → 沿用
  EXPECT_EQ(cache_.Size(), 2u) << "stale cache is kept while master is down";

  MasterOptions opts;  // 同端口复活（真实部署 master 地址不变，syncer 持有的 addr 才能复用）
  runtime2_ = std::make_unique<MasterRuntime>(opts, [this] { return now_.load(); });
  ASSERT_EQ(runtime2_->Start(port_), port_);

  // brpc 通道重连是异步的：旧连接死于 Stop，死亡窗口内的失败连接进入退避，
  // 复活后首批 RPC 会吃 E112(Not connected yet)——轮询至通道恢复、注册表确认为空。
  ASSERT_EQ(PollMasterSize(0), 0);

  RegisterServer("srv-1", 8002);  // server 心跳重建注册表
  RegisterServer("srv-2", 8003);

  // syncer 自己的通道同样需要重连窗口：轮询同步直至收敛（deadline 2s）
  bool recovered = false;
  for (int i = 0; i < 100 && !recovered; ++i) {
    syncer.SyncOnce();
    recovered = cache_.Size() == 2u;
    if (!recovered) std::this_thread::sleep_for(milliseconds(20));
  }
  EXPECT_TRUE(recovered) << "cache did not recover after master restart";
}

// 6) 线程循环：Start 起线程立即首拍（冷启动不等周期），Stop 幂等收尸
TEST_F(ServerListSyncerTest, StartStopThreadCycle) {
  RegisterServer("srv-1", 8002);
  ServerListSyncer syncer(addr_, "test-client", cache_, milliseconds{50});
  syncer.Start();

  bool converged = false;
  for (int i = 0; i < 100 && !converged; ++i) {
    converged = cache_.Size() == 1;
    if (!converged) std::this_thread::sleep_for(milliseconds(20));
  }
  syncer.Stop();
  syncer.Stop();  // 幂等
  EXPECT_TRUE(converged) << "background sync thread did not converge within deadline";
}

}  // namespace
