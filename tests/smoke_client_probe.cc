// 票 02 CP3：长驻 client 探针——真实进程边界 + 跨故障窗口的活缓存。
// 一次性探针（smoke_query 同型）演不出「master 死亡期沿用旧缓存」：
// 缓存随进程生灭，故障窗口需要活着的缓存。故本探针长驻，
// 手动逐拍驱动 SyncOnce 而非 Start() 起线程，换取每拍 ok/fail 可观测——
// 脚本能区分「同步恢复」与「一直失败吃旧缓存」。
//
// 线程路径的覆盖分工（reviewer CP3 Challenge-1 答疑）：不走 Loop 线程是因为四幕断言
// 依赖每拍 ok/fail 可观测，线程模式反而要弱化断言或给 syncer 加观测 API（YAGNI）。
// Loop 线程背书三足：CP2 用例 6（真线程真 master Start/Stop）+ 用例 5（重启逐拍驱动）
// + HeartbeatReporter 逐点同构形态已过 W4 多进程烟测（含 TERM 优雅停机）；多拍连续失败
// 的节拍漂移 = 显式语义「beat = RPC 耗时 + interval」（见 syncer 头注释）。
// 用法: smoke_client_probe <master_addr> <interval_ms> [client_id]
// 每拍一行（fflush 即时可见，脚本 grep 断言）：
//   SYNC ok size=N    本拍采纳（含空表 = 合法的 size=0，如 master 重启后重注册前的窗口）
//   SYNC fail kept=N  本拍失败，沿用旧缓存
// SIGTERM/SIGINT → 退出码 0。
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "compress/server_list_cache.h"
#include "compress/server_list_syncer.h"

namespace {
volatile std::sig_atomic_t g_stop = 0;  // 信号处理器只写它（async-signal-safe 纪律）
extern "C" void OnStopSignal(int) { g_stop = 1; }
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <master_addr> <interval_ms> [client_id]\n", argv[0]);
    return 2;
  }
  const std::string addr = argv[1];
  const auto interval = std::chrono::milliseconds(std::atoi(argv[2]));
  const std::string client_id = argc > 3 ? argv[3] : "smoke-client";

  std::signal(SIGTERM, OnStopSignal);
  std::signal(SIGINT, OnStopSignal);

  compress::ServerListCache cache;
  compress::ServerListSyncer syncer(addr, client_id, cache, interval);

  while (g_stop == 0) {
    const bool ok = syncer.SyncOnce();
    if (ok) {
      std::printf("SYNC ok size=%zu\n", cache.Size());
    } else {
      std::printf("SYNC fail kept=%zu\n", cache.Size());
    }
    std::fflush(stdout);  // 重定向到文件也即时可见：脚本 grep 依赖行到达
    std::this_thread::sleep_for(interval);
  }
  return 0;
}
