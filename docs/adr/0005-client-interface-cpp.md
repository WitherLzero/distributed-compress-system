# ADR-0005: compress_client 对外接口回退为 C++ 接口

- **Status**: Accepted（2026-11-03 第 3 课导师反馈确认方向；**2026-11-07 接口形态经 issue 02-A 讨论定稿**，见「已定接口形态」节；**2026-12-09 实施回填（as-built）**，见末节）
- **Date**: 2026-11-03
- **Deciders**: 导师（第 3 课会议）+ 林昕祺（学员）

## Context

[ADR-0003](0003-c-abi-client-interface.md) 决定 `compress_client` 对宿主暴露 C ABI 最小函数集（`ccl_*` 6 函数），理由之一是"C++ 无稳定 ABI，宿主与库为独立编译的二进制"。

第 3 课（2026-11-03）导师反馈重新审视了这一前提：

- **宿主假设是类 HDFS 的 C++ 系统**：宿主进程本身就是 C++ 编写，与 `compress_client` 同语言，不存在跨编译器/跨语言的 ABI 不稳定问题——C ABI 解决的是一个本项目不存在的问题；
- **C ABI 增加复杂度且易出错**：C 接口需要手工管理内存所有权、异常边界转换、不透明句柄等，对实习项目的实现与调试都是额外负担；
- **跨语言（Java JNI）才需要 C ABI**：若宿主为 Java 等异构语言，JNI 调用 C 接口在工程上极易 crash，除非确有跨语言需求，不应预先支付 C ABI 的成本。

## Decision

`compress_client` 对外接口由 C ABI 回退为 **C++ 接口**。具体形态（函数式 vs 类、错误码 vs 异常、头文件组织）经讨论定稿后更新设计文档 §6.2 / §7.2（见 issue 02-A）。

本 ADR **取代 ADR-0003**。

## 已定接口形态（2026-11-07，issue 02-A 定稿）

对外接口收敛为「一个类 + 一个配置结构体 + 一个错误码枚举」（`include/compress_client/client.h`，宿主唯一可见头文件，Pimpl 隐藏内部类型）：

```cpp
namespace compress::client {

enum class CompressErr { kOk = 0, kInvalidArg, kWrongState, kIo,
                         kBufSmall, kBusy, /* …§5.5 体系… */ };

struct Options {                  // 全部可配置项；数值默认值占位、联调标定（§5.6）
    std::string data_dir;
    std::string master_addr = "127.0.0.1:8001";
    int scan_interval_sec = 30;
    double min_saving_ratio = 0.10;      // 整块节省率阈值，低于则放弃压缩（见设计文档 5.4）
};

class Client {
public:
    static Result Create(const Options& opts, std::unique_ptr<Client>* out); // 只装配，不起线程
    CompressErr Start();              // 幂等
    CompressErr Read(const std::string& path, uint64_t offset,
                     void* buf, size_t cap, size_t* out_len);  // 同步、可多线程并发
    void Shutdown() noexcept;         // 幂等
    ~Client();                        // 未 Shutdown 则自动兜底（RAII）
};

const char* Version() noexcept;       // 宿主启动时校验兼容性
}
```

四条接口纪律：

1. **接口 `noexcept`**：库内异常在边界统一 catch 转 `CompressErr`。ADR-0003 时代「异常不得穿越边界」的纪律保留，理由从「C ABI 约束」改为「一个库内 bug 不应 terminate 宿主进程」；
2. **库内禁止 `DEFINE_*`（gflags）**：gflags 注册表是进程级全局且扁平无命名空间，库在 dlopen 时注册与宿主冲突即 abort；且库 flag 的值只能经宿主命令行传入，构成对宿主启动契约的隐式耦合。gflags 仅用于带 `main()` 的二进制（master / server / mock_datanode），库配置一律经 `Options` 注入；
3. **`Read` 对齐 POSIX `pread`**：调用方出 buffer、同步阻塞、多线程并发；缓冲不足时 `*out_len` 带回所需容量返回 `kBufSmall`（继承 C ABI 版 `CCL_EBUFSMALL` 语义）；
4. **零 dlopen 期静态初始化**：全部装配收进显式 `Create`（继承自 ADR-0003 纪律）。

## Rationale

- 同语言集成的动态库应使用自然的 C++ 接口（类 + 异常/错误码），避免 C 外壳的转发损耗与出错面；
- 6 周实习项目的工程复杂度应集中在分布式压缩核心，而非边界胶水层；
- 若未来出现跨语言宿主需求，可在 C++ 接口之上再包一层 C ABI 导出（增量扩展，不回退本决策）。

## Consequences

**正面**

- 接口形态自然，宿主集成代码量减少，无 `extern "C"` 边界纪律负担；
- 可直接使用 C++ 类型（`std::string`、`std::span` 等）传递元信息，减少手工序列化。

**负面 / 代价**

- 失去"跨编译器/跨语言即插即用"的属性——若宿主为异构语言，需要额外包装层；
- 接口变更需要与宿主同步编译（同语言下为常规操作）。

## 实施回填（as-built，2026-12-09，PR #4 review 裁决）

实现事实与「已定接口形态」存在漂移。裁决：**以实现为准、本节回填入档**；漂移不构成违规——四条接口纪律的实质全部达成（见末节核对），且实现已被 130+ 测试钉死为事实合同。定稿记录保留原貌作历史。

### 实现事实

- 入口类为 `compress::ClientCore`（`include/compress/client_core.h`）；**无 `compress::client::Client` 门面**。设计文档曾规划门面转发层（§6.2.1 上方），按票 03 CP1 Challenge-2 同逻辑裁掉：零行为收益的翻译壳，不建。
- 装配为显式两步 `Assemble(const ClientOptions&, IBlockCatalog*) → Start()`，替代 `static Create(opts, unique_ptr*)`。新增 `IBlockCatalog` 宿主契约（`include/compress/block_catalog.h`）：宿主经回调供给块元信息快照（`Snapshot()`，值语义返回），清单内存与 atime 真相归宿主账本——这是设计文档 §3.1.3「进程内存清单、不遍历文件系统」纪律的必答题，定稿时未回答，实现阶段补完（非随意加戏）。
- `Read(data_id, offset, len, std::string* out)`：**string 出参**，替代 `void* buf + cap + out_len` 的 pread 形态。

### Read 形态裁决（review Challenge-2 二选一：维持 string 出参）

1. **容量协商在格式层被消灭，而非转嫁宿主**：切片原始长度由文件头定长推导（`i × slice_size`，ADR-0006），解压前缓冲尺寸已知（读路径按 `slice_origin` 精确分配，read_path.cpp）。pread 形态最难的「容量从哪来」在库内已解决且测过；在宿主边界重推一遍 = 出错面不变、实现次数 ×N。
2. **错误面收敛**：宿主可见错误码全为状态/参数/IO 类；容量类（kBufSmall/kBusy 一族）内化消化。
3. **所有权仍单向**：库分配 → 宿主接收（string*），void* buf 的宿主侧失败模式（缓冲生命周期/cap 算错/部分填充误读）整类消除。设计文档 §6.2.3③ 方向反转、纪律实质不变。
4. **已兑现资产**：Assemble 注入 IBlockCatalog（与库内部 IRpcAdapter/RemoteFileAccessor 三缝）是 22 组测试 + chaos 三幕无宿主可跑的直接前提。
5. **代价记账**：string 出参多一次窗口拷贝；GB 级读窗有翻倍扩容毛刺（本系统读窗为 datanode 块读，相对解压 CPU 为噪音）。**重新入场条件**：出现零拷贝/宿主池化缓冲硬需求（io_uring 注册缓冲一类）时，pread 形态连同 Version() 容量协商一起重新设计，并升级本 ADR。

### kBufSmall 分层归属（review「死码」判定修正）

pread 形态缺席宿主边界 ≠ kBufSmall 死码。三层活用法：①ICodec 缝压缩侧容量协商（server worker slack 估算失败 → kBufSmall 精确报容量 → 扩容重调）；②ICodec 解压侧裸指针契约原语；③头部解析截断信号（区分「缓冲不足」与「数据损坏」）。枚举保留；宿主经 Read 边界不可达。

### IBlockCatalog 宿主契约形态（review Challenge-1）

回调式供给（参照 leveldb Env）：宿主实现 `Snapshot()` 返回全量块元信息副本（值语义），进程内清单由宿主账本持有；client 不遍历文件系统、不读 stat-atime。noatime 退化场景：mock 形态测试卷文件系统须挂 relatime（保证 atime 随读更新）；真实宿主走内存账本，不受影响。

### Version()

定稿冻结的 `const char* Version() noexcept` 实现曾缺失，随符号可见性收口（review I1，同一 PR）回填：导出白名单 = ClientCore + IBlockCatalog + Version 一小组，详见 `src/client/CMakeLists.txt`。

### 公开头面与依赖隔离（架构轮票 13/14）

`include/compress/` 收敛为唯一宿主契约面 5 头：`client_core.h` / `client_export.h` / `error_code.h` / `block_catalog.h` / `client_options.h`。
其余 18 个内部头全部下放 `src/` 对应模块（client 13、meta 2、codec/common/master/server 各 1）；`options.h` 降级为 `src/client/` 内部兼容垫片（仅 `using Options = ClientOptions;`，不伞入 server/master 头）。
`compress_client` 的 `BRPC::brpc` 与 `Threads::Threads` 由 PUBLIC 降为 PRIVATE：宿主仅用 `-Iinclude -Lbuild/src/client -lcompress_client`（不传 brpc/gflags/protobuf 头路径或 `-pthread`）即可编译、链接并运行，导出符号仍 16 个、`ldd -r` 无未定义符号。

### 接口纪律达成核对

1. **接口 noexcept**：达成（ReadPath::Read「铁壳软心」同纪律贯穿库边界）。
2. **库内禁 gflags**：达成（库内零 DEFINE_*）；可见性收口后 brpc/gflags 符号不再泄漏出动态符号表，gflags 双注册场景彻底消除。
3. **pread 对齐**：未采纳，见上裁决（协商在格式层消灭）。
4. **零 dlopen 期静态初始化**：达成（显式 Assemble + Start 两步装配）。

## 关联

- 取代：[ADR-0003](0003-c-abi-client-interface.md)（Superseded）
- 接口规格更新位置：ADR 本节为定稿记录；设计文档 §6.2 已按本节重写（2026-11-07，随 issue 02 A–D 全部定稿一次落）
- 讨论记录：`meeting/见识星球 昕棋 软件研发实习第3课.md`（01:05:31–01:07:39）；issue 02-A 讨论（2026-11-07）
