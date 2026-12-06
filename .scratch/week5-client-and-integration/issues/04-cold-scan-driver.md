# 04: Client 冷数据扫描驱动

**What to build:** 从"手工指定 block"升级为"系统自动发现"：ColdScanner 按可配置周期（默认 1 天，第 4 课反馈定稿）扫描 data node 进程内存中的 block 元信息清单（block id + atime，**不遍历文件系统**，§3.1.3），按阈值标记候选——达浅压缩阈值（7 天）且未压缩 → 浅压缩候选；达深压缩阈值（14 天）且当前浅压缩态 → 深压缩候选——提交内部任务队列，由 issue 03 的 executor 自动接力完成压缩回写。扫描线程数与周期可配置。

可独立演示：构造一批不同 atime 的 block，启动后无需人工干预，候选被自动压缩替换；不该候选的块原样不动。

**Blocked by:** 03: Client 压缩主流程端到端

**Status:** ready-for-agent

- [x] 三态判定正确：浅候选 / 深候选 / 不候选（阈值边界用例覆盖）
- [x] 候选自动入队并完成压缩回写（扫描→队列→执行全自动接力，端到端无人干预）
- [x] 扫描周期可配置生效；扫描对象为内存元信息清单而非文件系统遍历
- [x] 重复扫描不重复入队：已压缩块、在途任务块去重
- [x] 扫描线程随 client 启停，优雅退出不挂死
- [x] `ctest` 全绿，`-Wall -Wextra` 零警告

## 设计挑战台账

### CP1 Challenge-1（reviewer，判断型）：状态探测 IO 成本
- 问题：每个 atime 过阈候选每轮 1 次 4KB pread；深压块稳态下永久反复探测、
  NoGain 块每日重试，百万块级时是扫描器主要 IO 成本项（8T 盘 ≈ 200 万块）。
- 结论（学员拍板 a）：mtime 指纹缓存——state 按 (path, mtime) 记忆，mtime 变即
  懒失效重判；缓存「它是什么」冻不住「它多老」（年龄每轮从 atime 现算，浅压块
  到 14 天照常成为深压候选）；PruneStateCache 随快照对账清理消失块。
- 欠账：NoGain 记忆（免每日 RPC 重试）、缓存持久化（重启冷启动一轮可接受）——
  均 YAGNI 缓议，架构优化轮再评估。
- 拍板：用户「按a改」（m01592）。

### CP2 Challenge-1（reviewer，判断型偏上）：Done 漏调 = 永久占位泄漏
- 问题：去重协议把销记责任交给 executor；executor 未实现（CP3），若漏调 Done 或 worker 异常跳过，该 block_path 永久卡 inflight——比不去重更糟（静默丢任务、零报错）。
- 结论（学员拍板）：不引入 RAII 守卫（理由：executor 循环体为直线两行、ProcessOne noexcept 铁壳无异常路径，守卫属过度设计；且 executor 属 CP3 范畴尚未存在）。替代兜底 = 循环单出口纪律 + **CP3 必写「Done 后可重入」回归用例**（executor 处理完同块重扫可再入队；未来改漏 Done 此测试必红）。
- 拍板：学员（m01646）。

### CP2 Challenge-2（reviewer，判断型）：inflight 集合无界增长与重启语义
- 问题：executor 消费慢时 inflight 是否无界累积；重启后占位清零的语义。
- 结论（学员拍板）：不加机制——占位总量结构性 ≤ capacity + worker 数（inflight 只能由 Pop 产生，上游容量即天花板，消费慢只表现为队列满+背压）；重启集合清零由状态重探测 + 幂等重压缩兜底（已 rename→下轮判新态跳过；未 rename→重入队重压缩，temp 由 Start 清扫）。上界说明已写进 compress_task_queue.h 注释。
- 拍板：学员（m01645/m01646）。

### CP3 Challenge-1（reviewer，判断型）：syncer 的 void Start 破坏回滚链一致性
- 问题：三个线程组件里 executor/scanner 的 Start 返回 bool 可回滚，唯独 syncer 是 void（W4 遗产，早于三查语境），std::thread 创建失败在 noexcept 下直接 terminate。
- 结论（学员拍板）：修。ServerListSyncer::Start 改返 bool（joinable 检查防重复 Start），ClientCore::Start 统一三查回滚。
- 拍板：用户「可以」（m01745）。

### CP3 Challenge-2（reviewer Industry-1，判断型）：null impl_ 的错误码语义错位
- 问题：Assemble 开头 `impl_ == nullptr || catalog == nullptr` 共返 kInvalidArg——但 impl_ 为空是构造期 nothrow new 失败（kInternal），catalog 为空才是调用方参数错（kInvalidArg）。
- 结论（学员拍板）：拆开各回各码。pImpl 方向本身确认正确（ADR-0005 既定路线）。
- 拍板：用户「可以」（m01745）。

### 欠账记录：include/compress/ 目录三职混住（架构轮处理）
- 事实：ADR-0005 原定「宿主唯一可见头文件」（include/compress_client/client.h）；现状 18 头平铺 include/compress/，一身三职——(a) client 公共 API 4 头（client_core/options/error_code/block_catalog）、(b) client 内部头（出生证：W3 票 08 按目标形态生于 include/）、(c) 全仓共享内部头（codec/compressed_file_header/atomic_replacer/error_code/options 被 server/master/common 消费，因 include/ 是唯一共享 include 路径）。server/master 为纯二进制、头随实现同住（正常形态）。
- 处置（学员拍板 m01739/m01745）：本轮不拆（避免与票 05 读路径打架），留待系统完成后的架构轮：include/compress_client/ 只放 4 公共头、client 内部头挪回 src/client/、共享内部头独立内部目录不进宿主路径。
