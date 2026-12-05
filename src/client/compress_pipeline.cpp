#include "compress/compress_pipeline.h"

#include <butil/crc32c.h>

#include <cstring>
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

}  // namespace

CompressPipeline::Result CompressPipeline::ProcessOne(const std::string& block_path) noexcept {
  // noexcept 边界铁壳软心（§6.2.3 ①）：Impl 内的 string/vector 分配可能抛 bad_alloc，
  // 外壳统一捕获转 kInternal，绝不 terminate
  try {
    return ProcessOneImpl(block_path);
  } catch (...) {
    return Result::kInternal;
  }
}

CompressPipeline::Result CompressPipeline::ProcessOneImpl(const std::string& block_path) {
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
  const std::uint64_t version0 = deps_.meta->Version(block_path);

  // 2. 随机选点（缓存空 = master 未就绪/实例全灭，不崩溃）
  ServerEndpoint ep;
  if (!deps_.cache->Pick(&ep)) {
    return Result::kNoServer;
  }
  const std::string addr = ep.ip + ":" + std::to_string(ep.port);

  // 3. 逐切片串行 RPC：取消止损点在切片边界，内存 = 块 + 1 在途切片
  const std::size_t n = static_cast<std::size_t>((size + deps_.slice_size - 1) / deps_.slice_size);
  std::vector<SliceEntry> entries(n);
  std::vector<std::string> chunks(n);
  std::uint64_t total_comp = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint64_t off = i * deps_.slice_size;
    const std::size_t len =
        static_cast<std::size_t>(deps_.slice_size < size - off ? deps_.slice_size : size - off);
    ::compress::system::CompressRequest req;
    req.set_data_id(block_path);
    req.set_origin_len(len);
    req.set_level(::compress::system::SHALLOW);  // 深压分支 CP2
    req.set_version(version0);
    ::compress::system::CompressResponse resp;
    std::string comp;
    const RpcErr e = deps_.rpc->CallCompress(addr, req, std::string_view(origin).substr(off, len),
                                             &resp, &comp);
    // 防腐：len 与附件实际大小不一致按失败处理
    if (e != RpcErr::kOk || resp.result() != ::compress::system::OK ||
        comp.size() != resp.compressed_len()) {
      return Result::kRpcFailed;  // 退避重选策略在调用方（CP3 接线）
    }
    entries[i].compressed_len = static_cast<std::uint32_t>(comp.size());
    entries[i].crc32 = butil::crc32c::Value(origin.data() + off, len);
    total_comp += comp.size();
    chunks[i] = std::move(comp);
    // 每收齐一个切片比对一次版本号：变更即止损（已收切片随栈析构丢弃，§3.1.4）
    if (deps_.meta->Version(block_path) != version0) {
      return Result::kCancelled;
    }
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
  header.algorithm = static_cast<std::uint8_t>(CompressLevel::kShallow);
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
    auto codec = CodecFactory::Create(CompressLevel::kShallow);
    if (codec == nullptr) {
      break;
    }
    verified = true;
    for (std::size_t i = 0; verified && i < n; ++i) {
      const std::uint64_t off = i * deps_.slice_size;
      const std::size_t len =
          static_cast<std::size_t>(deps_.slice_size < size - off ? deps_.slice_size : size - off);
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
    replacer.Abort();
    return Result::kCancelled;
  }
  if (replacer.Commit() != CompressErr::kOk) {
    return Result::kIoError;
  }
  return Result::kReplaced;
}

}  // namespace compress
