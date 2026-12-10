// master_service_impl.h —— MasterService 的 BRPC 实现（第5课反馈 A：两 service 合一）。
// Heartbeat：首报心跳即注册（Upsert）；GetWorkersInfo：查询原样返回注册表全量
// （不排序、不二次过滤——选点由 client 随机自选，§3.2 职责划分）。
// 时间戳由 master 侧 Clock 统一取值（事件时间不信任调用方）。
#pragma once

#include <chrono>

#include "compress_service.pb.h"
#include "server_manager.h"

namespace compress {

class MasterServiceImpl : public system::MasterService {
 public:
  MasterServiceImpl(ServerManager& manager, Clock clock,
                    std::chrono::milliseconds ttl_ms,
                    std::chrono::milliseconds beat_interval_ms);
  void GetWorkersInfo(google::protobuf::RpcController* cntl,
                      const system::WorkersInfoRequest* req,
                      system::WorkersInfoResponse* resp,
                      google::protobuf::Closure* done) override;
  void Heartbeat(google::protobuf::RpcController* cntl,
                 const system::HeartbeatRequest* req,
                 system::HeartbeatResponse* resp,
                 google::protobuf::Closure* done) override;

 private:
  ServerManager& manager_;
  Clock clock_;
  std::chrono::milliseconds ttl_;
  std::chrono::milliseconds beat_interval_;
};

}  // namespace compress
