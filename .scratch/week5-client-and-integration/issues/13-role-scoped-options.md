# 13: Options 按角色拆分（Client / Server / Master）与配置校验

**What to build:** PR#4 review Sp2 + Challenge-4 架构轮决策（用户已拍板推进）。
当前 `include/compress/options.h` 16 个字段中 6 个归 server/master
（heartbeat_interval_sec / death_ttl_sec / death_scan_interval_sec /
server_worker_count / server_queue_capacity / max_task_age_ms），
client 宿主传入会被 client 静默吞掉，违反 ADR-0005 配置边界。
按 gRPC ChannelArguments vs ServerBuilder 范式拆分为：

- `ClientOptions`（迁入 `client_options.h`）：原 client 10 字段 + `rpc_timeout_ms=3000`
  （与票 08 size-aware 超时模型对齐：作为 flat 基数暴露，票 08 在此基础上引入按块大小缩放）+
  `worker_count=1` / `queue_capacity=8`（角色结构体内省略冗余 `client_` 前缀，与票 12 容量旋钮衔接）。
- `ServerOptions`：`master_addr`、`worker_count=0`（0=硬件并发）、`queue_capacity=32`、`max_task_age_ms=10000`。
- `MasterOptions`：`heartbeat_interval_sec=5`、`death_ttl_sec=20`、`death_scan_interval_sec=2`。
- 过渡期保留 `using Options = ClientOptions;` 兼容别名，各入口分别 `Validate*Options()`，非法值报错不静默。

设计纪律：区分「部署调优旋钮」与「格式/协议常量」（如切片大小、解压算法属格式常量，不进 Options）；
不新增无多实现分发的工厂壳，`ClientCore::Assemble` 保持唯一组合根。

**Blocked by:** 无硬阻塞；先于票 08 落地（`rpc_timeout_ms` 先作为 flat 配置项暴露，票 08 再改为按块大小缩放）。

**Status:** completed

- [x] 新建 `client_options.h` / `server_options.h` / `master_options.h`，各角色入口（client Assemble / server main / master main）只收各自 Options 并校验
- [x] client 硬编码 `BrpcRpcAdapter rpc{3000}` / `CompressTaskQueue queue{8}` / 单 worker 改为读取 ClientOptions（rpc/queue 改 unique_ptr 在 Assemble 按 opts 创建）
- [x] 全仓 Options 引用迁移，保留过渡别名；server/master/syncer 测试同步迁移（编译器额外抓到 server_list_syncer_test 拿 Options 喂 MasterRuntime 的跨角色误用）
- [x] 新增各角色非法配置校验单测（0/负值/越界/TTL≤心跳）+ 自定义 worker_count=2/queue_capacity=2 启停用例
- [x] `ctest` 22/22 全绿（含 4 个 smoke），设计文档 §4.1/§5.6/§6.2.1 配置表同步

## 台账

- 裁决记录：角色结构体内字段去掉冗余角色前缀（`ServerOptions::worker_count` / `ClientOptions::worker_count`）；gflags 命令行 flag 名保持不变（`--server_worker_count` / `--server_queue_capacity`），外部脚本零改动。
- `ClientOptions` 新增 3 旋钮默认值与原硬编码一致：`rpc_timeout_ms=3000`、`worker_count=1`、`queue_capacity=8`；`worker_count` 上限 64（防误配打爆 HDD/CPU）。
- 校验器就近放在各角色 runtime 源文件（`client_core.cpp` / `server_runtime.cpp` / `master_runtime.cpp`），不新增编译单元，`compress_client` 不引入 `compress_common`/gflags 依赖。
