# Week 5 — Client 模块编码与三方整体联调（含第 5 课反馈落地）

- **Status**: in-progress
- **Owner**: 林昕祺
- **依据**: 实习大纲 W5——"完成 Client 模块编码，实现三方整体联调"（`meeting/实习工作安排大纲（飞书存档）.md`）；第 5 课导师反馈（`meeting/见识星球 昕棋 软件研发实习第5课.md`，2026-11-26）
- **导师课**: 第 5 课复盘 W4 master/server 代码，给出修订清单；学员承诺下次课前完成 client

## Goal

两条线：

1. **第 5 课反馈落地**（issue 01）：导师对 master/server 实现代码的评审修订——服务合并、命名、锁纪律、metrics 归置、scanner 归属、出队后超时/停止判断，全部落码并同步设计文档。
2. **Client 模块 100% + 三方联调（本周里程碑）**：按 tracer bullet 顺序推进——列表同步选点（02）→ 单块压缩端到端（03）→ 扫描驱动（04）→ 解压读路径（05）→ 三方联调（06）。Client—Server—Master 端到端主流程跑通，联调问题定位修复。

## Deliverables

| 交付物 | 落点 | 状态 |
|---|---|---|
| 第 5 课反馈逐条落地 | WSL 侧 master/server + 设计文档/GLOSSARY | ⬜ issue 01 |
| client 列表同步与随机选点 | WSL 侧 `src/client/` | ⬜ issue 02 |
| 单块压缩端到端（tracer bullet） | WSL 侧 `src/client/` | ⬜ issue 03 |
| 冷数据扫描驱动 | WSL 侧 `src/client/` | ⬜ issue 04 |
| 解压读路径 + 读取消联动 | WSL 侧 `src/client/` | ⬜ issue 05 |
| 三方联调脚本与问题修复 | WSL 侧 `scripts/` + 全链路 | ⬜ issue 06 |

## Acceptance

- 第 5 课反馈无残留：issue 01 逐条勾验，既有 ctest 全绿不回退。
- 大纲 W5 交付物：三模块全部完成，可协同运行完成主流程的整套二进制（扫描→压缩→回写→读取解压全链路）。
- client 侧设计文档 §3.1 职责全覆盖：扫描（内存 block 元信息 + atime 阈值）、压缩（版本号机制 + temp + rename 原子替换）、解压（本地、上层无感知）、可靠性表逐项有背书。
- W4 票 06 移交项落地：datanode 启动 .tmp 残留清扫（随 issue 03）。
- 联调标定：BRPC 超时与 server 出队超时判断的实际取值经联调实测回填设计文档 §5.6（第 5 课 E-10 遗留）。

## Out of scope

- 单机流控令牌桶实现（§3.1.5 设计储备，本期不实现——第 4 课已确认）。
- 监控体系建设（metrics 仅按第 5 课反馈归置现有打点，不新建体系）。
- 分布式流控、master HA、注册表持久化（设计文档已定稿不做）。
- 深压缩的"远端解压"演进路径（§3.1.3 记为演进方向，本期本地解压）。

## Key constraints

- 沿用 W3/W4 约定：代码只在 WSL 侧开发（`docs/agents/dev-workflow.md`）；纯逻辑类 gtest；`-Wall -Wextra` 零警告；BRPC 链路并发验证 = 压测连跑 + 锁纪律审查（TSAN 对 bthread 无判别力，W4 票 05 欠账节）。
- 协作节奏：票 → 检查点 → 四拍循环（`docs/agents/collaboration-protocol.md`）；commit 与票勾选同步。
- client 全部对外接口异常内捕、以返回值表达错误，不得向宿主（datanode 进程）抛出（§3.1.4 故障隔离）。
- 分支：W5 开工从 main 最新切 `feat/w5-client`（若 W4 分支未合并先合并，见 `dev-workflow.md` §3）。

## Dependencies

- W4 产出：master/server 二进制（PR #2）、codec、文件头 16B 条目、AtomicReplacer、TaskQueue、多实例 smoke 脚手架。

## Issues

| # | 标题 | 状态 |
|---|---|---|
| 01 | 第 5 课反馈落地——master/server 修订与文档同步 | ready-for-agent |
| 02 | Client 列表同步与随机选点 | ready-for-agent |
| 03 | Client 压缩主流程端到端（单块 tracer bullet） | ready-for-agent（依赖 02） |
| 04 | Client 冷数据扫描驱动 | ready-for-agent（依赖 03） |
| 05 | Client 解压读路径与读取消联动 | ready-for-agent（依赖 03） |
| 06 | 三方联调端到端 | ready-for-agent（依赖 01/04/05） |
