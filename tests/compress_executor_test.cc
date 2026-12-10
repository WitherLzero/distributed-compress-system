// compress_executor_test —— 票 04 CP3：executor 线程包装（Pop→ProcessOne→Done 循环）、
// 「Done 后可重入」回归（票 04 台账 CP2-C1：漏调 Done 此用例必红）、
// Shutdown 排干、以及扫描→压缩无人干预端到端（fake RPC，线程自主完成全部工作）。
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>

#include "compress/block_catalog.h"
#include "compress/block_meta_view.h"
#include "compress/cold_scanner.h"
#include "compress/compress_executor.h"
#include "compress/compress_pipeline.h"
#include "compress/compress_task_queue.h"
#include "compress/compressed_file_header.h"
#include "compress/options.h"
#include "compress/read_path.h"
#include "compress/remote_file_accessor.h"
#include "compress/server_list_cache.h"
#include "fake_rpc_adapter.h"

namespace {

using namespace compress;

// 高度可压数据（重复模式，LZ4 轻松压掉一半以上，稳过 min_saving_ratio）
std::string MakeCompressible(std::size_t size) {
  std::string s;
  s.reserve(size);
  const char* pat = "0123456789abcdef";
  while (s.size() < size) {
    s.append(pat, std::min(std::strlen(pat), size - s.size()));
  }
  return s;
}

std::string WriteBlock(const std::filesystem::path& dir, const std::string& name,
                       const std::string& content) {
  const std::string path = (dir / name).string();
  std::ofstream(path, std::ios::binary) << content;
  return path;
}

bool StartsWithMagic(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  char buf[4] = {0};
  ifs.read(buf, 4);
  return ifs.gcount() == 4 && LooksCompressed(reinterpret_cast<const std::uint8_t*>(buf));
}

// 轮询等待块被替换（代替固定 sleep；fake RPC 下通常远早于 deadline）
bool WaitReplaced(const std::string& path, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (StartsWithMagic(path)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return StartsWithMagic(path);
}

struct FakeCatalog : IBlockCatalog {
  std::vector<BlockMeta> blocks;
  std::vector<BlockMeta> Snapshot() const override { return blocks; }
};

class CompressExecutorTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("compress_executor_test_" + std::string(::testing::UnitTest::GetInstance()
                                           ->current_test_info()
                                           ->name()));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    cache_.Replace({{"s1", "127.0.0.1", 1}});
    CompressPipeline::Deps deps;
    deps.cache = &cache_;
    deps.rpc = &fake_;
    deps.files = &files_;
    deps.meta = &meta_;
    deps.backoff_ms = 1;  // 失败重试不拖测试
    pipeline_ = std::make_unique<CompressPipeline>(deps);
    executor_.Init(&queue_, pipeline_.get());
  }
  void TearDown() override {
    executor_.Shutdown();
    std::filesystem::remove_all(dir_);
  }

  std::filesystem::path dir_;
  ServerListCache cache_;
  FakeRpcAdapter fake_;
  RemoteFileAccessor files_;
  BlockMetaView meta_;
  CompressTaskQueue queue_{8};
  std::unique_ptr<CompressPipeline> pipeline_;
  CompressExecutor executor_;
};

// CP2-C1 回归：块被 worker 取走（Pop=在途）并完成处理后 Done 销记——
// 同一路径可再次入队。若未来有人把循环改成漏调 Done，此断言必 false。
TEST_F(CompressExecutorTest, DoneReleasesReservationForRescan) {
  const std::string path =
      WriteBlock(dir_, "a.blk", MakeCompressible(2u << 20));
  ASSERT_TRUE(queue_.TryPush({path, CompressLevel::kShallow}));
  ASSERT_TRUE(executor_.Start(1));
  ASSERT_TRUE(WaitReplaced(path, std::chrono::seconds(5))) << "worker 未完成替换";
  EXPECT_TRUE(queue_.TryPush({path, CompressLevel::kShallow}))
      << "Done 未销记：在途占位泄漏（票 04 台账 CP2-C1）";
}

// ⑤：Shutdown 先排干再退出——入队两块后立即 Shutdown，两块都被处理完、
// 线程 join 不挂死（一次性语义：此后不可再 Start，进程级生命周期）
TEST_F(CompressExecutorTest, ShutdownDrainsQueueThenJoins) {
  const std::string a = WriteBlock(dir_, "a.blk", MakeCompressible(2u << 20));
  const std::string b = WriteBlock(dir_, "b.blk", MakeCompressible(2u << 20));
  ASSERT_TRUE(queue_.TryPush({a, CompressLevel::kShallow}));
  ASSERT_TRUE(queue_.TryPush({b, CompressLevel::kShallow}));
  ASSERT_TRUE(executor_.Start(1));
  const auto t0 = std::chrono::steady_clock::now();
  executor_.Shutdown();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(10));
  EXPECT_TRUE(StartsWithMagic(a));
  EXPECT_TRUE(StartsWithMagic(b));
}

TEST_F(CompressExecutorTest, StartWithoutInitFails) {
  CompressExecutor e;
  EXPECT_FALSE(e.Start(1));
  EXPECT_FALSE(e.Start(0));  // 线程数非法
}

// ②⑤端到端：扫描线程 scan-on-start 发现冷块入队，executor worker 自主完成压缩替换，
// 全程无人干预（fake RPC；scan_interval 设 1 小时，测试只跑第一轮）
TEST_F(CompressExecutorTest, ScanToReplaceEndToEnd) {
  const std::string path = WriteBlock(dir_, "cold.blk", MakeCompressible(2u << 20));
  const std::uint64_t now = static_cast<std::uint64_t>(std::time(nullptr));
  FakeCatalog catalog;
  catalog.blocks = {{path, now - 8 * 86400, 100}};  // atime 8 天前：过浅压阈

  Options opts;
  opts.data_dir = dir_.string();
  opts.cold_shallow_age_sec = 7 * 86400;
  opts.cold_deep_age_sec = 14 * 86400;
  opts.scan_interval_sec = 3600;  // 周期不影响本测试：scan-on-start 即第一轮
  ColdScanner scanner;
  scanner.Init(&catalog, &queue_, &files_, opts);
  ASSERT_TRUE(scanner.Start());
  ASSERT_TRUE(executor_.Start(1));
  EXPECT_TRUE(WaitReplaced(path, std::chrono::seconds(5)))
      << "扫描→入队→压缩→替换全链路未完成";
  scanner.Stop();
}

// 票 05 CP2 验收③端到端：压缩中途读命中 → Bump → 在途任务在切片边界止损、
// temp 清净、日志留痕、旧任务不回写；Done 销记后重扫再入队，新任务正常完成。
// 双闸门 hook 让每一步都确定性：idx0 卡在首片 RPC（在途窗口），idx1 卡在第二任务
// 首片 RPC（给我们从容断言「旧任务未回写」的窗口）。
TEST_F(CompressExecutorTest, ReadMidCompressCancelsTask) {
  const std::string origin = MakeCompressible(9u << 20);  // 3 片，切片边界止损
  const std::string path = WriteBlock(dir_, "hot.blk", origin);

  std::mutex mu;
  std::condition_variable cv;
  bool entered0 = false, release0 = false, entered1 = false, release1 = false;
  fake_.hook = [&](int idx) {
    std::unique_lock<std::mutex> lk(mu);
    if (idx == 0) {
      entered0 = true;
      cv.notify_all();
      cv.wait(lk, [&] { return release0; });
    } else if (idx == 1) {
      entered1 = true;
      cv.notify_all();
      cv.wait(lk, [&] { return release1; });
    }
  };

  ASSERT_TRUE(queue_.TryPush({path, CompressLevel::kShallow}));
  ASSERT_TRUE(executor_.Start(1));
  {
    std::unique_lock<std::mutex> lk(mu);
    ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(5), [&] { return entered0; }))
        << "worker 未进入在途 RPC";
  }

  // 压缩中途读：块还是生块 → 直通返回原始字节；命中即 Bump（CP1 机制）
  ReadPath reader({&files_, &meta_});
  std::string out;
  ASSERT_EQ(reader.Read(path, 0, 100, &out), CompressErr::kOk);
  EXPECT_EQ(out, origin.substr(0, 100));
  ASSERT_EQ(meta_.Version(path), 1u);

  ::testing::internal::CaptureStderr();
  {
    std::lock_guard<std::mutex> lk(mu);
    release0 = true;
  }
  cv.notify_all();

  // 取消完成 + Done 销记的确定性观测点：TryPush 成功（=重扫再入队），
  // worker 取走第二任务并卡在 idx1
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!queue_.TryPush({path, CompressLevel::kShallow})) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "Done 未销记（取消后占位泄漏）";
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  {
    std::unique_lock<std::mutex> lk(mu);
    ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(5), [&] { return entered1; }));
  }
  const std::string logs = ::testing::internal::GetCapturedStderr();

  // 四断言（③）：旧任务未回写（块仍是生块）、temp 清净、日志留痕、版本已变
  EXPECT_FALSE(StartsWithMagic(path)) << "旧任务回写了已取消的块";
  for (const auto& e : std::filesystem::recursive_directory_iterator(dir_)) {
    EXPECT_EQ(e.path().extension(), ".blk") << "temp 残留: " << e.path();
  }
  EXPECT_NE(logs.find("compress cancelled by version change"), std::string::npos)
      << "取消路径无日志留痕";
  EXPECT_EQ(meta_.Version(path), 1u);

  // 版本已变不妨碍新任务：放行 idx1，新任务采样新版本正常完成替换
  {
    std::lock_guard<std::mutex> lk(mu);
    release1 = true;
  }
  cv.notify_all();
  EXPECT_TRUE(WaitReplaced(path, std::chrono::seconds(5))) << "重扫的新任务未完成替换";
}

}  // namespace