#include "compress/compress_pipeline.h"

#include <butil/crc32c.h>

#include <butil/logging.h>  // butil 日志：与 brpc 同体，避开系统 glog 双 -v 注册冲突（票 05 欠账）

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include "compress/atomic_replacer.h"
#include "compress/block_meta_view.h"
#include "compress/codec.h"
#include "compress/rpc_adapter.h"
#include "compress/compressed_file_header.h"
#include "compress/remote_file_accessor.h"
#include "compress/server_list_cache.h"
#include "compress_service.pb.h"  // 防腐层内侧：pb 类型只出现在 .cpp

namespace compress {
namespace {

// pwrite 循环写满：短写/中断重试，失败即 kIo
CompressErr WriteAllFd(int fd, const void* data, std::size_t len, std::uint64_t offset) noexcept {
  const char* p = static_cast<const char*>(data);
  std::size_t done = 0;
  while (done < len) {
    const ssize_t n = ::pwrite(fd, p + done, len - done, static_cast<off_t>(offset + done));
    if (n <= 0) {
      return CompressErr::kIo;
    }
    done += static_cast<std::size_t>(n);
  }
  return CompressErr::kOk;
}

CompressErr ReadAllFd(int fd, void* buf, std::size_t len, std::uint64_t offset) noexcept {
  char* p = static_cast<char*>(buf);
  std::size_t done = 0;
  while (done < len) {
    const ssize_t n = ::pread(fd, p + done, len - done, static_cast<off_t>(offset + done));
    if (n <= 0) {
      return CompressErr::kIo;
    }
    done += static_cast<std::size_t>(n);
  }
  return CompressErr::kOk;
}

constexpr std::uint32_t kMaxBackoffMs = 2000;  // 退避封顶（§5.3）

}  // namespace

CompressPipeline::Result CompressPipeline::ProcessOne(const std::string& block_path,
                                                      CompressLevel level) noexcept {
  // noexcept 边界铁壳软心（§6.2.3 ①）：Impl 内的 string/vector 分配可能抛 bad_alloc，
  // 外壳统一捕获转 kInternal，绝不 terminate
  try {
    return ProcessOneImpl(block_path, level);
  } catch (...) {
    return Result::kInternal;
  }
}

CompressPipeline::Result CompressPipeline::ProcessOneImpl(const std::string& block_path,
                                                          CompressLevel level) {
  // 1. 读原始数据一次留内存（§3.1.4：重试复用该 buffer，不得重读）
  std::uint64_t size = 0;
  if (deps_.files->FileSize(block_path, &size) != CompressErr::kOk) {
    return Result::kIoError;
  }
  if (size == 0) {
    return Result::kNoGain;  // 空块无压缩意义
  }
  std::string origin(size, '\0');
  {
    std::size_t got = 0;
    if (deps_.files->Pread(block_path, 0, origin.data(), origin.size(), &got) !=
            CompressErr::kOk ||
        got != size) {
      return Result::kIoError;
    }
  }
  // 1.5 深压前置（票 03 CP2）：块已是压缩格式时先本地解压还原原料——server 只接受
  // 原始数据；已是目标格式的块短路返回（不重复压缩）
  if (LooksCompressed(reinterpret_cast<const std::uint8_t*>(origin.data()))) {
    FileHeader cur{};
    std::vector<SliceEntry> cur_entries;
    if (ParseHeader(reinterpret_cast<const std::uint8_t*>(origin.data()), origin.size(), &cur,
                    &cur_entries) != CompressErr::kOk ||
        ValidateEntryChain(cur_entries) != CompressErr::kOk) {
      return Result::kIoError;  // 压缩块头部损坏：不碰，原样保留
    }
    if (cur.algorithm == static_cast<std::uint8_t>(level)) {
      return Result::kNoGain;  // 已是目标格式
    }
    auto dec = CodecFactory::Create(static_cast<CompressLevel>(cur.algorithm));
    if (dec == nullptr) {
      return Result::kInternal;
    }
    // 顺序累加还原（reviewer CP2 Challenge-1）：不依赖全局 slice_size——切片按序连续
    // 平铺是格式定义（ADR-0006），落点=前一片实际终点，长度由解码器报告，总量自洽校验兜底
    std::string raw(cur.origin_block_size, '\0');
    std::size_t woff = 0;
    for (std::size_t i = 0; i < cur_entries.size(); ++i) {
      if (woff >= raw.size()) {
        return Result::kIoError;  // 条目链超出声明总原长：不碰
      }
      std::size_t got = 0;
      if (dec->Decompress(reinterpret_cast<const std::uint8_t*>(origin.data()) +
                              cur_entries[i].compressed_offset,
                          cur_entries[i].compressed_len,
                          reinterpret_cast<std::uint8_t*>(raw.data()) + woff, raw.size() - woff,
                          &got) != CompressErr::kOk) {
        return Result::kIoError;  // 解压还原失败：不碰原块
      }
      woff += got;
    }
    if (woff != raw.size()) {
      return Result::kIoError;  // 还原总量与头部声明不符：不碰
    }
    origin = std::move(raw);
    size = origin.size();
  }

  const std::uint64_t version0 = deps_.meta->Version(block_path);

  // 2+3. 选点 + 逐切片串行 RPC（§3.1.3）；RPC 失败退避重选重试（§5.3）——
  // 原料 buffer 全程复用，任何重试不得二次读盘（§3.1.4）
  // PR#4 review Sp3：切片定长钉死 kDefaultSliceSize——Deps 可配字段已删（写出读不回的双源真值地雷）；
  // 格式真要变切片属版本升级，不是运行时旋钮
  const std::size_t n =
      static_cast<std::size_t>((size + kDefaultSliceSize - 1) / kDefaultSliceSize);
  std::vector<SliceEntry> entries(n);
  std::vector<std::string> chunks(n);
  std::uint64_t total_comp = 0;
  bool all_ok = false;
  std::uint32_t backoff = deps_.backoff_ms;
  for (int attempt = 0; attempt < deps_.max_attempts && !all_ok; ++attempt) {
    if (attempt > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
      backoff = std::min(backoff * 2, kMaxBackoffMs);
    }
    ServerEndpoint ep;
    if (!deps_.cache->Pick(&ep)) {
      return Result::kNoServer;  // 缓存空 = master 未就绪/实例全灭，不崩溃
    }
    const std::string addr = ep.ip + ":" + std::to_string(ep.port);
    total_comp = 0;  // 本轮重新累计（上轮可能有在途切片残骸）
    bool round_ok = true;
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint64_t off = i * kDefaultSliceSize;
      const std::size_t len =
          static_cast<std::size_t>(kDefaultSliceSize < size - off ? kDefaultSliceSize : size - off);
      ::compress::system::CompressRequest req;
      req.set_data_id(block_path);
      req.set_origin_len(len);
      req.set_level(level == CompressLevel::kShallow ? ::compress::system::SHALLOW
                                                     : ::compress::system::DEEP);
      req.set_version(version0);
      ::compress::system::CompressResponse resp;
      std::string comp;
      const RpcErr e =
          deps_.rpc->CallCompress(addr, req, std::string_view(origin).substr(off, len), &resp,
                                  &comp);
      // 防腐：len 与附件实际大小不一致按失败处理
      if (e != RpcErr::kOk || resp.result() != ::compress::system::OK ||
          comp.size() != resp.compressed_len()) {
        LOG(WARNING) << "compress slice rpc failed, block=" << block_path << " slice=" << i
                     << " attempt=" << attempt << " addr=" << addr;
        round_ok = false;
        break;
      }
      entries[i].compressed_len = static_cast<std::uint32_t>(comp.size());
      entries[i].crc32 = butil::crc32c::Value(origin.data() + off, len);
      total_comp += comp.size();
      chunks[i] = std::move(comp);
      // 每收齐一个切片比对一次版本号：变更即止损（已收切片随栈析构丢弃，§3.1.4）
      if (deps_.meta->Version(block_path) != version0) {
        LOG(WARNING) << "compress cancelled by version change, block=" << block_path
                     << " slice=" << i;
        return Result::kCancelled;
      }
    }
    all_ok = round_ok;
  }
  if (!all_ok) {
    return Result::kRpcFailed;  // 重试耗尽：原料 buffer 随栈析构，块保持原样
  }

  // 4. 收益校验（§5.4）：按落盘总字节（头 + 数据区）算整块节省率
  const std::uint64_t hdr_size = SerializedHeaderSize(static_cast<std::uint32_t>(n));
  const double saving = 1.0 - static_cast<double>(hdr_size + total_comp) / size;
  if (saving < deps_.min_saving_ratio) {
    return Result::kNoGain;  // 膨胀或收益不足：保留原数据不回写
  }

  // 5. 构造自包含文件头（ADR-0006：16B 条目存 compressed_offset）+ 写 temp
  FileHeader header{};
  std::memcpy(header.magic, "CPS1", 4);
  header.format_version = kFormatVersion;
  header.algorithm = static_cast<std::uint8_t>(level);
  header.slice_count = static_cast<std::uint32_t>(n);
  header.origin_block_size = size;
  header.compressed_len = total_comp;
  std::uint64_t chain = DataRegionOffset(static_cast<std::uint32_t>(n));
  for (std::size_t i = 0; i < n; ++i) {
    entries[i].compressed_offset = chain;
    chain += entries[i].compressed_len;
  }
  std::vector<std::uint8_t> hdr_buf(hdr_size);
  std::size_t hdr_len = 0;
  if (SerializeHeader(header, entries.data(), static_cast<std::uint32_t>(n), hdr_buf.data(),
                      hdr_buf.size(), &hdr_len) != CompressErr::kOk) {
    return Result::kVerifyFailed;  // 序列化失败 = 内部不一致（前提满足时不发生）
  }

  AtomicReplacer replacer(block_path, deps_.temp_dir);
  if (replacer.Open() != CompressErr::kOk) {
    return Result::kIoError;
  }
  std::uint64_t woff = 0;
  bool io_ok = WriteAllFd(replacer.Fd(), hdr_buf.data(), hdr_len, woff) == CompressErr::kOk;
  woff += hdr_len;
  for (std::size_t i = 0; io_ok && i < n; ++i) {
    io_ok = WriteAllFd(replacer.Fd(), chunks[i].data(), chunks[i].size(), woff) == CompressErr::kOk;
    woff += chunks[i].size();
  }
  if (!io_ok) {
    replacer.Abort();
    return Result::kIoError;
  }

  // 6. rename 前整文件读回校验无损（temp 即最终字节的彩排）
  const std::uint64_t total_len = hdr_size + total_comp;
  std::string back(total_len, '\0');
  if (ReadAllFd(replacer.Fd(), back.data(), back.size(), 0) != CompressErr::kOk) {
    replacer.Abort();
    return Result::kIoError;
  }
  bool verified = false;
  do {
    FileHeader ph{};
    std::vector<SliceEntry> pe;
    if (ParseHeader(reinterpret_cast<const std::uint8_t*>(back.data()), back.size(), &ph, &pe) !=
        CompressErr::kOk) {
      break;
    }
    if (ValidateEntryChain(pe) != CompressErr::kOk || ph.origin_block_size != size) {
      break;
    }
    auto codec = CodecFactory::Create(level);
    if (codec == nullptr) {
      break;
    }
    verified = true;
    for (std::size_t i = 0; verified && i < n; ++i) {
      const std::uint64_t off = i * kDefaultSliceSize;
      const std::size_t len =
          static_cast<std::size_t>(kDefaultSliceSize < size - off ? kDefaultSliceSize : size - off);
      std::vector<std::uint8_t> out(len);
      std::size_t out_len = 0;
      if (codec->Decompress(reinterpret_cast<const std::uint8_t*>(back.data()) +
                                pe[i].compressed_offset,
                            pe[i].compressed_len, out.data(), out.size(), &out_len) !=
              CompressErr::kOk ||
          out_len != len || std::memcmp(out.data(), origin.data() + off, len) != 0 ||
          butil::crc32c::Value(origin.data() + off, len) != pe[i].crc32) {
        verified = false;
      }
    }
  } while (false);
  if (!verified) {
    replacer.Abort();
    return Result::kVerifyFailed;
  }

  // 7. 回写前二次版本校验（同一机制覆盖块被删除，§3.1.4），通过才 rename
  if (deps_.meta->Version(block_path) != version0) {
    LOG(WARNING) << "compress cancelled by version change before rename, block=" << block_path;
    replacer.Abort();
    return Result::kCancelled;
  }
  if (replacer.Commit() != CompressErr::kOk) {
    return Result::kIoError;
  }
  return Result::kReplaced;
}

}  // namespace compress
