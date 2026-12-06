// 票 03 CP4：ClientCore 生命周期纪律 + datanode 启动 .tmp 残留清扫（W4 票 06 移交）
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "compress/client_core.h"

namespace {

using compress::ClientCore;
using compress::CompressErr;
using compress::Options;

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
};

TEST_F(ClientCoreTest, StartBeforeAssembleIsWrongState) {
  ClientCore core;
  EXPECT_EQ(core.Start(), CompressErr::kWrongState);
}

TEST_F(ClientCoreTest, AssembleEmptyDataDirIsInvalidArg) {
  ClientCore core;
  EXPECT_EQ(core.Assemble(Options{}), CompressErr::kInvalidArg);
}

// ⑧：启动清扫——.tmp 里的孤儿 temp 被清掉，目录本身与无关文件不动
TEST_F(ClientCoreTest, StartSweepsTmpResidue) {
  const auto tmp = dir_ / ".tmp";
  std::filesystem::create_directories(tmp);
  std::ofstream(tmp / "blk-a.tmp.XXXXXX") << "partial";
  std::ofstream(tmp / "blk-b.tmp.YYYYYY") << "partial";
  std::ofstream(tmp / "operator-note.txt") << "not ours";  // 非 temp 命名：幸存
  std::ofstream(dir_ / "keep.me") << "data";

  Options opts;
  opts.data_dir = dir_.string();
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts), CompressErr::kOk);
  ASSERT_EQ(core.Start(), CompressErr::kOk);

  EXPECT_FALSE(std::filesystem::exists(tmp / "blk-a.tmp.XXXXXX"));  // temp 残留清净
  EXPECT_FALSE(std::filesystem::exists(tmp / "blk-b.tmp.YYYYYY"));
  EXPECT_TRUE(std::filesystem::exists(tmp / "operator-note.txt"));  // 模式过滤：非 temp 幸存
  EXPECT_TRUE(std::filesystem::exists(tmp));                        // 目录本身保留
  EXPECT_TRUE(std::filesystem::exists(dir_ / "keep.me"));           // 无关文件不动
}

TEST_F(ClientCoreTest, StartWithoutTmpDirIsOk) {
  Options opts;
  opts.data_dir = dir_.string();
  ClientCore core;
  ASSERT_EQ(core.Assemble(opts), CompressErr::kOk);
  EXPECT_EQ(core.Start(), CompressErr::kOk);  // 无 .tmp = 无残留，正常
}

}  // namespace
