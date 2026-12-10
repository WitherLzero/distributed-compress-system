// block 元信息源接缝：扫描器的输入（设计文档 §3.1.3「进程内存清单，不遍历文件系统」）。
// 真实环境由 datanode 宿主实现（其内存 block 索引，含 atime）；测试用 fake。
// 防腐层：扫描器只依赖本接口，不认识宿主类型（与 IRpcAdapter 同一套路）。
#pragma once

#include "compress/client_export.h"

#include <cstdint>
#include <string>
#include <vector>

namespace compress {

struct BlockMeta {
  std::string path;         // 块文件路径
  // 最后一次访问时间（Unix 秒）——冷热判定的唯一输入。
  // atime 真相由宿主账本供给（§3.1.3）：真实宿主从自己的内存 block 索引/访问
  // 流水记账，不读文件系统 stat。实现本接口时禁止照抄 mock 的 stat-atime 形态——
  // noatime 挂载下读对 atime 不可见，热块会被误判为冷（票 06 CP1 设计挑战-1 裁决）。
  std::uint64_t atime_sec;
  std::uint64_t mtime_sec;  // 内容最后修改时间（Unix 秒）——文件指纹：本系统任何
                            // 内容变化都是换新文件（temp+rename），mtime 必变
};

class COMPRESS_CLIENT_EXPORT IBlockCatalog {
 public:
  virtual ~IBlockCatalog() = default;
  // 取当前全量 block 元信息快照（值语义返回，调用方持有副本随意消费）
  virtual std::vector<BlockMeta> Snapshot() const = 0;
};

}  // namespace compress
