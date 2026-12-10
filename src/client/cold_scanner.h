// 冷数据扫描线程主体：周期读进程内存中的 block 元信息（atime，不遍历文件系统），
// 产出候选压缩任务入队（设计文档 §7.2、§3.1.3）。
// 三态判定（§3.1.3 扫描流程 2-4）：未压缩且距最后访问 ≥ 浅阈 → 浅压候选；
// 浅压态且 ≥ 深阈 → 深压候选；其余（含已深压、头损坏）→ 不动。
// 三道筛子从免费到昂贵：①atime 粗筛（取两阈较小值，纯内存）→ ②mtime 指纹比对
// （命中缓存零 IO）→ ③DetectState 现读现判（唯一真 IO，见下方缓存注释）。
#pragma once

#include <condition_variable>
#include <cstdint>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "compress/block_catalog.h"
#include "compress/client_options.h"

namespace compress {

class CompressTaskQueue;
class RemoteFileAccessor;

// block 压缩状态：真相在文件头（ADR-0006 自包含），扫描器对每个 atime 过阈候选现读现判
enum class BlockState : std::uint8_t { kRaw, kShallow, kDeep };

// 扫描候选判定结果
enum class Candidate : std::uint8_t { kNone, kShallow, kDeep };

/**
 * @brief 三态判定纯逻辑（无 IO，可单测）：达浅阈且未压缩 → 浅候选；
 *        达深阈且当前浅压态 → 深候选；其余不候选。阈值边界为闭区间（≥）。
 */
Candidate ClassifyBlock(std::uint64_t age_sec, BlockState state, std::uint64_t shallow_after_sec,
                        std::uint64_t deep_after_sec) noexcept;

/**
 * @brief 读文件头判压缩状态：无魔数 = 未压缩；有头按 algorithm 字段分浅/深。
 * IO 失败或头损坏（魔数命中但解析失败）按 kDeep 返回——ClassifyBlock 对 kDeep
 * 永不候选，即「读不清就不碰」：宁可本轮跳过（下轮重判），不把状态不明的块
 * 当原料二次压缩放大损坏。
 */
BlockState DetectState(RemoteFileAccessor* files, const std::string& path) noexcept;

// —— 状态缓存（reviewer CP1 Challenge-1，票 04 台账 C1）——
// 每轮对每个 atime 过阈候选现读现判，稳态下深压块会被永久反复探测（百万块级
// 是扫描器主要 IO 项）。缓存按 (path, mtime) 记忆探测结论：mtime 是本系统
// 可靠的文件指纹（任何内容变化 = temp+rename 换新文件 = mtime 必变），
// mtime 不变 ⇒ 上次结论仍成立 ⇒ 跳过 pread。
// 关键性质：缓存冻住的只是「它是什么」，冻不住「它多老」——年龄每轮从 atime
// 现算，浅压块到 14 天照样因「缓存 state × 新鲜年龄」组合成为深压候选。
// 扫描线程单线程独占本缓存，无锁；只存「过过阈」的块，热块不进缓存。
struct BlockStateCacheEntry {
  std::uint64_t mtime_sec;  // 探测时见到的文件指纹
  BlockState state;         // 当时判出的状态
};
using BlockStateCache = std::unordered_map<std::string, BlockStateCacheEntry>;

// 三道筛子的②③道：mtime 命中缓存直接返回（零 IO）；未命中走 DetectState
// 现读现判并写入/刷新缓存
BlockState DetectStateCached(RemoteFileAccessor* files, BlockStateCache* cache,
                             const BlockMeta& meta);

// 随 catalog 快照对账：快照里消失的块（被宿主删除）从缓存擦除
void PruneStateCache(BlockStateCache* cache, const std::vector<BlockMeta>& snapshot);

// 扫描线程本体（票 04 CP2）：Init 装配依赖 → Start 起线程（scan-on-start：重启即
// 摸底，随后按周期 sleep）→ Stop 经 cv 唤醒立即退出，不等满一个周期。
// ScanOnce 公开：线程与测试共用同一入口；契约=不与线程并发调用（测试不 Start）。
class ColdScanner {
 public:
  ColdScanner() = default;
  ~ColdScanner() { Stop(); }

  ColdScanner(const ColdScanner&) = delete;
  ColdScanner& operator=(const ColdScanner&) = delete;

  // 装配：deps 均不拥有；阈值/周期从 opts 值拷贝（Init 后改 opts 不影响本扫描器）
  void Init(IBlockCatalog* catalog, CompressTaskQueue* queue, RemoteFileAccessor* files,
            const ClientOptions& opts);
  bool Start();  // false = 未 Init 或已启动
  void Stop();   // 幂等；cv 唤醒立即退出，join 收尾

  // 单轮：快照 → 筛①(atime 粗筛) → 筛②③(状态缓存/现读) → 分类 → 去重入队。
  // TryPush 的 false（满/重复）不区分处理：本轮跳过，下轮自然再来（§7.4 丢弃候选）
  void ScanOnce();

 private:
  void Loop();

  IBlockCatalog* catalog_ = nullptr;
  CompressTaskQueue* queue_ = nullptr;
  RemoteFileAccessor* files_ = nullptr;
  std::uint64_t shallow_after_sec_ = 0;
  std::uint64_t deep_after_sec_ = 0;
  int interval_sec_ = 0;

  BlockStateCache state_cache_;  // 仅扫描线程（或未 Start 时的调用方线程）触碰

  std::thread worker_;
  std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false;
  bool started_ = false;
};

}  // namespace compress