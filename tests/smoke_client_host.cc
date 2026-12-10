// 票 06 CP1：联调宿主——把 compress_client 当真实 .so 嵌进宿主进程的全真装配。
// 三进程全真（master/server/client 代码），唯一 mock = datanode 块存储：
// 一个普通目录 + DirectoryCatalog（stat 读 atime/mtime 喂 IBlockCatalog 接缝）——
// 这正是 ADR-0001 的边界：client 内部无任何代码知道宿主是真是假。
//
// 两阶段：
//   run    Assemble→Start→跑 run_sec（扫描/同步/压缩线程全真跑）
//   verify （给了 --verify-dir 时）在 Running 态对 data-dir 每块经 ClientCore::Read 全量读回，
//          读回完成后 Shutdown（review S7：Read 要求 Running 态；并发换文件由原子改名兜底），
//          与原始副本逐字节比对——压缩正确性的终极判据（读取解压 == 原始数据）
// 每行输出 fflush 即时可见，脚本 grep 断言：
//   HOST start / HOST done / VERIFY ok <name> size=N / VERIFY FAIL <name> / HOST verify fails=N
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <vector>

#include "compress/block_catalog.h"
#include "compress/client_core.h"
#include "compress/client_options.h"

namespace fs = std::filesystem;

namespace {
volatile std::sig_atomic_t g_stop = 0;  // 信号处理器只写它（async-signal-safe 纪律）
extern "C" void OnStopSignal(int) { g_stop = 1; }

// mock datanode 的块索引：目录快照（stat atime/mtime）——仅为测试简化（§3.1.3 的
// 真实形态是宿主账本，读请求经宿主记账，不读 stat）。禁止照抄到真实宿主：noatime
// 挂载下 stat atime 永不随读更新，热块会被误判为冷（票 06 CP1 设计挑战-1 裁决）。
// 跳过点开头文件（.tmp 临时目录/隐藏文件不是块）。
class DirectoryCatalog final : public compress::IBlockCatalog {
 public:
  explicit DirectoryCatalog(std::string dir) : dir_(std::move(dir)) {}
  std::vector<compress::BlockMeta> Snapshot() const override {
    std::vector<compress::BlockMeta> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir_, ec)) {
      if (ec || !e.is_regular_file()) continue;
      const std::string name = e.path().filename().string();
      if (!name.empty() && name.front() == '.') continue;
      struct stat st {};
      if (::stat(e.path().c_str(), &st) != 0) continue;
      out.push_back({e.path().string(), static_cast<std::uint64_t>(st.st_atime),
                     static_cast<std::uint64_t>(st.st_mtime)});
    }
    return out;
  }

 private:
  std::string dir_;
};

std::string ReadAll(const std::string& path, bool* ok) {
  std::ifstream in(path, std::ios::binary);
  if (!in) { *ok = false; return {}; }
  std::ostringstream ss;
  ss << in.rdbuf();
  *ok = true;
  return ss.str();
}

struct Args {
  std::string data_dir, temp_dir, master, client_id = "smoke-host";
  std::string verify_dir;
  int scan_sec = 1, sync_sec = 1, run_sec = 18;
  std::uint64_t shallow_age = 2, deep_age = 4;
};

bool ParseArgs(int argc, char** argv, Args* a) {
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&](const char* name) -> const char* {
      if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", name); return nullptr; }
      return argv[++i];
    };
    const char* v = nullptr;
    if (k == "--data-dir" && (v = val("--data-dir"))) a->data_dir = v;
    else if (k == "--temp-dir" && (v = val("--temp-dir"))) a->temp_dir = v;
    else if (k == "--master" && (v = val("--master"))) a->master = v;
    else if (k == "--client-id" && (v = val("--client-id"))) a->client_id = v;
    else if (k == "--verify-dir" && (v = val("--verify-dir"))) a->verify_dir = v;
    else if (k == "--scan-sec" && (v = val("--scan-sec"))) a->scan_sec = std::atoi(v);
    else if (k == "--sync-sec" && (v = val("--sync-sec"))) a->sync_sec = std::atoi(v);
    else if (k == "--run-sec" && (v = val("--run-sec"))) a->run_sec = std::atoi(v);
    else if (k == "--shallow-age" && (v = val("--shallow-age"))) a->shallow_age = std::strtoull(v, nullptr, 10);
    else if (k == "--deep-age" && (v = val("--deep-age"))) a->deep_age = std::strtoull(v, nullptr, 10);
    else { std::fprintf(stderr, "unknown arg: %s\n", k.c_str()); return false; }
  }
  if (a->data_dir.empty() || a->temp_dir.empty() || a->master.empty()) {
    std::fprintf(stderr, "usage: %s --data-dir D --temp-dir T --master H:P [--client-id id] "
                         "[--scan-sec 1] [--sync-sec 1] [--run-sec 18] "
                         "[--shallow-age 2] [--deep-age 4] [--verify-dir ORIG]\n", "smoke_client_host");
    return false;
  }
  return true;
}
}  // namespace

int main(int argc, char** argv) {
  Args a;
  if (!ParseArgs(argc, argv, &a)) return 2;
  std::signal(SIGTERM, OnStopSignal);
  std::signal(SIGINT, OnStopSignal);

  DirectoryCatalog catalog(a.data_dir);
  compress::ClientOptions opts;
  opts.data_dir = a.data_dir;
  opts.temp_dir = a.temp_dir;
  opts.master_addr = a.master;
  opts.client_id = a.client_id;
  opts.scan_interval_sec = a.scan_sec;
  opts.list_sync_interval_sec = a.sync_sec;
  opts.cold_shallow_age_sec = a.shallow_age;
  opts.cold_deep_age_sec = a.deep_age;

  compress::ClientCore core;
  if (core.Assemble(opts, &catalog) != compress::CompressErr::kOk) {
    std::fprintf(stderr, "HOST assemble failed\n");
    return 1;
  }
  if (core.Start() != compress::CompressErr::kOk) {
    std::fprintf(stderr, "HOST start failed\n");
    return 1;
  }
  std::printf("HOST start run_sec=%d\n", a.run_sec);
  std::fflush(stdout);

  for (int t = 0; t < a.run_sec * 10 && g_stop == 0; ++t) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (a.verify_dir.empty()) {
    core.Shutdown();
    std::printf("HOST done\n");
    std::fflush(stdout);
    return 0;
  }

  int fails = 0;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(a.data_dir, ec)) {
    if (ec || !e.is_regular_file()) continue;
    const std::string name = e.path().filename().string();
    if (!name.empty() && name.front() == '.') continue;
    bool ok = false;
    const std::string orig = ReadAll((fs::path(a.verify_dir) / name).string(), &ok);
    std::string got;
    const compress::CompressErr err =
        core.Read(e.path().string(), 0, UINT64_MAX, &got);
    if (!ok || err != compress::CompressErr::kOk || got != orig) {
      std::printf("VERIFY FAIL %s (orig_ok=%d err=%d got=%zu orig=%zu)\n", name.c_str(),
                  ok ? 1 : 0, static_cast<int>(err), got.size(), orig.size());
      ++fails;
    } else {
      std::printf("VERIFY ok %s size=%zu\n", name.c_str(), got.size());
    }
    std::fflush(stdout);
  }
  std::printf("HOST verify fails=%d\n", fails);
  core.Shutdown();  // Running 态读回校验完毕后再停机
  std::printf("HOST done\n");
  std::fflush(stdout);
  return fails == 0 ? 0 : 1;
}
