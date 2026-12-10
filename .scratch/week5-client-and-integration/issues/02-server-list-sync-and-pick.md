# 02: Client 列表同步与随机选点

**What to build:** client 侧的实例发现能力：独立的列表同步线程按可配置周期向真 master 拉取 GetWorkersInfo，全量存入内存缓存（§3.1.3：压缩线程直接使用缓存，**不得为每个块单独请求 master**）；选点接口从缓存随机返回一个可用实例，供压缩执行消费。选点策略 = client 侧 random（设计定稿：master 全量下发不排序不指定）。

可独立演示：harness 起真 master + 2 个 server，断言 client 缓存收敛到 2 实例；强杀 1 个实例过判死阈值后缓存同步收缩；master 重启后靠心跳重建、缓存随之恢复。

**Blocked by:** None (can start immediately)

**Status:** ready-for-agent

- [x] 列表同步线程按可配置周期拉取并整体替换缓存，周期默认值带算账注释（沿用 MaxConcurrencyOf 先例：公式先于数字）——CP2
- [x] 随机选点接口：非空缓存随机返回实例；空缓存返回错误而非崩溃（master 未就绪/全灭场景）——CP1
- [x] 单测覆盖：同步收敛、实例下线收缩、master 重启后缓存恢复、随机选点不偏向（非排序非指定语义）——CP1+CP2
- [x] 对真 master 集成断言（复用 W4 smoke 脚手架）——CP2（进程内）+CP3（外部进程四幕烟测）
- [x] `ctest` 全绿，`-Wall -Wextra` 零警告——CP3 收口 15/15

