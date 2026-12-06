// client 组合根填肉（票 03 CP4 起）：Assemble/Start/Shutdown 生命周期 +
// datanode 启动 .tmp 残留清扫（W4 票 06 移交）。扫描/压缩线程接线在 issue 04。
#include "compress/client_core.h"

#include <butil/logging.h>

#include <filesystem>
#include <system_error>

namespace compress {

CompressErr ClientCore::Assemble(const Options& opts) noexcept {
  if (opts.data_dir.empty()) {
    return CompressErr::kInvalidArg;
  }
  opts_ = opts;
  assembled_ = true;
  return CompressErr::kOk;
}

CompressErr ClientCore::Start() noexcept {
  if (!assembled_) {
    return CompressErr::kWrongState;
  }
  // 启动清扫：进程重启后 temp 目录里全是上次崩溃/被杀留下的孤儿 temp（正常退出
  // Abort 已自清），datanode 启动时一次性清掉（W4 票 06 移交项）。
  // 按命名模式过滤（只删 *.tmp.*，AtomicReplacer 的 <basename>.tmp.XXXXXX）：
  // temp_dir 是 Options 可配置项，不能假设目录独占——HDFS datanode recovery
  // 同样按命名模式识别而非全清（reviewer CP4 Challenge-1，学员拍板）。
  // 扫描/压缩/列表同步线程的接线在 issue 04，本函数当前只做清扫。
  const std::string temp_dir =
      opts_.temp_dir.empty() ? opts_.data_dir + "/.tmp" : opts_.temp_dir;
  std::error_code ec;
  std::filesystem::directory_iterator it(temp_dir, ec);
  if (ec) {
    return CompressErr::kOk;  // 目录不存在 = 无残留可清，正常路径
  }
  int swept = 0;
  const std::filesystem::directory_iterator end;
  for (; it != end; it.increment(ec)) {
    if (ec) {
      break;
    }
    if (it->path().filename().string().find(".tmp.") == std::string::npos) {
      continue;  // 非 temp 命名的条目不动（可配置目录不假设独占）
    }
    std::error_code rec;
    std::filesystem::remove_all(it->path(), rec);
    if (!rec) {
      ++swept;
    }
  }
  if (swept > 0) {
    LOG(WARNING) << "swept " << swept << " tmp residue(s) under " << temp_dir;
  }
  return CompressErr::kOk;
}

void ClientCore::Shutdown() noexcept {
  // 线程 join 随 issue 04 接线；当前无线程可停。
}

CompressErr ClientCore::Read(const char* path, std::uint64_t offset, char* buf,
                             std::size_t cap, std::size_t* out_len) noexcept {
  (void)path;
  (void)offset;
  (void)buf;
  (void)cap;
  (void)out_len;
  // 读路径填肉在 issue 05（与版本 Bump 触发源同票）；当前诚实返回未就绪。
  return CompressErr::kWrongState;
}

}  // namespace compress
