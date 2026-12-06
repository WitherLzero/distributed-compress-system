// 库配置结构体：全部可配置项经 Options 值注入（§6.2.1）。
// 数值默认值均为占位，联调期标定（§5.6）；库内禁止 gflags（§6.2.3 边界纪律 2）。
#pragma once

#include <cstdint>
#include <string>

namespace compress {

struct Options {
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

  // 判死参数（§3.2：阈值按心跳周期倍数设定，扫描周期远小于阈值）
  int heartbeat_interval_sec = 5;  // server 心跳周期
  int death_ttl_sec = 20;          // 判死阈值 = 心跳间隔 × 4，容忍偶发丢失与抖动
  int death_scan_interval_sec = 2; // 判死扫描周期，1~2s 取上限

  // server 执行模型（票 06 CP6 装配参数）：
  // 内存预算 ≈ queue_capacity×payload + worker_count×(payload + out≈payload×1.125)
  // 以 4MB 块计：32×4MB + 4×4.5MB ≈ 146MB；容量产生延迟而非拒绝，超发缓冲
  int server_worker_count = 0;    // 压缩 worker 线程数；0 = 按硬件并发自动
                                  // （std::thread::hardware_concurrency，下限 1）。
                                  // 压缩为 CPU 密集，与核数对齐；联调/测试显式指定固定值
  int server_queue_capacity = 32; // 有界排队缓冲；容量+线程=系统容量上限（§5.5 背压）
  int max_task_age_ms = 10000;    // 出队超龄阈值（§5.5，第5课反馈 E9）：任务入队到出队
                                  // 超龄直接 FAILED 不压（client 早已超时，压完也是浪费）。
                                  // 默认 10s ≈ 2× LZMA 单任务时长；联调期标定（issue 06 / §5.6）
};

}  // namespace compress
