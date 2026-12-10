// 票 04 CP1：三态判定纯逻辑（阈值边界）+ 文件头状态探测（真文件 fixture）
#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "compress/cold_scanner.h"
#include "compress/compress_task_queue.h"
#include "compress/compressed_file_header.h"
#include "compress/options.h"
#include "compress/remote_file_accessor.h"

namespace {

using compress::BlockMeta;
using compress::BlockState;
using compress::BlockStateCache;
using compress::Candidate;
using compress::ClassifyBlock;
using compress::DetectState;
using compress::DetectStateCached;
using compress::PruneStateCache;
using compress::FileHeader;
using compress::RemoteFileAccessor;
using compress::SliceEntry;

constexpr std::uint64_t kDay = 86400;
constexpr std::uint64_t kShallowAfter = 7 * kDay;
constexpr std::uint64_t kDeepAfter = 14 * kDay;

Candidate Classify(std::uint64_t age, BlockState state) {
  return ClassifyBlock(age, state, kShallowAfter, kDeepAfter);
}

// ---- ClassifyBlock：三态 × 阈值边界 ----

TEST(ClassifyBlockTest, RawBelowShallowThresholdIsNone) {
  EXPECT_EQ(Classify(kShallowAfter - 1, BlockState::kRaw), Candidate::kNone);
}

TEST(ClassifyBlockTest, RawAtShallowThresholdIsShallow) {
  EXPECT_EQ(Classify(kShallowAfter, BlockState::kRaw), Candidate::kShallow);
}

TEST(ClassifyBlockTest, RawPastDeepThresholdStillShallowNotDeep) {
  // 深压的前提是当前浅压态：生块放 100 天也只配浅压（§3.1.3 流程 3/4）
  EXPECT_EQ(Classify(100 * kDay, BlockState::kRaw), Candidate::kShallow);
}

TEST(ClassifyBlockTest, ShallowBelowDeepThresholdIsNone) {
  EXPECT_EQ(Classify(kDeepAfter - 1, BlockState::kShallow), Candidate::kNone);
}

TEST(ClassifyBlockTest, ShallowAtDeepThresholdIsDeep) {
  EXPECT_EQ(Classify(kDeepAfter, BlockState::kShallow), Candidate::kDeep);
}

TEST(ClassifyBlockTest, DeepStateIsNeverCandidate) {
  EXPECT_EQ(Classify(100 * kDay, BlockState::kDeep), Candidate::kNone);
}

// ---- DetectState：真文件 fixture ----

class DetectStateTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "detect_state_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  // 造一个带头压缩块：algorithm 0=浅 1=深；payload 内容无所谓（探测只读头）
  std::string WriteCompressed(const std::string& name, std::uint8_t algorithm) {
    FileHeader h{};
    std::memcpy(h.magic, "CPS1", 4);
    h.format_version = compress::kFormatVersion;
    h.algorithm = algorithm;
    h.slice_count = 1;
    h.origin_block_size = 100;
    h.compressed_len = 50;
    SliceEntry e{};
    e.compressed_offset = compress::kFixedHeaderSize + compress::kSliceEntrySize;
    e.compressed_len = 50;
    e.crc32 = 0;
    std::vector<std::uint8_t> buf(compress::SerializedHeaderSize(1));
    std::size_t out_len = 0;
    EXPECT_EQ(compress::SerializeHeader(h, &e, 1, buf.data(), buf.size(), &out_len),
              compress::CompressErr::kOk);
    const std::string path = (dir_ / name).string();
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(out_len));
    ofs << std::string(50, 'x');
    return path;
  }

  std::filesystem::path dir_;
  RemoteFileAccessor files_;
};

TEST_F(DetectStateTest, RawFileIsRaw) {
  const std::string path = (dir_ / "raw.blk").string();
  std::ofstream(path) << "plain data, no magic";
  EXPECT_EQ(DetectState(&files_, path), BlockState::kRaw);
}

TEST_F(DetectStateTest, ShallowFileIsShallow) {
  EXPECT_EQ(DetectState(&files_, WriteCompressed("s.blk", 0)), BlockState::kShallow);
}

TEST_F(DetectStateTest, DeepFileIsDeep) {
  EXPECT_EQ(DetectState(&files_, WriteCompressed("d.blk", 1)), BlockState::kDeep);
}

TEST_F(DetectStateTest, CorruptHeaderIsFrozenAsDeep) {
  const std::string path = (dir_ / "corrupt.blk").string();
  std::string garbage(compress::kFixedHeaderSize, '\0');
  std::memcpy(garbage.data(), "CPS1", 4);  // 魔数命中、版本字段为 0 → 解析失败
  std::ofstream(path, std::ios::binary) << garbage;
  EXPECT_EQ(DetectState(&files_, path), BlockState::kDeep);  // 冻结不碰
}

TEST_F(DetectStateTest, MissingFileIsFrozenAsDeep) {
  EXPECT_EQ(DetectState(&files_, (dir_ / "no-such.blk").string()), BlockState::kDeep);
}


// ---- 状态缓存：mtime 指纹懒失效（黑盒取证：改文件内容但保持 mtime 入参不变，
//      若返回旧结论即证明没有重读——不需要任何生产接缝） ----

TEST_F(DetectStateTest, StateCacheHitSkipsRedetect) {
  const std::string path = WriteCompressed("c.blk", 0);  // 浅压块
  BlockStateCache cache;
  const BlockMeta meta{path, 0, 100};
  ASSERT_EQ(DetectStateCached(&files_, &cache, meta), BlockState::kShallow);

  // 破坏文件内容（真读会判 kRaw），但快照 mtime 不变 → 缓存命中返回旧结论
  std::ofstream(path, std::ios::binary | std::ios::trunc) << "plain data, no magic";
  EXPECT_EQ(DetectStateCached(&files_, &cache, meta), BlockState::kShallow);  // 零 IO 证据

  // mtime 变（压缩回写/宿主改写）→ 懒失效，重新现读现判
  const BlockMeta changed{path, 0, 101};
  EXPECT_EQ(DetectStateCached(&files_, &cache, changed), BlockState::kRaw);
}

TEST_F(DetectStateTest, StateCachePruneEvictsVanishedBlocks) {
  const std::string keep = WriteCompressed("keep.blk", 0);
  const std::string gone = WriteCompressed("gone.blk", 0);
  BlockStateCache cache;
  ASSERT_EQ(DetectStateCached(&files_, &cache, BlockMeta{keep, 0, 100}), BlockState::kShallow);
  ASSERT_EQ(DetectStateCached(&files_, &cache, BlockMeta{gone, 0, 100}), BlockState::kShallow);

  // 快照只剩 keep：gone 被擦除，keep 保留
  PruneStateCache(&cache, {BlockMeta{keep, 0, 100}});

  // keep 仍命中：破坏内容 + mtime 不变 → 返回缓存旧结论
  std::ofstream(keep, std::ios::binary | std::ios::trunc) << "plain data, no magic";
  EXPECT_EQ(DetectStateCached(&files_, &cache, BlockMeta{keep, 0, 100}), BlockState::kShallow);
  // gone 已被擦除：同样破坏 + mtime 不变 → 重读出新状态
  std::ofstream(gone, std::ios::binary | std::ios::trunc) << "plain data, no magic";
  EXPECT_EQ(DetectStateCached(&files_, &cache, BlockMeta{gone, 0, 100}), BlockState::kRaw);
}

// ---- 扫描线程本体（CP2）：fake catalog + 真队列 + 真文件 ----

using compress::ColdScanner;
using compress::CompressLevel;
using compress::CompressTask;
using compress::CompressTaskQueue;
using compress::IBlockCatalog;
using compress::Options;

struct FakeCatalog : IBlockCatalog {
  std::vector<BlockMeta> blocks;
  std::vector<BlockMeta> Snapshot() const override { return blocks; }
};

class ScannerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "cold_scanner_cp2_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    opts_.cold_shallow_age_sec = 7 * kDay;
    opts_.cold_deep_age_sec = 14 * kDay;
    opts_.scan_interval_sec = 3600;  // 测试不依赖周期触发（scan-on-start + 手动 ScanOnce）
    scanner_.Init(&catalog_, &queue_, &files_, opts_);
  }
  void TearDown() override {
    scanner_.Stop();
    std::filesystem::remove_all(dir_);
  }

  std::uint64_t Now() { return static_cast<std::uint64_t>(std::time(nullptr)); }

  std::string WriteRaw(const std::string& name) {
    const std::string path = (dir_ / name).string();
    std::ofstream(path) << "plain data, no magic";
    return path;
  }
  std::string WriteCompressed(const std::string& name, std::uint8_t algorithm) {
    FileHeader h{};
    std::memcpy(h.magic, "CPS1", 4);
    h.format_version = compress::kFormatVersion;
    h.algorithm = algorithm;
    h.slice_count = 1;
    h.origin_block_size = 100;
    h.compressed_len = 50;
    SliceEntry e{};
    e.compressed_offset = compress::kFixedHeaderSize + compress::kSliceEntrySize;
    e.compressed_len = 50;
    e.crc32 = 0;
    std::vector<std::uint8_t> buf(compress::SerializedHeaderSize(1));
    std::size_t out_len = 0;
    EXPECT_EQ(compress::SerializeHeader(h, &e, 1, buf.data(), buf.size(), &out_len),
              compress::CompressErr::kOk);
    const std::string path = (dir_ / name).string();
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(out_len));
    ofs << std::string(50, 'x');
    return path;
  }

  // Close 后排干收集全部任务（Pop 阻塞语义下唯一的取空方式）
  std::vector<CompressTask> DrainAll() {
    queue_.Close();
    std::vector<CompressTask> out;
    CompressTask t;
    while (queue_.Pop(&t)) {
      out.push_back(std::move(t));
    }
    return out;
  }

  std::filesystem::path dir_;
  RemoteFileAccessor files_;
  FakeCatalog catalog_;
  CompressTaskQueue queue_{8};
  Options opts_;
  ColdScanner scanner_;
};

// ②③：四类块各归各位——生块过浅阈→浅候选；浅压块过深阈→深候选；
// 深压块永不候选；热块筛①直接过滤。level 随任务携带（决策④）
TEST_F(ScannerTest, ScanOnceRoutesCandidatesWithLevel) {
  const std::string raw_old = WriteRaw("raw_old.blk");
  const std::string shallow_old = WriteCompressed("shallow_old.blk", 0);
  catalog_.blocks = {
      {raw_old, Now() - 8 * kDay, 100},
      {shallow_old, Now() - 15 * kDay, 200},
      {WriteCompressed("deep_old.blk", 1), Now() - 20 * kDay, 300},
      {WriteRaw("raw_hot.blk"), Now() - 1 * kDay, 400},
  };
  scanner_.ScanOnce();

  const auto tasks = DrainAll();
  ASSERT_EQ(tasks.size(), 2u);
  EXPECT_EQ(tasks[0].block_path, raw_old);
  EXPECT_EQ(tasks[0].level, CompressLevel::kShallow);
  EXPECT_EQ(tasks[1].block_path, shallow_old);
  EXPECT_EQ(tasks[1].level, CompressLevel::kDeep);
}

// ④：重复扫描不重复入队——同一批候选连扫两轮，队列里只有一份
TEST_F(ScannerTest, RescanDoesNotDuplicateQueued) {
  catalog_.blocks = {{WriteRaw("a.blk"), Now() - 8 * kDay, 100},
                     {WriteRaw("b.blk"), Now() - 9 * kDay, 200}};
  scanner_.ScanOnce();
  scanner_.ScanOnce();  // 重复扫描
  EXPECT_EQ(queue_.Size(), 2u);
}

// ④：在途未 Done 不重复接收；Done 销记后下轮可重新入队（executor 完成协议）
TEST_F(ScannerTest, InflightBlocksRescanUntilDone) {
  const std::string path = WriteRaw("c.blk");
  catalog_.blocks = {{path, Now() - 8 * kDay, 100}};
  scanner_.ScanOnce();

  CompressTask t;
  ASSERT_TRUE(queue_.Pop(&t));  // 出队 = 进入在途
  EXPECT_EQ(t.block_path, path);

  scanner_.ScanOnce();  // 在途期间重扫：不重复接收
  EXPECT_EQ(queue_.Size(), 0u);

  queue_.Done(path);  // executor 完成销记
  scanner_.ScanOnce();
  EXPECT_EQ(queue_.Size(), 1u);
}

// ⑤：scan-on-start 立即摸底 + Stop 经 cv 唤醒立即退出（不等 1 小时周期）
TEST_F(ScannerTest, StartScansImmediatelyAndStopIsPrompt) {
  catalog_.blocks = {{WriteRaw("d.blk"), Now() - 8 * kDay, 100}};
  ASSERT_TRUE(scanner_.Start());
  // 等 scan-on-start 那一轮落队（轮询代替固定 sleep）
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (queue_.Size() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(queue_.Size(), 1u);  // scan-on-start 生效
  scanner_.Stop();               // 周期设的是 3600s：能返回即证明 cv 唤醒而非等满
  scanner_.Stop();               // 幂等
  EXPECT_EQ(DrainAll().size(), 1u);
}

}  // namespace
