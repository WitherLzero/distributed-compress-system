// 测试共享黑盒故障注入道具（票 03 CP3 起）：可编程 RPC 错误脚本 + 调用内回调——
// 在压缩中途「作案」（删源文件 / Bump 版本 / 删块），全部不经生产代码接缝。
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "compress/codec.h"
#include "compress/rpc_adapter.h"
#include "compress_service.pb.h"

namespace compress {

class FakeRpcAdapter : public IRpcAdapter {
 public:
  std::function<void(int)> hook;  // 第 idx 次调用前执行
  std::vector<RpcErr> script;     // 第 idx 次调用返回的错误；耗尽后正常压缩
  int calls = 0;

  RpcErr CallCompress(const std::string& server_addr,
                      const ::compress::system::CompressRequest& req, std::string_view payload,
                      ::compress::system::CompressResponse* resp,
                      std::string* resp_payload) noexcept override {
    (void)server_addr;
    (void)req;
    const int idx = calls++;
    if (hook) {
      hook(idx);
    }
    const RpcErr e = idx < static_cast<int>(script.size()) ? script[idx] : RpcErr::kOk;
    if (e != RpcErr::kOk) {
      return e;
    }
    auto codec = CodecFactory::Create(CompressLevel::kShallow);
    std::string out(payload.size() + payload.size() / 255 + 64, '\0');  // LZ4 bound
    std::size_t out_len = 0;
    if (codec == nullptr ||
        codec->Compress(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size(),
                        reinterpret_cast<std::uint8_t*>(out.data()), out.size(), &out_len) !=
            CompressErr::kOk) {
      return RpcErr::kOther;
    }
    resp->set_result(::compress::system::OK);
    resp->set_compressed_len(out_len);
    resp_payload->assign(out.data(), out_len);
    return RpcErr::kOk;
  }
};

}  // namespace compress