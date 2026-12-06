// 块 → 版本号映射：压缩中途被读的取消机制（设计文档 §3.1.4）。
// version 管「现在」——读路径命中即 Bump，在途压缩任务逐切片比对版本发现失效立即止损；
// atime 管「未来」——下轮扫描不再选中。块删除经 Remove 立墓碑（UINT64_MAX）覆盖：
// 擦除会让「被删」与「从未变过」同呈 0，rename 复活已删块。
// 清理约束（reviewer CP3 Challenge-1）：任何清理（墓碑或普通条目）只允许在
// 「无任何在途压缩引用该块」时进行——清理与版本比对竞争会让复活窗口重现；
// 在途集合归 executor 所有，清理编排落 issue 05（静默点清扫）。
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace compress {

class BlockMetaView {
 public:
  BlockMetaView() = default;

  std::uint64_t Version(const std::string& block_path) const noexcept;  // 查询当前版本号
  void Bump(const std::string& block_path) noexcept;    // 读路径命中：版本 +1
  void Remove(const std::string& block_path) noexcept;  // 块删除：立墓碑 UINT64_MAX

 private:
  // 纯内存映射，随进程生灭——版本号管「现在」，无持久化意义（§3.1.4）
  mutable std::mutex mu_;
  std::unordered_map<std::string, std::uint64_t> versions_;
};

}  // namespace compress
