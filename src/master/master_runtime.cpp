#include "master_runtime.h"

#include <butil/logging.h>  // brpc 内嵌日志：与系统 glog 互斥（双 -v 注册），链接 BRPC 的二进制统一走这里
#include <brpc/controller.h>
#include <chrono>

namespace compress {

namespace {

Clock RealClockMs() {
  return [] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
}

}  // namespace

MasterRuntime::MasterRuntime(MasterOptions options, Clock clock)
    : options_(std::move(options)),
      manager_(clock ? clock : RealClockMs(),
               std::chrono::seconds(options_.death_ttl_sec),
               std::chrono::seconds(options_.death_scan_interval_sec)),
      master_svc_(manager_, clock ? clock : RealClockMs(),
                  std::chrono::seconds(options_.death_ttl_sec),
                  std::chrono::seconds(options_.heartbeat_interval_sec)) {}

MasterRuntime::~MasterRuntime() { Stop(); }

int MasterRuntime::Start(int port) {
  if (server_.AddService(&master_svc_, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
    LOG(ERROR) << "AddService MasterService failed";
    return -1;
  }

  // 慢 handler 并发上限（写者饿死解法阶梯第一层：入口限并发，读者数有上界）。
  // 算账：心跳 300 实例 × 5s 周期 = 60 QPS，256 上限 ≈ 4 倍冗余；查询由 client
  // 周期拉取（§3.2），64 上界防慢 handler 并发打爆。语义是熔断阀门不是容量规划。
  // storm 实测标定（2026-11-25）：300 渐起/300 爆发/1000 爆发三档零失败，
  // CPU profile 平（最大单帧 2.67%），在途并发远低于上限，64/256 维持。
  // 第5课反馈 A：两 service 合一后，限流路径统一挂在 MasterService 下。
  server_.MaxConcurrencyOf("compress.system.MasterService.GetWorkersInfo") = 64;
  server_.MaxConcurrencyOf("compress.system.MasterService.Heartbeat") = 256;

  brpc::ServerOptions opts;
  opts.idle_timeout_sec = -1;
  if (server_.Start(port, &opts) != 0) {
    LOG(ERROR) << "master Start failed, port=" << port;
    return -1;
  }
  port_ = server_.listen_address().port;

  manager_.Start();  // 判死扫描线程随服务就绪启动（原 DeathScanner，第5课反馈 D 并入）
  LOG(INFO) << "master listening on port " << port_
            << " ttl=" << options_.death_ttl_sec << "s"
            << " scan=" << options_.death_scan_interval_sec << "s";
  return port_;
}

void MasterRuntime::Stop() {
  manager_.Stop();  // 先停扫描（其对注册表的访问随线程退出终结）
  server_.Stop(0);  // 再停 BRPC：拒绝新请求，等在途请求收尾
  server_.Join();
}

CompressErr ValidateMasterOptions(const MasterOptions& opts) noexcept {
  if (opts.heartbeat_interval_sec < 1 || opts.death_scan_interval_sec < 1 ||
      opts.death_ttl_sec <= opts.heartbeat_interval_sec) {
    return CompressErr::kInvalidArg;
  }
  return CompressErr::kOk;
}

}  // namespace compress
