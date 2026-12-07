# 06: 三方联调端到端

**What to build:** Client—Server—Master 整套二进制端到端跑通（大纲 W5 交付物：三模块全部完成、可协同运行完成主流程），并定位修复联调问题：

1. **主链路**：一键脚本起 master + N server + client（mock 存储预置不同 atime 的 block 集），跑通 扫描→压缩→回写→读取解压 全链路；
2. **异常路径**（§6.4：调度系统直接杀实例是常态）：压缩中途强杀 server → client 超时退避改投完成；强杀 client 进程 → temp 残留 → 重启清扫；master 重启 → 注册表靠心跳重建、client 缓存恢复；
3. **超时时长标定**（第 5 课 E-10 遗留）：BRPC RPC 超时与 server 出队超时判断的实际取值，按 LZ4/LZMA 实测压缩时长联调标定，回填设计文档 §5.6；
4. 联调发现的问题逐一修复或立项。

**Blocked by:** 01: 第 5 课反馈落地；04: Client 冷数据扫描驱动；05: Client 解压读路径与读取消联动

**Status:** ready-for-agent

- [ ] 一键脚本跑通三方全链路：候选 block 被自动压缩替换，读取返回原始数据字节一致
- [ ] 杀 server 场景：在途任务经超时退避改投到其他实例完成，无悬挂无丢失
- [ ] 杀 client 场景：temp 残留由重启清扫，无半成品被误用
- [ ] master 重启场景：注册表心跳重建，client 列表缓存随之恢复
- [ ] 超时取值（RPC timeout / 出队年龄阈值）实测标定并回填设计文档 §5.6
- [ ] 联调问题清零或立项跟踪；`ctest` 全绿
- [ ] （票 05 移交）宿主块 ID → 文件路径的映射归属裁定：当前 client.Read 的 data_id 直接是路径，真实宿主只有块 ID，翻译方（client 按 data_dir 解析 vs 宿主传路径）集成时定
- [ ] （票 05 移交）实测宿主随机读窗口分布：若 64KB 小窗主导，评估子片 seek 解码或解压块 LRU 缓存（票 05 CP1 Challenge-1 的成本标定）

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
