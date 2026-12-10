// compress_server 角色配置（票 13 / PR#4 review Sp2+C4）：进程入口注入，不暴露给 client 宿主。
// server 无状态、不落盘，不消费 temp_dir / 扫描阈值等 client 字段。
#pragma once

#include <string>

#include "compress/error_code.h"

namespace compress {

struct ServerOptions {
  std::string master_addr = "127.0.0.1:8001";  // master 地址（首报即注册 + 周期心跳）

  // server 执行模型（票 06 CP6 装配参数）：
  // 内存预算 ≈ queue_capacity×payload + worker_count×(payload + out≈payload×1.125)
  // 以 4MB 块计：32×4MB + 4×4.5MB ≈ 146MB；容量产生延迟而非拒绝，超发缓冲
  int worker_count = 0;    // 压缩 worker 线程数；0 = 按硬件并发自动
                           // （std::thread::hardware_concurrency，下限 1）。
                           // 压缩为 CPU 密集，与核数对齐；联调/测试显式指定固定值
  int queue_capacity = 32; // 有界排队缓冲；容量+线程=系统容量上限（§5.5 背压）
  int max_task_age_ms = 10000;  // 出队超龄阈值（§5.5，第5课反馈 E9）：任务入队到出队
                                // 超龄直接 FAILED 不压（client 早已超时，压完也是浪费）。
                                // 默认 10s ≈ 2× LZMA 单任务时长；联调期标定（issue 06 / §5.6）
};

// 入口校验：非法返回 kInvalidArg；合法返回 kOk。
CompressErr ValidateServerOptions(const ServerOptions& opts) noexcept;

}  // namespace compress
