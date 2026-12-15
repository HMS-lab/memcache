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

// 懒删除条目的访问序号：置为最小值，使按访问序号选择淘汰候选的路径优先淘汰懒删除 key，
// 同时不破坏「链表尾到头访问序号递增」的候选收集假设。
constexpr uint64_t kLazyDemotedAccessSequence = 0;

constexpr size_t kMinEvictionReserve = 64U;

/**
 * @brief 为目标数量预留向上取整的 10% 额外候选，至少预留 64 个。
 * @param target [in] 本轮期望淘汰的对象数
 * @return 含备用候选的窗口上限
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

    explicit MmcMetaContainerLRU(std::function<MediaType(const Value &)> getTypeFunc) : getTypeFunc_(getTypeFunc)
    {
        expireCursor_.store(pinnedList_.Sentinel(), std::memory_order_relaxed);
        for (size_t i = 0; i < static_cast<size_t>(MEDIA_NONE); ++i) {
            lazySuffixBegin_[i] = lruLists_[i].Sentinel();
            nonPinnedLazySuffixBegin_[i] = nonPinnedLruLists_[i].Sentinel();
        }
    }

    struct EvictionCandidate {
        // 候选 key 会带出容器锁外（MultiLevelElimination 分阶段处理），必须持有拷贝
        OwnedKey key;
        uint64_t accessSequence;
        // 为 true 表示该候选来自「全部 pinned」回退，执行时允许淘汰 pinned 对象
        bool allowPinned{false};
    };

    /**
     * @brief 注册判断对象是否受 soft pin 保护的回调。
     * @param isPinnedFunc [in] 判断对象当前是否受保护的回调
     */
    void SetIsPinnedFunc(std::function<bool(const Value &)> isPinnedFunc) override
    {
        isPinnedFunc_ = isPinnedFunc;
    }

private:
    struct ValueLruItem : MainLinkTag, NonPinnedLinkTag, PinnedLinkTag {
        /**
         * @brief 保存对象引用和所属介质，三组链接初始均未挂链。
         * @param value     [in] 待检查的对象引用
         * @param mediaType [in] 目标介质类型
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
     * @brief 经指定的链接基类还原所属的元数据节点。
     * @tparam Tag 标识节点中对应链表链接的基类
     * @param link [in] 指定 Tag 的节点链接，不可传入哨兵
     * @return 包含该链接的 ValueLruItem 指针
     */
    template<typename Tag>
    static ValueLruItem *FromLink(IntrusiveLink *link) noexcept
    {
        return static_cast<ValueLruItem *>(static_cast<Tag *>(link));
    }

    /**
     * @brief 经指定的链接基类还原所属的元数据节点。
     * @tparam Tag 标识节点中对应链表链接的基类
     * @param link [in] 指定 Tag 的节点链接，不可传入哨兵
     * @return 包含该链接的 ValueLruItem 指针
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
    // 所有 ShardedLRU 模板实例共用一个全局、单调递增的访问序号；
    // 从 1 开始分配，0 保留给 kLazyDemotedAccessSequence，避免懒删除哨兵值与正常访问序号冲突
    inline static std::atomic<uint64_t> nextAccessSequence_{1};

    /**
     * @brief 摘除懒删除节点时递减对应链表的后缀计数，发现下溢时记录错误。
     * @param lazyCount [in,out] 当前链表的懒删除后缀计数
     * @param wasLazy   [in] 摘链前保存的懒删除标志，清除标志前须先取值
     * @param mediaType [in] 目标介质类型
     * @param listName  [in] 用于计数异常日志的链表名称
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
     * @brief 若待摘节点是懒删除后缀起点，将边界推进到下一懒节点或哨兵。
     * @tparam Tag 标识节点中对应链表链接的基类
     * @param list     [in] 目标链表
     * @param boundary [in,out] 当前懒删除后缀的起点，空后缀指向哨兵
     * @param node     [in] 要操作的节点链接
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
     * @brief 从队尾反向扫描连续懒删除节点，重建后缀边界和计数。
     * @tparam Tag 标识节点中对应链表链接的基类
     * @param list      [in] 目标链表
     * @param lazyCount [out] 从队尾重新统计的连续懒删除节点数
     * @return 后缀首节点；后缀为空时返回哨兵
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
     * @brief 从 nonPinnedLruLists_ 摘除节点，并更新对应介质的 nonPinnedLazySuffixBegin_ 和 nonPinnedLazySuffixCounts_。
     * @param item [in,out] metaMap_ 中的 ValueLruItem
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
     * @brief 从 lruLists_ 和 nonPinnedLruLists_ 摘除 item，将 mediaType_ 置为 MEDIA_NONE，保留其在 pinnedList_ 中的位置。
     * @param item [in,out] metaMap_ 中的 ValueLruItem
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
     * @brief 从 pinnedList_ 摘除 item；若 expireCursor_ 指向它，先将 expireCursor_ 移到下一节点。
     * @param item [in,out] metaMap_ 中的 ValueLruItem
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
     * @brief 删除 metaMap_ 中的 item 前，先从 lruLists_、nonPinnedLruLists_ 和 pinnedList_ 摘除它。
     * @param item [in,out] metaMap_ 中的 ValueLruItem
     */
    void UnlinkAll(ValueLruItem &item)
    {
        UnlinkMemoryLru(item);
        UnlinkPinned(item);
    }

    using MapIterator = typename std::unordered_map<Key, ValueLruItem>::iterator;

    /**
     * @brief 在调用方持有两把写锁时提交淘汰结果：删除对象或摘下内存 LRU 链接。
     * @param item   [in,out] metaMap_ 中的 ValueLruItem
     * @param result [in] 回调返回的淘汰结果
     * @param iter   [in] 待删除对象的 map 迭代器，传 end() 时按键定位
     * @return 已执行 REMOVE 或 MOVE_DOWN 返回 true，其他结果返回 false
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
     * @brief 通过已注册的回调查询当前保护状态。
     * @param value [in] 待检查的对象引用
     * @return 回调报告有效保护时返回 true，未配置回调时返回 false
     */
    bool IsValuePinned(const Value &value) const
    {
        return isPinnedFunc_ ? isPinnedFunc_(value) : false;
    }

    // 持有 metaLock_ 读或写锁和 lruLock_ 写锁。对象锁只保护引用清理，普通链由调用方维护。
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
            ClearExpiredPinLocked(item); // 两次读取时钟之间恰好过期
        return false;
    }

    /**
     * @brief 按 soft pin 状态更新 pinnedList_，已过期但尚未清理的对象继续留在表中。
     * @param item   [in,out] metaMap_ 中的 ValueLruItem
     * @param pinned [in] 当前的有效保护状态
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
     * @brief 在指定介质和目标 rank 上查找可读副本，未指定 rank 时跳过筛选。
     * @param value       [in] 待检查的对象引用
     * @param mediaType   [in] 目标介质类型
     * @param targetRanks [in] 候选副本的目标 rank 集合
     * @return 通过副本筛选时返回 true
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
        // 读锁与全部写路径（Erase*/Insert/清空）互斥，mutator 执行期间条目不会被摘除/替换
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
        UpdateLRU(iter->first, iter->second);
        return MMC_OK;
    }

    void PromoteEntries(const std::vector<PromoteEntry> &entries) override
    {
        if (entries.empty()) {
            return;
        }
        // 一次持锁处理整批，把逐 key Promote 的 O(N) 次锁申请/释放降为 O(1)；锁序与 Promote 一致（先 metaLock_ 再 lruLock_）。
        MmcReadGuard metaGuard(metaLock_);
        // 懒取 lruLock_：全部未命中时只付 meta 读锁，完全不碰写锁（仅命中才需要调整 LRU 链），
        // 避免低命中批量查询与淘汰竞争写锁（写锁 guard 不可移动，用 optional + emplace 延迟构造）。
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
                UpdateLRULocked(iter->first, iter->second);
            }
        }
    }

    Result Demote(const Key &key) override
    {
        return DemoteInternal(key, nullptr);
    }

    /**
     * @brief 复核 key 仍指向预期对象后执行懒删除降级，拒绝降级仍受保护的对象。
     * @param key      [in] 要操作的对象键
     * @param expected [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @return 成功返回 MMC_OK，身份或保护状态冲突时返回对应错误码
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
     * @brief 在锁内复核对象身份和 pin 状态，再将节点移入懒删除后缀。
     * @param key      [in] 要操作的对象键
     * @param expected [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @return 成功返回 MMC_OK，查找或状态检查失败时返回对应错误码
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
     * @brief 沿 lruLists_ 寻找相邻的 non-pin 节点，将 item 插回 nonPinnedLruLists_；向前最多查找 64 步，超限后按调用场景选择冷热端。
     * @param item               [in,out] metaMap_ 中的 ValueLruItem
     * @param fallbackToColdTail [in] 查找普通邻居超限时是否优先放回冷端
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
     * @brief 持有 metaLock_ 读锁和 lruLock_ 写锁时校验 expected，再执行 updateFunc 并更新 pinnedList_ 和 nonPinnedLruLists_。成功时可将对象移至 MRU 端。
     * @param key                [in] 要操作的对象键
     * @param expected           [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @param updateFunc         [in] 在身份复核通过后更新对象并返回状态码的回调
     * @param requireInMemoryLru [in] 是否要求对象仍挂在内存 LRU 上
     * @param promoteLru         [in] 更新成功时是否将对象提升到热端
     * @return 身份或介质不匹配时返回错误码，否则返回更新回调的结果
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
            UpdateLRULocked(key, iter->second, false);
        } else if (inMemoryLru) {
            SyncNonPinnedInMemory(iter->second, pinned);
        }
        return updateRet;
    }

    /**
     * @brief 检查 pinnedList_ 是否为空。
     * @return pinnedList_ 非空时返回 true，其中可能包含已过期的对象
     */
    bool HasPinnedKeys()
    {
        MmcReadGuard lruGuard(lruLock_);
        return !pinnedList_.Empty();
    }

    /**
     * @brief 在扫描和清理预算内复核过期引用，清除保护并恢复仍在内存 LRU 中的普通候选资格。
     * @param nowMs    [in] 单调时钟的当前毫秒数
     * @param maxBatch [in] 本轮最多收集或清理的过期键数
     * @param maxScan  [in] 本轮最多检查的 pinnedList_ 节点数
     * @return 本轮实际清理的过期对象数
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
     * @brief 在扫描和清理预算内复核过期引用，清除保护并恢复仍在内存 LRU 中的普通候选资格。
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
     * @brief 持锁从 expireCursor_ 继续扫描 pinnedList_，只复制已过期对象的 key，并更新 expireCursor_。
     * @param isExpiredFunc [in] 判断对象是否已到期的回调
     * @param maxBatch      [in] 本轮最多收集或清理的过期键数
     * @param maxScan       [in] 本轮最多检查的 pinnedList_ 节点数
     * @param candidates    [in,out] 本轮候选集合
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
     * @brief 在容器和 LRU 读锁下按介质、冷热边界及可读副本筛选候选。
     * @param mediaType     [in] 目标介质类型
     * @param cutoff        [in] 划分冷热窗口的 accessSequence
     * @param olderOrEqual  [in] true 选取序号小于等于 cutoff 的候选，false 选取较新的候选
     * @param candidates    [in,out] 本轮候选集合
     * @param includePinned [in] 是否从 lruLists_ 取样；false 时使用 nonPinnedLruLists_
     * @param targetRanks   [in] 候选副本的目标 rank 集合
     * @param limit         [in] 允许收集的候选数量上限
     * @param pinnedOnly    [in] 是否仅从 pin fallback 集合选取候选
     * @param scanLimit     [in] 最多检查的候选节点数
     * @param attempted     [in] 补取时用于排除首轮已尝试的同序号候选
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
     * @brief 在调用方持有读锁时从冷端扫描候选，并将 accessSequence_ 和 allowPinned 写入候选快照。
     * @param mediaType     [in] 目标介质类型
     * @param cutoff        [in] 划分冷热窗口的 accessSequence
     * @param olderOrEqual  [in] true 选取序号小于等于 cutoff 的候选，false 选取较新的候选
     * @param candidates    [in,out] 本轮候选集合
     * @param includePinned [in] 是否从 lruLists_ 取样；false 时使用 nonPinnedLruLists_
     * @param targetRanks   [in] 候选副本的目标 rank 集合
     * @param limit         [in] 允许收集的候选数量上限
     * @param pinnedOnly    [in] 是否仅从 pin fallback 集合选取候选
     * @param scanLimit     [in] 最多检查的候选节点数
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
     * @brief 按 mediaType 读取 lruLists_ 或 nonPinnedLruLists_ 的节点数。
     * @param mediaType     [in] 目标介质类型
     * @param includePinned [in] 是否从 lruLists_ 取样；false 时使用 nonPinnedLruLists_
     * @return 指定介质上的候选数，非内存介质返回 0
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

    // rank 过滤先于窗口计数。乱序回插时 cutoff 只控制收集，不延长窗口或提前结束扫描。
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
     * @brief 从 lruLists_ 或 nonPinnedLruLists_ 的冷端采样 accessSequence，供 shard 计算全局候选边界。
     * @param mediaType     [in] 目标介质类型
     * @param limit         [in] 允许收集的候选数量上限
     * @param sequences     [in,out] LRU 冷端的 accessSequence_ 样本
     * @param includePinned [in] 是否从 lruLists_ 取样；false 时使用 nonPinnedLruLists_
     * @param pinnedOnly    [in] 是否仅从 pin fallback 集合选取候选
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
        // 有活跃租约等原因跳过淘汰：把 key 放回原介质。懒候选回队尾（最早 Demote 的先淘汰）；
        // 普通候选必须回到懒删除后缀之前，否则回调期间并发 Demote 的 key 会排在其后，
        // 破坏「尾部连续为懒条目」和访问序号从尾到头递增的约定，导致后续淘汰先选普通 key，
        // 且 cutoff 候选收集在队尾提前 break、漏掉懒删除 key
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
                               uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0) override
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
            EvictSingleMedia(mediaType, high, low, nowThreshold, moveFunc, yieldInterval, yieldDurationUs);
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
                          uint32_t yieldInterval, uint32_t yieldDurationUs)
    {
        lruLock_.LockRead();
        const size_t oriNum = lruLists_[mediaType].Size();
        const size_t nonPinCandidates = nonPinnedLruLists_[mediaType].Size();
        lruLock_.UnLock();

        const size_t numEvictObjs =
            std::max(std::min(oriNum * (nowThreshold - low) / high, oriNum), static_cast<size_t>(1));

        size_t evicted = 0;
        size_t attempted = 0;
        const size_t windowLimit = EvictionWindowLimit(numEvictObjs);
        std::vector<EvictionCandidate> ordinary;
        CollectEvictionCandidates(mediaType, std::numeric_limits<uint64_t>::max(), true, ordinary, false, {},
                                  windowLimit);
        EvictCandidateBatch(ordinary, numEvictObjs, moveFunc, mediaType, yieldInterval, yieldDurationUs, evicted,
                            attempted);
        const size_t nonPinEvicted = evicted;
        const size_t nonPinAttempts = attempted;
        const bool pinFallback = evicted < numEvictObjs;
        if (pinFallback) {
            const size_t fbLimit = EvictionWindowLimit(numEvictObjs - evicted);
            std::vector<EvictionCandidate> pinned;
            CollectEvictionCandidates(mediaType, std::numeric_limits<uint64_t>::max(), true, pinned, true, {}, fbLimit,
                                      true);
            std::stable_partition(pinned.begin(), pinned.end(),
                                  [](const auto &candidate) { return !candidate.allowPinned; });
            EvictCandidateBatch(pinned, numEvictObjs, moveFunc, mediaType, yieldInterval, yieldDurationUs, evicted,
                                attempted);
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
    void UpdateLRU(const Key &key, ValueLruItem &lruItem)
    {
        MmcWriteGuard lockGuard(lruLock_);
        UpdateLRULocked(key, lruItem);
    }

    /**
     * @brief 调用方持有 metaLock_ 读锁和 lruLock_ 写锁；将内存对象升至热端，并按 touch 决定是否续期或清理过期保护。
     * @param key     [in] 要操作的对象键
     * @param lruItem [in,out] 待提升的 LRU 节点
     * @param touch   [in] 是否按访问处理 soft pin 续期或过期清理
     */
    void UpdateLRULocked(const Key &key, ValueLruItem &lruItem, bool touch = true)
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
     * @brief 持有 metaLock_ 读锁和 lruLock_ 写锁时，将节点插在懒删除后缀起点，维持先降级先淘汰的队尾顺序。
     * @tparam Tag 标识节点中对应链表链接的基类
     * @param list      [in,out] 接收新懒删除节点的目标链表
     * @param lazyCount [in,out] 当前链表的懒删除后缀计数
     * @param boundary  [in,out] 当前懒删除后缀的起点，空后缀指向哨兵
     * @param node      [in,out] 待插入的未挂链链接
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
