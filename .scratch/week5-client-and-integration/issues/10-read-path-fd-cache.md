# 10: 读路径 fd 缓存与预读（RemoteFileAccessor 缝内）

**What to build:** PR#4 review I2 记账。`RemoteFileAccessor::Pread` 每次调用
open/close（文件头 + 每个切片各一次）——热读路径 syscall 放大。缝内补 fd 缓存
（按路径短 TTL 或 LRU 上限）与可选预读。

**关键设计约束：** AtomicReplacer 以 rename 原子替换，fd 缓存按路径持有句柄时必须
处理「路径不变 inode 已换」——缓存命中需校验（fstat 比较 inode/ctime 或每次重新
open 但保 fd 池）；只读场景下 rename 后命中旧句柄 = 读丢新数据，必须避免。

**Blocked by:** 无（纯 client 内部缝；issue 07 宿主读窗口分布实测可为其提供
预读粒度依据，非硬阻塞）

**Status:** ready-for-agent

- [ ] fd 缓存策略设计（失效判定：rename 后不得命中旧 inode）
- [ ] 实现 + 替换/并发读回归（AtomicReplacer 用例 + chaos 幕一/幕三仍绿）
- [ ] 读路径延迟粗测（before/after syscall 次数）
- [ ] `ctest` 全绿
