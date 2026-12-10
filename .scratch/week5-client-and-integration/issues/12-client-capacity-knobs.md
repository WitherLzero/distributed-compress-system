# 12: client 容量旋钮与容量数学落档（Options 一族）

**What to build:** PR#4 review I4 + Sp2 记账。client 自身旋钮全硬编码：压缩
worker 数=1（executor.Start 默认）、队列容量=8、RPC 超时 flat 3000ms、scan 周期。
容量数学：1 worker × ≈1.5MB/s 深压 ≈ 130GB/天 ≈ 2MB 块 6.5 万块/天；净增 TB 级
即积压。把容量旋钮经 Options 暴露并与 issue 08（size-aware 超时）、issue 09
（指标断言）一族落地；Options 职责拆分（client/server/master 旋钮混住一个结构）
随架构轮 Challenge-4 决策同步处理。

**Blocked by:** issue 08 同族（可并行立项，实现顺序建议 08 → 12）

**Status:** ready-for-agent

- [ ] 容量数学回填 §7.3（worker/队列/scan 周期与积压的关系式）
- [ ] Options 暴露 client 旋钮（worker 数、队列容量、scan 周期）+ 非法值校验
- [ ] 多 worker 回归（executor 并发 ProcessOne 安全性确认：BlockMetaView/队列）
- [ ] `ctest` 全绿
