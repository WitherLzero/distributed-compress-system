#include "compress/brpc_rpc_adapter.h"

#include <brpc/channel.h>
#include <brpc/controller.h>

#include <cerrno>  // EHOSTDOWN/ECONNREFUSED：连接层错误 brpc 透传系统 errno

#include "compress_service.pb.h"  // 防腐层内侧：pb 类型只出现在 .cpp

namespace compress {

BrpcRpcAdapter::BrpcRpcAdapter(int timeout_ms) : timeout_ms_(timeout_ms) {}

BrpcRpcAdapter::~BrpcRpcAdapter() = default;

RpcErr BrpcRpcAdapter::CallCompress(const std::string& server_addr,
                                    const ::compress::system::CompressRequest& req,
                                    std::string_view payload,
                                    ::compress::system::CompressResponse* resp,
                                    std::string* resp_payload) noexcept {
  // noexcept 边界铁壳软心（§6.2.3 ①）：IOBuf append / std::string 分配可能抛 bad_alloc，
  // 统一捕获转 kOther，绝不 terminate
  try {
    brpc::Channel* ch = ChannelFor(server_addr);
    if (ch == nullptr) {
      return RpcErr::kUnreachable;
    }
    brpc::Controller cntl;
    cntl.request_attachment().append(payload.data(), payload.size());  // IOBuf 拷贝进附件
    ::compress::system::CompressService_Stub stub(ch);
    stub.Compress(&cntl, &req, resp, nullptr);  // 同步：线程挂起至响应或超时
    if (cntl.Failed()) {
      switch (cntl.ErrorCode()) {
        case brpc::ELIMIT:
          return RpcErr::kLimited;
        case brpc::ELOGOFF:
          return RpcErr::kLogoff;
        case brpc::ERPCTIMEDOUT:
          return RpcErr::kTimeout;
        case EHOSTDOWN:      // 对端宕机：系统 errno，brpc 透传
        case ECONNREFUSED:  // 连接被拒：系统 errno
          return RpcErr::kUnreachable;
        default:
          return RpcErr::kOther;
      }
    }
    cntl.response_attachment().copy_to(resp_payload);
    return RpcErr::kOk;
  } catch (...) {
    return RpcErr::kOther;
  }
}

brpc::Channel* BrpcRpcAdapter::ChannelFor(const std::string& server_addr) {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = channels_.find(server_addr);
  if (it != channels_.end()) {
    return it->second.get();
  }
  auto ch = std::make_unique<brpc::Channel>();
  brpc::ChannelOptions opts;
  opts.timeout_ms = timeout_ms_;
  if (ch->Init(server_addr.c_str(), &opts) != 0) {
    return nullptr;  // 不缓存失败：对端复活后下次调用重试建连
  }
  brpc::Channel* raw = ch.get();
  channels_.emplace(server_addr, std::move(ch));
  return raw;
}

}  // namespace compress
