# 08: size-aware RPC 超时实现（§5.6 标定落地）

**What to build:** 把 §5.6 标定公式落到 client：RPC 超时按块大小动态计算
`rpc_timeout_ms ≈ 1000(排队余量) + 块MB ÷ 1.5 MB/s × 1000`，系数经 Options 可配；
BrpcRpcAdapter 超时从构造期固定（client_core.cpp:29 flat 3000ms，仅覆盖 ≤~5MB 难压块）
改为按调用传入；同步把 server 出队超龄闸 `max_task_age_ms` 的配比规则
（≈2× 超时上限 + 排队余量，§5.6）落到可配/文档。票 06 验收⑤ 决策 A=b 的立项跟踪。

**Blocked by:** 无（公式与系数已标定；真实块尺寸分布到位后可能复调系数）

**Status:** ready-for-agent

- [ ] CallCompress 链路按块大小计算超时（pipeline 经 catalog 已知 size）
- [ ] Options 暴露系数（排队余量、每 MB 毫秒数）并带 §5.6 缺省值
- [ ] 大块（如 64MB）深压端到端在动态超时下完成（smoke 扩展）
- [ ] max_task_age_ms 配比规则可配/文档化
- [ ] `ctest` 全绿
