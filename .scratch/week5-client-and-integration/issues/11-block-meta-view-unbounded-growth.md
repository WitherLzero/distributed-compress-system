# 11: BlockMetaView versions_ 无界增长清理

**What to build:** PR#4 review I3 记账（票 05 台账已有承诺、仅有头注释未落地）。
`versions_` 每读一块追加一条版本记录，墓碑（kTombstone）常驻不清理；
百万块规模 = O(块数) 内存。补清理策略：容量上限（LRU 驱逐）或墓碑 TTL，
以「读路径不得为清理付出锁竞争」为约束。

**Blocked by:** 无

**Status:** ready-for-agent

- [ ] 清理策略选型（LRU 上限 vs TTL），写清与墓碑防复活语义的兼容性
- [ ] 实现 + 回归：票 05 读路径测试（含墓碑用例）仍绿
- [ ] 内存形态说明（上限的量级）回填头注释承诺
- [ ] `ctest` 全绿
