// 票 05 CP1：ReadPath 纯逻辑——已压块本地解压字节一致（①）、未压直通（②）、
// 16B 条目随机定位无前缀和（⑤）、命中即 Bump（m01768）。
// 压缩块夹具走与 pipeline 写盘同源的路径（CodecFactory + SerializeHeader + 条目布局），
// 直接消费格式契约本身；pipeline 产物与格式的一致性已由 compress_pipeline_test 钉死。
#include "compress/read_path.h"

#include <gtest/gtest.h>

#include <butil/crc32c.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <thread>
#include <fstream>
#include <string>
#include <vector>

#include "compress/block_meta_view.h"
#include "compress/codec.h"
#include "compress/compressed_file_header.h"
#include "compress/remote_file_accessor.h"

namespace {

using compress::BlockMetaView;
using compress::CompressErr;
using compress::CompressLevel;
using compress::FileHeader;
using compress::ReadPath;
using compress::RemoteFileAccessor;
using compress::SliceEntry;

// 可压缩字节模式（LZ4/LZMA 都能压小，compressed_len < origin 不触发歧义）
std::string Pattern(std::uint64_t n) {
  std::string s;
  s.reserve(n);
  while (s.size() < n) {
    s += "0123456789ABCDEF";
  }
  s.resize(n);
  return s;
}

class ReadPathTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "read_path_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::string WriteRaw(const std::string& name, const std::string& bytes) {
    const std::string path = (dir_ / name).string();
    std::ofstream(path, std::ios::binary) << bytes;
    return path;
  }

  // 与 pipeline 写盘同源：逐片压缩 → 条目（compressed_offset 绝对偏移）→ SerializeHeader
  std::string WriteCompressed(const std::string& name, CompressLevel level,
                              const std::string& origin) {
    auto codec = compress::CodecFactory::Create(level);
    EXPECT_NE(codec, nullptr);
    std::vector<std::string> packed;
    std::vector<SliceEntry> entries;
    std::uint64_t data_off = compress::kFixedHeaderSize +
                             compress::kSliceEntrySize * ((origin.size() + compress::kDefaultSliceSize - 1) / compress::kDefaultSliceSize);
    for (std::uint64_t off = 0; off < origin.size(); off += compress::kDefaultSliceSize) {
      const std::size_t len = static_cast<std::size_t>(std::min<std::uint64_t>(compress::kDefaultSliceSize, origin.size() - off));
      std::vector<std::uint8_t> out(len + len / 8 + 1024);  // 足够大的上界缓冲
      std::size_t out_len = 0;
      EXPECT_EQ(codec->Compress(reinterpret_cast<const std::uint8_t*>(origin.data() + off), len,
                                out.data(), out.size(), &out_len),
                CompressErr::kOk);
      SliceEntry e{};
      e.compressed_offset = data_off;
      e.compressed_len = static_cast<std::uint32_t>(out_len);
      e.crc32 = butil::crc32c::Value(origin.data() + off, len);
      entries.push_back(e);
      packed.emplace_back(reinterpret_cast<const char*>(out.data()), out_len);
      data_off += out_len;
    }
    FileHeader h{};
    std::memcpy(h.magic, "CPS1", 4);
    h.format_version = compress::kFormatVersion;
    h.algorithm = level == CompressLevel::kDeep ? 1 : 0;
    h.slice_count = static_cast<std::uint32_t>(entries.size());
    h.origin_block_size = origin.size();
    h.compressed_len = data_off - (compress::kFixedHeaderSize + compress::kSliceEntrySize * entries.size());
    std::vector<std::uint8_t> head(compress::SerializedHeaderSize(entries.size()));
    std::size_t head_len = 0;
    EXPECT_EQ(compress::SerializeHeader(h, entries.data(), entries.size(), head.data(), head.size(), &head_len),
              CompressErr::kOk);
    const std::string path = (dir_ / name).string();
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head_len));
    for (const auto& p : packed) {
      ofs.write(p.data(), static_cast<std::streamsize>(p.size()));
    }
    return path;
  }

  std::string ReadAll(const std::string& path, std::uint64_t offset, std::uint64_t len) {
    std::string out;
    EXPECT_EQ(path_.Read(path, offset, len, &out), CompressErr::kOk);
    return out;
  }

  std::filesystem::path dir_;
  RemoteFileAccessor files_;
  BlockMetaView meta_;
  ReadPath path_{{&files_, &meta_}};
  static constexpr std::uint64_t k4M = compress::kDefaultSliceSize;
};

// ②：未压缩直通——任意窗口字节一致；EOF 截断与越界语义对齐 pread
TEST_F(ReadPathTest, RawPassthrough) {
  const std::string origin = Pattern(1024 * 1024 + 7);
  const std::string path = WriteRaw("raw.blk", origin);
  EXPECT_EQ(ReadAll(path, 0, origin.size()), origin);
  EXPECT_EQ(ReadAll(path, 1000, 500), origin.substr(1000, 500));
  EXPECT_EQ(ReadAll(path, origin.size() - 3, 100), origin.substr(origin.size() - 3));  // 截断
  EXPECT_EQ(ReadAll(path, origin.size(), 10), "");  // EOF
  EXPECT_EQ(ReadAll(path, origin.size() + 100, 10), "");  // 越界
  EXPECT_EQ(ReadAll(path, 0, 0), "");  // 零长
}

// ①：浅压块读回与原始数据完全一致（3 片：4M+4M+尾片）
TEST_F(ReadPathTest, ShallowReadMatchesOrigin) {
  const std::string origin = Pattern(9 * k4M + 123);
  const std::string path = WriteCompressed("shallow.blk", CompressLevel::kShallow, origin);
  EXPECT_EQ(ReadAll(path, 0, origin.size()), origin);
}

// ①：深压块同样一致（LZMA 分支）
TEST_F(ReadPathTest, DeepReadMatchesOrigin) {
  const std::string origin = Pattern(5 * k4M + 999);
  const std::string path = WriteCompressed("deep.blk", CompressLevel::kDeep, origin);
  EXPECT_EQ(ReadAll(path, 0, origin.size()), origin);
}

// ⑤：随机窗口按条目直达——跨片、片内、单片边界、尾片，全部字节一致
TEST_F(ReadPathTest, RandomWindowsHitEntriesDirectly) {
  const std::string origin = Pattern(3 * k4M + 5000);
  const std::string path = WriteCompressed("rand.blk", CompressLevel::kShallow, origin);
  EXPECT_EQ(ReadAll(path, 0, 100), origin.substr(0, 100));                 // 头
  EXPECT_EQ(ReadAll(path, k4M - 10, 20), origin.substr(k4M - 10, 20));     // 跨片 0/1
  EXPECT_EQ(ReadAll(path, k4M, 1), origin.substr(k4M, 1));                 // 片 1 首字节
  EXPECT_EQ(ReadAll(path, k4M - 1, 2), origin.substr(k4M - 1, 2));         // 跨界点
  EXPECT_EQ(ReadAll(path, 2 * k4M + 100, 3000), origin.substr(2 * k4M + 100, 3000));  // 尾片内
  EXPECT_EQ(ReadAll(path, 3 * k4M, 6000), origin.substr(3 * k4M));         // 尾片截断
}

// 命中即 Bump（m01768）：生块已压块一视同仁，逐次命中递增——在途任务止损的信号源
TEST_F(ReadPathTest, EveryHitBumpsVersion) {
  const std::string raw = WriteRaw("raw.blk", Pattern(100));
  const std::string comp = WriteCompressed("c.blk", CompressLevel::kShallow, Pattern(1000));
  EXPECT_EQ(meta_.Version(raw), 0u);
  ReadAll(raw, 0, 10);
  EXPECT_EQ(meta_.Version(raw), 1u);
  ReadAll(raw, 0, 10);
  EXPECT_EQ(meta_.Version(raw), 2u);
  ReadAll(comp, 0, 10);
  EXPECT_EQ(meta_.Version(comp), 1u);
}

// 损坏块不猜不解：魔数命中但头/条目是垃圾 → kInvalidArg，不抛异常
TEST_F(ReadPathTest, CorruptCompressedBlockRejected) {
  std::string garbage = "CPS1";
  garbage.append(300, '\x7f');
  const std::string path = WriteRaw("corrupt.blk", garbage);
  std::string out;
  EXPECT_NO_THROW(EXPECT_EQ(path_.Read(path, 0, 100, &out), CompressErr::kInvalidArg));
  EXPECT_TRUE(out.empty());
}

// 不存在的块：IO 失败返回 kIo 不抛（⑦ 异常内捕的读路径分支）
TEST_F(ReadPathTest, MissingBlockIsIoError) {
  std::string out;
  EXPECT_NO_THROW(EXPECT_EQ(path_.Read((dir_ / "nope.blk").string(), 0, 10, &out), CompressErr::kIo));
}

// out 为 nullptr：参数非法（noexcept 边界内不崩）
TEST_F(ReadPathTest, NullOutRejected) {
  const std::string path = WriteRaw("raw.blk", Pattern(10));
  EXPECT_EQ(path_.Read(path, 0, 10, nullptr), CompressErr::kInvalidArg);
}

// ④：解压并发闸门——单 permit 下，持闸期间并发压缩读 kBusy（不排队），
// 生块直通不受闸门影响；闸归还后读恢复。LZMA 深压块给持闸窗口（解压耗时 >> 轮询间隔）
TEST_F(ReadPathTest, PermitGateBusyRawBypassAndRelease) {
  const std::string origin(8 << 20, 'y');  // 8MB 高可压，LZMA 解压窗口 ~百 ms 级
  const std::string deep = WriteCompressed("gated.blk", CompressLevel::kDeep, origin);
  const std::string raw = WriteRaw("raw.blk", "plain");
  ReadPath gated{{&files_, &meta_, 1}};  // 单 permit

  std::atomic<bool> holder_done{false};
  CompressErr holder_rc = CompressErr::kInternal;
  std::thread holder([&] {
    std::string out;
    CompressErr rc;
    do {  // kBusy 重试是闸门契约的一部分：抢不到稍后再来
      rc = gated.Read(deep, 0, origin.size(), &out);
    } while (rc == CompressErr::kBusy && !holder_done);
    holder_rc = rc;
    holder_done = true;
  });

  bool saw_busy = false;
  bool raw_ok_while_held = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline && !holder_done && !saw_busy) {
    std::string out;
    const CompressErr rc = gated.Read(deep, 0, 64, &out);
    if (rc == CompressErr::kBusy) {
      saw_busy = true;  // kBusy ⟺ holder 正持闸（本线程此刻不持闸）
      EXPECT_EQ(gated.Read(raw, 0, 5, &out), CompressErr::kOk);  // 直通不闸
      raw_ok_while_held = true;
    }
  }
  holder.join();
  EXPECT_TRUE(saw_busy) << "解压持闸期间并发读应被 kBusy 拒绝";
  EXPECT_TRUE(raw_ok_while_held);
  EXPECT_EQ(holder_rc, CompressErr::kOk);

  std::string out;  // 闸已归还：读恢复
  ASSERT_EQ(gated.Read(deep, 0, 64, &out), CompressErr::kOk);
  EXPECT_EQ(out, origin.substr(0, 64));
}

// permits <1 按 1 钳制：不锁死、正常可读
TEST_F(ReadPathTest, ZeroPermitsClampToOne) {
  const std::string path = WriteCompressed("c.blk", CompressLevel::kShallow, "hello clamp");
  ReadPath zero{{&files_, &meta_, 0}};
  std::string out;
  ASSERT_EQ(zero.Read(path, 0, 5, &out), CompressErr::kOk);
  EXPECT_EQ(out, "hello");
}

}  // namespace