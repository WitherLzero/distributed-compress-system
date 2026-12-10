// compress_client 角色配置（票 13 / PR#4 review Sp2+C4）：宿主经 Assemble 值注入。
// 数值默认值均为占位，联调期标定（§5.6）；库内禁止 gflags（§6.2.3 边界纪律 2）。
#pragma once

#include <cstdint>
#include <string>

#include "compress/error_code.h"

namespace compress {

struct ClientOptions {
  std::string data_dir;                        // 扫描根目录（块文件所在）
  std::string master_addr = "127.0.0.1:8001";  // master 地址
  // 冷数据扫描周期：默认 1 天（第 4 课反馈定稿）——触发阈值是天级（7/14 天），
  // 扫描粒度与阈值同量级即可，无需高频遍历元数据（§3.1.3）；联调/测试显式调小。
  int scan_interval_sec = 86400;
  // 解压并发闸门（票 05）：同时在解压的读请求上限，超出即 kBusy 由调用方稍后重试。
  // 每 permit 峰值 ≈ 2×切片（packed+plain）≈ 8MB，默认 4 ≈ 32MB 封顶（§7.4 预算）
  std::uint32_t read_decompress_permits = 4;
  std::uint64_t cold_shallow_age_sec = 7 * 86400;   // 浅压触发：距最后访问 ≥ 7 天且未压缩
  std::uint64_t cold_deep_age_sec = 14 * 86400;     // 深压触发：≥ 14 天且当前浅压态
  double min_saving_ratio = 0.10;  // 整块节省率阈值，低于则放弃压缩（§5.4）
  std::string temp_dir;            // AtomicReplacer 临时目录；空 = <目标目录>/.tmp/。
                                   // 消费方 = compress_client 回写路径（W5）：datanode 宿主
                                   // 启动清扫 + 原子替换均发生在 client 侧（§3.1.4）；server
                                   // 不落盘，不消费本字段。
                                   // 须与目标文件同卷（st_dev 校验，跨卷 Open 即拒绝）

  // client 实例发现（票 02）：列表同步周期。收敛时延 = master 判死 TTL + 扫描周期 + 本周期，
  // 被 TTL(20s) 主导，周期再小收益淹没；master 侧 QPS = N_client / 周期，
  // 千级 client / 5s ≈ 200 QPS 单方法无压力（公式先于数字，MaxConcurrencyOf 先例）。
  int list_sync_interval_sec = 5;
  // client 稳定标识（datanode 身份）：GetWorkersInfo 携带；master 当前不消费（proto 前向
  // 字段，为可观测性预留，理由见 §6.1.1）。
  // 装配契约（reviewer Challenge-1 答疑）：只能由宿主在 Create(Options) 时注入其节点身份
  // （存储集群节点 ID 或 ip:port）——宿主唯一知道自己是谁，.so 无从得知；不读配置文件
  // （第二真相源），不自动填 hostname/pid（会把临时值洗成看似真实的值，比空更糟）。
  // 空 = 宿主未装配的诚实 unknown，master 未来消费时必须容忍空。
  // 唯一性预期：每 datanode 宿主唯一（一宿主一 datanode 一 .so 实例）。
  std::string client_id;

  // —— client 容量与超时旋钮（票 13 暴露，原硬编码于 ClientCore::Impl）——
  int rpc_timeout_ms = 3000;     // CallCompress 单次 RPC 超时（§7.2 缺省 3s）；
                                 // 票 08 将在此基础上引入按块大小缩放（系数见票 08）
  int worker_count = 1;          // 压缩 worker 线程数（默认 1：HDD 节点随机 IO 预算，§7.3）
  int queue_capacity = 8;        // 扫描→压缩候选有界队列容量；满时拒绝，下轮重扫（§7.4）
};

// 装配期校验（§6.2.1）：非法返回 kInvalidArg；合法返回 kOk。
CompressErr ValidateClientOptions(const ClientOptions& opts) noexcept;

}  // namespace compress
