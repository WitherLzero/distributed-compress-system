// compress_pipeline_test —— 票 03 CP1：单块压缩管线端到端（浅压）。
// in-process 真 server（WorkerPool + CompressServiceImpl，真 codec）+ tmp 目录 mock 存储；
// 管线经 BrpcRpcAdapter 走真 RPC（attachment 传数据）。覆盖验收 ①②③：
//   1) 冷块经完整管线被压缩替换，文件头解析正确（16B 条目、compressed_offset 随机定位可读）
//   2) round-trip：压缩产物经 codec 解压与原数据字节一致
//   3) 膨胀块不回写，原数据保持不动（§5.4）；附：空缓存选点返回错误不崩溃
#include <gtest/gtest.h>
#include <brpc/server.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "compress/block_meta_view.h"
#include "compress/brpc_rpc_adapter.h"
#include "compress/codec.h"
#include "compress/compress_pipeline.h"
#include "compress/compressed_file_header.h"
#include "compress/remote_file_accessor.h"
#include "compress/rpc_adapter.h"
#include "compress/server_list_cache.h"
#include "compress_service_impl.h"
#include "worker_pool.h"

namespace {

using namespace compress;

std::string MakeCompressible(std::size_t bytes) {
  std::string s(bytes, '\0');
  for (std::size_t i = 0; i < bytes; ++i) s[i] = static_cast<char>('a' + i % 26);
  return s;
}

std::string MakeIncompressible(std::size_t bytes) {
  std::string s(bytes, '\0');
  std::mt19937 rng(42);
  for (auto& ch : s) ch = static_cast<char>(rng() & 0xff);
  return s;
}

std::string ReadFileBytes(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

class CompressPipelineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("pipeline_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter_++));
    std::filesystem::create_directories(dir_);
    pool_ = std::make_unique<WorkerPool>(2, 64, 60000);
    service_ = std::make_unique<CompressServiceImpl>(*pool_);
    ASSERT_EQ(server_.AddService(service_.get(), brpc::SERVER_DOESNT_OWN_SERVICE), 0);
    ASSERT_EQ(server_.Start(0, nullptr), 0);
    port_ = server_.listen_address().port;
  }

  void TearDown() override {
    pool_->Stop();
    server_.Stop(0);
    server_.Join();
    std::filesystem::remove_all(dir_);
  }

  std::string WriteBlock(const std::string& name, const std::string& content) {
    const std::string path = (dir_ / name).string();
    std::ofstream out(path, std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return path;
  }

  CompressPipeline::Deps MakeDeps(ServerListCache* cache, BlockMetaView* meta) {
    CompressPipeline::Deps deps;
    deps.cache = cache;
    deps.rpc = &adapter_;
    deps.files = &files_;
    deps.meta = meta;
    deps.min_saving_ratio = 0.10;
    return deps;
  }

  void FillCache(ServerListCache* cache) {
    cache->Replace({ServerEndpoint{"srv-1", "127.0.0.1", static_cast<std::uint32_t>(port_)}});
  }

  static std::string DecompressSlice(ICodec* codec, const char* data, std::size_t len,
                                     std::size_t origin_len) {
    std::vector<std::uint8_t> out(origin_len);
    std::size_t out_len = 0;
    EXPECT_EQ(codec->Decompress(reinterpret_cast<const std::uint8_t*>(data), len, out.data(),
                                out.size(), &out_len),
              CompressErr::kOk);
    EXPECT_EQ(out_len, origin_len);
    return std::string(reinterpret_cast<const char*>(out.data()), out_len);
  }

  std::filesystem::path dir_;
  int port_ = 0;
  std::unique_ptr<WorkerPool> pool_;
  std::unique_ptr<CompressServiceImpl> service_;
  brpc::Server server_;
  BrpcRpcAdapter adapter_{15000};
  RemoteFileAccessor files_;
  inline static int counter_ = 0;
};

// CP3 黑盒故障注入道具：可编程 RPC 错误脚本 + 调用内回调（在压缩中途「作案」——
// 删源文件 / Bump 版本 / 删块，全部不经生产代码接缝）
class FakeRpcAdapter : public IRpcAdapter {
 public:
  std::function<void(int)> hook;  // 第 idx 次调用前执行
  std::vector<RpcErr> script;     // 第 idx 次调用返回的错误；耗尽后正常压缩
  int calls = 0;

  RpcErr CallCompress(const std::string& server_addr,
                      const ::compress::system::CompressRequest& req, std::string_view payload,
                      ::compress::system::CompressResponse* resp,
                      std::string* resp_payload) noexcept override {
    (void)server_addr;
    (void)req;
    const int idx = calls++;
    if (hook) {
      hook(idx);
    }
    const RpcErr e = idx < static_cast<int>(script.size()) ? script[idx] : RpcErr::kOk;
    if (e != RpcErr::kOk) {
      return e;
    }
    auto codec = CodecFactory::Create(CompressLevel::kShallow);
    std::string out(payload.size() + payload.size() / 255 + 64, '\0');  // LZ4 bound
    std::size_t out_len = 0;
    if (codec == nullptr ||
        codec->Compress(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size(),
                        reinterpret_cast<std::uint8_t*>(out.data()), out.size(), &out_len) !=
            CompressErr::kOk) {
      return RpcErr::kOther;
    }
    resp->set_result(::compress::system::OK);
    resp->set_compressed_len(out_len);
    resp_payload->assign(out.data(), out_len);
    return RpcErr::kOk;
  }
};

// ①②：8MB 可压冷块（2 切片）经完整管线被压缩替换；文件头解析正确、
// compressed_offset 随机定位可读、逐切片解压与原数据字节一致
TEST_F(CompressPipelineTest, ShallowEndToEndReplacesBlock) {
  const std::string origin = MakeCompressible(8u << 20);
  const std::string path = WriteBlock("blk-0001", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow), CompressPipeline::Result::kReplaced);

  const std::string now = ReadFileBytes(path);
  ASSERT_GE(now.size(), kFixedHeaderSize);
  ASSERT_TRUE(LooksCompressed(reinterpret_cast<const std::uint8_t*>(now.data())));

  FileHeader header{};
  std::vector<SliceEntry> entries;
  ASSERT_EQ(ParseHeader(reinterpret_cast<const std::uint8_t*>(now.data()), now.size(), &header,
                        &entries),
            CompressErr::kOk);
  EXPECT_EQ(header.algorithm, 0);  // LZ4 浅压
  EXPECT_EQ(header.slice_count, 2u);
  EXPECT_EQ(header.origin_block_size, origin.size());
  ASSERT_EQ(entries.size(), 2u);
  // ADR-0006 布局：条目 0 偏移 = 数据区起点，条目链恒等式成立
  EXPECT_EQ(entries[0].compressed_offset, DataRegionOffset(2));
  EXPECT_EQ(ValidateEntryChain(entries), CompressErr::kOk);
  EXPECT_EQ(now.size(), DataRegionOffset(2) + header.compressed_len);

  // 随机定位可读：按条目 1 的 compressed_offset 直接 pread 第二切片并解压
  auto codec = CodecFactory::Create(CompressLevel::kShallow);
  ASSERT_NE(codec, nullptr);
  const std::string slice1 =
      DecompressSlice(codec.get(), now.data() + entries[1].compressed_offset,
                      entries[1].compressed_len, 4u << 20);
  EXPECT_EQ(slice1, origin.substr(4u << 20));

  // round-trip：两切片拼接还原整块
  const std::string slice0 =
      DecompressSlice(codec.get(), now.data() + entries[0].compressed_offset,
                      entries[0].compressed_len, 4u << 20);
  EXPECT_EQ(slice0 + slice1, origin);
}

// ③：不可压缩数据（随机字节）膨胀 → 不回写，原数据保持不动
TEST_F(CompressPipelineTest, IncompressibleKeepsOriginal) {
  const std::string origin = MakeIncompressible(4u << 20);
  const std::string path = WriteBlock("blk-0002", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow), CompressPipeline::Result::kNoGain);

  const std::string now = ReadFileBytes(path);
  EXPECT_EQ(now, origin);  // 字节级不动
  EXPECT_FALSE(LooksCompressed(reinterpret_cast<const std::uint8_t*>(now.data())));
}

// 选点空缓存：返回错误不崩溃，块文件不动
TEST_F(CompressPipelineTest, EmptyCacheReturnsNoServer) {
  const std::string origin = MakeCompressible(1u << 20);
  const std::string path = WriteBlock("blk-0003", origin);
  ServerListCache cache;  // 空
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow), CompressPipeline::Result::kNoServer);
  EXPECT_EQ(ReadFileBytes(path), origin);
}

// ⑥：深压分支——浅压块先本地解压还原原料，再 LZMA 深压；跨两次压缩 round-trip 还原最初数据
TEST_F(CompressPipelineTest, DeepCompressesShallowBlock) {
  const std::string origin = MakeCompressible(8u << 20);
  const std::string path = WriteBlock("blk-deep-1", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow),
            CompressPipeline::Result::kReplaced);
  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kDeep), CompressPipeline::Result::kReplaced);

  const std::string now = ReadFileBytes(path);
  FileHeader header{};
  std::vector<SliceEntry> entries;
  ASSERT_EQ(ParseHeader(reinterpret_cast<const std::uint8_t*>(now.data()), now.size(), &header,
                        &entries),
            CompressErr::kOk);
  EXPECT_EQ(header.algorithm, 1);  // LZMA 深压
  EXPECT_EQ(header.slice_count, 2u);
  EXPECT_EQ(header.origin_block_size, origin.size());
  ASSERT_EQ(ValidateEntryChain(entries), CompressErr::kOk);

  // 跨两次压缩 round-trip：LZMA 逐切片解压拼接 == 最初原始数据
  auto codec = CodecFactory::Create(CompressLevel::kDeep);
  ASSERT_NE(codec, nullptr);
  std::string restored;
  for (const auto& e : entries) {
    restored += DecompressSlice(codec.get(), now.data() + e.compressed_offset, e.compressed_len,
                                4u << 20);
  }
  EXPECT_EQ(restored, origin);
}

// 已是目标格式短路：深压块再请求深压 → kNoGain，文件字节不动
TEST_F(CompressPipelineTest, DeepOnAlreadyDeepIsNoop) {
  const std::string origin = MakeCompressible(2u << 20);
  const std::string path = WriteBlock("blk-deep-2", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kDeep), CompressPipeline::Result::kReplaced);
  const std::string deep_bytes = ReadFileBytes(path);
  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kDeep), CompressPipeline::Result::kNoGain);
  EXPECT_EQ(ReadFileBytes(path), deep_bytes);
}

// 生块直接深压（无浅压前置）：LZMA round-trip 还原
TEST_F(CompressPipelineTest, DeepOnRawBlock) {
  const std::string origin = MakeCompressible(2u << 20);
  const std::string path = WriteBlock("blk-deep-3", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kDeep), CompressPipeline::Result::kReplaced);

  const std::string now = ReadFileBytes(path);
  FileHeader header{};
  std::vector<SliceEntry> entries;
  ASSERT_EQ(ParseHeader(reinterpret_cast<const std::uint8_t*>(now.data()), now.size(), &header,
                        &entries),
            CompressErr::kOk);
  EXPECT_EQ(header.algorithm, 1);
  ASSERT_EQ(entries.size(), 1u);
  auto codec = CodecFactory::Create(CompressLevel::kDeep);
  ASSERT_NE(codec, nullptr);
  EXPECT_EQ(DecompressSlice(codec.get(), now.data() + entries[0].compressed_offset,
                            entries[0].compressed_len, origin.size()),
            origin);
}

// reviewer CP2 Challenge-1 回归：历史块用 8MB 步长切片（当前配置 4MB），
// 还原路径不得依赖全局 slice_size——深压后 round-trip 仍还原最初数据
TEST_F(CompressPipelineTest, DeepRestoresLegacyBlockWithDifferentSliceSize) {
  const std::string origin = MakeCompressible(10u << 20);  // 10MB：8MB + 2MB 两片
  constexpr std::size_t kLegacyStride = 8u << 20;

  // 手工构造「历史块」：8MB 步长浅压切片 + 自包含头
  auto codec = CodecFactory::Create(CompressLevel::kShallow);
  ASSERT_NE(codec, nullptr);
  std::vector<std::string> comps;
  for (std::size_t off = 0; off < origin.size(); off += kLegacyStride) {
    const std::size_t len = std::min(kLegacyStride, origin.size() - off);
    std::string comp(len * 2 + 1024, '\0');
    std::size_t comp_len = 0;
    ASSERT_EQ(codec->Compress(reinterpret_cast<const std::uint8_t*>(origin.data()) + off, len,
                              reinterpret_cast<std::uint8_t*>(comp.data()), comp.size(),
                              &comp_len),
              CompressErr::kOk);
    comps.emplace_back(comp.data(), comp_len);
  }
  FileHeader legacy{};
  std::memcpy(legacy.magic, "CPS1", 4);
  legacy.format_version = kFormatVersion;
  legacy.algorithm = 0;  // LZ4
  legacy.slice_count = static_cast<std::uint32_t>(comps.size());
  legacy.origin_block_size = origin.size();
  std::vector<SliceEntry> entries(comps.size());
  std::uint64_t chain = DataRegionOffset(legacy.slice_count);
  std::uint64_t total = 0;
  for (std::size_t i = 0; i < comps.size(); ++i) {
    entries[i].compressed_offset = chain;
    entries[i].compressed_len = static_cast<std::uint32_t>(comps[i].size());
    entries[i].crc32 = 0;  // 本用例不校验 crc
    chain += comps[i].size();
    total += comps[i].size();
  }
  legacy.compressed_len = total;
  const std::string path = (dir_ / "blk-legacy").string();
  {
    std::vector<std::uint8_t> hdr_buf(SerializedHeaderSize(legacy.slice_count));
    std::size_t hdr_len = 0;
    ASSERT_EQ(SerializeHeader(legacy, entries.data(), legacy.slice_count, hdr_buf.data(),
                              hdr_buf.size(), &hdr_len),
              CompressErr::kOk);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(hdr_buf.data()),
              static_cast<std::streamsize>(hdr_len));
    for (const auto& c : comps) out.write(c.data(), static_cast<std::streamsize>(c.size()));
  }

  // 当前配置 4MB 的管线深压这块 8MB 步长的历史块
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  CompressPipeline pipe(MakeDeps(&cache, &meta));
  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kDeep), CompressPipeline::Result::kReplaced);

  // LZMA round-trip 还原最初 10MB
  const std::string now = ReadFileBytes(path);
  FileHeader header{};
  std::vector<SliceEntry> out_entries;
  ASSERT_EQ(ParseHeader(reinterpret_cast<const std::uint8_t*>(now.data()), now.size(), &header,
                        &out_entries),
            CompressErr::kOk);
  EXPECT_EQ(header.algorithm, 1);
  EXPECT_EQ(header.origin_block_size, origin.size());
  auto lzma = CodecFactory::Create(CompressLevel::kDeep);
  ASSERT_NE(lzma, nullptr);
  std::string restored;
  for (const auto& e : out_entries) {
    restored += DecompressSlice(lzma.get(), now.data() + e.compressed_offset, e.compressed_len,
                                std::min<std::size_t>(4u << 20, origin.size() - restored.size()));
  }
  EXPECT_EQ(restored, origin);
}


// ④：ELIMIT 失败后退避重选重试成功；首次 RPC 时源文件被删仍成功 =
// 重试复用内存 buffer，原始数据未发生二次读取（§3.1.4/§5.3）
TEST_F(CompressPipelineTest, RetryAfterElimitSucceedsWithoutReread) {
  const std::string origin = MakeCompressible(4u << 20);
  const std::string path = WriteBlock("blk-retry", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  FakeRpcAdapter fake;
  fake.script = {RpcErr::kLimited};
  fake.hook = [&](int idx) {
    if (idx == 0) std::filesystem::remove(path);  // 首次 RPC 时删掉源文件
  };
  auto deps = MakeDeps(&cache, &meta);
  deps.rpc = &fake;
  deps.backoff_ms = 1;
  CompressPipeline pipe(deps);

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow), CompressPipeline::Result::kReplaced);
  EXPECT_EQ(fake.calls, 2);  // 首发 ELIMIT + 重试成功

  // round-trip：重试产物可还原最初数据
  const std::string now = ReadFileBytes(path);
  FileHeader header{};
  std::vector<SliceEntry> entries;
  ASSERT_EQ(ParseHeader(reinterpret_cast<const std::uint8_t*>(now.data()), now.size(), &header,
                        &entries),
            CompressErr::kOk);
  auto codec = CodecFactory::Create(CompressLevel::kShallow);
  ASSERT_NE(codec, nullptr);
  EXPECT_EQ(DecompressSlice(codec.get(), now.data() + entries[0].compressed_offset,
                            entries[0].compressed_len, origin.size()),
            origin);
}

// ④：重试耗尽（连续超时）→ kRpcFailed，块保持原样
TEST_F(CompressPipelineTest, RetryExhaustedReturnsRpcFailed) {
  const std::string origin = MakeCompressible(4u << 20);
  const std::string path = WriteBlock("blk-exhaust", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  FakeRpcAdapter fake;
  fake.script = {RpcErr::kTimeout, RpcErr::kTimeout, RpcErr::kTimeout};
  auto deps = MakeDeps(&cache, &meta);
  deps.rpc = &fake;
  deps.backoff_ms = 1;
  CompressPipeline pipe(deps);

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow),
            CompressPipeline::Result::kRpcFailed);
  EXPECT_EQ(fake.calls, 3);  // max_attempts 上限
  EXPECT_EQ(ReadFileBytes(path), origin);
}

// ⑤：压缩中途块被读（版本 Bump）→ 切片边界止损：任务取消、第二片不再请求、
// 原块字节不动、无 temp 残留（取消发生在 temp 创建前）
TEST_F(CompressPipelineTest, VersionBumpMidFlightCancels) {
  const std::string origin = MakeCompressible(8u << 20);  // 2 切片
  const std::string path = WriteBlock("blk-bump", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  FakeRpcAdapter fake;
  fake.hook = [&](int idx) {
    if (idx == 0) meta.Bump(path);  // 第一片在途时被读
  };
  auto deps = MakeDeps(&cache, &meta);
  deps.rpc = &fake;
  deps.backoff_ms = 1;
  CompressPipeline pipe(deps);

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow), CompressPipeline::Result::kCancelled);
  EXPECT_EQ(fake.calls, 1);  // 止损点在切片边界：第二片从未发出
  EXPECT_EQ(ReadFileBytes(path), origin);
  EXPECT_FALSE(std::filesystem::exists(dir_ / ".tmp"));
}

// ⑤：压缩中途块被删除（墓碑）→ 取消且已删块不复活（rename 未执行）；
// 无墓碑时 Version 返回 0 == version0，rename 会把 temp 改成已删路径 = 复活
TEST_F(CompressPipelineTest, BlockRemovedMidFlightCancelsNoResurrect) {
  const std::string origin = MakeCompressible(4u << 20);
  const std::string path = WriteBlock("blk-removed", origin);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  FakeRpcAdapter fake;
  fake.hook = [&](int idx) {
    if (idx == 0) {
      std::filesystem::remove(path);  // 宿主删块
      meta.Remove(path);              // 看板立墓碑
    }
  };
  auto deps = MakeDeps(&cache, &meta);
  deps.rpc = &fake;
  deps.backoff_ms = 1;
  CompressPipeline pipe(deps);

  ASSERT_EQ(pipe.ProcessOne(path, CompressLevel::kShallow), CompressPipeline::Result::kCancelled);
  EXPECT_EQ(fake.calls, 1);
  EXPECT_FALSE(std::filesystem::exists(path));  // 已删块未复活
  EXPECT_FALSE(std::filesystem::exists(dir_ / ".tmp"));
}


// ⑦：IO 失败分支不抛异常——读不存在路径返回 kIoError 而非抛出
TEST_F(CompressPipelineTest, IoFailureReturnsErrorNotThrow) {
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  auto deps = MakeDeps(&cache, &meta);
  CompressPipeline pipe(deps);
  CompressPipeline::Result r = CompressPipeline::Result::kInternal;  // 占位，EXPECT_NO_THROW 内覆写
  EXPECT_NO_THROW(r = pipe.ProcessOne((dir_ / "no-such-block").string(),
                                       CompressLevel::kShallow));
  EXPECT_EQ(r, CompressPipeline::Result::kIoError);
}

// ⑦：codec/格式失败分支不抛异常——CPS1 魔数 + 垃圾头的损坏压缩块走深压，
// 1.5 还原步 ParseHeader 失败：返回 kIoError、不抛出、原文件字节不动
TEST_F(CompressPipelineTest, CorruptCompressedBlockDeepReturnsIoErrorNotThrow) {
  std::string garbage(kFixedHeaderSize, '\0');
  std::memcpy(garbage.data(), "CPS1", 4);  // 魔数命中 LooksCompressed，头是垃圾
  const std::string path = WriteBlock("blk-corrupt", garbage);
  ServerListCache cache;
  FillCache(&cache);
  BlockMetaView meta;
  auto deps = MakeDeps(&cache, &meta);
  CompressPipeline pipe(deps);
  CompressPipeline::Result r = CompressPipeline::Result::kInternal;  // 占位，EXPECT_NO_THROW 内覆写
  EXPECT_NO_THROW(r = pipe.ProcessOne(path, CompressLevel::kDeep));
  EXPECT_EQ(r, CompressPipeline::Result::kIoError);
  EXPECT_EQ(ReadFileBytes(path), garbage);  // 原块未动
}

}  // namespace
