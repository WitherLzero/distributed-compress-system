# 14: include/ 公开头面收敛为宿主契约（闭环 PR#4 review S5）

**What to build:** PR#4 review S5 + 架构轮目录治理（用户已拍板推进）。
票 13 后 `include/compress/` 平铺 23 个头，但宿主实际只需 5 个契约头，
`server_list_syncer.h` 等内部头直接暴露且把 `brpc/channel.h` 等内部依赖带进公开面；
叠加 CMake 中 `BRPC::brpc` 为 PUBLIC，宿主链接 .so 即被传染 brpc 头文件路径。

目标结构：

- `include/compress/` 仅保留宿主 ABI 契约 5 头：
  `client_core.h` / `client_export.h` / `error_code.h` / `block_catalog.h` / `client_options.h`。
- `src/client/`：client 内部 13 头（含过渡垫片 `options.h`）随实现同目录私有存放。
- `src/meta/`（2）、`src/codec/`（1）、`src/common/`（1）、`src/master/`（1）、`src/server/`（1）：
  回归各自模块目录，经 target_include_directories 传递，不回摆 include/。

**Blocked by:** 与票 13 同处架构轮分支；13 → 14 串行（已完成）。

**Status:** completed

- [x] `include/compress/` 收敛为 5 个宿主契约头，其余 18 个头文件经 `git mv` 移入 `src/` 对应模块并更新全仓 #include
- [x] `compress_client` 的 `BRPC::brpc`（及 `Threads::Threads`）由 PUBLIC 降为 PRIVATE；内部单测经 `compress_client_testing` 获取私有 include
- [x] 导出符号数不变（`nm -D --defined-only` 仍 16）；`ldd -r` 无 undefined
- [x] 独立宿主最小编译冒烟：仅用 `-Iinclude -Lbuild/src/client -lcompress_client`（不传 brpc/gflags/protobuf include 或 -pthread）编译并链接运行成功
- [x] `ctest` 22/22 全绿（含 4 个进程级 smoke，123.67s）

## 台账

- 计数口径：票 13 后 `include/compress/` 共 23 头 → 5 宿主契约头 + 18 内部头（client 13 / meta 2 / codec 1 / common 1 / master 1 / server 1）。
- `options.h` 裁决：移至 `src/client/options.h` 作内部过渡垫片，仅保留 `#include "compress/client_options.h"` + `using Options = ClientOptions;`，删除对 server/master 头的伞入（否则客户端测试会被迫包含 server/master 头）。真实宿主侧 `smoke_client_host.cc` 与链真 .so 的 `client_core_test.cc` 改用公开 `compress/client_options.h` + `ClientOptions`。
- `compress_client_testing`（内部静态测试替身，不交付）保留 PUBLIC `src/client` include 目录与 BRPC/meta/codec 头路径，供直接 include 内部头的单测使用；`task_queue_test` / `server_list_cache_test` 由裸链 `compress_api` 改链 `compress_client_testing`。
- 验证实证：`include/compress/` = 5 头；导出符号 16（9 T + 7 W/u，0 第三方）；`ldd -r` 无 undefined；独立宿主程序编译运行输出 `version=0.5.0-week5` / `assemble_empty=0` / `assemble_bad=1`。
