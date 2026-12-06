#include "compress/client_core.h"

#include <cstdint>
#include <filesystem>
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
#include "compress/options.h"
#include "compress/remote_file_accessor.h"
#include "compress/server_list_cache.h"
#include "compress/server_list_syncer.h"

namespace compress {

struct ClientCore::Impl {
  Options opts;
  IBlockCatalog* catalog = nullptr;

  ServerListCache cache;
  BrpcRpcAdapter rpc{3000};  // RPC 超时 3s（§7.2 client 侧缺省）
  BlockMetaView meta;
  RemoteFileAccessor files;
  ServerListSyncer* syncer = nullptr;   // 构造需 cache 引用，Assemble 时创建
  CompressTaskQueue queue{8};           // client 队列容量：扫描候选丢弃下轮重扫（§7.4）
  CompressPipeline* pipeline = nullptr;
  CompressExecutor executor;
  ColdScanner scanner;
  bool assembled = false;
  bool started = false;
};

ClientCore::ClientCore() : impl_(new (std::nothrow) Impl()) {}

ClientCore::~ClientCore() {
  Shutdown();
  delete impl_->pipeline;
  delete impl_->syncer;
  delete impl_;
}

CompressErr ClientCore::Assemble(const Options& opts, IBlockCatalog* catalog) noexcept {
  if (impl_ == nullptr) {
    return CompressErr::kInternal;  // 构造期 nothrow new 失败，非调用方之错（票 04 台账 CP3-C2）
  }
  if (catalog == nullptr) {
    return CompressErr::kInvalidArg;
  }
  if (opts.data_dir.empty()) {
    return CompressErr::kInvalidArg;
  }
  impl_->opts = opts;
  impl_->catalog = catalog;
  delete impl_->syncer;
  impl_->syncer = new (std::nothrow) ServerListSyncer(
      opts.master_addr, opts.client_id, impl_->cache,
      std::chrono::milliseconds(opts.list_sync_interval_sec * 1000));
  delete impl_->pipeline;
  CompressPipeline::Deps deps;
  deps.cache = &impl_->cache;
  deps.rpc = &impl_->rpc;
  deps.files = &impl_->files;
  deps.meta = &impl_->meta;
  deps.temp_dir = opts.temp_dir;
  impl_->pipeline = new (std::nothrow) CompressPipeline(deps);
  if (impl_->pipeline == nullptr || impl_->syncer == nullptr) {
    return CompressErr::kInternal;
  }
  impl_->executor.Init(&impl_->queue, impl_->pipeline);
  impl_->scanner.Init(catalog, &impl_->queue, &impl_->files, impl_->opts);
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
  if (!impl_->syncer->Start() || !impl_->executor.Start() || !impl_->scanner.Start()) {
    Shutdown();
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
  (void)data_id;
  (void)offset;
  (void)len;
  (void)out;
  return CompressErr::kWrongState;  // 读路径留 W5 票 05；诚实拒绝优于假成功
}

}  // namespace compress