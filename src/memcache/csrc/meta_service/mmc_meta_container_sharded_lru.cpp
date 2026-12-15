/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef MF_HYBRID_MMC_META_CONTAINER_SHARDED_LRU_H
#define MF_HYBRID_MMC_META_CONTAINER_SHARDED_LRU_H

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <thread>
#include <unordered_set>
#include <vector>

#include "mmc_meta_container_lru.cpp"

namespace ock {
namespace mmc {

constexpr uint64_t kShardHashBits = 64;

template<typename Key, typename Value>
class MmcMetaContainerShardedLRU : public MmcMetaContainer<Key, Value> {
public:
    using typename MmcMetaContainer<Key, Value>::OwnedKey;
    using typename MmcMetaContainer<Key, Value>::PromoteEntry;

    explicit MmcMetaContainerShardedLRU(std::function<MediaType(const Value &)> getTypeFunc, uint32_t lruShardCount)
        : shardSelectShift_(kShardHashBits - GetShardSelectBits(lruShardCount))
    {
        shards_.reserve(lruShardCount);
        for (uint32_t i = 0; i < lruShardCount; ++i) {
            shards_.emplace_back(std::make_unique<MmcMetaContainerLRU<Key, Value>>(getTypeFunc));
        }
    }

    Result Insert(const Key &key, const Value &value) override
    {
        return ShardOf(key).Insert(key, value);
    }

    Result Get(const Key &key, Value &value) override
    {
        return ShardOf(key).Get(key, value);
    }

    Result MutateIfPresent(const Key &key, const std::function<void(Value &)> &mutator) override
    {
        // 原子性来自该 key 所属 shard 的内部锁（见 MmcMetaContainerLRU::MutateIfPresent）
        return ShardOf(key).MutateIfPresent(key, mutator);
    }

    Result Erase(const Key &key) override
    {
        return ShardOf(key).Erase(key);
    }

    Result Erase(const Key &key, Value &value) override
    {
        return ShardOf(key).Erase(key, value);
    }

    Result EraseIfMatch(const Key &key, const Value &expected) override
    {
        return ShardOf(key).EraseIfMatch(key, expected);
    }

    Result EraseIfEmpty(const Key &key, std::function<bool(const Value &)> isEmptyFunc) override
    {
        return ShardOf(key).EraseIfEmpty(key, isEmptyFunc);
    }

    size_t EraseIfEmptyBatch(const std::vector<OwnedKey> &keys,
                             const std::function<bool(const Value &)> &isEmptyFunc) override
    {
        if (keys.empty() || shards_.empty()) {
            return 0;
        }
        // 按 shard 归组后逐片一次写锁处理，避免逐 key 取写锁
        std::vector<std::vector<OwnedKey>> perShard(shards_.size());
        for (const auto &key : keys) {
            perShard[ShardIndex(key)].push_back(key);
        }
        size_t erased = 0;
        for (size_t i = 0; i < shards_.size(); ++i) {
            if (!perShard[i].empty()) {
                erased += shards_[i]->EraseIfEmptyBatch(perShard[i], isEmptyFunc);
            }
        }
        return erased;
    }

    Result EraseAll(std::function<void(const Key &, const Value &)> removeFunc) override
    {
        if (shards_.empty()) {
            return MMC_OK;
        }
        if (shardLruPool_ == nullptr) {
            return EraseAllSerial(removeFunc);
        }
        return EraseAllParallel(removeFunc);
    }

    void SetShardLruPool(MmcThreadPoolPtr pool) override
    {
        shardLruPool_ = std::move(pool);
    }

    uint32_t ShardCount() const override
    {
        return static_cast<uint32_t>(shards_.size());
    }

    size_t ShardIndexOf(const Key &key) const override
    {
        return ShardIndex(key);
    }

    void EraseIf(std::function<bool(const Key &, const Value &)> matchFunc) override
    {
        const size_t shardCount = shards_.size();
        if (shardCount == 0) {
            return;
        }
        if (shardLruPool_ == nullptr) {
            for (size_t i = 0; i < shardCount; ++i) {
                shards_[i]->EraseIf(matchFunc);
            }
            return;
        }

        std::vector<std::future<void>> futures;
        futures.reserve(shardCount);
        for (size_t i = 0; i < shardCount; ++i) {
            auto future = shardLruPool_->Enqueue([this, i, &matchFunc]() { shards_[i]->EraseIf(matchFunc); });
            if (!future.valid()) {
                // 线程池已停止（Enqueue 返回无效 future）：当前 shard 退化为串行执行
                shards_[i]->EraseIf(matchFunc);
                continue;
            }
            futures.emplace_back(std::move(future));
        }
        for (auto &future : futures) {
            try {
                future.get();
            } catch (const std::exception &e) {
                MMC_LOG_WARN("EraseIf shard task failed: " << e.what());
            }
        }
    }

    void IterateIf(std::function<bool(const Key &, const Value &)> matchFunc,
                   std::map<OwnedKey, Value> &matchedValues) override
    {
        const size_t shardCount = shards_.size();
        if (shardCount == 0) {
            return;
        }
        if (shardLruPool_ == nullptr) {
            for (size_t i = 0; i < shardCount; ++i) {
                shards_[i]->IterateIf(matchFunc, matchedValues);
            }
            return;
        }

        // 并行遍历：每个 shard 写自己的结果 map，避免并发写同一个 std::map；
        // 合并阶段单线程执行，语义与串行版本一致（matchFunc 需线程安全，见头文件约定）。
        std::vector<std::map<OwnedKey, Value>> shardResults(shardCount);
        std::vector<std::future<void>> futures;
        futures.reserve(shardCount);
        for (size_t i = 0; i < shardCount; ++i) {
            auto future = shardLruPool_->Enqueue(
                [this, i, &matchFunc, &shardResults]() { shards_[i]->IterateIf(matchFunc, shardResults[i]); });
            if (!future.valid()) {
                // 线程池已停止（Enqueue 返回无效 future）：当前 shard 退化为串行执行
                shards_[i]->IterateIf(matchFunc, shardResults[i]);
                continue;
            }
            futures.emplace_back(std::move(future));
        }
        for (auto &future : futures) {
            try {
                future.get();
            } catch (const std::exception &e) {
                MMC_LOG_WARN("IterateIf shard task failed: " << e.what());
            }
        }
        for (auto &result : shardResults) {
            matchedValues.insert(result.begin(), result.end());
        }
    }

    void GetAllKeys(std::vector<OwnedKey> &keys) override
    {
        for (size_t i = 0; i < shards_.size(); ++i) {
            shards_[i]->GetAllKeys(keys);
        }
    }

    size_t GetKeyCount() override
    {
        size_t keyCount = 0;
        for (size_t i = 0; i < shards_.size(); ++i) {
            keyCount += shards_[i]->GetKeyCount();
        }
        return keyCount;
    }

    size_t GetKeyCount(MediaType mediaType) override
    {
        if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD) {
            return 0;
        }

        size_t keyCount = 0;
        for (const auto &shard : shards_) {
            keyCount += shard->GetKeyCount(mediaType);
        }
        return keyCount;
    }

    /**
     * @brief 在指定内存介质上获取有限的普通或回退候选，回退窗口内优先选择已过期引用。
     * @param mediaType       [in] 目标介质类型
     * @param count           [in] 请求的最大候选数
     * @param allowPinned     [out] 可选输出，报告本次是否进入 pin fallback
     * @param targetRanks     [in] 候选副本的目标 rank 集合
     * @param pinnedOnly      [in] 是否仅从 pin fallback 集合选取候选
     * @param firstLivePinned [out] 可选输出，首个允许淘汰有效 pin 的下标，无此类候选时等于结果长度
     * @return 按本轮选择顺序排列的 key，数量最多为 count
     */
    std::vector<OwnedKey> GetEvictCandidateKeys(MediaType mediaType, size_t count, bool *allowPinned = nullptr,
                                                const std::vector<uint32_t> &targetRanks = {}, bool pinnedOnly = false,
                                                size_t *firstLivePinned = nullptr) override
    {
        std::vector<OwnedKey> keys;
        if (!IsValidEvictRequest(mediaType, count)) {
            if (allowPinned != nullptr)
                *allowPinned = false;
            if (firstLivePinned != nullptr) {
                *firstLivePinned = 0;
            }
            return keys;
        }

        constexpr size_t kCensusThreadCount = 4;
        const size_t shardCount = shards_.size();
        const size_t threadCount = std::min(kCensusThreadCount, shardCount);
        const size_t shardsPerThread = (shardCount + threadCount - 1) / threadCount;

        const bool includePinned = ShouldIncludePinned(mediaType, pinnedOnly);
        uint64_t cutoff = UINT64_MAX;
        if (!includePinned && targetRanks.empty()) {
            auto sequences = CollectGlobalColdSequences(mediaType, count, threadCount, shardsPerThread);
            cutoff = SequenceCutoff(sequences, count);
        }
        auto candidates =
            CollectKeyWindows(mediaType, count, cutoff, includePinned, targetRanks, threadCount, shardsPerThread);
        std::sort(candidates.begin(), candidates.end());
        if (allowPinned != nullptr)
            *allowPinned = includePinned && !candidates.empty();
        if (firstLivePinned != nullptr) {
            const auto split = std::partition_point(candidates.begin(), candidates.end(),
                                                    [](const auto &entry) { return !entry.allowPinned; });
            *firstLivePinned = static_cast<size_t>(split - candidates.begin());
        }
        keys.reserve(candidates.size());
        for (auto &candidate : candidates)
            keys.emplace_back(std::move(candidate.key));
        return keys;
    }

    Result Promote(const Key &key) override
    {
        return ShardOf(key).Promote(key);
    }

    void PromoteEntries(const std::vector<PromoteEntry> &entries) override
    {
        if (entries.empty()) {
            return;
        }
        if (shards_.size() == 1 || entries.size() == 1) {
            ShardOf(entries.front().key).PromoteEntries(entries);
            return;
        }
        // 小批量：为全部分片构造/析构临时 bucket 的开销可能超过减少加锁的收益（16 分片下 2 key 分桶
        // 4.9μs vs 逐项 1.5μs，分片数越大越明显）。阈值以下按请求顺序逐 key 路由到对应分片，天然保持
        // 原逐 key 提升的 accessSequence 请求顺序语义。阈值按 DEBUG 微基准保守取 64，RELEASE 下可再调。
        constexpr size_t kSmallBatchThreshold = 64;
        if (entries.size() <= kSmallBatchThreshold) {
            std::vector<PromoteEntry> single(1);
            for (const auto &entry : entries) {
                single[0] = entry;
                ShardOf(entry.key).PromoteEntries(single);
            }
            return;
        }
        // 大批量：分片内保持请求顺序，结果直接写回原始位置（每个 entry 自带 value/result 输出槽，
        // 分片重排不影响结果落位）。注意：按分片编号升序处理，分片内提升时才分配全局 accessSequence，
        // 因此批内跨分片的相对冷热次序是近似 LRU（编号大的分片会被当作访问得更晚），与逐 key 提升的
        // 严格请求顺序语义有差异；若需严格保序需按请求顺序预分配 accessSequence，当前接受近似语义。
        std::vector<std::vector<PromoteEntry>> buckets(shards_.size());
        for (const auto &entry : entries) {
            buckets[ShardIndex(entry.key)].push_back(entry);
        }
        for (size_t i = 0; i < buckets.size(); ++i) {
            if (!buckets[i].empty()) {
                shards_[i]->PromoteEntries(buckets[i]);
            }
        }
    }

    Result Demote(const Key &key) override
    {
        return ShardOf(key).Demote(key);
    }

    /**
     * @brief 将有身份约束的懒删除操作交给 key 所在的 shard。
     * @param key      [in] 要操作的对象键
     * @param expected [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @return 所属 shard 的降级结果
     */
    Result DemoteIfMatch(const Key &key, const Value &expected) override
    {
        return ShardOf(key).DemoteIfMatch(key, expected);
    }

    MediaType GetMediaType(const Key &key) override
    {
        return ShardOf(key).GetMediaType(key);
    }

    Result InsertLru(const Key &key, MediaType type) override
    {
        return ShardOf(key).InsertLru(key, type);
    }

    Result InsertLruIfMatch(const Key &key, const Value &expected, MediaType type) override
    {
        return ShardOf(key).InsertLruIfMatch(key, expected, type);
    }

    Result RemoveFromLru(const Key &key, MediaType type) override
    {
        return ShardOf(key).RemoveFromLru(key, type);
    }

    /**
     * @brief 向每个 shard 注册同一个保护状态判定回调。
     * @param isPinnedFunc [in] 判断对象当前是否受保护的回调
     */
    void SetIsPinnedFunc(std::function<bool(const Value &)> isPinnedFunc) override
    {
        for (const auto &shard : shards_) {
            shard->SetIsPinnedFunc(isPinnedFunc);
        }
    }

    /**
     * @brief 将 maxScan 和 maxBatch 分配给 pinnedList_ 非空的 shard，合计实际清理数。
     * @param isExpiredFunc    [in] 判断对象是否已到期的回调
     * @param clearExpiredFunc [in] 复核并清理过期引用的回调，清理成功返回 true
     * @param maxBatch         [in] 本轮最多收集或清理的过期键数
     * @param maxScan          [in] 本轮最多检查的 pinnedList_ 节点数
     * @return 本轮实际清理的过期对象数
     */
    size_t ExpirePinned(const std::function<bool(const Value &)> &isExpiredFunc,
                        const std::function<bool(const Value &)> &clearExpiredFunc, size_t maxBatch = 4096,
                        size_t maxScan = 4096) override
    {
        return ExpirePinnedShards(maxBatch, maxScan, [&](auto &shard, size_t batch, size_t scan) {
            return shard.ExpirePinned(isExpiredFunc, clearExpiredFunc, batch, scan);
        });
    }

    /**
     * @brief 将 maxScan 和 maxBatch 分配给 pinnedList_ 非空的 shard，合计实际清理数。
     * @param nowMs    [in] 单调时钟的当前毫秒数
     * @param maxBatch [in] 本轮最多收集或清理的过期键数
     * @param maxScan  [in] 本轮最多检查的 pinnedList_ 节点数
     * @return 本轮实际清理的过期对象数
     */
    size_t ExpirePinned(uint64_t nowMs, size_t maxBatch = 4096, size_t maxScan = 4096) override
    {
        return ExpirePinnedShards(maxBatch, maxScan, [nowMs](auto &shard, size_t batch, size_t scan) {
            return shard.ExpirePinned(nowMs, batch, scan);
        });
    }

    /**
     * @brief 按 key 路由到所属 shard，由该 shard 校验对象身份并同步引用和候选索引。
     * @param key              [in] 要操作的对象键
     * @param expected         [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @param updateFunc       [in] 在身份复核通过后更新对象并返回状态码的回调
     * @param requireMemoryLru [in] 是否要求对象仍挂在内存 LRU 上
     * @param promoteLru       [in] 更新成功时是否将对象提升到热端
     * @return 所属 shard 的状态码
     */
    Result UpdateIfMatch(const Key &key, const Value &expected, const std::function<Result(const Value &)> &updateFunc,
                         bool requireMemoryLru = false, bool promoteLru = false) override
    {
        return ShardOf(key).UpdateIfMatch(key, expected, updateFunc, requireMemoryLru, promoteLru);
    }

    void MultiLevelElimination(const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarks,
                               const std::vector<MediaType> &needEvictList,
                               const std::vector<uint16_t> &nowMemoryThresholds,
                               std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                               uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0) override
    {
        if (shards_.empty()) {
            return;
        }
        for (size_t i = 0; i < needEvictList.size(); ++i) {
            const MediaType mediaType = needEvictList[i];
            const uint16_t nowThreshold = nowMemoryThresholds[i];
            if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD) {
                MMC_LOG_ERROR("Invalid mediaType: " << mediaType);
                continue;
            }

            const uint16_t high = evictWatermarks[mediaType].first;
            const uint16_t low = evictWatermarks[mediaType].second;
            if (high == 0 || nowThreshold <= low) {
                continue;
            }

            EvictMedia(mediaType, static_cast<uint16_t>(nowThreshold - low), high,
                       {moveFunc, yieldInterval, yieldDurationUs});
        }
    }

    size_t EvictDefragTargets(const std::vector<Key> &keys,
                              std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                              MediaType mediaType, uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0) override
    {
        std::vector<std::vector<Key>> shardKeys(shards_.size());
        for (const auto &key : keys) {
            shardKeys[ShardIndex(key)].push_back(key);
        }

        size_t evicted = 0;
        for (size_t shard = 0; shard < shards_.size(); ++shard) {
            if (shardKeys[shard].empty()) {
                continue;
            }
            const size_t shardEvicted = shards_[shard]->EvictDefragTargets(shardKeys[shard], moveFunc, mediaType,
                                                                           yieldInterval, yieldDurationUs);
            evicted += shardEvicted;
            MMC_LOG_DEBUG("EvictDefragTargets shard " << shard << ", media: " << mediaType << ", keys: "
                                                      << shardKeys[shard].size() << ", evicted: " << shardEvicted);
        }

        MMC_LOG_INFO("EvictDefragTargets done, media: " << mediaType << ", shards: " << shards_.size()
                                                        << ", keys: " << keys.size() << ", evicted: " << evicted);
        return evicted;
    }

private:
    /**
     * @brief 轮换起始 shard，把扫描和过期清理预算分给pinnedList_ 非空的 shard。
     * @tparam Expire 接受 shard 和本轮预算的巡检回调类型
     * @param maxBatch [in] 本轮最多收集或清理的过期键数
     * @param maxScan  [in] 本轮最多检查的 pinnedList_ 节点数
     * @param expire   [in] 在单个 shard 中按所分预算执行巡检的回调
     * @return 各 shard 本轮实际清理的对象总数
     */
    template<typename Expire>
    size_t ExpirePinnedShards(size_t maxBatch, size_t maxScan, Expire expire)
    {
        if (maxScan == 0 || maxBatch == 0) {
            return 0;
        }
        std::vector<size_t> active;
        for (size_t i = 0; i < shards_.size(); ++i) {
            if (shards_[i]->HasPinnedKeys()) {
                active.push_back(i);
            }
        }
        if (active.empty()) {
            return 0;
        }
        constexpr size_t kMinShardScan = 64U;
        const size_t perShardScan =
            std::max(maxScan >= kMinShardScan ? kMinShardScan : size_t{1}, 1 + (maxScan - 1) / active.size());
        // Rotate when the scan or expiration budget can serve only a prefix of the active shards.
        size_t index = expireShardCursor_.fetch_add(1, std::memory_order_relaxed) % active.size();
        size_t expired = 0;
        size_t remainingScan = maxScan;
        for (size_t i = 0; i < active.size() && remainingScan > 0 && expired < maxBatch; ++i) {
            const size_t quota = std::min(perShardScan, remainingScan);
            expired += expire(*shards_[active[index]], maxBatch - expired, quota);
            remainingScan -= quota;
            index = (index + 1) % active.size();
        }
        return expired;
    }

    using Candidate = typename MmcMetaContainerLRU<Key, Value>::EvictionCandidate;

    // EraseAll 串行路径：未注入并行池（或池不可用）时逐 shard 顺序清理，保留首个非 MMC_OK 返回值。
    Result EraseAllSerial(std::function<void(const Key &, const Value &)> removeFunc)
    {
        Result ret = MMC_OK;
        for (size_t i = 0; i < shards_.size(); ++i) {
            const Result shardRet = shards_[i]->EraseAll(removeFunc);
            if (shardRet != MMC_OK && ret == MMC_OK) {
                ret = shardRet;
            }
        }
        return ret;
    }

    // EraseAll 并行路径：向 shardLruPool_ 逐 shard 投递清理任务，收割全部 future 后才返回，
    // 调用方在函数返回后才能安全进入 Unmount 等收尾流程；
    // Enqueue 返回无效 future（线程池已停止）时该 shard 退化为串行执行，与 EraseIf 先例一致。
    // 回调按值捕获：任务与形参生命周期解耦，杜绝函数返回后栈引用悬垂；
    // shard 失败记录首个错误码并继续清理其余 shard（对齐 EraseAllSerial 语义）；
    // 任务内异常不捕获，与串行路径同款语义直接向调用方传播，由上层 HA/net 边界统一收口。
    Result EraseAllParallel(std::function<void(const Key &, const Value &)> removeFunc)
    {
        std::vector<std::pair<size_t, std::future<Result>>> futures;
        futures.reserve(shards_.size());
        Result ret = MMC_OK;
        for (size_t i = 0; i < shards_.size(); ++i) {
            auto future = shardLruPool_->Enqueue([this, i, fn = removeFunc]() { return shards_[i]->EraseAll(fn); });
            if (!future.valid()) {
                const Result shardRet = shards_[i]->EraseAll(removeFunc);
                if (shardRet != MMC_OK) {
                    MMC_LOG_WARN("EraseAll serial fallback failed, shard=" << i << ", ret=" << shardRet);
                    if (ret == MMC_OK) {
                        ret = shardRet;
                    }
                }
                continue;
            }
            futures.emplace_back(i, std::move(future));
        }
        for (auto &entry : futures) {
            const Result shardRet = entry.second.get();
            if (shardRet != MMC_OK) {
                MMC_LOG_WARN("EraseAll shard task failed, shard=" << entry.first << ", ret=" << shardRet);
                if (ret == MMC_OK) {
                    ret = shardRet;
                }
            }
        }
        return ret;
    }

    struct ShardCandidate {
        size_t shard;
        Candidate candidate;
    };

    struct EvictionAction {
        const std::function<EvictResult(const Key &, const Value &, MediaType)> &move;
        uint32_t yieldInterval;
        uint32_t yieldDurationUs;
    };

    struct EvictionProgress {
        size_t evicted = 0;
        size_t attempted = 0;
    };

    void EvictPrimaryCandidates(MediaType mediaType, size_t primaryTarget, size_t candidateCount, size_t threadCount,
                                size_t shardsPerThread, EvictionProgress &progress, const EvictionAction &action)
    {
        const size_t shardCount = shards_.size();
        const size_t reserveCount = std::min(candidateCount, EvictionWindowLimit(primaryTarget));
        auto coldSequences = CollectGlobalColdSequences(mediaType, reserveCount, threadCount, shardsPerThread);
        const auto targetCutoff = SequenceCutoff(coldSequences, primaryTarget);
        const auto reserveCutoff = SequenceCutoff(coldSequences, reserveCount);
        auto ordinary = CollectCandidates(mediaType, reserveCutoff, true, threadCount, shardsPerThread, false, {},
                                          reserveCount, false, reserveCount, reserveCount);
        // Try the global primary cohort before spending the reserve on skipped or stale candidates.
        std::stable_partition(ordinary.begin(), ordinary.end(), [targetCutoff](const auto &entry) {
            return entry.candidate.accessSequence <= targetCutoff;
        });
        EvictCandidates(ordinary, primaryTarget, progress, mediaType, action);
        if (progress.evicted < primaryTarget && reserveCount < candidateCount) {
            constexpr size_t kRefillShardSlack = 16U;
            const size_t refillLimit = EvictionWindowLimit(primaryTarget - progress.evicted);
            const size_t perShardLimit =
                std::max(kMinEvictionReserve, (refillLimit * 2U) / shardCount + kRefillShardSlack);
            // Failed lazy keys return to the tail. Their first-pass snapshots own the keys through refill.
            std::unordered_set<Key> attempted;
            if (reserveCutoff == kLazyDemotedAccessSequence) {
                attempted.reserve(ordinary.size());
                for (const auto &entry : ordinary)
                    attempted.emplace(entry.candidate.key);
            }
            auto refill = CollectCandidates(mediaType, reserveCutoff, false, threadCount, shardsPerThread, false, {},
                                            perShardLimit, false, reserveCount + perShardLimit, refillLimit,
                                            reserveCutoff == kLazyDemotedAccessSequence ? &attempted : nullptr);
            if (reserveCutoff == kLazyDemotedAccessSequence)
                SortByAccessSequence(refill);
            EvictCandidates(refill, primaryTarget, progress, mediaType, action);
        }
    }

    void EvictMedia(MediaType mediaType, uint16_t excess, uint16_t high, const EvictionAction &action)
    {
        constexpr size_t kCensusThreadCount = 4;
        const size_t shardCount = shards_.size();
        const size_t threadCount = std::min(kCensusThreadCount, shardCount);
        const size_t shardsPerThread = (shardCount + threadCount - 1) / threadCount;
        size_t totalCount = 0;
        size_t candidateCount = 0;
        for (const auto &shard : shards_) {
            candidateCount += shard->GetEvictionCandidateCount(mediaType);
            totalCount += shard->GetEvictionCandidateCount(mediaType, true);
        }
        if (totalCount == 0) {
            return;
        }

        const size_t numEvictObjs =
            std::max(std::min(totalCount * static_cast<size_t>(excess) / high, totalCount), static_cast<size_t>(1));
        const size_t primaryTarget = std::min(numEvictObjs, candidateCount);
        EvictionProgress progress;
        if (primaryTarget > 0) {
            EvictPrimaryCandidates(mediaType, primaryTarget, candidateCount, threadCount, shardsPerThread, progress,
                                   action);
        }
        const size_t nonPinEvicted = progress.evicted;
        const size_t nonPinAttempts = progress.attempted;
        const bool pinFallback = progress.evicted < numEvictObjs && totalCount > candidateCount;
        if (pinFallback) {
            EvictPinnedFallback(mediaType, numEvictObjs, totalCount - candidateCount, threadCount, shardsPerThread,
                                progress, action);
        }
        MMC_LOG_INFO("Evicted " << progress.evicted << " keys from " << mediaType << ", target=" << numEvictObjs
                                << ", nonPinCandidates=" << candidateCount << ", nonPinEvicted=" << nonPinEvicted
                                << ", pinFallback=" << pinFallback
                                << ", fallbackAttempted=" << (progress.attempted - nonPinAttempts)
                                << ", fallbackEvicted=" << (progress.evicted - nonPinEvicted));
    }

    template<typename Func>
    void ForEachShardRangeInParallel(size_t threadCount, size_t shardsPerThread, Func func)
    {
        std::vector<std::thread> threads;
        threads.reserve(threadCount);
        for (size_t thread = 0; thread < threadCount; ++thread) {
            threads.emplace_back([&, thread] {
                const size_t firstShard = thread * shardsPerThread;
                const size_t lastShard = std::min(firstShard + shardsPerThread, shards_.size());
                func(thread, firstShard, lastShard);
            });
        }
        for (auto &thread : threads) {
            thread.join();
        }
    }

    template<typename T>
    static void TrimColdWindow(std::vector<T> &window, size_t limit)
    {
        if (window.size() > limit) {
            std::nth_element(window.begin(), window.begin() + limit, window.end());
            window.resize(limit);
        }
    }

    template<typename T>
    static std::vector<T> MergeColdWindows(std::vector<std::vector<T>> &windows, size_t limit)
    {
        auto result = std::move(windows.front());
        for (size_t i = 1; i < windows.size(); ++i) {
            auto window = std::move(windows[i]);
            result.insert(result.end(), std::make_move_iterator(window.begin()), std::make_move_iterator(window.end()));
            TrimColdWindow(result, limit);
        }
        return result;
    }

    auto CollectKeyWindows(MediaType media, size_t count, uint64_t cutoff, bool pinnedOnly,
                           const std::vector<uint32_t> &ranks, size_t threadCount, size_t shardsPerThread)
    {
        std::vector<std::vector<typename MmcMetaContainerLRU<Key, Value>::KeyCandidate>> windows(threadCount);
        ForEachShardRangeInParallel(threadCount, shardsPerThread, [&](size_t t, size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                shards_[i]->CollectKeyWindow(media, count, cutoff, pinnedOnly, ranks, static_cast<uint32_t>(i),
                                             windows[t]);
                TrimColdWindow(windows[t], count);
            }
        });
        return MergeColdWindows(windows, count);
    }

    /**
     * @brief 并行采样各 shard 冷端序号，每个线程仅保留最冷的 reserveCount 个再合并。
     * @param mediaType       [in] 目标介质类型
     * @param reserveCount    [in] 每个线程保留的冷端样本数上限
     * @param threadCount     [in] 参与候选收集的线程数
     * @param shardsPerThread [in] 每个线程负责的 shard 数量
     * @param pinnedOnly      [in] 是否仅从 pin fallback 集合选取候选
     * @return 用于选取全局冷热边界的 accessSequence 样本
     */
    std::vector<uint64_t> CollectGlobalColdSequences(MediaType mediaType, size_t reserveCount, size_t threadCount,
                                                     size_t shardsPerThread, bool pinnedOnly = false)
    {
        std::vector<std::vector<uint64_t>> localFrontiers(threadCount);
        ForEachShardRangeInParallel(
            threadCount, shardsPerThread, [&](size_t thread, size_t firstShard, size_t lastShard) {
                auto &frontier = localFrontiers[thread];
                std::vector<uint64_t> shardSequences;
                for (size_t shard = firstShard; shard < lastShard; ++shard) {
                    shardSequences.clear();
                    shards_[shard]->CollectColdestEvictionSequences(mediaType, reserveCount, shardSequences, pinnedOnly,
                                                                    pinnedOnly);
                    frontier.insert(frontier.end(), shardSequences.begin(), shardSequences.end());
                    TrimColdWindow(frontier, reserveCount);
                }
            });
        return MergeColdWindows(localFrontiers, reserveCount);
    }

    /**
     * @brief 通过部分排序取得指定名次的 accessSequence，样本不足时放宽后续收集边界。
     * @param sequences [in,out] LRU 冷端的 accessSequence_ 样本
     * @param rank      [in] 从 1 开始的目标名次
     * @return 第 rank 小的 accessSequence，样本不足返回 UINT64_MAX
     */
    static uint64_t SequenceCutoff(std::vector<uint64_t> &sequences, size_t rank)
    {
        if (sequences.size() < rank) {
            // The shard population changed during sampling. The collection window still limits the next pass.
            return std::numeric_limits<uint64_t>::max();
        }
        const auto boundary = sequences.begin() + (rank - 1);
        std::nth_element(sequences.begin(), boundary, sequences.end());
        return *boundary;
    }

    /**
     * @brief 并行扫描各 shard 并合并候选；窗口超限时按 accessSequence 裁剪， pin fallback 优先保留已过期者。
     * @param mediaType       [in] 目标介质类型
     * @param cutoff          [in] 划分冷热窗口的 accessSequence
     * @param olderOrEqual    [in] true 选取序号小于等于 cutoff 的候选，false 选取较新的候选
     * @param threadCount     [in] 参与候选收集的线程数
     * @param shardsPerThread [in] 每个线程负责的 shard 数量
     * @param includePinned   [in] 是否从 lruLists_ 取样；false 时使用 nonPinnedLruLists_
     * @param targetRanks     [in] 候选副本的目标 rank 集合
     * @param perShardLimit   [in] 单个 shard 最多返回的候选数
     * @param pinnedOnly      [in] 是否仅从 pin fallback 集合选取候选
     * @param scanLimit       [in] 最多检查的候选节点数
     * @param windowLimit     [in] 合并后最多保留的候选数
     * @param attempted       [in] 补取时用于排除首轮已尝试的同序号候选
     * @return 携带来源 shard 和 accessSequence 的候选集合
     */
    std::vector<ShardCandidate>
    CollectCandidates(MediaType mediaType, uint64_t cutoff, bool olderOrEqual, size_t threadCount,
                      size_t shardsPerThread, bool includePinned = false, const std::vector<uint32_t> &targetRanks = {},
                      size_t perShardLimit = std::numeric_limits<size_t>::max(), bool pinnedOnly = false,
                      size_t scanLimit = std::numeric_limits<size_t>::max(),
                      size_t windowLimit = std::numeric_limits<size_t>::max(),
                      const std::unordered_set<Key> *attempted = nullptr)
    {
        // A tied cutoff (e.g. the lazy suffix) or concurrent insertions can fill several shards' windows.
        auto trimWindow = [windowLimit, pinnedOnly](std::vector<ShardCandidate> &window) {
            if (window.size() > windowLimit) {
                SortByAccessSequence(window);
                if (pinnedOnly) {
                    PrioritizeExpiredPins(window);
                }
                window.erase(window.begin() + windowLimit, window.end());
            }
        };
        std::vector<std::vector<ShardCandidate>> localCandidates(threadCount);
        ForEachShardRangeInParallel(
            threadCount, shardsPerThread, [&](size_t thread, size_t firstShard, size_t lastShard) {
                for (size_t shard = firstShard; shard < lastShard; ++shard) {
                    std::vector<Candidate> shardCandidates;
                    shards_[shard]->CollectEvictionCandidates(mediaType, cutoff, olderOrEqual, shardCandidates,
                                                              includePinned, targetRanks, perShardLimit, pinnedOnly,
                                                              scanLimit, attempted);
                    for (auto &candidate : shardCandidates) {
                        localCandidates[thread].push_back({shard, std::move(candidate)});
                    }
                    trimWindow(localCandidates[thread]);
                }
            });

        std::vector<ShardCandidate> candidates;
        for (auto &local : localCandidates) {
            candidates.insert(candidates.end(), std::make_move_iterator(local.begin()),
                              std::make_move_iterator(local.end()));
            trimWindow(candidates);
        }
        return candidates;
    }

    void EvictCandidates(const std::vector<ShardCandidate> &batch, size_t targetCount, EvictionProgress &progress,
                         MediaType mediaType, const EvictionAction &action)
    {
        for (const auto &candidate : batch) {
            if (progress.evicted >= targetCount)
                break;
            const auto result = shards_[candidate.shard]->EvictCandidate(candidate.candidate, action.move, mediaType);
            if (result != EvictResult::FAIL) {
                ++progress.evicted;
            }
            ++progress.attempted;
            if (action.yieldInterval > 0 && action.yieldDurationUs > 0 &&
                progress.attempted % action.yieldInterval == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(action.yieldDurationUs));
            }
        }
    }

    /**
     * @brief 根据尚缺的淘汰数采样回退窗口，优先处理窗口内过期对象，再按序号尝试有效 pin。
     * @param mediaType       [in] 目标介质类型
     * @param targetCount     [in] 本轮普通和回退候选合计需达到的淘汰数
     * @param pinnedTotal     [in] 统计阶段观察到的回退候选数
     * @param threadCount     [in] 参与候选收集的线程数
     * @param shardsPerThread [in] 每个线程负责的 shard 数量
     * @param evicted         [in,out] 本轮累计成功淘汰数
     * @param attempted       [in,out] 本轮累计尝试数，用于控制让出执行时间的频率
     * @param moveFunc        [in] 对单个候选执行迁移或删除的回调
     * @param yieldInterval   [in] 每尝试多少个候选让出一次执行时间，0 表示禁用
     * @param yieldDurationUs [in] 每次让出的时长（微秒）
     */
    void EvictPinnedFallback(MediaType mediaType, size_t targetCount, size_t pinnedTotal, size_t threadCount,
                             size_t shardsPerThread, EvictionProgress &progress, const EvictionAction &action)
    {
        const size_t fbReserve = std::min(pinnedTotal, EvictionWindowLimit(targetCount - progress.evicted));
        if (fbReserve == 0) {
            return;
        }
        auto coldSequences = CollectGlobalColdSequences(mediaType, fbReserve, threadCount, shardsPerThread, true);
        const uint64_t fbCutoff = SequenceCutoff(coldSequences, fbReserve);
        auto pinned = CollectCandidates(mediaType, fbCutoff, true, threadCount, shardsPerThread, true, {}, fbReserve,
                                        true, fbReserve, fbReserve);
        SortByAccessSequence(pinned);
        PrioritizeExpiredPins(pinned);
        EvictCandidates(pinned, targetCount, progress, mediaType, action);
    }

    /**
     * @brief 稳定分组回退候选，在各组内保持原顺序。
     * @param candidates [in,out] 本轮候选集合
     * @return 首个允许淘汰有效 pin 的候选迭代器，无此类候选时为 end()
     */
    static auto PrioritizeExpiredPins(std::vector<ShardCandidate> &candidates)
    {
        return std::stable_partition(candidates.begin(), candidates.end(),
                                     [](const auto &item) { return !item.candidate.allowPinned; });
    }

    /**
     * @brief 按候选快照的 accessSequence 从冷到热稳定排序。
     * @param candidates [in,out] 本轮候选集合
     */
    bool IsValidEvictRequest(MediaType mediaType, size_t count) const noexcept
    {
        return mediaType < MEDIA_NONE && mediaType != MEDIA_SSD && count > 0 && !shards_.empty();
    }

    bool ShouldIncludePinned(MediaType mediaType, bool pinnedOnly) const
    {
        return pinnedOnly || std::none_of(shards_.begin(), shards_.end(), [mediaType](const auto &shard) {
                   return shard->GetEvictionCandidateCount(mediaType) != 0;
               });
    }

    static void SortByAccessSequence(std::vector<ShardCandidate> &candidates)
    {
        std::stable_sort(candidates.begin(), candidates.end(), [](const auto &left, const auto &right) {
            return left.candidate.accessSequence < right.candidate.accessSequence;
        });
    }

    static uint64_t GetShardSelectBits(uint32_t shardCount)
    {
        uint64_t shardSelectBits = 0;
        while (shardCount > 1) {
            ++shardSelectBits;
            shardCount >>= 1;
        }
        return shardSelectBits;
    }

    MmcMetaContainerLRU<Key, Value> &ShardOf(const Key &key)
    {
        return *shards_[ShardIndex(key)];
    }

    size_t ShardIndex(const Key &key) const
    {
        if (shards_.size() == 1) {
            return 0;
        }
        const uint64_t hash = static_cast<uint64_t>(std::hash<Key>{}(key));
        return hash >> shardSelectShift_;
    }

    std::atomic<size_t> expireShardCursor_{0};
    uint64_t shardSelectShift_;
    std::vector<std::unique_ptr<MmcMetaContainerLRU<Key, Value>>> shards_;
    MmcThreadPoolPtr shardLruPool_;
};

template class MmcMetaContainerShardedLRU<std::string, MmcMemObjMetaPtr>;
template class MmcMetaContainerShardedLRU<std::string_view, MmcMemObjMetaPtr>;

template<typename Key, typename Value>
MmcRef<MmcMetaContainer<Key, Value>>
MmcMetaContainerFactory<Key, Value>::Create(MetaLruType lruType, std::function<MediaType(const Value &)> getTypeFunc,
                                            uint32_t lruShardCount)
{
    switch (lruType) {
        case MetaLruType::LRU:
            return MmcMakeRef<MmcMetaContainerLRU<Key, Value>>(getTypeFunc).Get();
        case MetaLruType::SHARDED_LRU:
            return MmcMakeRef<MmcMetaContainerShardedLRU<Key, Value>>(getTypeFunc, lruShardCount).Get();
        default:
            return nullptr;
    }
}

template class MmcMetaContainerFactory<std::string, MmcMemObjMetaPtr>;
template class MmcMetaContainerFactory<std::string_view, MmcMemObjMetaPtr>;

} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_META_CONTAINER_SHARDED_LRU_H
