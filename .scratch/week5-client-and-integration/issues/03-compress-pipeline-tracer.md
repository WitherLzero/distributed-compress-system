# 03: Client 压缩主流程端到端（单块 tracer bullet）

**What to build:** 手工指定一个冷 block，走通完整压缩管线（§3.1.3 压缩流程 + §4.2 主流程）：读原始数据**一次**留内存（重试复用该 buffer，不得重读——§3.1.4 重试粒度）→ 从缓存随机选点 → 发起压缩 RPC（原始数据走 attachment，阻塞等响应）→ 接收结果（服务端无条件返回，含膨胀）→ §5.4 收益校验（膨胀则保留原数据不回写）→ 写 temp 目录 → **rename 前整文件读回校验无损** → AtomicReplacer rename 原子替换，压缩元信息文件头自包含（16B 条目存 compressed_offset，§7.1）。失败/被拒（ELIMIT/ELOGOFF）退避后重新随机选点重试。深压缩任务先在本节点把浅压缩块解压为原始数据再走压缩（LZ4 输出不可再压，§3.1.3）。

版本号机制（§3.1.4）随本票就位：BlockMetaView 维护 block→version；压缩线程每收齐一个切片比对一次版本号，变更即终止任务、丢弃已收切片、删 temp、记日志；全部收齐后回写前二次校验，通过才 rename（同一机制覆盖块被删除场景）。

异常纪律：client 全部对外接口异常内捕、返回值表达错误，不向宿主抛出（§3.1.4 故障隔离）。

含 W4 票 06 移交项：**datanode 启动时扫描清理 temp 目录 .tmp 残留**（进程被杀留下的未完成副本，§3.1.4 配套要求）。

**Blocked by:** 02: Client 列表同步与随机选点

**Status:** ready-for-agent

- [x] mock 存储中一个冷块经完整管线被压缩替换，文件头解析正确（16B 条目、compressed_offset 随机定位可读）
- [x] round-trip：压缩产物经 codec 解压与原数据字节一致
- [x] 膨胀块（不可压缩数据）不回写，原数据保持不动（§5.4）
- [x] RPC 失败注入（ELIMIT/超时）下退避重选重试成功，且原始数据未发生二次读取
- [x] 版本号中途变更：任务取消、已收切片丢弃、temp 删除、日志可查；rename 前二次校验拦截
- [x] 深压缩：浅压缩块先本地解压再 LZMA，产物 round-trip 一致
- [x] 启动 .tmp 清扫：构造残留后启动被清理
- [x] 全部对外接口异常内捕（注入 codec/RPC/IO 异常不向调用方抛出）
- [x] `ctest` 全绿，`-Wall -Wextra` 零警告

## 设计挑战台账

### CP1 Challenge-1（reviewer，硬发现）：noexcept 边界的分配失败策略
- 问题：ProcessOne/CallCompress 标 noexcept 但内部有 string/vector/IOBuf 分配，bad_alloc 逃逸 = std::terminate。
- 修法（a，§6.2.3 ①铁壳软心）：ProcessOne 外壳 try/catch(...)→新增 Result::kInternal；CallCompress 壳 catch→kOther；本体改名 ProcessOneImpl 可抛。CP3 异常注入测试补 bad_alloc 路径用例。

### CP1 Challenge-2（reviewer，判断型）：stub 的 Middle Man 去留
- 问题：CompressServiceRpcStub 是无行为传话筒，IRpcAdapter 接缝已取代其设计意图。
- 结论（学员拍板）：删。管线直接持有 IRpcAdapter*；设计文档 §7.2 本就只写 IRpcAdapter（桩从未进文档），补登 CompressPipeline 类声明。

### CP2 Challenge-1（reviewer，判断型）：还原路径依赖全局 slice_size
- 问题：深压前置还原循环用 deps_.slice_size 推旧块切片落点/长度，正确性隐式依赖「旧块写入步长 == 当前进程配置」。
- 修法：顺序累加还原——切片按序连续平铺是格式定义（ADR-0006），落点=前一片实际终点、长度由解码器报告、总量==origin_block_size 兜底校验；写新块仍用 deps_.slice_size（合法用途）。补回归测试 DeepRestoresLegacyBlockWithDifferentSliceSize（8MB 步长历史块 × 4MB 配置深压 round-trip）。
- 拍板：用户「继续」（m01359）；pipeline_test 7/7、ctest 16/16 绿。

### CP3 Challenge-1（reviewer，判断型）：墓碑 map 清理的正确性前置
- 问题：map 只增不减的清理策略有正确性约束——清理必须只在「无任何在途压缩引用该块」时进行，否则清理与版本比对竞争、复活窗口重现；在途集合归 executor/任务队列。
- 结论（学员拍板）：①清理编排列入 issue 05（与 Bump 触发源同族落地，策略草图=executor 静默点清扫）；②「清理必须避开在途任务」约束现在写进 BlockMetaView 头注释。
- 拍板：用户「CP3收尾」（m01462）。

### CP4 Challenge-1（reviewer，判断型）：启动清扫范围与「无关文件」边界
- 问题：清空 .tmp 全部条目（remove_all 不挑后缀）会把宿主/运维误放进 .tmp 的非 temp 文件无差别删除；AtomicReplacer 命名有 .tmp. 中缀可识别，HDFS datanode recovery 也是按命名模式识别而非全清。
- 结论（学员拍板）：按 *.tmp.* 模式过滤（只删自家 temp 命名的条目）。理由：temp_dir 是 Options 可配置项，可指向已有内容的目录，不能假设独占；一行过滤成本近零，消掉生产误删种子。强所有权注释仍写（目录用途说明），两者不冲突。
- 拍板：用户「修复并收尾CP4」（m01510）。
