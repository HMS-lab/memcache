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
#include "mmc_meta_container_tree.cpp"

namespace ock {
namespace mmc {

constexpr uint64_t kShardHashBits = 64;

template<typename Key, typename Value>
class MmcMetaContainerShardedLRU : public MmcMetaContainer<Key, Value> {
public:
    using typename MmcMetaContainer<Key, Value>::OwnedKey;
    using typename MmcMetaContainer<Key, Value>::PromoteEntry;

    explicit MmcMetaContainerShardedLRU(std::function<MediaType(const Value &)> getTypeFunc, uint32_t lruShardCount,
                                        bool fifoEvictionEnabled = false)
        : shardSelectShift_(kShardHashBits - GetShardSelectBits(lruShardCount))
    {
        shards_.reserve(lruShardCount);
        for (uint32_t i = 0; i < lruShardCount; ++i) {
            shards_.emplace_back(
                std::make_unique<MmcMetaContainerLRU<Key, Value>>(getTypeFunc, fifoEvictionEnabled));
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
        // The owning shard lock provides atomicity. See MmcMetaContainerLRU::MutateIfPresent.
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
        // Press the shell to group and write the locks one by one, avoiding the key-by-key ticking locks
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

        // Parallel Walk: Each shell writes its own Map and avoids and writes the same std::map;
        // One-way execution during the consolidation phase, semantics consistent with the serial version (metchFunc requires thread security, as agreed in the header).
        std::vector<std::map<OwnedKey, Value>> shardResults(shardCount);
        std::vector<std::future<void>> futures;
        futures.reserve(shardCount);
        for (size_t i = 0; i < shardCount; ++i) {
            auto future = shardLruPool_->Enqueue(
                [this, i, &matchFunc, &shardResults]() { shards_[i]->IterateIf(matchFunc, shardResults[i]); });
            if (!future.valid()) {
                // Thread pool stopped (Enqueue returns invalid future): Current shard decays to serial execution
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
     * @brief Bound ordinary or fallback candidates per medium, preferring expired fallback pins.
     * @param mediaType       [in] Target medium
     * @param count           [in] Maximum candidates requested
     * @param allowPinned     [out] Optional indication of pin fallback
     * @param targetRanks     [in] Target replica ranks
     * @param pinnedOnly      [in] Select only pin fallback candidates
     * @param firstLivePinned [out] Optional first evictable active pin index, or result length if absent
     * @return At most count keys in selection order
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
        // For small batches temporary buckets can cost more than saved locks. Two keys over 16 shards took
        // 4.9 us versus 1.5 us individually, worsening with more shards. Route small batches in request order
        // to preserve accessSequence. DEBUG microbenchmarks suggest 64. Retune in RELEASE if needed.
        constexpr size_t kSmallBatchThreshold = 64;
        if (entries.size() <= kSmallBatchThreshold) {
            std::vector<PromoteEntry> single(1);
            for (const auto &entry : entries) {
                single[0] = entry;
                ShardOf(entry.key).PromoteEntries(single);
            }
            return;
        }
        // Large batches preserve order per shard. Each entry writes value and result directly to its original slots.
        // Process shards by ascending index and assign global accessSequence at promotion time within each shard.
        // Cross-shard recency is approximate because higher shard IDs appear later. Strict request order would
        // require reserving sequences in input order. Approximate LRU is acceptable here.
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
     * @brief Route identity-checked lazy deletion to the owning shard.
     * @param key      [in] Object key
     * @param expected [in] Previously obtained instance for identity checks
     * @return Shard demotion result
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

    size_t EvictPreferredCandidates(const std::vector<Key> &keys,
                                    std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                    MediaType mediaType, uint32_t yieldInterval = 0,
                                    uint32_t yieldDurationUs = 0) override
    {
        if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD || shards_.empty()) {
            return 0;
        }
        std::vector<std::vector<Key>> shardKeys(shards_.size());
        for (const auto &key : keys) {
            shardKeys[ShardIndex(key)].push_back(key);
        }
        size_t evicted = 0;
        for (size_t shard = 0; shard < shards_.size(); ++shard) {
            if (shardKeys[shard].empty()) {
                continue;
            }
            evicted += shards_[shard]->EvictPreferredCandidates(shardKeys[shard], moveFunc, mediaType,
                                                                 yieldInterval, yieldDurationUs);
        }
        return evicted;
    }

    /**
     * @brief Register the same protection predicate on every shard.
     * @param isPinnedFunc [in] Test current object protection
     */
    void SetIsPinnedFunc(std::function<bool(const Value &)> isPinnedFunc) override
    {
        for (const auto &shard : shards_) {
            shard->SetIsPinnedFunc(isPinnedFunc);
        }
    }

    /**
     * @brief Share maxScan and maxBatch among shards with pinned entries and sum cleanups.
     * @param isExpiredFunc    [in] Test for expiry
     * @param clearExpiredFunc [in] Recheck and clear expired references, returning true on cleanup
     * @param maxBatch         [in] Maximum expired keys to collect or clear per pass
     * @param maxScan          [in] Maximum pinnedList_ nodes to inspect per pass
     * @return Expired objects cleared this pass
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
     * @brief Share maxScan and maxBatch among shards with pinned entries and sum cleanups.
     * @param nowMs    [in] Current monotonic milliseconds
     * @param maxBatch [in] Maximum expired keys to collect or clear per pass
     * @param maxScan  [in] Maximum pinnedList_ nodes to inspect per pass
     * @return Expired objects cleared this pass
     */
    size_t ExpirePinned(uint64_t nowMs, size_t maxBatch = 4096, size_t maxScan = 4096) override
    {
        return ExpirePinnedShards(maxBatch, maxScan, [nowMs](auto &shard, size_t batch, size_t scan) {
            return shard.ExpirePinned(nowMs, batch, scan);
        });
    }

    /**
     * @brief Route by key for identity validation and reference and candidate index updates.
     * @param key              [in] Object key
     * @param expected         [in] Previous instance to verify
     * @param updateFunc       [in] Update after identity validation and return status
     * @param requireMemoryLru [in] Require memory LRU membership
     * @param promoteLru       [in] Promote to the hot end on success
     * @return Owning shard status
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
                                uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0,
                                std::function<std::vector<Key>(MediaType, size_t)> preferredKeyProvider = {},
                                std::function<void(size_t, size_t, size_t)> preferredEvictionReporter = {}) override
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
                       {moveFunc, yieldInterval, yieldDurationUs}, preferredKeyProvider, preferredEvictionReporter);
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
     * @brief Rotate the first shard and share scan and cleanup budgets across nonempty pin lists.
     * @tparam Expire Callback accepting a shard and its budget
     * @param maxBatch [in] Maximum expired keys to collect or clear per pass
     * @param maxScan  [in] Maximum pinnedList_ nodes to inspect per pass
     * @param expire   [in] Scan one shard within its budget
     * @return Total objects cleared across shards this pass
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

    // Without a usable pool, EraseAll clears shards serially and retains the first non-MMC_OK result.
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

    // Parallel EraseAll submits one task per shard to shardLruPool_ and gathers all futures before return.
    // Only then can the caller safely proceed to Unmount and other cleanup.
    // An invalid future from a stopped pool triggers serial processing for that shard, as in EraseIf.
    // Capture callbacks by value so tasks cannot retain dangling stack references.
    // Keep the first shard error and finish remaining shards as in EraseAllSerial.
    // Propagate task exceptions as on the serial path for handling at the HA or network boundary.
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

    void EvictMedia(MediaType mediaType, uint16_t excess, uint16_t high, const EvictionAction &action,
                    const std::function<std::vector<Key>(MediaType, size_t)> &preferredKeyProvider,
                    const std::function<void(size_t, size_t, size_t)> &preferredEvictionReporter)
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
        size_t preferredAttempted = 0;
        size_t preferredEvicted = 0;
        if (preferredKeyProvider) {
            const auto preferredKeys = preferredKeyProvider(mediaType, numEvictObjs);
            preferredAttempted = preferredKeys.size();
            preferredEvicted = EvictPreferredCandidates(preferredKeys, action.move, mediaType, action.yieldInterval,
                                                         action.yieldDurationUs);
        }
        const size_t remainingTarget = numEvictObjs > preferredEvicted ? numEvictObjs - preferredEvicted : 0U;
        const size_t primaryTarget = std::min(remainingTarget, candidateCount);
        EvictionProgress progress;
        if (primaryTarget > 0) {
            EvictPrimaryCandidates(mediaType, primaryTarget, candidateCount, threadCount, shardsPerThread, progress,
                                   action);
        }
        const size_t nonPinEvicted = progress.evicted;
        const size_t nonPinAttempts = progress.attempted;
        const bool pinFallback = progress.evicted < remainingTarget && totalCount > candidateCount;
        if (pinFallback) {
            EvictPinnedFallback(mediaType, remainingTarget, totalCount - candidateCount, threadCount, shardsPerThread,
                                progress, action);
        }
        if (preferredEvictionReporter && preferredKeyProvider) {
            preferredEvictionReporter(preferredAttempted, preferredEvicted, progress.evicted);
        }
        MMC_LOG_INFO("Evicted " << (preferredEvicted + progress.evicted) << " keys from " << mediaType
                                << ", target=" << numEvictObjs << ", nonPinCandidates=" << candidateCount
                                << ", nonPinEvicted=" << nonPinEvicted << ", pinFallback=" << pinFallback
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
     * @brief Sample cold sequences in parallel and merge each thread's coldest reserveCount samples.
     * @param mediaType       [in] Target medium
     * @param reserveCount    [in] Cold sample limit per thread
     * @param threadCount     [in] Candidate collection threads
     * @param shardsPerThread [in] Shards assigned per thread
     * @param pinnedOnly      [in] Select only pin fallback candidates
     * @return Access sequences for global cutoff selection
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
     * @brief Partially sort for the requested sequence rank and relax cutoff if samples run short.
     * @param sequences [in,out] Cold LRU accessSequence_ samples
     * @param rank      [in] One-based order statistic
     * @return Requested smallest sequence or UINT64_MAX for insufficient samples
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
     * @brief Merge parallel scans and trim by sequence, preferring expired pins on fallback.
     * @param mediaType       [in] Target medium
     * @param cutoff          [in] Access sequence separating hot and cold windows
     * @param olderOrEqual    [in] Select sequences at or below cutoff if true, newer ones otherwise
     * @param threadCount     [in] Candidate collection threads
     * @param shardsPerThread [in] Shards assigned per thread
     * @param includePinned   [in] Sample lruLists_ if true, nonPinnedLruLists_ otherwise
     * @param targetRanks     [in] Target replica ranks
     * @param perShardLimit   [in] Candidate limit per shard
     * @param pinnedOnly      [in] Select only pin fallback candidates
     * @param scanLimit       [in] Maximum nodes to inspect
     * @param windowLimit     [in] Maximum candidates after merging
     * @param attempted       [in] Exclude first-pass candidates with unchanged sequences on refill
     * @return Candidates with source shard and access sequence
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
     * @brief Size fallback by remaining target and try expired objects before active pins in sequence order.
     * @param mediaType       [in] Target medium
     * @param targetCount     [in] Combined ordinary and fallback eviction target
     * @param pinnedTotal     [in] Observed fallback candidate count
     * @param threadCount     [in] Candidate collection threads
     * @param shardsPerThread [in] Shards assigned per thread
     * @param evicted         [in,out] Successful evictions this pass
     * @param attempted       [in,out] Attempts this pass for yield scheduling
     * @param moveFunc        [in] Move or delete one candidate
     * @param yieldInterval   [in] Attempts per yield, zero disables yielding
     * @param yieldDurationUs [in] Yield duration in microseconds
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
     * @brief Partition fallback candidates while preserving order within groups.
     * @param candidates [in,out] Candidates this pass
     * @return First candidate allowing active pin eviction or end()
     */
    static auto PrioritizeExpiredPins(std::vector<ShardCandidate> &candidates)
    {
        return std::stable_partition(candidates.begin(), candidates.end(),
                                     [](const auto &item) { return !item.candidate.allowPinned; });
    }

    /**
     * @brief Stable-sort candidate snapshots from cold to hot by accessSequence.
     * @param candidates [in,out] Candidates this pass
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
                                             uint32_t lruShardCount, bool fifoEvictionEnabled)
{
    switch (lruType) {
        case MetaLruType::LRU:
            return MmcMakeRef<MmcMetaContainerLRU<Key, Value>>(getTypeFunc, fifoEvictionEnabled).Get();
        case MetaLruType::SHARDED_LRU:
            return MmcMakeRef<MmcMetaContainerShardedLRU<Key, Value>>(getTypeFunc, lruShardCount,
                                                                      fifoEvictionEnabled)
                .Get();
        case MetaLruType::TREE:
            return MmcMakeRef<MmcMetaContainerTree<Key, Value>>(getTypeFunc, lruShardCount).Get();
        default:
            return nullptr;
    }
}

template class MmcMetaContainerFactory<std::string, MmcMemObjMetaPtr>;
template class MmcMetaContainerFactory<std::string_view, MmcMemObjMetaPtr>;

} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_META_CONTAINER_SHARDED_LRU_H
