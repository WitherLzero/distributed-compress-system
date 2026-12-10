// compress_master 角色配置（票 13 / PR#4 review Sp2+C4）：进程入口注入，不暴露给 client 宿主。
// 判死周期由 master 单源裁定，经心跳响应 beat_interval_ms 下发给 server。
#pragma once

#include "compress/error_code.h"

namespace compress {

struct MasterOptions {
  // 判死参数（§3.2：阈值按心跳周期倍数设定，扫描周期远小于阈值）
  int heartbeat_interval_sec = 5;   // server 心跳周期（beat_interval_ms）
  int death_ttl_sec = 20;           // 判死阈值 = 心跳间隔 × 4，容忍偶发丢失与抖动
  int death_scan_interval_sec = 2;  // 判死扫描周期，1~2s 取上限
};

// 入口校验：非法返回 kInvalidArg（如 death_ttl_sec <= heartbeat_interval_sec）；合法返回 kOk。
CompressErr ValidateMasterOptions(const MasterOptions& opts) noexcept;

}  // namespace compress
