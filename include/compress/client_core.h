// ClientCore —— 宿主（datanode）嵌入 client 的动态库入口（设计文档 §6.1）。
// 组合根：装配并持有全部组件；实现细节经 pImpl 隐藏（Options 前向声明亦可——
// 宿主源码只需头 + 动态库）。票 04 CP3 起 Start 拉起三线程：
//   ServerListSyncer（master 同步）→ CompressExecutor（worker）→ ColdScanner（扫描）；
// Shutdown 逆序收尾：scanner.Stop → syncer.Stop → executor.Shutdown
//   （先断任务来源，再断服务发现，最后排干队列）。
// 线程随 Start 启动、随 Shutdown 退出，均 cv 唤醒即退，不挂死宿主进程（票 04 ⑤）。
#pragma once

#include <cstdint>
#include <string>

#include "compress/client_export.h"
#include "compress/error_code.h"

namespace compress {

class IBlockCatalog;
struct ClientOptions;

class COMPRESS_CLIENT_EXPORT ClientCore {
 public:
  ClientCore();
  ~ClientCore();  // 内部调 Shutdown

  ClientCore(const ClientCore&) = delete;
  ClientCore& operator=(const ClientCore&) = delete;

  // 装配：校验 Options、创建全部组件并接线。cold catalog 由宿主实现（决策⑥）。
  CompressErr Assemble(const ClientOptions& opts, IBlockCatalog* catalog) noexcept;
  // 启动：清扫 .tmp 残留 → 拉起三线程。须在 Assemble 之后调用。
  CompressErr Start() noexcept;
  // 停机：逆序停三线程并 join，幂等。
  void Shutdown() noexcept;
  // 读路径（票 05）：pread 语义读取块数据；未压缩直通、已压缩本地解压，
  // 命中即 Bump 版本（在途压缩任务止损，§3.1.4）。未 Assemble、未 Start 或 Shutdown 后
  // 均返 kWrongState（服务中操作要求 Running 态，review S7）。
  // data_id 即块文件路径（票 06 验收⑦ 裁定）：块 ID→路径翻译归宿主账本/集成层，
  // client 不按 data_dir 反解块 ID（宿主内部结构不进 client）。
  CompressErr Read(const std::string& data_id, std::uint64_t offset,
                   std::uint64_t len, std::string* out) noexcept;

 private:
  struct Impl;
  Impl* impl_ = nullptr;  // 裸指针 + new/delete：noexcept 构造期无分配异常路径
};

// 库版本（ADR-0005 冻结接口）：宿主启动时校验兼容性。
COMPRESS_CLIENT_EXPORT const char* Version() noexcept;

}  // namespace compress