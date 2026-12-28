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
#ifndef MF_HYBRID_MMC_META_CONTAINER_H
#define MF_HYBRID_MMC_META_CONTAINER_H

#include <memory>

#include "mmc_blob_allocator.h"
#include "mmc_def.h"
#include "mmc_ref.h"
#include "mmc_thread_pool.h"

#include <string_view>

namespace ock {
namespace mmc {

enum class MetaLruType : uint32_t {
    LRU = MMC_META_LRU_TYPE_LRU,
    SHARDED_LRU = MMC_META_LRU_TYPE_SHARDED_LRU,
    TREE = MMC_META_LRU_TYPE_TREE,
};

/**
 * @brief metadata container interface.
 * @tparamKeykey type. Production path uses std::string_view (non-possession, points to the key held inside Value,
 *              that MmcMemObjMeta::key_) avoids each key saving another string in the container;
 *              Test/separate use of std::string (possession). Life cycle contracts under non-owner mode:
 *              The view must point to the internal stable storage of Value (the object may not be revalued/released during its life in the container),
 *              It is prohibited to point to temporary strings such as the requested parameters.
 * @tparamValue type.
 * Note: The interface (GetAllKeys / IterateIf / GetEvictCandidateKeys) that needs to be brought out of the container needs to be returned uniformly
 *     OwnedKey (std::string copies at Key = std::string_view) is called for safe use outside the container lock.
 */

// The type that is required for a key outside the container lock: the default follows Key; the non-possession view must be copied into the type of possession.
template<typename K>
struct MmcOwnedKey {
    using type = K;
};

template<>
struct MmcOwnedKey<std::string_view> {
    using type = std::string;
};

template<typename Key, typename Value>
class MmcMetaContainer : public MmcReferable {
public:
    using OwnedKey = typename MmcOwnedKey<Key>::type;

    virtual ~MmcMetaContainer() = default;
    virtual Result Insert(const Key &key, const Value &value) = 0;
    virtual Result Get(const Key &key, Value &value) = 0;
    virtual Result Erase(const Key &key) = 0;
    virtual Result Erase(const Key &key, Value &value) = 0;
    // Identity-checked variant: delete only if key still maps to expected; otherwise return MMC_UNMATCHED_KEY without
    // changes.
    // Fallback decisions (such as full deletion without SSD) must use the examined object version to avoid deleting a
    // recreated key.
    virtual Result EraseIfMatch(const Key &key, const Value &expected) = 0;
    virtual Result EraseIfEmpty(const Key &key, std::function<bool(const Value &)> isEmptyFunc) = 0;
    // Batch emptied: Handle multiple keys in a container writing lock (break-of-chain clean-up of the thermal path and avoid a key-by-key extraction lock).
    // Semantics are equal to each EraseIfEmpty: the word is emptied twice in the writing lock, and the unhit/ non-empty key skips.
    // @return actually deleted key numbers
    virtual size_t EraseIfEmptyBatch(const std::vector<OwnedKey> &keys,
                                     const std::function<bool(const Value &)> &isEmptyFunc) = 0;
    // With a pool, shards can invoke removeFunc concurrently. The caller must ensure thread safety.
    // Without a pool calls are serial. Finish every shard and return the first non-MMC_OK result.
    virtual Result EraseAll(std::function<void(const Key &, const Value &)> removeFunc) = 0;
    virtual void EraseIf(std::function<bool(const Key &, const Value &)> matchFunc) = 0;
    // The manager supplies ShardLruPool at startup for EraseAll, EraseIf and IterateIf.
    // All three run serially without it.
    virtual void SetShardLruPool(MmcThreadPoolPtr pool)
    {
        (void)pool;
    }
    // Note: After the injection of the thread pool, each shard goes through the same time, trackFunc will be called together.
    // The incoming lmbda needs to lock itself if you change the sharing status (reading snapshots only to determine natural safety).
    virtual void IterateIf(std::function<bool(const Key &, const Value &)> matchFunc,
                           std::map<OwnedKey, Value> &matchedValues) = 0;
    virtual void GetAllKeys(std::vector<OwnedKey> &keys) = 0;
    virtual size_t GetKeyCount() = 0;
    virtual size_t GetKeyCount(MediaType mediaType) = 0;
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
    virtual std::vector<OwnedKey> GetEvictCandidateKeys(MediaType mediaType, size_t count, bool *allowPinned = nullptr,
                                                        const std::vector<uint32_t> &targetRanks = {},
                                                        bool pinnedOnly = false, size_t *firstLivePinned = nullptr) = 0;
    virtual Result Promote(const Key &key) = 0;
    // Batch raising of cold heat: A batch of keyes with a lock to replace the O(N) sublock application/release from key Promote.
    // Batch scenes such as exist/Query (e. g. batch_is_exist) first collect the hit key and then call this interface.
    // PromoteEntry optionally receives the object in value and per-key status in result (MMC_OK on hit,
    // MMC_UNMATCHED_KEY on miss). Null skips an output. PromoteEntries combines lookup and promotion,
    // reducing O(N) Get read locks to O(1) and avoiding a second map lookup. For std::string_view keys
    // callers keep the underlying strings alive through this synchronous call.
    struct PromoteEntry {
        Key key;
        Value *value = nullptr;
        Result *result = nullptr;
    };

    virtual void PromoteEntries(const std::vector<PromoteEntry> &entries) = 0;

    // Convenience overload equivalent to a PromoteEntry without output slots per key.
    Result BatchPromote(const std::vector<Key> &keys)
    {
        std::vector<PromoteEntry> entries;
        entries.reserve(keys.size());
        for (const auto &key : keys) {
            entries.push_back({key});
        }
        PromoteEntries(entries);
        return MMC_OK;
    }
    virtual Result Demote(const Key &key) = 0;
    /**
     * @brief Recheck identity before lazy demotion and reject protected objects.
     * @param key      [in] Object key
     * @param expected [in] Previously obtained instance for identity checks
     * @return MMC_OK or the corresponding identity or protection error
     */
    virtual Result DemoteIfMatch(const Key &key, const Value &expected) = 0;
    virtual MediaType GetMediaType(const Key &key) = 0;
    virtual Result InsertLru(const Key &key, MediaType type) = 0;
    virtual Result InsertLruIfMatch(const Key &key, const Value &expected, MediaType type) = 0;
    virtual Result RemoveFromLru(const Key &key, MediaType type) = 0;

    // Tree-only eviction lifecycle hooks. LRU implementations intentionally leave these as no-ops.
    virtual Result RegisterEvictionParentIfMatch(const Key &key, const Value &expected, const Key &parentKey)
    {
        (void)key;
        (void)expected;
        (void)parentKey;
        return MMC_SKIPPED;
    }
    virtual Result MarkEvictionReadyIfMatch(const Key &key, const Value &expected)
    {
        (void)key;
        (void)expected;
        return MMC_SKIPPED;
    }

    // Evict caller-supplied best-effort candidates while holding the container's normal identity/LRU locks. A
    // candidate may be stale or belong to a different tier; implementations must validate it before moveFunc runs.
    virtual size_t EvictPreferredCandidates(const std::vector<Key> &keys,
                                            std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                            MediaType mediaType, uint32_t yieldInterval = 0,
                                            uint32_t yieldDurationUs = 0) = 0;

    virtual void MultiLevelElimination(const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarks,
                                        const std::vector<MediaType> &needEvictList,
                                        const std::vector<uint16_t> &nowMemoryThresholds,
                                        std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                        uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0,
                                        std::function<std::vector<Key>(MediaType, size_t)> preferredKeyProvider = {},
                                        std::function<void(size_t, size_t, size_t)> preferredEvictionReporter = {})
        = 0;
    // yieldInterval: evict this many objects then sleep yieldDurationUs microseconds to release
    //                the write lock, allowing blocked requests to acquire the lock. 0 disables yield.

    /**
     * @brief 碎片整理目标释放：对 DefragEvictForMedia 选中的 key 列表逐个执行 move-down
     *        释放，与 EvictOneLeastRecentlyUsed 同构——持容器写锁调 moveFunc，锁内做
     *        Erase（REMOVE）或 LRU 摘除（MOVE_DOWN），消除 ABA 窗口。每 yieldInterval 个
     *        key 后 yield 一次，让被阻塞的 Get/Put/Exist 有窗口获取 metaLock_
     * @param keys           [in] DefragEvictForMedia 返回的目标 key 列表
     * @param moveFunc       [in] 释放回调（EvictCallBackFunction，执行 move-down 或纯释放）
     * @param mediaType      [in] 源介质类型
     * @param yieldInterval  [in] 每 N 个 key yield 一次（0=禁用）
     * @param yieldDurationUs [in] 每次 yield 睡眠微秒数
     * @return 实际释放（REMOVE + MOVE_DOWN）的 key 个数
     */
    virtual size_t EvictDefragTargets(const std::vector<Key> &keys,
                                      std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                      MediaType mediaType, uint32_t yieldInterval = 0,
                                      uint32_t yieldDurationUs = 0) = 0;

    // Append virtual methods here to preserve existing derived vtable prefixes.

    // Shard count for bucketing parallel RebuildMeta work. Unsharded containers return one.
    virtual uint32_t ShardCount() const
    {
        return 1;
    }

    virtual size_t ShardIndexOf(const Key &key) const
    {
        (void)key;
        return 0;
    }

    // Mutate in place under the container lock. Return MMC_OK or MMC_UNMATCHED_KEY for insertion.
    //The mutator locks shard then object to close the ABA window after Get and concurrent removal.
    // The non-atomic default is only for lockless fallback or test containers.
    virtual Result MutateIfPresent(const Key &key, const std::function<void(Value &)> &mutator)
    {
        Value value;
        if (Get(key, value) != MMC_OK) {
            return MMC_UNMATCHED_KEY;
        }
        mutator(value);
        return MMC_OK;
    }

    /**
     * @brief Install a protection predicate. The default ignores it.
     * @param isPinnedFunc [in] Test current object protection
     */
    virtual void SetIsPinnedFunc(std::function<bool(const Value &)> isPinnedFunc)
    {
        (void)isPinnedFunc;
    }
    /**
     * @brief With meta read and LRU write locks, verify identity, update pin indexes and optionally promote.
     * @param key                [in] Object key
     * @param expected           [in] Previous instance to verify
     * @param updateFunc         [in] Update after identity validation and return status
     * @param requireInMemoryLru [in] Require memory LRU membership
     * @param promoteLru         [in] Promote to the hot end on success
     * @return Identity or medium error, otherwise callback status
     */
    virtual Result UpdateIfMatch(const Key &key, const Value &expected,
                                 const std::function<Result(const Value &)> &updateFunc,
                                 bool requireInMemoryLru = false, bool promoteLru = false) = 0;

    /**
     * @brief Provide callback-driven expiry scans. The default skips scanning.
     * @param isExpiredFunc    [in] Test for expiry
     * @param clearExpiredFunc [in] Recheck and clear expired references, returning true on cleanup
     * @param maxBatch         [in] Maximum expired keys to collect or clear per pass
     * @param maxScan          [in] Maximum pinnedList_ nodes to inspect per pass
     * @return Number cleared, zero by default
     */
    virtual size_t ExpirePinned(const std::function<bool(const Value &)> &isExpiredFunc,
                                const std::function<bool(const Value &)> &clearExpiredFunc, size_t maxBatch = 4096,
                                size_t maxScan = 4096)
    {
        (void)isExpiredFunc;
        (void)clearExpiredFunc;
        (void)maxBatch;
        (void)maxScan;
        return 0;
    }

    /**
     * @brief Within budgets, clear confirmed expirations and restore ordinary memory LRU eligibility.
     * @param nowMs    [in] Current monotonic milliseconds
     * @param maxBatch [in] Maximum expired keys to collect or clear per pass
     * @param maxScan  [in] Maximum pinnedList_ nodes to inspect per pass
     * @return Expired objects cleared this pass
     */
    virtual size_t ExpirePinned(uint64_t nowMs, size_t maxBatch = 4096, size_t maxScan = 4096) = 0;
};

template<typename Key, typename Value>
class MmcMetaContainerFactory {
public:
    static MmcRef<MmcMetaContainer<Key, Value>>
    Create(MetaLruType lruType, std::function<MediaType(const Value &)> getTypeFunc, uint32_t lruShardCount,
           bool fifoEvictionEnabled = false);
};
} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_META_CONTAINER_H
