// 读取与解压路径（票 05，设计文档 §3.1.3 解压流程 + §4.3）：上层无感知——
// 未压缩块 pread 直通；已压缩块按 16B 条目 compressed_offset 随机定位切片、
// 本地解压返回原始字节（只解被读到的片，绝不整流解压）。
// 命中即 Bump（生块已压块一视同仁，票 05 讨论 m01768）：在途压缩任务逐切片比对
// 版本发现失效立刻止损（§3.1.4）；Bump 是命中后的第一个副作用，先于定位/解压/返回。
// 纯逻辑组件：不拥有线程，在调用方线程上同步执行；并发闸门（permits）随 CP3 加入。
#pragma once

#include <cstdint>
#include <string>

#include "compress/error_code.h"

namespace compress {

class BlockMetaView;
class RemoteFileAccessor;

class ReadPath {
 public:
  struct Deps {
    RemoteFileAccessor* files;  // 全部文件 IO 接缝（不拥有）
    BlockMetaView* meta;        // 命中 Bump（不拥有）
  };

  explicit ReadPath(Deps deps) : deps_(deps) {}

  /// pread 语义读块：offset 越界返回 kOk + 空串（EOF 截断对齐 pread）。
  /// 异常内捕：任何内部分配异常不外抛（§3.1.4 故障隔离）。
  CompressErr Read(const std::string& block_path, std::uint64_t offset, std::uint64_t len,
                   std::string* out) noexcept;

 private:
  CompressErr ReadImpl(const std::string& block_path, std::uint64_t offset, std::uint64_t len,
                       std::string* out);
  Deps deps_;
};

}  // namespace compress