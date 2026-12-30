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

#ifndef MF_HYBRID_MMC_META_CONTAINER_LRU_H
#define MF_HYBRID_MMC_META_CONTAINER_LRU_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <utility>

#include "mmc_mem_obj_meta.h"
#include "mmc_rwlock.h"
#include "mmc_intrusive_list.h"
#include "mmc_meta_container.h"

namespace ock {
namespace mmc {

// Use the minimum access sequence for lazy entries so sequence-based candidate selection prioritizes them,
// while preserving the assumption that access sequences increase from list tail to head.
constexpr uint64_t kLazyDemotedAccessSequence = 0;

constexpr size_t kMinEvictionReserve = 64U;

/**
 * @brief Reserve an extra 10% of target candidates, rounded up with a minimum of 64.
 * @param target [in] Desired eviction count this pass
 * @return Window limit including reserves
 */
inline size_t EvictionWindowLimit(size_t target)
{
    constexpr size_t kReserveDivisor = 10U;
    return target + std::max(kMinEvictionReserve, (target + kReserveDivisor - 1) / kReserveDivisor);
}

struct MainLinkTag : IntrusiveLink {};
struct NonPinnedLinkTag : IntrusiveLink {};
struct PinnedLinkTag : IntrusiveLink {};

template<typename Key, typename Value>
class MmcMetaContainerLRU : public MmcMetaContainer<Key, Value> {
public:
    using typename MmcMetaContainer<Key, Value>::OwnedKey;
    using typename MmcMetaContainer<Key, Value>::PromoteEntry;

    explicit MmcMetaContainerLRU(std::function<MediaType(const Value &)> getTypeFunc,
                                 bool fifoEvictionEnabled = false)
        : getTypeFunc_(getTypeFunc), fifoEvictionEnabled_(fifoEvictionEnabled)
    {
        expireCursor_.store(pinnedList_.Sentinel(), std::memory_order_relaxed);
        for (size_t i = 0; i < static_cast<size_t>(MEDIA_NONE); ++i) {
            lazySuffixBegin_[i] = lruLists_[i].Sentinel();
            nonPinnedLazySuffixBegin_[i] = nonPinnedLruLists_[i].Sentinel();
        }
    }

    struct EvictionCandidate {
        // Candidate Key will take out the container lock (MultiLevelElimination phased) and must have a copy
        OwnedKey key;
        uint64_t accessSequence;
        // True for an all-pinned fallback candidate that can evict an active pin.
        bool allowPinned{false};
    };

    /**
     * @brief Register the soft pin predicate.
     * @param isPinnedFunc [in] Test current object protection
     */
    void SetIsPinnedFunc(std::function<bool(const Value &)> isPinnedFunc) override
    {
        isPinnedFunc_ = isPinnedFunc;
    }

private:
    struct ValueLruItem : MainLinkTag, NonPinnedLinkTag, PinnedLinkTag {
        /**
         * @brief Save object and medium with all three links initially detached.
         * @param value     [in] Object reference to check
         * @param mediaType [in] Target medium
         */
        ValueLruItem(const Value &value, MediaType mediaType) : value_(value), mediaType_(mediaType) {}
        ValueLruItem(const ValueLruItem &) = delete;
        ValueLruItem &operator=(const ValueLruItem &) = delete;
        ValueLruItem(ValueLruItem &&) = delete;
        ValueLruItem &operator=(ValueLruItem &&) = delete;

        Value value_;
        const Key *keyPtr_{nullptr};
        uint64_t accessSequence_{0};
        MediaType mediaType_{MEDIA_NONE};
        bool lazy_{false};
    };

    /**
     * @brief Recover the owning metadata node through the specified link base.
     * @tparam Tag Base selecting the list link within a node
     * @param link [in] Link for Tag, excluding the sentinel
     * @return Owning ValueLruItem pointer
     */
    template<typename Tag>
    static ValueLruItem *FromLink(IntrusiveLink *link) noexcept
    {
        return static_cast<ValueLruItem *>(static_cast<Tag *>(link));
    }

    /**
     * @brief Recover the owning metadata node through the specified link base.
     * @tparam Tag Base selecting the list link within a node
     * @param link [in] Link for Tag, excluding the sentinel
     * @return Owning ValueLruItem pointer
     */
    template<typename Tag>
    static const ValueLruItem *FromLink(const IntrusiveLink *link) noexcept
    {
        return static_cast<const ValueLruItem *>(static_cast<const Tag *>(link));
    }

    std::unordered_map<Key, ValueLruItem> metaMap_;
    IntrusiveList lruLists_[MEDIA_NONE];
    IntrusiveList nonPinnedLruLists_[MEDIA_NONE];
    size_t lazySuffixCounts_[MEDIA_NONE]{};
    size_t nonPinnedLazySuffixCounts_[MEDIA_NONE]{};
    IntrusiveLink *lazySuffixBegin_[MEDIA_NONE];
    IntrusiveLink *nonPinnedLazySuffixBegin_[MEDIA_NONE];
    IntrusiveList pinnedList_;
    std::atomic<IntrusiveLink *> expireCursor_{nullptr};
    std::mutex expireScanMutex_;
    // 保护链表和 LRU 状态；同时加锁时必须先获取 metaLock_，再获取 lruLock_。
    MmcReadWriteLock lruLock_;
    MmcReadWriteLock metaLock_;
    std::function<MediaType(const Value &)> getTypeFunc_;
    std::function<bool(const Value &)> isPinnedFunc_;
    const bool fifoEvictionEnabled_;
    // All ShardedLRU template instances share one global, monotonically increasing access sequence.
    // Allocate from 1; reserve 0 for kLazyDemotedAccessSequence to avoid collision with normal access sequences.
    inline static std::atomic<uint64_t> nextAccessSequence_{1};

    /**
     * @brief Decrement the lazy suffix count on removal and log underflow.
     * @param lazyCount [in,out] Lazy suffix count for this list
     * @param wasLazy   [in] Lazy flag saved before unlinking and clearing
     * @param mediaType [in] Target medium
     * @param listName  [in] List name for count diagnostics
     */
    void DecreaseLazySuffixCount(size_t &lazyCount, bool wasLazy, MediaType mediaType, const char *listName)
    {
        if (!wasLazy) {
            return;
        }
        if (lazyCount == 0) {
            MMC_LOG_ERROR("lazy suffix count underflow, list=" << listName
                                                               << ", media=" << static_cast<int>(mediaType));
            return;
        }
        --lazyCount;
    }

    /**
     * @brief Advance a removed suffix boundary to the next lazy node or sentinel.
     * @tparam Tag Base selecting the list link within a node
     * @param list     [in] Target list
     * @param boundary [in,out] Lazy suffix start or sentinel when empty
     * @param node     [in] Node link
     */
    template<typename Tag>
    static void AdvanceLazySuffixBegin(IntrusiveList &list, IntrusiveLink *&boundary, Tag *node)
    {
        if (boundary == node) {
            auto *next = node->next;
            boundary = next != list.Sentinel() && FromLink<Tag>(next)->lazy_ ? next : list.Sentinel();
        }
    }

    /**
     * @brief Rebuild the suffix boundary and count by scanning consecutive lazy nodes from the tail.
     * @tparam Tag Base selecting the list link within a node
     * @param list      [in] Target list
     * @param lazyCount [out] Recounted consecutive lazy tail nodes
     * @return First suffix node or sentinel for an empty suffix
     */
    template<typename Tag>
    static IntrusiveLink *ScanLazySuffixBoundary(IntrusiveList &list, size_t &lazyCount)
    {
        auto *boundary = list.Sentinel();
        lazyCount = 0;
        for (auto *link = list.Back(); link != list.Sentinel() && FromLink<Tag>(link)->lazy_; link = link->prev) {
            boundary = link;
            ++lazyCount;
        }
        return boundary;
    }

    /**
     * @brief Unlink from nonPinnedLruLists_ and update the medium's lazy boundary and count.
     * @param item [in,out] ValueLruItem in metaMap_
     */
    void UnlinkNonPinned(ValueLruItem &item)
    {
        auto *link = static_cast<NonPinnedLinkTag *>(&item);
        if (!link->IsLinked()) {
            return;
        }
        const auto type = item.mediaType_;
        auto &list = nonPinnedLruLists_[type];
        if (item.lazy_) {
            AdvanceLazySuffixBegin(list, nonPinnedLazySuffixBegin_[type], link);
            DecreaseLazySuffixCount(nonPinnedLazySuffixCounts_[type], true, type, "non_pinned");
        }
        list.Unlink(link);
    }

    /**
     * @brief Unlink both memory LRUs and set MEDIA_NONE while keeping the pinnedList_ position.
     * @param item [in,out] ValueLruItem in metaMap_
     */
    void UnlinkMemoryLru(ValueLruItem &item)
    {
        auto *link = static_cast<MainLinkTag *>(&item);
        if (!link->IsLinked()) {
            return;
        }
        UnlinkNonPinned(item);
        const auto type = item.mediaType_;
        auto &list = lruLists_[type];
        if (item.lazy_) {
            AdvanceLazySuffixBegin(list, lazySuffixBegin_[type], link);
            DecreaseLazySuffixCount(lazySuffixCounts_[type], true, type, "main");
        }
        list.Unlink(link);
        item.mediaType_ = MEDIA_NONE;
        item.lazy_ = false;
    }

    /**
     * @brief Advance expireCursor_ if necessary before removing the item from pinnedList_.
     * @param item [in,out] ValueLruItem in metaMap_
     */
    void UnlinkPinned(ValueLruItem &item)
    {
        auto *link = static_cast<PinnedLinkTag *>(&item);
        if (!link->IsLinked()) {
            return;
        }
        if (expireCursor_.load(std::memory_order_relaxed) == link) {
            expireCursor_.store(link->next, std::memory_order_relaxed);
        }
        pinnedList_.Unlink(link);
    }

    /**
     * @brief Unlink all three lists before erasing the metaMap_ entry.
     * @param item [in,out] ValueLruItem in metaMap_
     */
    void UnlinkAll(ValueLruItem &item)
    {
        UnlinkMemoryLru(item);
        UnlinkPinned(item);
    }

    using MapIterator = typename std::unordered_map<Key, ValueLruItem>::iterator;

    /**
     * @brief Commit eviction under both write locks by deleting or unlinking from memory.
     * @param item   [in,out] ValueLruItem in metaMap_
     * @param result [in] Eviction callback result
     * @param iter   [in] Map iterator to erase, or end() for key lookup
     * @return True for completed REMOVE or MOVE_DOWN
     */
    bool ApplyEvictResult(ValueLruItem &item, EvictResult result, MapIterator iter)
    {
        if (result == EvictResult::REMOVE) {
            if (iter == metaMap_.end()) {
                iter = metaMap_.find(*item.keyPtr_);
            }
            UnlinkAll(item);
            metaMap_.erase(iter);
            return true;
        }
        const bool cleared = ClearExpiredPinLocked(item);
        if (result == EvictResult::MOVE_DOWN) {
            UnlinkMemoryLru(item);
            return true;
        }
        if (cleared && item.MainLinkTag::IsLinked() && !item.NonPinnedLinkTag::IsLinked())
            InsertNonPinnedInMainOrder(item, true);
        return false;
    }

    /**
     * @brief Query protection through the registered predicate.
     * @param value [in] Object reference to check
     * @return True for active protection, false without a predicate
     */
    bool IsValuePinned(const Value &value) const
    {
        return isPinnedFunc_ ? isPinnedFunc_(value) : false;
    }

    // Hold metaLock_ and write-lock lruLock_. Object locking covers cleanup. Caller maintains ordinary links.
    bool ClearExpiredPinLocked(ValueLruItem &item, uint64_t nowMs = 0)
    {
        if constexpr (std::is_same_v<Value, MmcMemObjMetaPtr>) {
            const auto &value = item.value_;
            if (!item.PinnedLinkTag::IsLinked() || value == nullptr)
                return false;
            nowMs = nowMs == 0 ? SoftPinNowMs() : nowMs;
            if (!value->IsSoftPinExpired(nowMs))
                return false;
            std::unique_lock<std::mutex> guard(value->Mutex());
            const bool cleared = value->ClearExpiredSoftPin(nowMs);
            guard.unlock();
            if (cleared && !IsValuePinned(value)) {
                UnlinkPinned(item);
                return true;
            }
        }
        return false;
    }

    bool IsPinnedAfterExpiryLocked(ValueLruItem &item)
    {
        if (!ClearExpiredPinLocked(item) && IsValuePinned(item.value_))
            return true;
        if (item.PinnedLinkTag::IsLinked())
            ClearExpiredPinLocked(item); // Expired between the two clock reads.
        return false;
    }

    /**
     * @brief Update pinnedList_ and retain expired objects awaiting cleanup.
     * @param item   [in,out] ValueLruItem in metaMap_
     * @param pinned [in] Current active protection
     */
    void SyncPinned(ValueLruItem &item, bool pinned)
    {
        if constexpr (std::is_same_v<Value, MmcMemObjMetaPtr>) {
            pinned = pinned || (item.value_ != nullptr && item.value_->IsSoftPinExpired());
        }
        auto *link = static_cast<PinnedLinkTag *>(&item);
        if (!pinned) {
            UnlinkPinned(item);
        } else if (!link->IsLinked()) {
            pinnedList_.PushBack(link);
        }
    }

    /**
     * @brief Check for a readable replica on this medium, optionally filtering target ranks.
     * @param value       [in] Object reference to check
     * @param mediaType   [in] Target medium
     * @param targetRanks [in] Eligible replica ranks
     * @return True if the replica passes filtering
     */
    static bool HasReadableBlobOnRanks(const Value &value, MediaType mediaType,
                                       const std::vector<uint32_t> &targetRanks)
    {
        if constexpr (std::is_same_v<Value, MmcMemObjMetaPtr>) {
            if (!targetRanks.empty()) {
                if (value == nullptr)
                    return false;
                std::lock_guard<std::mutex> guard(value->Mutex());
                for (const auto &blob : std::as_const(*value.Get()).GetBlobs()) {
                    if (blob != nullptr && blob->Type() == mediaType && blob->State() == READABLE &&
                        std::find(targetRanks.begin(), targetRanks.end(), blob->Rank()) != targetRanks.end())
                        return true;
                }
                return false;
            }
        }
        return true;
    }

public:
    Result Insert(const Key &key, const Value &value) override
    {
        MmcWriteGuard metaGuard(metaLock_);
        const MediaType blobType = GetBlobType(value);
        if (blobType == MEDIA_NONE) {
            return metaMap_.find(key) != metaMap_.end() ? MMC_DUPLICATED_OBJECT : MMC_ERROR;
        }
        const MediaType type = blobType == MEDIA_SSD ? MEDIA_NONE : blobType;
        auto ret =
            metaMap_.emplace(std::piecewise_construct, std::forward_as_tuple(key), std::forward_as_tuple(value, type));
        if (!ret.second) {
            return MMC_DUPLICATED_OBJECT;
        }
        auto &item = ret.first->second;
        item.keyPtr_ = &ret.first->first;
        item.accessSequence_ = NextAccessSequence();
        MmcWriteGuard lruGuard(lruLock_);
        const bool pinned = IsValuePinned(value);
        SyncPinned(item, pinned);
        if (type != MEDIA_NONE) {
            lruLists_[type].PushFront(static_cast<MainLinkTag *>(&item));
            if (!pinned) {
                nonPinnedLruLists_[type].PushFront(static_cast<NonPinnedLinkTag *>(&item));
            }
        }
        return MMC_OK;
    }

    Result Get(const Key &key, Value &value) override
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter != metaMap_.end()) {
            value = iter->second.value_;
            return MMC_OK;
        }
        MMC_LOG_DEBUG("Get: Key " << key << " not found in MmcMetaContainer. ErrCode: " << MMC_UNMATCHED_KEY);
        return MMC_UNMATCHED_KEY;
    }

    Result MutateIfPresent(const Key &key, const std::function<void(Value &)> &mutator) override
    {
        // The read lock prevents erase, insert and clear from removing or replacing the entry during mutation.
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            return MMC_UNMATCHED_KEY;
        }
        mutator(iter->second.value_);
        return MMC_OK;
    }

    Result Erase(const Key &key) override
    {
        Value value;
        return Erase(key, value);
    }

    Result Erase(const Key &key, Value &value) override
    {
        MmcWriteGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_DEBUG("Key " << key << " not found in MmcMetaContainer. ErrCode: " << MMC_UNMATCHED_KEY);
            return MMC_UNMATCHED_KEY;
        }
        if (IsValuePinned(iter->second.value_)) {
            return MMC_OBJECT_SOFT_PINNED;
        }
        value = iter->second.value_;
        MmcWriteGuard lruGuard(lruLock_);
        UnlinkAll(iter->second);
        metaMap_.erase(iter);
        return MMC_OK;
    }

    Result EraseIfMatch(const Key &key, const Value &expected) override
    {
        MmcWriteGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_DEBUG("EraseIfMatch: Key " << key << " not found.");
            return MMC_UNMATCHED_KEY;
        }
        if (!(iter->second.value_ == expected)) {
            MMC_LOG_WARN("EraseIfMatch: key=" << key << " was replaced concurrently, skip stale object");
            return MMC_UNMATCHED_KEY;
        }
        if (IsValuePinned(iter->second.value_)) {
            return MMC_OBJECT_SOFT_PINNED;
        }
        MmcWriteGuard lruGuard(lruLock_);
        UnlinkAll(iter->second);
        metaMap_.erase(iter);
        return MMC_OK;
    }

    Result EraseIfEmpty(const Key &key, std::function<bool(const Value &)> isEmptyFunc) override
    {
        MmcWriteGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_DEBUG("Key " << key << " not found in MmcMetaContainer. ErrCode: " << MMC_UNMATCHED_KEY);
            return MMC_UNMATCHED_KEY;
        }
        MmcWriteGuard lruGuard(lruLock_);
        // The predicate may take the object mutex while verifying that the current object is empty.
        if (!isEmptyFunc(iter->second.value_)) {
            return MMC_ERROR;
        }
        UnlinkAll(iter->second);
        metaMap_.erase(iter);
        return MMC_OK;
    }

    size_t EraseIfEmptyBatch(const std::vector<OwnedKey> &keys,
                             const std::function<bool(const Value &)> &isEmptyFunc) override
    {
        if (keys.empty()) {
            return 0;
        }
        size_t erased = 0;
        MmcWriteGuard lockGuard(metaLock_);
        MmcWriteGuard lruLockGuard(lruLock_);
        for (const auto &key : keys) {
            auto iter = metaMap_.find(key);
            if (iter == metaMap_.end() || !isEmptyFunc(iter->second.value_)) {
                continue;
            }
            UnlinkAll(iter->second);
            metaMap_.erase(iter);
            ++erased;
        }
        return erased;
    }

    Result EraseAll(std::function<void(const Key &, const Value &)> removeFunc) override
    {
        MmcWriteGuard metaGuard(metaLock_);
        MmcWriteGuard lruGuard(lruLock_);

        for (auto &pair : metaMap_) {
            removeFunc(pair.first, pair.second.value_);
        }

        for (size_t i = 0; i < MEDIA_NONE; ++i) {
            lruLists_[i].Clear();
            nonPinnedLruLists_[i].Clear();
            lazySuffixCounts_[i] = 0;
            nonPinnedLazySuffixCounts_[i] = 0;
            lazySuffixBegin_[i] = lruLists_[i].Sentinel();
            nonPinnedLazySuffixBegin_[i] = nonPinnedLruLists_[i].Sentinel();
        }
        expireCursor_.store(pinnedList_.Sentinel(), std::memory_order_relaxed);
        pinnedList_.Clear();
        metaMap_.clear();
        return MMC_OK;
    }

    void EraseIf(std::function<bool(const Key &, const Value &)> matchFunc) override
    {
        MmcWriteGuard lockGuard(metaLock_);
        for (auto iter = metaMap_.begin(); iter != metaMap_.end();) {
            if (matchFunc(iter->first, iter->second.value_)) {
                MmcWriteGuard lruLockGuard(lruLock_);
                UnlinkAll(iter->second);
                iter = metaMap_.erase(iter);
            } else {
                ++iter;
            }
        }
    }

    void IterateIf(std::function<bool(const Key &, const Value &)> matchFunc,
                   std::map<OwnedKey, Value> &matchedValues) override
    {
        MmcReadGuard lockGuard(metaLock_);
        for (auto iter = metaMap_.begin(); iter != metaMap_.end();) {
            if (matchFunc(iter->first, iter->second.value_)) {
                matchedValues.emplace(OwnedKey(iter->first), iter->second.value_);
            }
            ++iter;
        }
    }

    void GetAllKeys(std::vector<OwnedKey> &keys) override
    {
        MmcReadGuard lockGuard(metaLock_);
        keys.reserve(metaMap_.size());
        for (const auto &pair : metaMap_) {
            keys.emplace_back(pair.first);
        }
        MMC_LOG_DEBUG("Retrieved all keys, count=" << keys.size());
    }

    size_t GetKeyCount() override
    {
        MmcReadGuard lockGuard(metaLock_);
        return metaMap_.size();
    }

    size_t GetKeyCount(MediaType mediaType) override
    {
        if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD) {
            return 0;
        }
        MmcReadGuard lockGuard(lruLock_);
        return lruLists_[mediaType].Size();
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
        if (mediaType >= MEDIA_SSD || count == 0) {
            AssignEvictCandidateOutputs(allowPinned, firstLivePinned, false, 0);
            return keys;
        }

        MmcReadGuard metaGuard(metaLock_);
        MmcReadGuard lruGuard(lruLock_);
        const bool includePinned = pinnedOnly || nonPinnedLruLists_[mediaType].Empty();
        std::vector<EvictionCandidate> candidates;
        CollectEvictionCandidatesLocked(mediaType, UINT64_MAX, true, candidates, includePinned, targetRanks, count,
                                        includePinned);
        const auto split = includePinned
                               ? std::stable_partition(candidates.begin(), candidates.end(),
                                                       [](const auto &candidate) { return !candidate.allowPinned; })
                               : candidates.end();
        AssignEvictCandidateOutputs(allowPinned, firstLivePinned, includePinned && !candidates.empty(),
                                    static_cast<size_t>(std::distance(candidates.begin(), split)));
        keys.reserve(candidates.size());
        for (auto &candidate : candidates) {
            keys.emplace_back(std::move(candidate.key));
        }
        return keys;
    }

    Result Promote(const Key &key) override
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_ERROR("Promote: Key " << key << " not found in MmcMetaContainer. ErrCode: " << MMC_UNMATCHED_KEY);
            return MMC_UNMATCHED_KEY;
        }
        if (fifoEvictionEnabled_) {
            UpdateFifo(iter->first, iter->second);
        } else {
            UpdateLRU(iter->first, iter->second);
        }
        return MMC_OK;
    }

    void PromoteEntries(const std::vector<PromoteEntry> &entries) override
    {
        if (entries.empty()) {
            return;
        }
        // The O(N) sub-lock application/release from Key Promote was reduced to O (1); the lock sequence was the same as Promote (first metaLock_and then lruLock_).
        MmcReadGuard metaGuard(metaLock_);
        // Acquire lruLock_ only on hits. All misses take only a metadata read lock, avoiding contention
        // with eviction. Construct the nonmovable write guard lazily with optional and emplace.
        std::optional<MmcWriteGuard> lruGuard;
        for (const auto &entry : entries) {
            auto iter = metaMap_.find(entry.key);
            const bool hit = iter != metaMap_.end();
            if (entry.result != nullptr) {
                *entry.result = hit ? MMC_OK : MMC_UNMATCHED_KEY;
            }
            if (entry.value != nullptr) {
                *entry.value = hit ? iter->second.value_ : Value{};
            }
            if (hit) {
                if (!lruGuard) {
                    lruGuard.emplace(lruLock_);
                }
                if (fifoEvictionEnabled_) {
                    UpdateFifoLed(iter->first, iter->second);
                } else {
                    UpdateLRULocked(iter->first, iter->second);
                }
            }
        }
    }

    Result Demote(const Key &key) override
    {
        return DemoteInternal(key, nullptr);
    }

    /**
     * @brief Recheck identity before lazy demotion and reject protected objects.
     * @param key      [in] Object key
     * @param expected [in] Previously obtained instance for identity checks
     * @return MMC_OK or the corresponding identity or protection error
     */
    Result DemoteIfMatch(const Key &key, const Value &expected) override
    {
        return DemoteInternal(key, &expected);
    }

    MediaType GetMediaType(const Key &key) override
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            return MEDIA_NONE;
        }
        MmcReadGuard lruLockGuard(lruLock_);
        return iter->second.mediaType_;
    }

    Result InsertLru(const Key &key, MediaType type) override
    {
        return InsertLruInternal(key, nullptr, type);
    }

    Result InsertLruIfMatch(const Key &key, const Value &expected, MediaType type) override
    {
        return InsertLruInternal(key, &expected, type);
    }

private:
    /**
     * @brief Verify identity and pin state under lock before moving into the lazy suffix.
     * @param key      [in] Object key
     * @param expected [in] Previously obtained instance for identity checks
     * @return MMC_OK or the lookup or state error
     */
    Result DemoteInternal(const Key &key, const Value *expected)
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_DEBUG("Demote: Key " << key << " not found in MmcMetaContainer.");
            return MMC_UNMATCHED_KEY;
        }
        if (expected != nullptr && !(iter->second.value_ == *expected)) {
            MMC_LOG_WARN("Demote: key=" << key << " was replaced concurrently, skip stale object");
            return MMC_UNMATCHED_KEY;
        }
        MmcWriteGuard lruLockGuard(lruLock_);
        // InsertLru and RemoveFromLru can park a key while sharing metaLock_; inspect its links under lruLock_.
        if (IsPinnedAfterExpiryLocked(iter->second)) {
            return MMC_OBJECT_SOFT_PINNED;
        }
        if (iter->second.mediaType_ == MEDIA_NONE) {
            MMC_LOG_DEBUG("Skipped demote for key=" << key << ", mediaType is NONE (key in transition or SSD)");
            return MMC_SKIPPED;
        }
        auto &item = iter->second;
        if (item.lazy_) {
            if (!item.NonPinnedLinkTag::IsLinked())
                InsertNonPinnedInMainOrder(item, true);
            return MMC_OK;
        }
        const auto type = item.mediaType_;
        auto *main = static_cast<MainLinkTag *>(&item);
        lruLists_[type].Unlink(main);
        InsertBeforeLazySuffix(lruLists_[type], lazySuffixCounts_[type], lazySuffixBegin_[type], main);
        UnlinkNonPinned(item);
        InsertBeforeLazySuffix(nonPinnedLruLists_[type], nonPinnedLazySuffixCounts_[type],
                               nonPinnedLazySuffixBegin_[type], static_cast<NonPinnedLinkTag *>(&item));
        item.lazy_ = true;
        item.accessSequence_ = kLazyDemotedAccessSequence;
        return MMC_OK;
    }

    Result InsertLruInternal(const Key &key, const Value *expected, MediaType type)
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_ERROR("insert lru: Key " << key << " not found. ErrCode: " << MMC_UNMATCHED_KEY);
            return MMC_UNMATCHED_KEY;
        }
        if (expected != nullptr && !(iter->second.value_ == *expected)) {
            MMC_LOG_WARN("insert lru: key=" << key << " was replaced concurrently, skip stale object");
            return MMC_UNMATCHED_KEY;
        }
        MmcWriteGuard lruLockGuard(lruLock_);
        const bool pinned = IsPinnedAfterExpiryLocked(iter->second);
        if (type == MEDIA_SSD && pinned) {
            return MMC_OBJECT_SOFT_PINNED;
        }
        auto &item = iter->second;
        UnlinkMemoryLru(item);
        if (type != MEDIA_NONE && type != MEDIA_SSD) {
            item.mediaType_ = type;
            item.accessSequence_ = NextAccessSequence();
            lruLists_[type].PushFront(static_cast<MainLinkTag *>(&item));
            if (!pinned) {
                nonPinnedLruLists_[type].PushFront(static_cast<NonPinnedLinkTag *>(&item));
            }
        }
        MMC_LOG_DEBUG("Inserted LRU entry, key=" << key << ", type=" << type);
        return MMC_OK;
    }

    /**
     * @brief Restore by a nearby ordinary predecessor, falling back to hot or cold after 64 steps.
     * @param item               [in,out] ValueLruItem in metaMap_
     * @param fallbackToColdTail [in] Prefer cold fallback when the neighbor search exceeds its limit
     */
    IntrusiveLink *ResolveWalkCapPosition(const ValueLruItem &item, bool fallbackToColdTail)
    {
        const auto type = item.mediaType_;
        auto &ordinary = nonPinnedLruLists_[type];
        if (item.lazy_ && item.MainLinkTag::next == lruLists_[type].Sentinel()) {
            return ordinary.Sentinel();
        }
        if (fallbackToColdTail || item.lazy_) {
            return nonPinnedLazySuffixBegin_[type];
        }
        return ordinary.Front();
    }

    void InsertNonPinnedInMainOrder(ValueLruItem &item, bool fallbackToColdTail = false)
    {
        constexpr size_t kMaxNonPinnedOrderWalk = 64U;
        const auto type = item.mediaType_;
        auto &ordinary = nonPinnedLruLists_[type];
        auto *sentinel = lruLists_[type].Sentinel();
        auto *pos = ordinary.Front();
        size_t steps = 0;
        for (auto *link = item.MainLinkTag::prev; link != sentinel; link = link->prev) {
            if (steps == kMaxNonPinnedOrderWalk) {
                pos = ResolveWalkCapPosition(item, fallbackToColdTail);
                break;
            }
            ++steps;
            auto *neighbor = FromLink<MainLinkTag>(link);
            if (neighbor->NonPinnedLinkTag::IsLinked()) {
                pos =
                    item.lazy_ && !neighbor->lazy_ ? nonPinnedLazySuffixBegin_[type] : neighbor->NonPinnedLinkTag::next;
                break;
            }
        }
        auto *link = static_cast<NonPinnedLinkTag *>(&item);
        ordinary.InsertBefore(pos, link);
        if (item.lazy_) {
            if (nonPinnedLazySuffixBegin_[type] == ordinary.Sentinel() || pos == nonPinnedLazySuffixBegin_[type]) {
                nonPinnedLazySuffixBegin_[type] = link;
            }
            ++nonPinnedLazySuffixCounts_[type];
        }
    }

    void SyncNonPinnedInMemory(ValueLruItem &item, bool pinned)
    {
        if (pinned) {
            UnlinkNonPinned(item);
        } else if (!item.NonPinnedLinkTag::IsLinked()) {
            InsertNonPinnedInMainOrder(item);
        }
    }

public:
    Result RemoveFromLru(const Key &key, MediaType type) override
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_WARN("RemoveFromLru: Key " << key << " not found.");
            return MMC_UNMATCHED_KEY;
        }
        MmcWriteGuard lruLockGuard(lruLock_);
        if (iter->second.mediaType_ != MEDIA_NONE && iter->second.mediaType_ == type) {
            ClearExpiredPinLocked(iter->second);
            UnlinkMemoryLru(iter->second);
            MMC_LOG_DEBUG("Removed LRU entry, key=" << key << ", type=" << type);
        }
        return MMC_OK;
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
    Result UpdateIfMatch(const Key &key, const Value &expected, const std::function<Result(const Value &)> &updateFunc,
                         bool requireInMemoryLru = false, bool promoteLru = false) override
    {
        MmcReadGuard lockGuard(metaLock_);
        auto iter = metaMap_.find(key);
        if (iter == metaMap_.end()) {
            MMC_LOG_DEBUG("UpdateIfMatch: key " << key << " not found");
            return MMC_UNMATCHED_KEY;
        }
        if (!(iter->second.value_ == expected)) {
            MMC_LOG_WARN("UpdateIfMatch: key=" << key << " was replaced concurrently, skip stale object");
            return MMC_UNMATCHED_KEY;
        }
        MmcWriteGuard lruLockGuard(lruLock_);
        const MediaType mediaType = iter->second.mediaType_;
        const bool inMemoryLru = mediaType < MEDIA_NONE && mediaType != MEDIA_SSD;
        if (requireInMemoryLru && !inMemoryLru) {
            MMC_LOG_DEBUG("UpdateIfMatch: key=" << key << " is not in memory LRU");
            return MMC_UNMATCHED_STATE;
        }
        const Result updateRet = updateFunc(iter->second.value_);
        const bool pinned = IsValuePinned(iter->second.value_);
        SyncPinned(iter->second, pinned);
        if (updateRet == MMC_OK && promoteLru) {
            if (fifoEvictionEnabled_) {
                UpdateFifoLed(key, iter->second, false);
            } else {
                UpdateLRULocked(key, iter->second, false);
            }
        } else if (inMemoryLru) {
            SyncNonPinnedInMemory(iter->second, pinned);
        }
        return updateRet;
    }

    /**
     * @brief Check pinnedList_ for entries.
     * @return True if nonempty, possibly including expired objects
     */
    bool HasPinnedKeys()
    {
        MmcReadGuard lruGuard(lruLock_);
        return !pinnedList_.Empty();
    }

    /**
     * @brief Within budgets, clear confirmed expirations and restore ordinary memory LRU eligibility.
     * @param nowMs    [in] Current monotonic milliseconds
     * @param maxBatch [in] Maximum expired keys to collect or clear per pass
     * @param maxScan  [in] Maximum pinnedList_ nodes to inspect per pass
     * @return Expired objects cleared this pass
     */
    size_t ExpirePinned(uint64_t nowMs, size_t maxBatch = 4096, size_t maxScan = 4096) override
    {
        if constexpr (std::is_same_v<Value, MmcMemObjMetaPtr>) {
            return ExpirePinned([nowMs](const Value &value) { return value->IsSoftPinExpired(nowMs); },
                                [nowMs](const Value &value) {
                                    std::lock_guard<std::mutex> guard(value->Mutex());
                                    return value->ClearExpiredSoftPin(nowMs);
                                },
                                maxBatch, maxScan);
        }
        return 0;
    }

    /**
     * @brief Within budgets, clear confirmed expirations and restore ordinary memory LRU eligibility.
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
        if (maxBatch == 0 || maxScan == 0) {
            return 0;
        }
        std::vector<OwnedKey> candidates;
        {
            std::lock_guard<std::mutex> scanLock(expireScanMutex_);
            MmcReadGuard metaGuard(metaLock_);
            MmcReadGuard lruGuard(lruLock_);
            CollectExpiredKeysLocked(isExpiredFunc, maxBatch, maxScan, candidates);
        }

        constexpr size_t kExpireWriteMicroBatch = 64U;
        size_t expired = 0;
        for (size_t i = 0; i < candidates.size(); i += kExpireWriteMicroBatch) {
            const size_t end = std::min(i + kExpireWriteMicroBatch, candidates.size());
            expired += ExpirePinnedMicroBatch(candidates, i, end, clearExpiredFunc);
        }
        return expired;
    }

private:
    size_t ExpirePinnedMicroBatch(const std::vector<OwnedKey> &candidates, size_t begin, size_t end,
                                  const std::function<bool(const Value &)> &clearExpiredFunc)
    {
        size_t expired = 0;
        MmcReadGuard metaGuard(metaLock_);
        MmcWriteGuard lruGuard(lruLock_);
        for (size_t i = begin; i < end; ++i) {
            auto it = metaMap_.find(candidates[i]);
            if (it == metaMap_.end() || !it->second.PinnedLinkTag::IsLinked()) {
                continue;
            }
            auto &item = it->second;
            if (clearExpiredFunc(item.value_) && !IsValuePinned(item.value_)) {
                UnlinkPinned(item);
                if (item.MainLinkTag::IsLinked() && !item.NonPinnedLinkTag::IsLinked()) {
                    InsertNonPinnedInMainOrder(item, true);
                }
                ++expired;
            }
        }
        return expired;
    }
    /**
     * @brief Scan pinnedList_ under lock from expireCursor_, copy expired keys only and advance.
     * @param isExpiredFunc [in] Expiry predicate
     * @param maxBatch      [in] Expired key collection or cleanup limit per pass
     * @param maxScan       [in] Pinned node scan limit per pass
     * @param candidates    [in,out] Current candidates
     */
    void CollectExpiredKeysLocked(const std::function<bool(const Value &)> &isExpiredFunc, size_t maxBatch,
                                  size_t maxScan, std::vector<OwnedKey> &candidates)
    {
        if (pinnedList_.Empty()) {
            return;
        }
        auto *cursor = expireCursor_.load(std::memory_order_relaxed);
        const size_t limit = std::min(maxScan, pinnedList_.Size());
        for (size_t inspected = 0; inspected < limit && candidates.size() < maxBatch; ++inspected) {
            if (cursor == pinnedList_.Sentinel()) {
                cursor = pinnedList_.Front();
            }
            const auto *item = FromLink<PinnedLinkTag>(cursor);
            if (isExpiredFunc(item->value_)) {
                candidates.emplace_back(*item->keyPtr_);
            }
            cursor = cursor->next;
        }
        expireCursor_.store(cursor, std::memory_order_relaxed);
    }

public:
    size_t EvictPreferredCandidates(const std::vector<Key> &keys,
                                    std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                    MediaType mediaType, uint32_t yieldInterval = 0,
                                    uint32_t yieldDurationUs = 0) override
    {
        if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD) {
            return 0;
        }
        size_t evicted = 0;
        size_t attempted = 0;
        for (const auto &key : keys) {
            EvictionCandidate candidate{OwnedKey(key), 0U, false};
            {
                MmcReadGuard metaGuard(metaLock_);
                auto mapIter = metaMap_.find(key);
                if (mapIter == metaMap_.end() || IsValuePinned(mapIter->second.value_)) {
                    continue;
                }
                MmcReadGuard lruGuard(lruLock_);
                if (mapIter->second.mediaType_ != mediaType || !mapIter->second.MainLinkTag::IsLinked()) {
                    continue;
                }
                candidate.accessSequence = mapIter->second.accessSequence_;
            }
            ++attempted;
            if (EvictCandidate(candidate, moveFunc, mediaType) != EvictResult::FAIL) {
                ++evicted;
            }
            if (yieldInterval > 0U && yieldDurationUs > 0U && attempted % yieldInterval == 0U) {
                std::this_thread::sleep_for(std::chrono::microseconds(yieldDurationUs));
            }
        }
        return evicted;
    }

    bool EvictOneLeastRecentlyUsed(std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                   const MediaType mediaType)
    {
        if (mediaType == MEDIA_NONE) {
            MMC_LOG_ERROR("Invalid mediaType: " << mediaType);
            return false;
        }
        MmcWriteGuard lockGuard(metaLock_);
        MmcWriteGuard lruLockGuard(lruLock_);
        if (lruLists_[mediaType].Empty()) {
            return false;
        }
        auto &ordinary = nonPinnedLruLists_[mediaType];
        auto &item = ordinary.Empty() ? *FromLink<MainLinkTag>(lruLists_[mediaType].Back())
                                      : *FromLink<NonPinnedLinkTag>(ordinary.Back());
        const auto result = moveFunc(*item.keyPtr_, item.value_, mediaType);
        return ApplyEvictResult(item, result, metaMap_.end());
    }

    /**
     * @brief Filter by medium, sequence boundary and readable replicas under container and LRU read locks.
     * @param mediaType     [in] Target medium
     * @param cutoff        [in] Access sequence dividing cold and hot windows
     * @param olderOrEqual  [in] Select sequences at or below cutoff if true, newer ones otherwise
     * @param candidates    [in,out] Current candidates
     * @param includePinned [in] Sample lruLists_ if true, nonPinnedLruLists_ otherwise
     * @param targetRanks   [in] Eligible replica ranks
     * @param limit         [in] Maximum candidates to collect
     * @param pinnedOnly    [in] Select only pin fallback candidates
     * @param scanLimit     [in] Maximum nodes to inspect
     * @param attempted     [in] Exclude first-pass candidates with unchanged sequences on refill
     */
    void CollectEvictionCandidates(const MediaType mediaType, const uint64_t cutoff, const bool olderOrEqual,
                                   std::vector<EvictionCandidate> &candidates, const bool includePinned = false,
                                   const std::vector<uint32_t> &targetRanks = {},
                                   const size_t limit = std::numeric_limits<size_t>::max(),
                                   const bool pinnedOnly = false, size_t scanLimit = std::numeric_limits<size_t>::max(),
                                   const std::unordered_set<Key> *attempted = nullptr)
    {
        if (mediaType >= MEDIA_SSD || limit == 0) {
            return;
        }
        MmcReadGuard metaGuard(metaLock_);
        MmcReadGuard lruGuard(lruLock_);
        CollectEvictionCandidatesLocked(mediaType, cutoff, olderOrEqual, candidates, includePinned, targetRanks, limit,
                                        pinnedOnly, scanLimit, attempted);
    }

private:
    /**
     * @brief Scan from the cold end under read locks and snapshot accessSequence_ and allowPinned.
     * @param mediaType     [in] Target medium
     * @param cutoff        [in] Access sequence dividing cold and hot windows
     * @param olderOrEqual  [in] Select sequences at or below cutoff if true, newer ones otherwise
     * @param candidates    [in,out] Current candidates
     * @param includePinned [in] Sample lruLists_ if true, nonPinnedLruLists_ otherwise
     * @param targetRanks   [in] Eligible replica ranks
     * @param limit         [in] Maximum candidates to collect
     * @param pinnedOnly    [in] Select only pin fallback candidates
     * @param scanLimit     [in] Maximum nodes to inspect
     */
    static const ValueLruItem &ItemFromSourceLink(const IntrusiveLink *link, bool useMain) noexcept
    {
        return useMain ? *FromLink<MainLinkTag>(link) : *FromLink<NonPinnedLinkTag>(link);
    }

    bool MatchesEvictionWindow(const ValueLruItem &item, MediaType mediaType, uint64_t cutoff, bool olderOrEqual,
                               const std::vector<uint32_t> &targetRanks, const std::unordered_set<Key> *attempted) const
    {
        const bool untriedTie = attempted && item.accessSequence_ == cutoff && !attempted->count(*item.keyPtr_);
        const bool inWindow = olderOrEqual ? item.accessSequence_ <= cutoff : item.accessSequence_ > cutoff;
        return (inWindow || untriedTie) && HasReadableBlobOnRanks(item.value_, mediaType, targetRanks);
    }

    void CollectEvictionCandidatesLocked(MediaType mediaType, uint64_t cutoff, bool olderOrEqual,
                                         std::vector<EvictionCandidate> &candidates, bool includePinned,
                                         const std::vector<uint32_t> &targetRanks, size_t limit, bool pinnedOnly,
                                         size_t scanLimit = std::numeric_limits<size_t>::max(),
                                         const std::unordered_set<Key> *attempted = nullptr)
    {
        const auto &source = includePinned ? lruLists_[mediaType] : nonPinnedLruLists_[mediaType];
        if (pinnedOnly) {
            scanLimit = std::min(scanLimit, lruLists_[mediaType].Size() - nonPinnedLruLists_[mediaType].Size());
        }
        size_t examined = 0;
        size_t collected = 0;
        for (auto *link = source.Back(); link != source.Sentinel() && examined < scanLimit && collected < limit;
             link = link->prev) {
            const auto &item = ItemFromSourceLink(link, includePinned);
            if (pinnedOnly && item.NonPinnedLinkTag::IsLinked()) {
                continue;
            }
            ++examined;
            // Capped reinsertion can place an ordinary key out of sequence. Check the entire sampled window.
            if (MatchesEvictionWindow(item, mediaType, cutoff, olderOrEqual, targetRanks, attempted)) {
                candidates.emplace_back(EvictionCandidate{OwnedKey(*item.keyPtr_), item.accessSequence_,
                                                          includePinned && IsValuePinned(item.value_)});
                ++collected;
            }
        }
    }

public:
    /**
     * @brief Count main or ordinary LRU nodes by medium.
     * @param mediaType     [in] Target medium
     * @param includePinned [in] Sample lruLists_ if true, nonPinnedLruLists_ otherwise
     * @return Candidate count or zero for non-memory media
     */
    size_t GetEvictionCandidateCount(const MediaType mediaType, const bool includePinned = false)
    {
        if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD) {
            return 0;
        }
        MmcReadGuard lruGuard(lruLock_);
        return includePinned ? lruLists_[mediaType].Size() : nonPinnedLruLists_[mediaType].Size();
    }

    struct KeyCandidate {
        OwnedKey key;
        uint64_t accessSequence;
        size_t ordinalInShard;
        uint32_t shardIndex;
        bool allowPinned;
        bool operator<(const KeyCandidate &other) const
        {
            return std::tie(allowPinned, accessSequence, shardIndex, ordinalInShard) <
                   std::tie(other.allowPinned, other.accessSequence, other.shardIndex, other.ordinalInShard);
        }
    };

    static void AssignEvictCandidateOutputs(bool *allowPinned, size_t *firstLivePinned, bool allowValue,
                                            size_t splitOffset) noexcept
    {
        if (allowPinned != nullptr) {
            *allowPinned = allowValue;
        }
        if (firstLivePinned != nullptr) {
            *firstLivePinned = splitOffset;
        }
    }

    void TryCollectWindowCandidate(const ValueLruItem &item, MediaType mediaType, uint64_t cutoff, bool pinnedOnly,
                                   const std::vector<uint32_t> &targetRanks, uint32_t shardIndex, size_t &eligibleCount,
                                   std::vector<KeyCandidate> &collected) const
    {
        if (!HasReadableBlobOnRanks(item.value_, mediaType, targetRanks)) {
            return;
        }
        const size_t ordinal = eligibleCount++;
        if (item.accessSequence_ <= cutoff) {
            collected.push_back({OwnedKey(*item.keyPtr_), item.accessSequence_, ordinal, shardIndex,
                                 pinnedOnly && IsValuePinned(item.value_)});
        }
    }

    // Filter ranks before counting. With reordered inserts, cutoff filters collection only and cannot change scan length.
    size_t CollectKeyWindow(MediaType mediaType, size_t count, uint64_t cutoff, bool pinnedOnly,
                            const std::vector<uint32_t> &targetRanks, uint32_t shardIndex,
                            std::vector<KeyCandidate> &collected)
    {
        if (mediaType >= MEDIA_SSD || count == 0)
            return 0;
        MmcReadGuard metaGuard(metaLock_);
        MmcReadGuard lruGuard(lruLock_);
        const auto &ordinary = nonPinnedLruLists_[mediaType];
        const auto &source = pinnedOnly ? lruLists_[mediaType] : ordinary;
        const size_t available = pinnedOnly ? source.Size() - ordinary.Size() : source.Size();
        size_t sourceSeen = 0, eligibleCount = 0;
        for (auto *link = source.Back(); link != source.Sentinel() && sourceSeen < available && eligibleCount < count;
             link = link->prev) {
            const auto &item = ItemFromSourceLink(link, pinnedOnly);
            if (pinnedOnly && item.NonPinnedLinkTag::IsLinked())
                continue;
            ++sourceSeen;
            TryCollectWindowCandidate(item, mediaType, cutoff, pinnedOnly, targetRanks, shardIndex, eligibleCount,
                                      collected);
        }
        return sourceSeen;
    }

    /**
     * @brief Sample cold sequences from either LRU to compute a global shard boundary.
     * @param mediaType     [in] Target medium
     * @param limit         [in] Maximum candidates to collect
     * @param sequences     [in,out] Cold LRU accessSequence_ samples
     * @param includePinned [in] Sample lruLists_ if true, nonPinnedLruLists_ otherwise
     * @param pinnedOnly    [in] Select only pin fallback candidates
     */
    void CollectColdestEvictionSequences(const MediaType mediaType, const size_t limit,
                                         std::vector<uint64_t> &sequences, const bool includePinned = false,
                                         bool pinnedOnly = false)
    {
        if (mediaType >= MEDIA_SSD || sequences.size() >= limit) {
            return;
        }
        MmcReadGuard metaGuard(metaLock_);
        MmcReadGuard lruGuard(lruLock_);
        const bool useMain = includePinned || pinnedOnly;
        const auto &source = useMain ? lruLists_[mediaType] : nonPinnedLruLists_[mediaType];
        const size_t available = pinnedOnly ? source.Size() - nonPinnedLruLists_[mediaType].Size() : source.Size();
        const size_t take = std::min(limit - sequences.size(), available);
        sequences.reserve(sequences.size() + take);
        size_t collected = 0;
        for (auto *link = source.Back(); link != source.Sentinel() && collected < take; link = link->prev) {
            const auto &item = ItemFromSourceLink(link, useMain);
            if (pinnedOnly && item.NonPinnedLinkTag::IsLinked()) {
                continue;
            }
            sequences.push_back(item.accessSequence_);
            ++collected;
        }
    }

    void RestoreEvictionCandidate(const EvictionCandidate &candidate, const Value &value, MediaType mediaType,
                                  bool wasLazy)
    {
        // On skipped eviction such as active leases, restore the medium. Return lazy entries to the tail in Demote order.
        // Ordinary entries must precede the lazy suffix even if another key was demoted during the callback.
        // Otherwise the contiguous suffix and increasing tail-to-head sequences break. Eviction could choose ordinary keys
        // first and cutoff collection could stop at the tail before finding lazy keys.
        MmcWriteGuard metaGuard(metaLock_);
        MmcWriteGuard lruGuard(lruLock_);
        auto mapIter = metaMap_.find(candidate.key);
        if (mapIter == metaMap_.end() || mapIter->second.mediaType_ != MEDIA_NONE ||
            mapIter->second.accessSequence_ != candidate.accessSequence || !(mapIter->second.value_ == value)) {
            return;
        }
        auto &item = mapIter->second;
        auto *link = static_cast<MainLinkTag *>(&item);
        auto &list = lruLists_[mediaType];
        if (wasLazy) {
            list.PushBack(link);
            if (lazySuffixBegin_[mediaType] == list.Sentinel()) {
                lazySuffixBegin_[mediaType] = link;
            }
            ++lazySuffixCounts_[mediaType];
        } else {
            list.InsertBefore(lazySuffixBegin_[mediaType], link);
        }
        item.mediaType_ = mediaType;
        item.lazy_ = wasLazy;
        if (!IsPinnedAfterExpiryLocked(item)) {
            InsertNonPinnedInMainOrder(item);
        }
    }
    EvictResult EvictCandidate(const EvictionCandidate &candidate,
                               std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                               const MediaType mediaType)
    {
        Value value;
        bool wasLazy = false;
        {
            MmcWriteGuard metaGuard(metaLock_);
            MmcWriteGuard lruGuard(lruLock_);
            auto mapIter = metaMap_.find(candidate.key);
            if (mapIter == metaMap_.end() || mapIter->second.mediaType_ != mediaType ||
                mapIter->second.accessSequence_ != candidate.accessSequence ||
                (!candidate.allowPinned && IsValuePinned(mapIter->second.value_))) {
                return EvictResult::FAIL;
            }
            value = mapIter->second.value_;
            wasLazy = mapIter->second.lazy_;
            ClearExpiredPinLocked(mapIter->second);
            UnlinkMemoryLru(mapIter->second);
        }

        EvictResult result = moveFunc(candidate.key, value, mediaType);
        if (result == EvictResult::FAIL) {
            RestoreEvictionCandidate(candidate, value, mediaType, wasLazy);
        } else if (result == EvictResult::REMOVE) {
            EraseEvictedCandidate(candidate, value);
        }
        return result;
    }

    void MultiLevelElimination(const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarks,
                                const std::vector<MediaType> &needEvictList,
                                const std::vector<uint16_t> &nowMemoryThresholds,
                                std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0,
                                std::function<std::vector<Key>(MediaType, size_t)> preferredKeyProvider = {},
                                std::function<void(size_t, size_t, size_t)> preferredEvictionReporter = {}) override
    {
        for (size_t i = 0; i < needEvictList.size(); ++i) {
            auto mediaType = needEvictList[i];
            auto nowThreshold = nowMemoryThresholds[i];
            if (mediaType >= MEDIA_NONE || mediaType == MEDIA_SSD) {
                MMC_LOG_ERROR("Invalid mediaType: " << mediaType);
                continue;
            }
            uint16_t high = evictWatermarks[mediaType].first;
            uint16_t low = evictWatermarks[mediaType].second;
            if (high == 0 || nowThreshold <= low) {
                MMC_LOG_WARN("Skip eviction for mediaType=" << mediaType << ", high=" << high << ", low=" << low
                                                            << ", current=" << nowThreshold);
                continue;
            }
            EvictSingleMedia(mediaType, high, low, nowThreshold, moveFunc, yieldInterval, yieldDurationUs,
                             preferredKeyProvider, preferredEvictionReporter);
        }
    }

private:
    void EraseEvictedCandidate(const EvictionCandidate &candidate, const Value &value)
    {
        MmcWriteGuard metaGuard(metaLock_);
        MmcWriteGuard lruGuard(lruLock_);
        auto mapIter = metaMap_.find(candidate.key);
        if (mapIter != metaMap_.end() && mapIter->second.mediaType_ == MEDIA_NONE &&
            mapIter->second.accessSequence_ == candidate.accessSequence && mapIter->second.value_ == value) {
            UnlinkAll(mapIter->second);
            metaMap_.erase(mapIter);
        }
    }

    void EvictCandidateBatch(const std::vector<EvictionCandidate> &batch, size_t numEvictObjs,
                             const std::function<EvictResult(const Key &, const Value &, MediaType)> &moveFunc,
                             MediaType mediaType, uint32_t yieldInterval, uint32_t yieldDurationUs, size_t &evicted,
                             size_t &attempted)
    {
        for (const auto &candidate : batch) {
            if (evicted == numEvictObjs) {
                break;
            }
            if (EvictCandidate(candidate, moveFunc, mediaType) != EvictResult::FAIL) {
                ++evicted;
            }
            ++attempted;
            if (yieldInterval && yieldDurationUs && attempted % yieldInterval == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(yieldDurationUs));
            }
        }
    }

    void EvictSingleMedia(MediaType mediaType, uint16_t high, uint16_t low, uint16_t nowThreshold,
                          const std::function<EvictResult(const Key &, const Value &, MediaType)> &moveFunc,
                          uint32_t yieldInterval, uint32_t yieldDurationUs,
                          const std::function<std::vector<Key>(MediaType, size_t)> &preferredKeyProvider,
                          const std::function<void(size_t, size_t, size_t)> &preferredEvictionReporter)
    {
        lruLock_.LockRead();
        const size_t oriNum = lruLists_[mediaType].Size();
        const size_t nonPinCandidates = nonPinnedLruLists_[mediaType].Size();
        lruLock_.UnLock();

        const size_t numEvictObjs =
            std::max(std::min(oriNum * (nowThreshold - low) / high, oriNum), static_cast<size_t>(1));

        size_t preferredAttempted = 0;
        size_t preferredEvicted = 0;
        if (preferredKeyProvider) {
            const auto preferredKeys = preferredKeyProvider(mediaType, numEvictObjs);
            preferredAttempted = preferredKeys.size();
            preferredEvicted = EvictPreferredCandidates(preferredKeys, moveFunc, mediaType, yieldInterval,
                                                         yieldDurationUs);
        }
        size_t evicted = preferredEvicted;
        size_t attempted = 0;
        size_t nonPinEvicted = 0;
        size_t nonPinAttempts = 0;
        bool pinFallback = false;
        if (evicted < numEvictObjs) {
            const size_t windowLimit = EvictionWindowLimit(numEvictObjs - evicted);
            std::vector<EvictionCandidate> ordinary;
            CollectEvictionCandidates(mediaType, std::numeric_limits<uint64_t>::max(), true, ordinary, false, {},
                                      windowLimit);
            EvictCandidateBatch(ordinary, numEvictObjs, moveFunc, mediaType, yieldInterval, yieldDurationUs, evicted,
                                attempted);
            nonPinEvicted = evicted;
            nonPinAttempts = attempted;
            pinFallback = evicted < numEvictObjs;
            if (pinFallback) {
                const size_t fbLimit = EvictionWindowLimit(numEvictObjs - evicted);
                std::vector<EvictionCandidate> pinned;
                CollectEvictionCandidates(mediaType, std::numeric_limits<uint64_t>::max(), true, pinned, true, {},
                                          fbLimit, true);
                std::stable_partition(pinned.begin(), pinned.end(),
                                      [](const auto &candidate) { return !candidate.allowPinned; });
                EvictCandidateBatch(pinned, numEvictObjs, moveFunc, mediaType, yieldInterval, yieldDurationUs,
                                    evicted, attempted);
            }
        }
        if (preferredEvictionReporter && preferredKeyProvider) {
            preferredEvictionReporter(preferredAttempted, preferredEvicted, evicted - preferredEvicted);
        }
        MMC_LOG_INFO("Evicted " << evicted << " keys from " << mediaType << ". Number of keys: " << oriNum
                                << ", target=" << numEvictObjs << ", nonPinCandidates=" << nonPinCandidates
                                << ", nonPinEvicted=" << nonPinEvicted << ", pinFallback=" << pinFallback
                                << ", fallbackAttempted=" << (attempted - nonPinAttempts)
                                << ", fallbackEvicted=" << (evicted - nonPinEvicted));
    }

public:
    /**
     * @brief 与 EvictOneLeastRecentlyUsed 同构，但按指定 key 列表逐个释放（非 LRU 尾部）。
     */
    size_t EvictDefragTargets(const std::vector<Key> &keys,
                              std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                              MediaType mediaType, uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0) override
    {
        size_t evicted = 0;
        for (size_t i = 0; i < keys.size(); ++i) {
            const auto &key = keys[i];
            {
                MmcWriteGuard lockGuard(metaLock_);
                auto mapIter = metaMap_.find(key);
                if (mapIter == metaMap_.end() || IsValuePinned(mapIter->second.value_)) {
                    continue; // 已被并发路径删除
                }

                MmcWriteGuard lruLockGuard(lruLock_);
                if (!mapIter->second.MainLinkTag::IsLinked() || mapIter->second.mediaType_ != mediaType)
                    continue;
                const auto result = moveFunc(key, mapIter->second.value_, mediaType);
                if (ApplyEvictResult(mapIter->second, result, mapIter)) {
                    evicted++;
                }
            }
            // Yield: periodically sleep to extend the lock-free window between evictions,
            // giving blocked Put/Get/Exist threads enough time (~5us kernel scheduling)
            // to wake up and acquire metaLock_ during the ~100us sleep window.
            if (yieldInterval > 0 && yieldDurationUs > 0 && (i + 1) % yieldInterval == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(yieldDurationUs));
            }
        }
        return evicted;
    }

private:
    void UpdateFifo(const Key &key, ValueLruItem &lruItem)
    {
        MmcWriteGuard lockGuard(lruLock_);
        UpdateFifoLed(key, lruItem);
    }

    void UpdateFifoLed(const Key &key, ValueLruItem &lruItem, bool touch = true)
    {
        TouchSoftPinLocked(lruItem, touch);
        if (lruItem.mediaType_ == MEDIA_NONE) {
            MMC_LOG_DEBUG("Skipped FIFO access for key=" << key << ", mediaType is NONE (key in transition)");
            return;
        }
        if (!lruItem.lazy_) {
            return;
        }
        const auto type = lruItem.mediaType_;
        UnlinkMemoryLru(lruItem);
        lruItem.mediaType_ = type;
        lruItem.lazy_ = false;
        lruItem.accessSequence_ = NextAccessSequence();
        lruLists_[type].PushFront(static_cast<MainLinkTag *>(&lruItem));
        if (!IsValuePinned(lruItem.value_)) {
            nonPinnedLruLists_[type].PushFront(static_cast<NonPinnedLinkTag *>(&lruItem));
        }
    }

    void TouchSoftPinLocked(ValueLruItem &lruItem, bool touch)
    {
        if constexpr (std::is_same_v<Value, MmcMemObjMetaPtr>) {
            const auto &value = lruItem.value_;
            if (touch && value != nullptr && value->SoftPinExpireAtMs() != 0) {
                const auto nowMs = SoftPinNowMs();
                if (!ClearExpiredPinLocked(lruItem, nowMs)) {
                    value->TouchSoftPin(nowMs);
                }
            }
        }
    }

    void UpdateLRU(const Key &key, ValueLruItem &lruItem)
    {
        MmcWriteGuard lockGuard(lruLock_);
        UpdateLRULocked(key, lruItem);
    }

    /**
     * @brief Promote under meta read and LRU write locks. Use touch to renew or clear expired pins.
     * @param key     [in] Object key
     * @param lruItem [in,out] LRU node to promote
     * @param touch   [in] Handle renewal or expiry as an access
     */
    void UpdateLRULocked(const Key &key, ValueLruItem &lruItem, bool touch = true)
    {
        TouchSoftPinLocked(lruItem, touch);
        if (lruItem.mediaType_ == MEDIA_NONE) {
            MMC_LOG_DEBUG("Skipped promotion for key=" << key << ", mediaType is NONE (key in transition)");
            return;
        }
        const auto type = lruItem.mediaType_;
        UnlinkMemoryLru(lruItem);
        lruItem.mediaType_ = type;
        lruLists_[type].PushFront(static_cast<MainLinkTag *>(&lruItem));
        lruItem.accessSequence_ = NextAccessSequence();
        if (!IsValuePinned(lruItem.value_)) {
            nonPinnedLruLists_[type].PushFront(static_cast<NonPinnedLinkTag *>(&lruItem));
        }
    }

    static uint64_t NextAccessSequence()
    {
        return nextAccessSequence_.fetch_add(1, std::memory_order_relaxed);
    }

    /**
     * @brief Insert at the lazy boundary under meta read and LRU write locks for FIFO eviction.
     * @tparam Tag Base selecting the list link within a node
     * @param list      [in,out] Destination list for the lazy node
     * @param lazyCount [in,out] Lazy suffix count for this list
     * @param boundary  [in,out] Lazy suffix start or sentinel when empty
     * @param node      [in,out] Detached link to insert
     */
    template<typename Tag>
    static void InsertBeforeLazySuffix(IntrusiveList &list, size_t &lazyCount, IntrusiveLink *&boundary, Tag *node)
    {
        const bool valid =
            boundary == list.Sentinel()
                ? lazyCount == 0 && (list.Empty() || !FromLink<Tag>(list.Back())->lazy_)
                : FromLink<Tag>(boundary)->lazy_ && (boundary == list.Front() || !FromLink<Tag>(boundary->prev)->lazy_);
        if (!valid) {
            boundary = ScanLazySuffixBoundary<Tag>(list, lazyCount);
        }
        list.InsertBefore(boundary, node);
        boundary = node;
        ++lazyCount;
    }

    MediaType GetBlobType(const Value &value)
    {
        if (getTypeFunc_) {
            return getTypeFunc_(value);
        }
        return MEDIA_NONE;
    }
};

} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_META_CONTAINER_LRU_H
