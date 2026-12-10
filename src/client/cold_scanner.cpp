// 三态判定与状态探测实现（票 04 CP1）；扫描线程本体 CP2 填肉。
#include "compress/cold_scanner.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <vector>

#include "compress/compress_task_queue.h"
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

// ---- 扫描线程本体（票 04 CP2） ----

void ColdScanner::Init(IBlockCatalog* catalog, CompressTaskQueue* queue,
                       RemoteFileAccessor* files, const ClientOptions& opts) {
  catalog_ = catalog;
  queue_ = queue;
  files_ = files;
  shallow_after_sec_ = opts.cold_shallow_age_sec;
  deep_after_sec_ = opts.cold_deep_age_sec;
  interval_sec_ = opts.scan_interval_sec;
}

bool ColdScanner::Start() {
  if (started_ || catalog_ == nullptr || queue_ == nullptr || files_ == nullptr) {
    return false;
  }
  started_ = true;
  stop_ = false;
  worker_ = std::thread([this] { Loop(); });
  return true;
}

void ColdScanner::Stop() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!started_) {
      return;
    }
    stop_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  started_ = false;
}

void ColdScanner::Loop() {
  std::unique_lock<std::mutex> lock(mu_);
  for (;;) {
    lock.unlock();
    ScanOnce();  // scan-on-start：重启即摸底，随后按周期 sleep（票 04 讨论 m01585）
    lock.lock();
    if (cv_.wait_for(lock, std::chrono::seconds(interval_sec_),
                     [this] { return stop_; })) {
      return;  // Stop 唤醒：立即退出，不等满一个周期
    }
  }
}

void ColdScanner::ScanOnce() {
  const std::vector<BlockMeta> snapshot = catalog_->Snapshot();
  PruneStateCache(&state_cache_, snapshot);
  const std::uint64_t now = static_cast<std::uint64_t>(std::time(nullptr));
  // 筛①取两阈较小值：此时状态未知，必须放过所有「可能够格」的块，
  // 状态专属阈值留给 ClassifyBlock（票 04 讨论 m01588）
  const std::uint64_t coarse = std::min(shallow_after_sec_, deep_after_sec_);
  for (const BlockMeta& m : snapshot) {
    const std::uint64_t age = now > m.atime_sec ? now - m.atime_sec : 0;
    if (age < coarse) {
      continue;
    }
    const BlockState state = DetectStateCached(files_, &state_cache_, m);
    const Candidate cand = ClassifyBlock(age, state, shallow_after_sec_, deep_after_sec_);
    if (cand == Candidate::kNone) {
      continue;
    }
    CompressTask task;
    task.block_path = m.path;
    task.level = cand == Candidate::kShallow ? CompressLevel::kShallow : CompressLevel::kDeep;
    queue_->TryPush(std::move(task));  // false=满/重复：本轮跳过（§7.4）
  }
}

}  // namespace compress
