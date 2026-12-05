// brpc 生产适配器：IRpcAdapter 的 brpc channel 实现（票 03 CP1）。
// channel 按地址缓存复用（brpc::Channel 线程安全，内建连接池）；超时在 channel 级
// 配置，调用线程同步阻塞——worker 模型下背压自然（§7.3）。
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "compress/rpc_adapter.h"

namespace brpc {
class Channel;
}

namespace compress {

class BrpcRpcAdapter : public IRpcAdapter {
 public:
  // 构造/析构外联到 .cpp：map 值持有 unique_ptr<Channel>，此处 Channel 仅前置声明；
  // 内联构造的异常清理路径与析构都要求完整类型，且不该把 brpc 头传染给所有调用方
  explicit BrpcRpcAdapter(int timeout_ms);
  ~BrpcRpcAdapter() override;

  RpcErr CallCompress(const std::string& server_addr,
                      const ::compress::system::CompressRequest& req, std::string_view payload,
                      ::compress::system::CompressResponse* resp,
                      std::string* resp_payload) noexcept override;

 private:
  brpc::Channel* ChannelFor(const std::string& server_addr);  // 惰性建连，缓存复用

  const int timeout_ms_;
  std::mutex mu_;
  std::map<std::string, std::unique_ptr<brpc::Channel>> channels_;
};

}  // namespace compress
