// 冷数据扫描线程主体：周期读进程内存中的 block 元信息（atime，不遍历文件系统），
// 产出候选压缩任务入队（设计文档 §7.2、§3.1.3）。
// 三态判定（§3.1.3 扫描流程 2-4）：未压缩且距最后访问 ≥ 浅阈 → 浅压候选；
// 浅压态且 ≥ 深阈 → 深压候选；其余（含已深压、头损坏）→ 不动。
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "compress/block_catalog.h"

namespace compress {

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

// 扫描线程本体：CP2 填肉（Start/Stop/ScanOnce 接线 catalog → 判定 → 去重入队）
class ColdScanner {
 public:
  ColdScanner() = default;

  void Start(int interval_ms);  // 启动扫描线程，按周期触发 ScanOnce
  void ScanOnce();  // 单轮：读内存 block 元信息(atime) → 产出候选 → 入队
};

}  // namespace compress
