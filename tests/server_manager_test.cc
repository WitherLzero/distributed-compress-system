// server_manager_test.cc —— ServerManager（注册表 + 判死扫描线程，第5课反馈 D 并入）。
// 注册表是被动组件（设计文档 §3.2）：判死的"事实"（now+ttl 谓词）与"时机"
// （内部扫描线程）同驻一处。查询 = 快照语义（反馈 B）：锁内整体拷贝、锁外过滤。
// 时间源注入：Clock 假时钟推进，测试零真实 sleep 依赖（扫描周期除外）。
// manager 一律堆上构造（unique_ptr）：其 mutex 落堆地址，避免 TSAN 栈地址复用误报。
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "server_manager.h"

namespace {

using namespace std::chrono;
using compress::ServerManager;
using compress::WorkerInfo;

WorkerInfo MakeWorker(const std::string& id, int64_t hb_ms) {
  WorkerInfo w;
  w.server_id = id;
  w.last_heartbeat_ms = hb_ms;
  return w;
}

// 查询用 ttl 取极大值：绕过惰性过滤，看到的即是注册表物理内容——
// 扫描线程是否真把条目从 map 里摘走，只能靠这个判据证明
//（用正常 ttl 查询，过期条目被惰性过滤掉，扫描摘没摘都长一个样）。
constexpr int64_t kObserveAllTtl = 1LL << 60;

// ---------------- 注册表纯逻辑（四态流转 + 快照语义） ----------------

TEST(ServerManagerTest, UpsertNewWorkerAppearsInLiveList) {
  ServerManager mgr{[] { return int64_t{0}; }, milliseconds(2500), hours(1)};
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/1000));  // 心跳发生在 t=1000
  // 查询发生在 t=3000，ttl=2500：floor=500，最近心跳 1000 > 500 → 活
  auto workers = mgr.GetLiveWorkers(/*now=*/3000, /*ttl=*/2500);
  ASSERT_EQ(workers.size(), 1u);
  EXPECT_EQ(workers[0].server_id, "srv-1");
}

TEST(ServerManagerTest, UpsertSameIdRefreshesNotDuplicates) {
  ServerManager mgr{[] { return int64_t{0}; }, milliseconds(2500), hours(1)};
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/1000));
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/2000));  // 心跳续期
  auto workers = mgr.GetLiveWorkers(/*now=*/3000, /*ttl=*/2500);  // floor=500 < hb=2000 → 活
  ASSERT_EQ(workers.size(), 1u);
  EXPECT_EQ(workers[0].last_heartbeat_ms, 2000);  // 时间戳被刷新
}

TEST(ServerManagerTest, ExpiredWorkerIsFilteredOut) {
  ServerManager mgr{[] { return int64_t{0}; }, milliseconds(5000), hours(1)};
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/1000));
  // now=7000, ttl=5000：最近心跳 1000 < 7000-5000=2000 → 判死
  EXPECT_TRUE(mgr.GetLiveWorkers(7000, 5000).empty());
  // 边界：now-ttl == hb 恰好判死（存活条件是 hb > floor 严格大于）
  EXPECT_TRUE(mgr.GetLiveWorkers(6000, 5000).empty());
  // 再老 1ms 的 now：floor=999 < hb=1000 → 存活
  EXPECT_EQ(mgr.GetLiveWorkers(5999, 5000).size(), 1u);
}

TEST(ServerManagerTest, RemoveExpiredDropsOnlyStaleEntries) {
  ServerManager mgr{[] { return int64_t{0}; }, milliseconds(5000), hours(1)};
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/1000));  // 早期心跳，会过期
  mgr.Upsert(MakeWorker("srv-2", /*hb=*/9000));  // 近期心跳，仍新鲜
  mgr.RemoveExpired(/*now=*/12000, /*ttl=*/5000);  // floor=7000：1000 判死、9000 存活
  // 大 ttl 观测物理内容：srv-1 已被物理摘除，不只被过滤
  auto all = mgr.GetLiveWorkers(12000, kObserveAllTtl);
  ASSERT_EQ(all.size(), 1u);
  EXPECT_EQ(all[0].server_id, "srv-2");
}

TEST(ServerManagerTest, EmptyRegistryIsSafe) {
  ServerManager mgr{[] { return int64_t{0}; }, milliseconds(5000), hours(1)};
  EXPECT_TRUE(mgr.GetLiveWorkers(0, 5000).empty());
  mgr.RemoveExpired(0, 5000);  // 不崩即可
  EXPECT_TRUE(mgr.GetLiveWorkers(0, 5000).empty());
}

// 快照语义（反馈 B）：返回的是锁内拷贝时刻的冻结切片——查询返回后再 Upsert
// 续期，已返回的切片不受影响（by-value 拷贝，非活引用）。
TEST(ServerManagerTest, ReturnedSnapshotIsDetachedCopy) {
  ServerManager mgr{[] { return int64_t{0}; }, milliseconds(5000), hours(1)};
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/1000));
  auto snapshot = mgr.GetLiveWorkers(/*now=*/3000, /*ttl=*/5000);
  ASSERT_EQ(snapshot.size(), 1u);
  mgr.Upsert(MakeWorker("srv-1", /*hb=*/9999));  // 查询返回后续期
  EXPECT_EQ(snapshot[0].last_heartbeat_ms, 1000) << "已返回切片被后续 upsert 污染";
  // 新查询看到新时间戳
  auto fresh = mgr.GetLiveWorkers(/*now=*/10000, /*ttl=*/5000);
  ASSERT_EQ(fresh.size(), 1u);
  EXPECT_EQ(fresh[0].last_heartbeat_ms, 9999);
}

// 并发不变量：W 写者 + R 读者并发跑，读者永远看到
// ① server_id 集合无重复 ② 时间戳 <= 传入 now ③ 不崩（TSAN 下不报竞态）。
TEST(ServerManagerTest, ConcurrentUpsertAndQueryHoldsInvariants) {
  auto mgr = std::make_unique<ServerManager>(
      [] { return int64_t{0}; }, milliseconds(5000), hours(1));
  constexpr int kWriters = 8;
  constexpr int kReaders = 6;
  constexpr int kIters = 500;
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;

  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([mgr = mgr.get(), w] {
      for (int i = 0; i < kIters; ++i) {
        // 每个 writer 只写自己的一组 id，其中 1/3 概率重复写（模拟续期）
        const std::string id =
            "10.0.0." + std::to_string(w) + ":" + std::to_string(i % 170);
        mgr->Upsert(MakeWorker(id, i + 1));
      }
    });
  }
  for (int r = 0; r < kReaders; ++r) {
    threads.emplace_back([mgr = mgr.get(), &stop, kWriters, kIters] {
      int64_t now = 100000;
      // 有界轮次 + yield：忙等式无间隙抢读锁会饿死写者（shared_mutex 无写优先保证）
      for (int i = 0; i < kIters * 2 && !stop.load(std::memory_order_relaxed); ++i) {
        std::this_thread::yield();
        // ttl=now：floor=0，写入的时间戳（1~500）全部 > 0 → 读者总能看到全部条目，
        // 去重/上界两个不变量才非空转
        auto workers = mgr->GetLiveWorkers(now, /*ttl=*/now);
        std::set<std::string> seen;
        for (const auto& w : workers) {
          EXPECT_TRUE(seen.insert(w.server_id).second) << "duplicate: " << w.server_id;
          EXPECT_LE(w.last_heartbeat_ms, now);
          // 快照自洽：每个字段都必须落在某次真实 upsert 的值域内（id 归属某个
          // 写者网段、hb 在合法迭代范围内）。锁内整体拷贝下撕裂读结构上不可能，
          // 但若未来引入 lock-free 读路径（shared_ptr 快照），这条断言就是第一道闸。
          const int subnet = std::stoi(w.server_id.substr(7));  // "10.0.0." 之后（索引 7 起是子网数字）
          EXPECT_GE(subnet, 0);
          EXPECT_LT(subnet, kWriters);
          EXPECT_GT(w.last_heartbeat_ms, 0);
          EXPECT_LE(w.last_heartbeat_ms, kIters);
        }
      }
    });
  }
  for (int w = 0; w < kWriters; ++w) threads[w].join();
  stop.store(true);
  for (int r = kWriters; r < kWriters + kReaders; ++r) threads[r].join();

  // 终态不变量：170*8 个唯一 id 全部在册
  EXPECT_EQ(mgr->GetLiveWorkers(/*now=*/1000000, /*ttl=*/1000000).size(),
            static_cast<size_t>(kWriters * 170));
}

// ---------------- 判死扫描线程（原 DeathScanner 用例，反馈 D 并入） ----------------

// 1) 只摘过期，保留存活：Start 后首扫即验证（物理摘除判据 = 大 ttl 观测）
TEST(ServerManagerTest, SweepRemovesOnlyExpired) {
  std::atomic<int64_t> fake_now{12000};
  // fake_now=12000, ttl=5000 → floor=7000：hb=11000 存活，hb=1000 过期
  auto mgr = std::make_unique<ServerManager>(
      [&] { return fake_now.load(); },
      /*ttl=*/milliseconds(5000), /*interval=*/milliseconds(20));
  mgr->Upsert(MakeWorker("srv-alive", /*hb=*/11000));  // 存活
  mgr->Upsert(MakeWorker("srv-dead", /*hb=*/1000));    // 过期
  mgr->Start();
  // 轮询等首扫物理摘除过期条目（deadline 2s，与时序解耦）；
  // 大 ttl 绕过惰性过滤：size==1 只能来自物理摘除。
  bool swept = false;
  for (int i = 0; i < 100 && !swept; ++i) {
    swept = mgr->GetLiveWorkers(fake_now.load(), kObserveAllTtl).size() == 1;
    if (!swept) std::this_thread::sleep_for(milliseconds(20));
  }
  EXPECT_TRUE(swept) << "expired entry not swept";
  auto alive = mgr->GetLiveWorkers(fake_now.load(), kObserveAllTtl);
  ASSERT_EQ(alive.size(), 1u);
  EXPECT_EQ(alive[0].server_id, "srv-alive");
  mgr->Stop();
}

// 2) Start 后周期自动清扫：假时钟推进，过期条目在一个扫描周期内被物理摘除
TEST(ServerManagerTest, StartPeriodicallySweeps) {
  std::atomic<int64_t> fake_now{1000};  // 扫描线程读 / 主线程写：原子防撕裂
  auto mgr = std::make_unique<ServerManager>(
      [&] { return fake_now.load(); },
      /*ttl=*/milliseconds(5000), /*interval=*/milliseconds(20));
  mgr->Upsert(MakeWorker("srv-1", /*hb=*/1000));
  mgr->Start();
  fake_now.store(12000);  // 时间跳跃：hb=1000 已过期 (1000 <= 12000-5000)

  // 轮询等扫描线程物理摘除（deadline 2s，避免与时序耦合的硬 sleep）
  bool removed = false;
  for (int i = 0; i < 100 && !removed; ++i) {
    removed = mgr->GetLiveWorkers(fake_now.load(), kObserveAllTtl).empty();
    if (!removed) std::this_thread::sleep_for(milliseconds(20));
  }
  EXPECT_TRUE(removed) << "expired entry not swept after deadline";
  mgr->Stop();
}

// 3) Stop 及时返回且不再扫描：线程停在长 interval 等待中，notify 后立即醒
TEST(ServerManagerTest, StopIsPromptAndQuiesces) {
  std::atomic<int> clock_calls{0};
  auto mgr = std::make_unique<ServerManager>(
      [&] { clock_calls.fetch_add(1); return int64_t{1000}; },
      /*ttl=*/milliseconds(5000), /*interval=*/milliseconds(3600000));
  mgr->Start();
  // 等首轮扫描发生（clock 至少被调一次）
  for (int i = 0; i < 100 && clock_calls.load() == 0; ++i)
    std::this_thread::sleep_for(milliseconds(10));
  EXPECT_GE(clock_calls.load(), 1);

  std::this_thread::sleep_for(milliseconds(50));  // 确保扫描线程已入睡（探针）
  auto t0 = steady_clock::now();
  mgr->Stop();
  auto stop_ms = duration_cast<milliseconds>(steady_clock::now() - t0).count();
  EXPECT_LT(stop_ms, 1000) << "Stop should wake the wait immediately";

  int after = clock_calls.load();
  std::this_thread::sleep_for(milliseconds(100));
  EXPECT_EQ(clock_calls.load(), after) << "no scans after Stop";
}

}  // namespace
