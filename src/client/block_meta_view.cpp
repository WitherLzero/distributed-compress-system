#include "compress/block_meta_view.h"

namespace compress {

std::uint64_t BlockMetaView::Version(const std::string& block_path) const noexcept {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = versions_.find(block_path);
  return it == versions_.end() ? 0 : it->second;
}

void BlockMetaView::Bump(const std::string& block_path) noexcept {
  std::lock_guard<std::mutex> lock(mu_);
  ++versions_[block_path];
}

void BlockMetaView::Remove(const std::string& block_path) noexcept {
  std::lock_guard<std::mutex> lock(mu_);
  // 墓碑而非擦除（票 03 CP3 拍板）：擦除会让「被删」与「从未变过」都呈现为 0，
  // 在途压缩的版本比对检不出删除，rename 会复活已删块。代价是 map 只增不减，
  // 真实系统需配清理策略（mock 规模无碍，此处标注）。
  versions_[block_path] = UINT64_MAX;
}

}  // namespace compress
