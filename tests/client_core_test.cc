// 票 03 CP4 + 票 04 CP3：ClientCore 生命周期纪律、启动 .tmp 残留清扫（W4 票 06 移交）、
// 三线程随 Start/Shutdown 启停不挂死（票 04 ⑤）。
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "compress/block_catalog.h"
#include "compress/client_core.h"
#include "compress/client_options.h"

namespace {

using compress::ClientCore;
using compress::CompressErr;
using compress::ClientOptions;

struct EmptyCatalog : compress::IBlockCatalog {
  std::vector<compress::BlockMeta> Snapshot() const override { return {}; }
};

class ClientCoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("client_core_test_" + std::string(::testing::UnitTest::GetInstance()
                                     ->current_test_info()
                                     ->name()));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  EmptyCatalog catalog_;
};

TEST_F(ClientCoreTest, StartBeforeAssembleIsWrongState) {
  ClientCore core;
  EXPECT_EQ(core.Start(), CompressErr::kWrongState);
}

TEST_F(ClientCoreTest, ReadBeforeAssembleIsWrongState) {
  ClientCore core;
  std::string out;
  EXPECT_EQ(core.Read("/any/block.blk", 0, 10, &out), CompressErr::kWrongState);
}

// PR#4 review S7：Read 是服务中操作——Assembled 未 Start、Running 可读、Shutdown 后拒绝
TEST_F(ClientCoreTest, ReadRequiresRunningState) {
  const auto blk = dir_ / "warm.blk";
  const std::string payload(128, 'x');
  std::ofstream(blk, std::ios::binary) << payload;

  ClientOptions opts;
  opts.data_dir = dir_.string();
  opts.master_addr = "127.0.0.1:1";  // 空缓存不影响本地直通读
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts, &catalog_), CompressErr::kOk);

  std::string out;
  EXPECT_EQ(core.Read(blk.string(), 0, 64, &out), CompressErr::kWrongState);  // 未 Start
  EXPECT_TRUE(out.empty());

  ASSERT_EQ(core.Start(), CompressErr::kOk);
  ASSERT_EQ(core.Read(blk.string(), 0, 64, &out), CompressErr::kOk);
  EXPECT_EQ(out, payload.substr(0, 64));

  core.Shutdown();
  out.clear();
  EXPECT_EQ(core.Read(blk.string(), 0, 64, &out), CompressErr::kWrongState);  // Shutdown 后
}

TEST_F(ClientCoreTest, AssembleEmptyDataDirIsInvalidArg) {
  ClientCore core;
  EXPECT_EQ(core.Assemble(ClientOptions{}, &catalog_), CompressErr::kInvalidArg);
}

TEST_F(ClientCoreTest, AssembleNullCatalogIsInvalidArg) {
  ClientOptions opts;
  opts.data_dir = dir_.string();
  ClientCore core;
  EXPECT_EQ(core.Assemble(opts, nullptr), CompressErr::kInvalidArg);
}

// ⑧：启动清扫——.tmp 里的孤儿 temp 被清掉，目录本身与无关文件不动
TEST_F(ClientCoreTest, StartSweepsTmpResidue) {
  const auto tmp = dir_ / ".tmp";
  std::filesystem::create_directories(tmp);
  std::ofstream(tmp / "blk-a.tmp.XXXXXX") << "partial";
  std::ofstream(tmp / "blk-b.tmp.YYYYYY") << "partial";
  std::ofstream(tmp / "operator-note.txt") << "not ours";  // 非 temp 命名：幸存
  std::ofstream(dir_ / "keep.me") << "data";

  ClientOptions opts;
  opts.data_dir = dir_.string();
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts, &catalog_), CompressErr::kOk);
  ASSERT_EQ(core.Start(), CompressErr::kOk);

  EXPECT_FALSE(std::filesystem::exists(tmp / "blk-a.tmp.XXXXXX"));  // temp 残留清净
  EXPECT_FALSE(std::filesystem::exists(tmp / "blk-b.tmp.YYYYYY"));
  EXPECT_TRUE(std::filesystem::exists(tmp / "operator-note.txt"));  // 模式过滤：非 temp 幸存
  EXPECT_TRUE(std::filesystem::exists(tmp));                        // 目录本身保留
  EXPECT_TRUE(std::filesystem::exists(dir_ / "keep.me"));           // 无关文件不动
  core.Shutdown();  // Start 已拉起线程，必须收尾
}

TEST_F(ClientCoreTest, StartWithoutTmpDirIsOk) {
  ClientOptions opts;
  opts.data_dir = dir_.string();
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts, &catalog_), CompressErr::kOk);
  EXPECT_EQ(core.Start(), CompressErr::kOk);  // 无 .tmp = 无残留，正常
  core.Shutdown();
}

// 票 04 ⑤：扫描/同步/压缩三线程随 client 启停——master 不可达（127.0.0.1:1 快速拒绝）、
// 空清单下 Start 成功、Shutdown 迅速返回不挂死、幂等
TEST_F(ClientCoreTest, StartThreadsAndShutdownIsPrompt) {
  ClientOptions opts;
  opts.data_dir = dir_.string();
  opts.master_addr = "127.0.0.1:1";  // 不可达：同步线程失败沿用空缓存，不阻塞停机
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts, &catalog_), CompressErr::kOk);
  ASSERT_EQ(core.Start(), CompressErr::kOk);
  const auto t0 = std::chrono::steady_clock::now();
  core.Shutdown();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(2));
  core.Shutdown();  // 幂等
}

// 票 13：ClientOptions 装配期校验——原先硬编码的 rpc_timeout_ms / worker_count / queue_capacity
// 显式暴露后，零值/越界值必须在 Assemble 期拒绝，不带病进入线程模型。
TEST_F(ClientCoreTest, AssembleRejectsInvalidClientOptions) {
  const auto valid = [&] {
    compress::ClientOptions o;
    o.data_dir = dir_.string();
    return o;
  };
  ClientCore core;
  {
    auto o = valid(); o.rpc_timeout_ms = 0;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.worker_count = 0;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.worker_count = 65;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.queue_capacity = 0;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.read_decompress_permits = 0;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.cold_deep_age_sec = o.cold_shallow_age_sec;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.min_saving_ratio = 1.0;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
  {
    auto o = valid(); o.list_sync_interval_sec = 0;
    EXPECT_EQ(core.Assemble(o, &catalog_), CompressErr::kInvalidArg);
  }
}

// 票 13：自定义 worker_count=2 / queue_capacity=2 / rpc_timeout_ms=500 走完装配与三线程启停
TEST_F(ClientCoreTest, StartWithCustomWorkerAndQueueCapacity) {
  compress::ClientOptions opts;
  opts.data_dir = dir_.string();
  opts.master_addr = "127.0.0.1:1";
  opts.worker_count = 2;
  opts.queue_capacity = 2;
  opts.rpc_timeout_ms = 500;
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts, &catalog_), CompressErr::kOk);
  ASSERT_EQ(core.Start(), CompressErr::kOk);
  const auto t0 = std::chrono::steady_clock::now();
  core.Shutdown();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(2));
}

}  // namespace