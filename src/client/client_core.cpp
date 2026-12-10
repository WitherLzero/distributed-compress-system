#include "compress/client_core.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <utility>

#include "compress/block_catalog.h"
#include "compress/block_meta_view.h"
#include "compress/brpc_rpc_adapter.h"
#include "compress/cold_scanner.h"
#include "compress/compress_executor.h"
#include "compress/compress_pipeline.h"
#include "compress/compress_task_queue.h"
#include "compress/client_options.h"
#include "compress/read_path.h"
#include "compress/remote_file_accessor.h"
#include "compress/server_list_cache.h"
#include "compress/server_list_syncer.h"

namespace compress {

struct ClientCore::Impl {
  ClientOptions opts;
  IBlockCatalog* catalog = nullptr;

  ServerListCache cache;
  std::unique_ptr<BrpcRpcAdapter> rpc;  // Assemble 按 opts.rpc_timeout_ms 创建
  BlockMetaView meta;
  RemoteFileAccessor files;
  ServerListSyncer* syncer = nullptr;   // 构造需 cache 引用，Assemble 时创建
  std::unique_ptr<CompressTaskQueue> queue;  // Assemble 按 opts.queue_capacity 创建
  CompressPipeline* pipeline = nullptr;
  ReadPath* read_path = nullptr;  // 票 05：读路径纯逻辑，Assemble 接线
  CompressExecutor executor;
  ColdScanner scanner;
  bool assembled = false;
  bool started = false;
};

ClientCore::ClientCore() : impl_(new (std::nothrow) Impl()) {}

ClientCore::~ClientCore() {
  if (impl_ == nullptr) {
    return;  // PR#4 review S3：构造期 nothrow new 失败，以下成员访问皆 UB
  }
  Shutdown();
  delete impl_->read_path;
  delete impl_->pipeline;
  delete impl_->syncer;
  delete impl_;
}

CompressErr ClientCore::Assemble(const ClientOptions& opts, IBlockCatalog* catalog) noexcept {
  if (impl_ == nullptr) {
    return CompressErr::kInternal;  // 构造期 nothrow new 失败，非调用方之错（票 04 台账 CP3-C2）
  }
  if (catalog == nullptr || ValidateClientOptions(opts) != CompressErr::kOk) {
    return CompressErr::kInvalidArg;
  }
  impl_->opts = opts;
  impl_->rpc.reset(new (std::nothrow) BrpcRpcAdapter(opts.rpc_timeout_ms));
  impl_->queue.reset(
      new (std::nothrow) CompressTaskQueue(static_cast<std::size_t>(opts.queue_capacity)));
  impl_->catalog = catalog;
  delete impl_->syncer;
  impl_->syncer = new (std::nothrow) ServerListSyncer(
      opts.master_addr, opts.client_id, impl_->cache,
      std::chrono::milliseconds(opts.list_sync_interval_sec * 1000));
  delete impl_->pipeline;
  CompressPipeline::Deps deps;
  deps.cache = &impl_->cache;
  deps.rpc = impl_->rpc.get();
  deps.files = &impl_->files;
  deps.meta = &impl_->meta;
  deps.temp_dir = opts.temp_dir;
  impl_->pipeline = new (std::nothrow) CompressPipeline(deps);
  if (impl_->pipeline == nullptr || impl_->syncer == nullptr || impl_->rpc == nullptr ||
      impl_->queue == nullptr) {
    // PR#4 review S3：旧件已拆除而新件缺失，陈旧的 assembled=true 会带 nullptr 成员闯 Start()
    impl_->assembled = false;
    return CompressErr::kInternal;
  }
  impl_->executor.Init(impl_->queue.get(), impl_->pipeline);
  impl_->scanner.Init(catalog, impl_->queue.get(), &impl_->files, impl_->opts);
  ReadPath::Deps rd;
  rd.files = &impl_->files;
  rd.meta = &impl_->meta;
  rd.decompress_permits = impl_->opts.read_decompress_permits;
  delete impl_->read_path;
  impl_->read_path = new (std::nothrow) ReadPath(rd);
  if (impl_->read_path == nullptr) {
    impl_->assembled = false;  // 同上：read_path 已先行拆除，Read() 必须被拦
    return CompressErr::kInternal;
  }
  impl_->assembled = true;
  return CompressErr::kOk;
}

CompressErr ClientCore::Start() noexcept {
  if (impl_ == nullptr || !impl_->assembled) {
    return CompressErr::kWrongState;
  }
  if (impl_->started) {
    return CompressErr::kOk;
  }
  // W4 票 06 移交：启动清扫 temp 目录 .tmp 残留（上次进程被杀的在途任务尸体）。
  // 模式过滤（reviewer CP4 Challenge-1）：只清 AtomicReplacer 命名 *.tmp.*，
  // temp_dir 可配置后不能假设独占目录。
  const std::string temp_dir =
      impl_->opts.temp_dir.empty() ? impl_->opts.data_dir + "/.tmp" : impl_->opts.temp_dir;
  std::error_code ec;
  for (const auto& ent : std::filesystem::directory_iterator(temp_dir, ec)) {
    if (ent.path().filename().string().find(".tmp.") != std::string::npos) {
      std::filesystem::remove(ent.path(), ec);
    }
  }
  // PR#4 review S1+S2：noexcept 边界内捕获子组件线程构造异常（std::system_error 逃逸即
  // terminate 宿主进程，§6.2.3①红线）；失败分支按启动逆序停已启动组件——原实现调
  // Shutdown() 回滚，但其守卫 !started 在此刻恒真，回滚是空操作，靠析构兜底。
  try {
    if (!impl_->syncer->Start()) {
      return CompressErr::kInternal;  // syncer 未起，无回滚负担
    }
    if (!impl_->executor.Start(impl_->opts.worker_count)) {
      impl_->syncer->Stop();
      return CompressErr::kInternal;
    }
    if (!impl_->scanner.Start()) {
      impl_->executor.Shutdown();
      impl_->syncer->Stop();
      return CompressErr::kInternal;
    }
  } catch (...) {
    impl_->executor.Shutdown();  // noexcept 幂等：未 Start 时直接返回
    impl_->syncer->Stop();       // noexcept 幂等：未 Start 时直接返回
    return CompressErr::kInternal;
  }
  impl_->started = true;
  return CompressErr::kOk;
}

void ClientCore::Shutdown() noexcept {
  if (impl_ == nullptr || !impl_->started) {
    return;
  }
  impl_->scanner.Stop();       // 先断任务来源
  impl_->syncer->Stop();       // 再断服务发现
  impl_->executor.Shutdown(); // 最后排干队列并 join
  impl_->started = false;
}

CompressErr ClientCore::Read(const std::string& data_id, std::uint64_t offset,
                             std::uint64_t len, std::string* out) noexcept {
  // PR#4 review S7：服务中操作要求 Running 态——当前 mock 读虽全本地（不依赖三线程），
  // 契约须对真实集成（远程读依赖 server 列表同步）保持稳定，拒绝 Assembled 半可用态。
  if (impl_ == nullptr || !impl_->assembled || !impl_->started) {
    return CompressErr::kWrongState;
  }
  // 当前 data_id 即块文件路径（票 05 决策①）；宿主块 ID → 路径的映射归属未定，
  // 已记票 05 台账，归 issue 06 三方集成时裁定
  return impl_->read_path->Read(data_id, offset, len, out);
}

COMPRESS_CLIENT_EXPORT const char* Version() noexcept {
  return COMPRESS_CLIENT_VERSION;  // 由 src/client/CMakeLists.txt 注入
}

CompressErr ValidateClientOptions(const ClientOptions& opts) noexcept {
  if (opts.data_dir.empty() || opts.master_addr.empty()) {
    return CompressErr::kInvalidArg;
  }
  if (opts.scan_interval_sec < 1 || opts.list_sync_interval_sec < 1 ||
      opts.rpc_timeout_ms < 1 || opts.worker_count < 1 || opts.worker_count > 64 ||
      opts.queue_capacity < 1 || opts.read_decompress_permits < 1) {
    return CompressErr::kInvalidArg;
  }
  if (opts.cold_shallow_age_sec < 1 || opts.cold_deep_age_sec <= opts.cold_shallow_age_sec ||
      opts.min_saving_ratio < 0.0 || opts.min_saving_ratio >= 1.0) {
    return CompressErr::kInvalidArg;
  }
  return CompressErr::kOk;
}

}  // namespace compress