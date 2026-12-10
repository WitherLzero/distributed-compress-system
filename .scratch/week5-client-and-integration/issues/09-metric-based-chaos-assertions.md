# 09: chaos 断言升级为指标断言（client Metrics 落地后）

**What to build:** 票 06 CP2 Industry-1 前瞻的兑现项：§6.1 client 可观测性（Metrics）落地后，把 smoke_client_chaos.sh 幕一的「结果排除法」断言升级为**指标断言**——改投次数、退避时长分布直接可读，不再依赖"唯一 server 死亡 → 完成必经新 server"的间接推理。当前排除法在「无指标导出面」阶段合规务实，维持现状。

**Blocked by:** §6.1 client 可观测性（Metrics）落地（尚无对应票）

**Status:** needs-info

- [ ] client Metrics 导出面就绪（改投计数、退避时长、RPC 失败分类）
- [ ] chaos 幕一改投断言升级为指标断言
- [ ] 排除法断言保留为兜底（指标不可用时的降级路径）
