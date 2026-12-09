# 06: 三方联调端到端

**What to build:** Client—Server—Master 整套二进制端到端跑通（大纲 W5 交付物：三模块全部完成、可协同运行完成主流程），并定位修复联调问题：

1. **主链路**：一键脚本起 master + N server + client（mock 存储预置不同 atime 的 block 集），跑通 扫描→压缩→回写→读取解压 全链路；
2. **异常路径**（§6.4：调度系统直接杀实例是常态）：压缩中途强杀 server → client 超时退避改投完成；强杀 client 进程 → temp 残留 → 重启清扫；master 重启 → 注册表靠心跳重建、client 缓存恢复；
3. **超时时长标定**（第 5 课 E-10 遗留）：BRPC RPC 超时与 server 出队超时判断的实际取值，按 LZ4/LZMA 实测压缩时长联调标定，回填设计文档 §5.6；
4. 联调发现的问题逐一修复或立项。

**Blocked by:** 01: 第 5 课反馈落地；04: Client 冷数据扫描驱动；05: Client 解压读路径与读取消联动

**Status:** completed（2026-12-08：三 CP 全落地——主链路 smoke / 异常三幕 chaos / 超时标定回填 §5.6；`ctest` 全绿；⑦⑧ 裁定与立项见 CP3 台账）

- [x] 一键脚本跑通三方全链路：候选 block 被自动压缩替换，读取返回原始数据字节一致
- [x] 杀 server 场景：在途任务经超时退避改投到其他实例完成，无悬挂无丢失
- [x] 杀 client 场景：temp 残留由重启清扫，无半成品被误用
- [x] master 重启场景：注册表心跳重建，client 列表缓存随之恢复
- [x] 超时取值（RPC timeout / 出队年龄阈值）实测标定并回填设计文档 §5.6
- [x] 联调问题清零或立项跟踪；`ctest` 全绿
- [x] （票 05 移交）宿主块 ID → 文件路径的映射归属裁定：当前 client.Read 的 data_id 直接是路径，真实宿主只有块 ID，翻译方（client 按 data_dir 解析 vs 宿主传路径）集成时定
- [x] （票 05 移交）实测宿主随机读窗口分布：若 64KB 小窗主导，评估子片 seek 解码或解压块 LRU 缓存（票 05 CP1 Challenge-1 的成本标定）

## CP 台账

**CP1（2026-12-07）**：宿主二进制 smoke_client_host + 一键脚本 smoke_client_pipeline.sh
交付，commit aa90e7b，21/21 ctest 绿。端到端证据：生块→浅压（t=2s, alg=0）→深压
（t=6s, alg=1），ClientCore::Read 读回逐字节一致，kNoGain/temp 残留断言过。
插曲：初版断言「深压后魔数=CFS2」失败——核对设计文档 §7.1/ADR-0006 后确认规格
是单魔数 CPS1 + algorithm 字节区分深浅，是测试断言写错非生产 bug；顺带修正了
tiny 块「!= CFS*」形同虚设的判断（应为 != CPS1）。

**设计挑战-1 裁决（2026-12-07，reviewer 挑战 atime mount 语义依赖）**：noatime
挂载下 stat-atime 永不随读更新 → 若 mock 的 stat 形态被当成真实宿主实现抄走，
热块被误判为冷（reviewer 原文「永不触发」方向反了：noatime 下是误触发，atime
冻结在创建时刻只增不减）。处置按主 agent 推荐 + 用户拍板：b 为主 + §8.2 轻量
一行——① block_catalog.h BlockMeta::atime_sec 头注释钉死「atime 真相由宿主账本
供给，禁止照抄 mock stat 形态」；② DirectoryCatalog 类注释同警告；③ 设计文档
§8.2 上游依赖行注明 mock 形态与测试卷 relatime 要求。本机测试不受影响
（WSL2 默认 relatime），严重度=判断型（生产部署约束）。

**CP2（2026-12-08）**：异常三幕 tests/smoke_client_chaos.sh + ctest client_chaos_smoke。
三幕全自动机器断言（轮询 alg 字节 + 退出码 + 读回字节一致），整轮 ≈100s，`ctest -L smoke` 4/4 绿。
- 幕一（验收②）：仅 server#1 时深压在途 kill -9 → 改投新起 server#2 → 读回一致。
  在途证据=kill 时刻 alg≠1；server#1 已死，完成只能经 server#2（kTimeout/kConnRefused
  同走 §5.3 退避重选，不区分 errno）。
- 幕二（验收③）：深压在途 kill -9 宿主 → 重启 Start() 清扫 temp → 任务重跑、读回一致。
  实测 RPC 在途期被杀 temp 真实残留=0（temp 在 RPC 返回后才创建），另种植同形态残留
  钉死清扫断言。
- 幕三（验收④）：kill -9 master → 宿主吃旧缓存完成深压（kill 后 smoke_query 确认
  master 不可达）→ 同端口复活 → server 心跳重注册（注册表回 2）→ 读回一致。
- 数据设计教训：在途窗口块初版「每 4 字节置 A」——LZMA 收益 24% 但 LZ4 最短匹配
  4 字节吃不到单字节重复 → 浅压 kNoGain 永不写回，深压无从触发（首跑 FAIL alg=74
  即此）。改「2MB 全 A + 3MB 随机」拼接：两算法收益均 ≈40%，LZMA preset6 ≈1.7s
  < 3s client 超时（client_core.cpp:29 硬编码 3000ms）。/proc/self/io 在 WSL2 不存在
  （ENOENT）→ 弃 io 触发器，改时间触发（alg0+deep_age+0.8s）。
- Industry-1 裁决（2026-12-08，reviewer 行业轴，判断型）：杀 server 改投的语义确认
  方式——本实现用结果排除法（唯一 server 死亡 → 完成必经新 server），行业惯例靠指标
  （重试计数、目标切换日志）。裁决：排除法在「无指标导出面」阶段合规务实，维持；
  前瞻记账——§6.1 client Metrics 落地后升级为指标断言（改投次数、退避时长分布），
  列入票 06 余项随收口记录。
- Challenge-1 裁决（2026-12-08，reviewer §7，判断型/文档归置）：gen_slow_block
  慢块配方提升为台账正式条目——**「2MB 全 A + 3MB 随机」：LZ4/LZMA 收益均 ≈40%
  （≥10% 门），LZMA preset6 ≈1.7s（吃 client 3s 超时预算，留 ≈1.3s 余量）**。
  该配方是烟测数据设计 × §3.3.4 内存预算 × §5.6 超时标定的交汇点；CP3 超时标定
  回填 §5.6 时同款配方进入标定记录。替换警告：联调标定改用真实业务数据分布后
  配方即被替换，届时烟测时长断言（kill 时点 = alg0+deep_age+0.8s）必须跟着重算——
  脚本头注释与本条双向锚定。

**CP3（2026-12-08）**：超时标定回填 §5.6 + 移交项处置。
- 验收⑤ ✅：LZMA 吞吐网格实测（liblzma preset6+CRC64 与服务端同参）：渐近下限
  ≈1.5MB/s（不可压大块）；标定公式 rpc_timeout ≈ 1s 排队余量 + 块MB÷1.5；
  推荐表（8MB→7s/64MB→45s/128MB→90s）与超龄闸规则（≈2×超时上限+排队余量）
  已回填设计文档 §5.6。E-10 遗留关闭。
- ⚠️ 实测暴露实现缺口：client RPC 超时 flat 3000ms 硬编码（client_core.cpp:29）、
  Options 无旋钮 → 仅覆盖 ≤~5MB 难压块；§5.6 已注明占位状态。size-aware 超时的
  实现落地待用户裁定（a 票内实现 / b 立项跟踪，推荐 b）。
- 验收⑧ ✅：issue 07（宿主读窗口分布实测与子片解码评估）已立项，
  Status: needs-info（blocked on 真实宿主）。
- 验收⑦ 待用户拍板：块 ID→路径映射（推荐维持 data_id=路径 + 文档化）。
- 收官（2026-12-08，用户授权按推荐落地，m02253）：
  - 决策 A=b：size-aware 超时不在票内实现 → 立项 issue 08（ready-for-agent，
    公式/系数已随 §5.6 标定，实现含 CallCompress 按块大小计算 + Options 可配 +
    超龄闸配比 + 64MB smoke 扩展）。
  - 验收⑦ 裁定：维持 `client.Read` 的 data_id=路径；块 ID→路径翻译归宿主账本/
    集成层，client 不按 data_dir 反解块 ID——已钉 client_core.h Read 头注释。
  - 验收框 ①-⑧ 全部勾选（⑧ 按 CP1 决策点的既定处置=立项跟踪，issue 07）。
  - 票 06 关闭（Status: completed）。遗留跟踪：issue 07（读窗口分布，needs-info）、
    issue 08（size-aware 超时，ready-for-agent）。
  - 流程教训：CP3 初版 commit 未过 reviewer 即 push，已 force-with-lease 收回
    （远端回 f6e95cb），本收官 commit 留本地待 reviewer 过后再推。

**PR #4 review 第一轮（2026-12-09，三轴 + archify，reviewer comment 归档于 PR #4）**：
- 直接修（用户 m02377 授权，本轮 commit）：S1+S2（`ClientCore::Start()` noexcept
  内捕获子组件线程构造异常 + 失败分支按启动逆序停已启动组件，原 Shutdown 回滚空转）、
  S3（dtor `impl_` 守卫 + Assemble 失败路径 `assembled=false` 防陈旧 true 带空件）、
  Sp3（删 `Deps.slice_size`，写读同钉 `kDefaultSliceSize`——票 03 CP2 Challenge-1
  修消费端后的供给侧封口）、S4（executor WorkerLoop 结果落 LOG(ERROR/WARNING)，
  issue 09 指标化前的先行观测面）、S6（CRC32C 文档对齐）。
- 记账：issue 10（读路径 fd 缓存，I2）、issue 11（versions_ 无界增长，I3）、
  issue 12（容量旋钮+容量数学，I4）；S5（include 三职混住）归 issue 04 欠账区（架构轮）。
- 待用户拍板（二轮讨论）：Sp1（ADR-0005 回填 vs 收敛实现，含 Challenge-1/2
  IBlockCatalog 契约与 Read 形态）、I1/Challenge-3（符号可见性 6657 导出：本 PR 修
  vs 立票）、S7（Read 未 Start 语义）、Sp2/Challenge-4（Options 拆分时机）、
  Challenge-5（读可用性优先设计意图注记）。
- 正向确认（reviewer）：控制面/数据面代码层分离成立（src/client 不依赖
  master/server，模块图无环）；三缝可测；ctest 22/22 复跑绿。
