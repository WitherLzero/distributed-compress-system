// 三态判定与状态探测实现（票 04 CP1）；扫描线程本体 CP2 填肉。
#include "compress/cold_scanner.h"

#include <vector>

#include "compress/compressed_file_header.h"
#include "compress/remote_file_accessor.h"

namespace compress {

Candidate ClassifyBlock(std::uint64_t age_sec, BlockState state, std::uint64_t shallow_after_sec,
                        std::uint64_t deep_after_sec) noexcept {
  if (state == BlockState::kRaw && age_sec >= shallow_after_sec) {
    return Candidate::kShallow;
  }
  if (state == BlockState::kShallow && age_sec >= deep_after_sec) {
    return Candidate::kDeep;
  }
  return Candidate::kNone;
}

BlockState DetectState(RemoteFileAccessor* files, const std::string& path) noexcept {
  // 单次 IO 读满头部预算（§7.1）：头 + 条目合计 ≤ 4KB 由 ADR-0006 容量预算保证，
  // 只读定长 128B 会让 ParseHeader 因缺条目区返回 kBufSmall（误判损坏）
  char buf[kHeaderBudgetBytes];
  std::size_t got = 0;
  if (files->Pread(path, 0, buf, sizeof(buf), &got) != CompressErr::kOk) {
    return BlockState::kDeep;  // IO 失败：本轮不碰，下轮重判
  }
  if (got < 4 || !LooksCompressed(reinterpret_cast<const std::uint8_t*>(buf))) {
    return BlockState::kRaw;
  }
  FileHeader header{};
  std::vector<SliceEntry> entries;
  if (ParseHeader(reinterpret_cast<const std::uint8_t*>(buf), got, &header, &entries) !=
      CompressErr::kOk) {
    return BlockState::kDeep;  // 头损坏：冻结不碰（见头注释）
  }
  return header.algorithm == 1 ? BlockState::kDeep : BlockState::kShallow;
}

BlockState DetectStateCached(RemoteFileAccessor* files, BlockStateCache* cache,
                             const BlockMeta& meta) {
  const auto it = cache->find(meta.path);
  if (it != cache->end() && it->second.mtime_sec == meta.mtime_sec) {
    return it->second.state;  // 指纹未变：上次结论仍成立，零 IO
  }
  const BlockState state = DetectState(files, meta.path);
  (*cache)[meta.path] = BlockStateCacheEntry{meta.mtime_sec, state};
  return state;
}

void PruneStateCache(BlockStateCache* cache, const std::vector<BlockMeta>& snapshot) {
  std::unordered_map<std::string, char> alive;
  alive.reserve(snapshot.size());
  for (const BlockMeta& m : snapshot) {
    alive.emplace(m.path, 0);
  }
  for (auto it = cache->begin(); it != cache->end();) {
    it = alive.count(it->first) > 0 ? std::next(it) : cache->erase(it);
  }
}

}  // namespace compress
