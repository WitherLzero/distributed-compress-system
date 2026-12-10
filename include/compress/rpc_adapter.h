// RPC 执行层接缝（设计文档 §7.2 注，票 03 CP1 定稿）：编码/连接/超时的唯一抽象。
// 生产实现 = BrpcRpcAdapter（brpc channel，同步阻塞）；测试 = Fake（注入 ELIMIT/超时）。
// 同步语义与 executor worker 模型配套：worker 阻塞等响应，背压自然（§7.3）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace compress::system {
class CompressRequest;  // proto 前向声明（生成头在构建期产出）
class CompressResponse;
}  // namespace compress::system

namespace compress {

// RPC 层失败分类：client 重试策略的输入（§5.5：满=立即改投；停机=改投+短期降权）。
// 业务失败（CompressResponse.result=FAILED）不在此列——那是链路正常的执行失败。
enum class RpcErr : std::uint8_t {
  kOk = 0,       // RPC 层成功（业务结果看 resp.result）
  kTimeout,      // 超时（ERPCTIMEDOUT）
  kUnreachable,  // 连接失败/对端不可达（EHOSTDOWN/ECONNREFUSED 等）
  kLimited,      // ELIMIT：server 队列满——立即改投，不算实例死亡
  kLogoff,       // ELOGOFF：server 停机中——改投 + 对该实例短期降权
  kOther,        // 其余 RPC 层失败
};

class IRpcAdapter {
 public:
  virtual ~IRpcAdapter() = default;

  /**
   * @brief 同步压缩调用：原始数据经请求附件，压缩结果经响应附件（§6.1.3）。
   * @param server_addr  选点结果 "ip:port"
   * @param req          请求消息（data_id/origin_len/level/version）
   * @param payload      原始数据切片视图（仅调用期有效，实现方负责拷贝进附件）
   * @param resp         响应消息；kOk 时业务结果看 resp->result()
   * @param resp_payload 压缩数据附件；仅 kOk 时填充
   * @return kOk = RPC 层成功；非 kOk = RPC 层失败，resp/resp_payload 内容未指定
   */
  virtual RpcErr CallCompress(const std::string& server_addr,
                              const ::compress::system::CompressRequest& req,
                              std::string_view payload,
                              ::compress::system::CompressResponse* resp,
                              std::string* resp_payload) noexcept = 0;
};

}  // namespace compress
