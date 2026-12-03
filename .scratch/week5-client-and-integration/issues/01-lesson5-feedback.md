# 01: 第 5 课反馈落地——master/server 修订与文档同步

**What to build:** 导师第 5 课评审反馈（`meeting/见识星球 昕棋 软件研发实习第5课.md`，2026-11-26）逐条落码，master/server 的命名、并发纪律与生命周期行为符合反馈结论，设计文档与 GLOSSARY 同步，既有测试全绿不回退。修订项：

**A. 服务与命名**
1. **合并 RPC service**：`MasterServiceImpl`（GetWorkersInfo）与 `RegistryServiceImpl`（Heartbeat）合并为单个 master service——一个 service 多个方法即可，没必要两个（07:12）。
2. **`WorkerInfo.endpoint` 改名**：endpoint 业界默认指 IP+port，本字段是实例标识，改 `instance_id` 类命名（09:54；proto 字段与 C++ 两侧同步，内部协议无需保留旧名）。
3. **`ServerRegistry` → `ServerManager`**：类职责是整个生命周期管理（注册/心跳刷新/过期清理/查询下发），registry 只是其中一环，类名与文件名同步改（13:46）。
4. **`HealthyWorkers` → `GetLiveWorkers`**：返回值不保证 healthy（可能刚断连），按导师建议改 live 语义命名（16:17）。

**B. 锁纪律（重点）**
5. **查询路径锁内只拷贝**：`GetLiveWorkers` 现状在锁内 reserve + 遍历填充 out。改为：锁外声明临时 vector → **加锁，锁内仅做整体拷贝（`=` 赋值）→ 放锁** → 锁外遍历临时 vector 填充 out。拷贝必须在锁内（否则遍历与写并发会 crash），锁只锁拷贝一瞬间（16:24–20:41，学员"缝隙"疑问导师已明确）。
6. **`RemoveExpired` 两阶段**：先锁内拷贝出快照，锁外遍历判定待移除集合（移除是少数），确定后才加锁执行移除（19:09）。

**C. Metrics 归置**
7. **瞬态值导出时计算**：`alive_size`（bvar Status）现状每次 Upsert/Remove 加锁更新——瞬态值不应逐次打点，改为导出 metrics 时按注册表现状现算；只有逐请求都不同的量（压缩带宽/size 类）才逐次记录。如需保留打点，集中到独立 metric 文件管理（11:57–13:22）。

**D. 生命周期**
8. **判死 scanner 并入 ServerManager**：DeathScanner 不再独立成类，作为 ServerManager 内部线程存在——manager 管整个生命周期（24:54）。

**E. Server 出队后两道判断**
9. **出队超时判断**：任务入队到出队可能间隔很久（队列长时客户端早已超时），出队后先进压缩前先判请求年龄——距接收超过阈值（或超 client 指定 deadline）直接返回不压（40:34–42:06；具体阈值联调期标定，见 issue 06）。
10. **进压缩前再判停止标志**：优雅退出方向保持，但出队后、进压缩前再查一次停止标志——LZMA 单任务数秒，早判早返回（45:49–46:37）。

**F. 文档同步**
11. 设计文档 §3.2/§7.2 类名与职责表述、GLOSSARY 相关条目同步上述改名与归属调整。

**Blocked by:** None (can start immediately)

**Status:** completed（2026-12-03：A–F 组 + E 组出队两道闸全落地，12/12 ctest 全绿；代码 commit 662bbbb @ feat/week5-client-and-integration）

- [x] 两个 service 合并为一个 master service，BRPC 注册与 `MaxConcurrencyOf` 时序契约（AddService 后、Start 前）保持合规
- [x] 改名批完成且全仓无旧名残留（endpoint→**server_id**（见偏差注记）/ ServerRegistry→ServerManager / HealthyWorkers→GetLiveWorkers；proto 与 C++ 一致）
- [x] GetLiveWorkers 与 RemoveExpired 锁纪律改造落地，代码注释写明"锁内仅拷贝"契约；RemoveExpired 两阶段含锁内复核（TOCTOU 补丁）
- [x] alive_size 改为导出时计算（bvar PassiveStatus，导出回调现算），Upsert/Remove 路径不再有点击更新；upsert_total 保留 Adder（真累加量）
- [x] DeathScanner 并入 ServerManager，停止/退出语义不变（Stop 可打断、优雅退出用例不回退）；原 scanner 用例迁入 server_manager_test，物理摘除断言改用大 ttl 观测绕过惰性过滤
- [x] server 出队后超时判断 + 进压缩前停止再判，各有单测（ExpiredTaskSkippedAfterDequeue：50ms 阈值出队超龄 FAILED 不压；StoppedDequeueFailsFastWithElogoff：stop 后出队任务连接级快败、在压任务压完正常返回）
- [x] 设计文档 §3.2/§6.1 与 decision-basis 同步完成（GLOSSARY 无旧名引用，无需改）
- [x] `ctest` 全绿（12/12）

## 进度台账

- 2026-12-03：A/B/C/D/F 组落地完成（E 组按用户指示暂缓），WSL 工作区未 commit 待评审。
  - **偏差注记 1（命名）**：反馈转述的 `instance_id` 未采用——课上批注原文「改名：serverid」且 proto 字段本就叫 `server_id`，为全栈统一一名，结构体字段定为 `server_id`。
  - **偏差注记 2（metric 文件）**：未建独立 metric 文件——`alive_size` 改 `bvar::PassiveStatus` 导出时现算后只剩两行声明，集中文件收益不抵跳转成本；反馈中"集中管理"为"如需保留打点"的可选项。
  - **测试债**：TSAN 对 bthread 协程无判别力（W4 票 05 欠账），并发用例仅 std 线程层有效，BRPC 链路并发验证仍靠压测+锁纪律审查。
- 2026-12-03（二）：E 组落地完成，分支 feat/week5-client-and-integration，ctest 12/12 绿。
  - **E9 超龄闸**：任务入队时 handler 打 steady_clock 时间戳（RpcCompressTask.enqueue_ms），worker 出队先判年龄——超 `--max_task_age_ms`（Options 默认 10000≈2× 深压单任务时长，联调标定）直接回业务 FAILED + err_msg="task expired in queue"，不进压缩。阈值来源取 server 本地 flag（不改 proto、不信 client 时钟），用户已确认。
  - **E10 停止闸**：WorkerPool 加 `stopping_` 原子标志（与锁内 closed_ 分工：closed_ 守入队闸、stopping_ 守出队闸），Stop 先置位；出队判到停止中即 SetFailed(ELOGOFF) 快败——排干语义从「压完存量」收窄为「在压的压完、未压的快败」，用户已确认，设计文档 §3.3.3/§3.3.4/§5.2 已同步。
  - **发现注记（ELOGOFF 线上行为）**：brpc 对 server 侧 SetFailed(ELOGOFF) 走 IsCloseConnection 路径——直接关连接不回包，client 实际观测为连接级 EHOSTDOWN(112) 而非 2003（与既有入队拒绝 kClosed 路径同形态）。语义等价（连接级失败→client 退避改投+实例降权），设计文档 §5.5 已加注。
  - 新增用例 2 个（server_compress_test 7 用例全绿）：时序模板复用 QueueFull 用例的 1 worker+1 容量+4MB 随机深压占位+100ms 对齐 sleeps。
  - **收尾**：代码 commit `662bbbb`（26 files, +590/-510，rebase 后）于 feat/week5-client-and-integration；文档同步随 main 的 f4b39ee。
