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
  versions_.erase(block_path);
}

}  // namespace compress
