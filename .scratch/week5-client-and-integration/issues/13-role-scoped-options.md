# 13: Options 按角色拆分（Client / Server / Master）与配置校验

**What to build:** PR#4 review Sp2 + Challenge-4 架构轮决策（用户已拍板推进）。
当前 `include/compress/options.h` 16 个字段中 6 个归 server/master
（heartbeat_interval_sec / death_ttl_sec / death_scan_interval_sec /
server_worker_count / server_queue_capacity / max_task_age_ms），
client 宿主传入会被 client 静默吞掉，违反 ADR-0005 配置边界。
按 gRPC ChannelArguments vs ServerBuilder 范式拆分为：

- `ClientOptions`（迁入 `client_options.h`）：原 client 10 字段 + `rpc_timeout_ms=3000`
  （与票 08 size-aware 超时模型对齐：是否保留为上限/基数由票 08 定稿）+
  `client_worker_count=1` / `client_queue_capacity=8`（与票 12 容量旋钮衔接）。
- `ServerOptions`：心跳上报周期、`server_worker_count`、`server_queue_capacity`、`max_task_age_ms`。
- `MasterOptions`：`heartbeat_interval_sec`、`death_ttl_sec`、`death_scan_interval_sec`。
- 过渡期保留 `using Options = ClientOptions;` 兼容别名，各入口分别 `Validate()`，非法值报错不静默。

设计纪律：区分「部署调优旋钮」与「格式/协议常量」（如切片大小、解压算法属格式常量，不进 Options）；
不新增无多实现分发的工厂壳，`ClientCore::Assemble` 保持唯一组合根。

**Blocked by:** 无硬阻塞；实现顺序建议在票 08（超时模型定优先级）之后，与票 12 同族落地。

**Status:** ready-for-agent

- [ ] 新建 `client_options.h` / `server_options.h` / `master_options.h`，各角色入口（client Assemble / server main / master main）只收各自 Options 并校验
- [ ] client 硬编码 `BrpcRpcAdapter rpc{3000}` / `CompressTaskQueue queue{8}` / 单 worker 改为读取 ClientOptions
- [ ] 全仓 22 文件 54 处 Options 引用迁移，保留过渡别名；server/master 测试同步迁移
- [ ] 新增各角色非法配置校验单测（0/负值/越界）
- [ ] `ctest` 全绿（含 2 个 smoke），设计文档 §4.1/§5 配置表同步
