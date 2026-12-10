# 14: include/ 公开头面收敛为宿主契约（闭环 PR#4 review S5）

**What to build:** PR#4 review S5 + 架构轮目录治理（用户已拍板推进）。
当前 `include/compress/` 平铺 20 个头，但宿主实际只引用 4 个（经 client_core.h 带入共 5 个），
`server_list_syncer.h` 等 15 个内部头直接暴露且把 `brpc/channel.h` 等内部依赖带进公开面；
叠加 CMake 中 `BRPC::brpc` 为 PUBLIC，宿主链接 .so 即被传染 brpc 头文件路径。

目标结构：

- `include/compress/` 仅保留宿主 ABI 契约 5 头：
  `client_core.h` / `client_export.h` / `error_code.h` / `block_catalog.h` / `client_options.h`（票 13 产出，本票先用 `options.h`）。
- `src/client/`：client 内部 11 头随实现同目录私有存放（scanner/executor/pipeline/queue/
  read_path/remote_file_accessor/rpc_adapter/brpc_rpc_adapter/server_list_cache/server_list_syncer/block_meta_view）。
- `src/meta/` 与 `src/codec/`：`compressed_file_header.h` / `atomic_replacer.h` / `codec.h`
  回归各自静态库私有目录（若 server 侧复用则改经 target_include_directories 私有传递，不回摆 include/）。

**Blocked by:** 与票 13 同处架构轮分支；建议 13 → 14 串行（避免 options.h 移动冲突）。

**Status:** ready-for-agent

- [ ] `include/compress/` 收敛为 5 个宿主契约头，其余头文件移入 `src/` 对应模块并更新全仓 #include
- [ ] `compress_client` 的 `BRPC::brpc` 由 PUBLIC 降为 PRIVATE；内部单测经 `compress_client_testing` 获取私有 include
- [ ] 导出符号数不变（`nm -D --defined-only` 仍 16 个 T 符号）；`ldd -r` 无 undefined
- [ ] 独立宿主最小编译冒烟：仅用 `-Iinclude -Lbuild -lcompress_client`（不传 brpc/gflags/protobuf include）编译并链接运行成功
- [ ] `ctest` 全绿（含 2 个 smoke）
