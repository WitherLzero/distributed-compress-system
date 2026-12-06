#include "compress/read_path.h"

#include <butil/crc32c.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "compress/block_meta_view.h"
#include "compress/codec.h"
#include "compress/compressed_file_header.h"
#include "compress/remote_file_accessor.h"

namespace compress {

CompressErr ReadPath::Read(const std::string& block_path, std::uint64_t offset,
                           std::uint64_t len, std::string* out) noexcept {
  try {
    return ReadImpl(block_path, offset, len, out);
  } catch (...) {
    return CompressErr::kInternal;  // 铁壳软心（同 pipeline 纪律）
  }
}

CompressErr ReadPath::ReadImpl(const std::string& block_path, std::uint64_t offset,
                               std::uint64_t len, std::string* out) {
  if (out == nullptr) {
    return CompressErr::kInvalidArg;
  }
  out->clear();
  std::uint64_t file_size = 0;
  if (deps_.files->FileSize(block_path, &file_size) != CompressErr::kOk) {
    return CompressErr::kIo;
  }
  if (len == 0) {
    return CompressErr::kOk;  // 零长读：空
  }
  // 注意：此处不得用物理 file_size 做 EOF 判定——已压块的逻辑视图是
  // origin_block_size（可能远大于物理大小），物理 EOF 检查只属于生块直通分支

  // 单次 IO 读头部预算判态（§7.1，与 DetectState 同款）：头+条目 ≤ 4KB（ADR-0006）
  char head[kHeaderBudgetBytes];
  std::size_t head_len = 0;
  const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(file_size, sizeof(head)));
  if (deps_.files->Pread(block_path, 0, head, want, &head_len) != CompressErr::kOk) {
    return CompressErr::kIo;
  }

  if (head_len < 4 || !LooksCompressed(reinterpret_cast<const std::uint8_t*>(head))) {
    // 未压缩直通：无解压开销（验收②），但命中仍 Bump——在途任务压的正是生块。
    // 物理 EOF 截断对齐 pread（生块的逻辑视图 == 物理文件）
    if (offset >= file_size) {
      return CompressErr::kOk;
    }
    deps_.meta->Bump(block_path);
    std::size_t got = 0;
    const std::uint64_t avail = file_size - offset;
    const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(len, avail));
    out->resize(n);
    if (deps_.files->Pread(block_path, offset, out->data(), n, &got) != CompressErr::kOk) {
      out->clear();
      return CompressErr::kIo;
    }
    out->resize(got);
    return CompressErr::kOk;
  }

  // 已压缩：命中即 Bump——先于定位/解压/返回（m01768：等返回再 Bump，在途任务
  // 可能已多发数片甚至通过 rename 前校验，白做功从「一片」放大到「整块」）
  deps_.meta->Bump(block_path);

  FileHeader header{};
  std::vector<SliceEntry> entries;
  if (ParseHeader(reinterpret_cast<const std::uint8_t*>(head), head_len, &header, &entries) !=
          CompressErr::kOk ||
      ValidateEntryChain(entries) != CompressErr::kOk) {
    return CompressErr::kInvalidArg;  // 魔数命中但头/条目损坏：不猜、不部分解压
  }
  // 逻辑视图以 origin_block_size 为准：offset 越界按 pread 语义截断
  if (offset >= header.origin_block_size) {
    return CompressErr::kOk;
  }
  const std::uint64_t clamped = std::min<std::uint64_t>(len, header.origin_block_size - offset);

  auto codec = CodecFactory::Create(header.algorithm == 1 ? CompressLevel::kDeep
                                                          : CompressLevel::kShallow);
  if (codec == nullptr) {
    return CompressErr::kInternal;
  }

  // 随机定位（验收⑤）：片号 = offset / kDefaultSliceSize，条目 compressed_offset 直达，
  // 无前缀和遍历；只解压被窗口覆盖的片。
  // 成本语义（reviewer CP1 Challenge-1，学员拍板 m01837）：单片全解——窗口盖到的片整片
  // 解压再裁窗口，浪费上界 = 每窗口一片（4MB CPU + 4MB 缓冲）；小窗口高放大是否优化
  // （子片 seek / 解压块缓存）待 issue 06 实测宿主窗口分布后裁定，当前不改 codec 契约
  const std::uint64_t first = offset / kDefaultSliceSize;
  const std::uint64_t last = (offset + clamped - 1) / kDefaultSliceSize;
  for (std::uint64_t i = first; i <= last; ++i) {
    const SliceEntry& e = entries[static_cast<std::size_t>(i)];
    std::string packed(e.compressed_len, '\0');
    std::size_t got = 0;
    if (deps_.files->Pread(block_path, e.compressed_offset, packed.data(), packed.size(), &got) !=
            CompressErr::kOk ||
        got != e.compressed_len) {
      return CompressErr::kIo;
    }
    const std::uint64_t slice_origin =
        std::min<std::uint64_t>(kDefaultSliceSize, header.origin_block_size - i * kDefaultSliceSize);
    std::string plain(slice_origin, '\0');
    std::size_t plain_len = 0;
    if (codec->Decompress(reinterpret_cast<const std::uint8_t*>(packed.data()), packed.size(),
                          reinterpret_cast<std::uint8_t*>(plain.data()), plain.size(),
                          &plain_len) != CompressErr::kOk ||
        plain_len != slice_origin ||
        butil::crc32c::Value(plain.data(), plain_len) != e.crc32) {
      return CompressErr::kInvalidArg;  // 解压长度/CRC 不符：数据损坏，不返回可疑字节
    }
    const std::uint64_t slice_begin = i * kDefaultSliceSize;
    const std::uint64_t win_begin = std::max(offset, slice_begin);
    const std::uint64_t win_end = std::min(offset + clamped, slice_begin + plain_len);
    out->append(plain, static_cast<std::size_t>(win_begin - slice_begin),
                static_cast<std::size_t>(win_end - win_begin));
  }
  return CompressErr::kOk;
}

}  // namespace compress