// 单块压缩管线编排（票 03 CP1）：手工指定一个冷块走通完整压缩管线（§3.1.3 + §4.2）。
// 纯逻辑组件：不拥有线程，依赖全部构造注入，测试可脱离线程直接驱动 ProcessOne；
// executor 线程包装（Pop 循环）随 issue 04 扫描驱动接线。
// 范围（CP1）：浅压 happy path + 收益校验 + temp/rename 原子替换 + rename 前读回校验；
// 版本号止损结构就位（逐切片比对 + 回写前二次校验），注入测试在 CP3；
// CP2 起支持深压：浅压块先本地解压还原原料，再走同一管线发 LZMA（§3.1.3）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace compress {

enum class CompressLevel : std::uint8_t;
class BlockMetaView;
class IRpcAdapter;
class RemoteFileAccessor;
class ServerListCache;

class CompressPipeline {
 public:
  struct Deps {
    ServerListCache* cache;  // 随机选点（不拥有）
    IRpcAdapter* rpc;        // RPC 接缝（不拥有）——fake 即故障注入点
    RemoteFileAccessor* files;     // 全部文件 IO 接缝（不拥有）——「读一次」取证点
    BlockMetaView* meta;           // 版本号比对（不拥有）
    std::string temp_dir;          // AtomicReplacer 临时目录；空 = <目标目录>/.tmp/
    double min_saving_ratio = 0.10;          // §5.4 整块节省率阈值（按落盘总字节）
    std::size_t slice_size = 4 * 1024 * 1024;  // 切片定长（§6.1.4）
    int max_attempts = 3;            // RPC 失败重试上限（含首发，§5.3 退避重选）
    std::uint32_t backoff_ms = 100;  // 退避初值，逐次 ×2，封顶 2s
  };

  enum class Result : std::uint8_t {
    kReplaced,      // 压缩并原子替换成功
    kNoGain,        // 收益不足（含膨胀）：保留原数据不回写（§5.4）
    kNoServer,      // 缓存空：无可选实例（master 未就绪/实例全灭）
    kRpcFailed,     // RPC 层失败或 server 业务 FAILED，退避重选重试耗尽（§5.3）
    kCancelled,     // 版本号变更：任务取消止损（§3.1.4）
    kIoError,       // 本地文件 IO 失败
    kVerifyFailed,  // rename 前读回校验失败：未替换，原数据不动
    kInternal,      // 内部异常（bad_alloc 等）被 noexcept 外壳捕获（§6.2.3 ①）
  };

  explicit CompressPipeline(Deps deps) : deps_(deps) {}

  /**
   * @brief 处理一个冷块：读一次留内存 → 随机选点 → 逐切片 RPC → 收益校验 →
   *        temp + 读回校验 → 原子替换。原始数据全程只在内存一份（§3.1.4 重试粒度）。
   */
  Result ProcessOne(const std::string& block_path, CompressLevel level) noexcept;

 private:
  // 工序本体：内部分配可抛异常，由 ProcessOne 外壳统一捕获（铁壳软心）
  Result ProcessOneImpl(const std::string& block_path, CompressLevel level);

  Deps deps_;
};

}  // namespace compress
