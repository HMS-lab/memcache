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

#include "mmc_meta_manager.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <atomic>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "mmc_functions.h"
#include "mmc_logger.h"
#include "mmc_meta_metric_manager.h"
#include "mmc_msg_client_meta.h"
#include "mmc_types.h"
#include "mmc_ptracer.h"
#include "mmc_defrag_evict.h"
#include "mmc_config_const.h"
#include "mmc_meta_backup_mgr_factory.h"

namespace ock {
namespace mmc {

extern thread_local std::mt19937 gExpandRanksRng;

constexpr int TIMEOUT_SECOND = 60;
constexpr int BATCH_STORAGE_STAT_RPC_TIMEOUT_SECOND = 1;

namespace {
constexpr size_t kSoftPinRequestCacheCapacity = 65536U;
constexpr uint64_t kSoftPinTransitMarginMs = 1000U;
constexpr uint64_t kSoftPinRpcTimeoutMs = TIMEOUT_SECOND * 1000U;

/**
 * @brief Digest keys in request order to validate retries.
 * @param keys [in] Ordered keys including duplicates
 * @return 64-bit key sequence digest
 */
uint64_t HashKeys(const std::vector<std::string> &keys)
{
    // Combine individual string hashes in order, preserving key boundaries.
    constexpr uint64_t mix = 0x9e3779b97f4a7c15ULL;
    uint64_t hash = 0;
    for (const auto &key : keys)
        hash ^= std::hash<std::string>{}(key) + mix + (hash << 6U) + (hash >> 2U);
    return hash;
}

Result PrepareKeepSsdBlobs(const std::string &key, const MmcMemObjMetaPtr &objMeta, MmcBlobFilterPtr &memFilter,
                           bool &hasSsdBlob, bool &hasMemBlob)
{
    MmcBlobFilterPtr ssdFilter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, MEDIA_SSD, NONE);
    if (ssdFilter == nullptr) {
        MMC_LOG_ERROR("KeepSsdRemove: create filter failed for key=" << key);
        return MMC_MALLOC_FAILED;
    }
    // Prepare fallible resources before committing LRU changes. Otherwise failure leaves a memory blob
    // outside the memory LRU and unreachable by later pressure eviction.
    memFilter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, MEDIA_SSD, NONE, true);
    if (memFilter == nullptr) {
        MMC_LOG_ERROR("KeepSsdRemove: create mem filter failed for key=" << key);
        return MMC_MALLOC_FAILED;
    }
    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    hasSsdBlob = !objMeta->GetBlobs(ssdFilter).empty();
    hasMemBlob = !objMeta->GetBlobs(memFilter).empty();
    return MMC_OK;
}

void RollbackRewarmObject(const std::string &key, const MmcMemObjMetaPtr &objMeta, std::unique_lock<std::mutex> &guard,
                          uint32_t rollbackRank, MediaType dstMediaType, MmcGlobalAllocatorPtr &allocator)
{
    MmcBlobFilterPtr rbFilter = MmcMakeRef<MmcBlobFilter>(rollbackRank, dstMediaType, NONE);
    auto blobs = objMeta->DetachBlobs(rbFilter);
    guard.unlock();
    objMeta->FinalizeBlobs(key, allocator, blobs, false);
    guard.lock();
    objMeta->NotifyReadable();
}

constexpr size_t kSingleBlobCount = 1U;
constexpr size_t kSsdRewarmBlobCount = 2U;
constexpr uint32_t K_BACKUP_LEASE_RANK_ID = UINT32_MAX;
thread_local std::mt19937 g_storageRankRng{std::random_device{}()};

/* 强制淘汰策略：从 LRU 尾部直接强制释放 5% 的 key，有租约等不可释放的 key 跳过后向后延伸一次 */
constexpr uint64_t FORCE_EVICT_RELEASE_PERCENT = 5U;
constexpr uint64_t FORCE_EVICT_PERCENT_DENOM = 100U;
/* 候选取数倍率：目标数量外预留一倍余量，用于租约跳过后的一次向后延伸 */
constexpr uint64_t FORCE_EVICT_FETCH_MULTIPLIER = 2U;
constexpr uint32_t CAPACITY_EVICT_WAIT_RETRY_COUNT = 50U;
constexpr uint32_t CAPACITY_EVICT_WAIT_DURATION_MS = 1U;
constexpr size_t CAPACITY_PREFIX_CANDIDATE_LIMIT = 64U;

/* 碎片整理释放策略：单次释放上限 5% */
constexpr uint64_t DEFRAG_EVICT_RELEASE_PERCENT = 5U;
constexpr uint64_t PREFIX_TREE_METRIC_PUBLISH_INTERVAL = 1024U;
constexpr uint64_t DEFRAG_EVICT_CANDIDATE_PERCENT = 20U;
constexpr uint64_t EVICTION_SELECTION_BENCHMARK_RELEASE_WAIT_TIMEOUT_MS = 5000U;
/* 单次分配调用内强制淘汰的最大重试次数：首次失败后最多再重试一次，仍失败则终止，
   避免逐轮清空整个介质缓存造成无意义的数据丢失（如超过任一 rank 的总容量） */
constexpr uint64_t FORCE_EVICT_MAX_RETRY_COUNT = 1U;

/* drain target selection: randomly pick the target rank for each task; randomly re-select and try again when the target space is insufficient.
   Try up to 10 times, including the first attempt. Even a single target may succeed after concurrent eviction frees space. */
constexpr uint32_t kDrainDstMaxAttempts = 10U;
constexpr long double kDrainInitialWindowRatio = 0.1L;
constexpr long double kDrainOomHeadroomRatio = 0.05L;

/* random source for track target rank;thread_local avoiding cross-line competition */
thread_local std::mt19937 g_drainDstRng{std::random_device{}()};

/* Minimum parallel RebuildMeta batch. Run smaller batches serially to avoid scheduling overhead. */
constexpr size_t kRebuildMetaParallelMinEntries = 4096U;
class AtomicDurationGuard {
public:
    explicit AtomicDurationGuard(std::atomic<uint64_t> &totalUs)
        : totalUs_(totalUs), start_(std::chrono::steady_clock::now())
    {}

    ~AtomicDurationGuard()
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start_);
        totalUs_.fetch_add(static_cast<uint64_t>(elapsed.count()), std::memory_order_relaxed);
    }

private:
    std::atomic<uint64_t> &totalUs_;
    std::chrono::steady_clock::time_point start_;
};

class AtomicNanosecondDurationGuard {
public:
    explicit AtomicNanosecondDurationGuard(std::atomic<uint64_t> &totalNs)
        : totalNs_(totalNs), start_(std::chrono::steady_clock::now())
    {}

    ~AtomicNanosecondDurationGuard()
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start_);
        totalNs_.fetch_add(static_cast<uint64_t>(elapsed.count()), std::memory_order_relaxed);
    }

private:
    std::atomic<uint64_t> &totalNs_;
    std::chrono::steady_clock::time_point start_;
};

void RecordElapsedUs(const std::chrono::steady_clock::time_point &start, std::atomic<uint64_t> &totalUs)
{
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    totalUs.fetch_add(static_cast<uint64_t>(elapsed.count()), std::memory_order_relaxed);
}

bool IsGvaReadableMedia(MediaType mediaType)
{
    return mediaType == MEDIA_HBM || mediaType == MEDIA_DRAM;
}

Result SelectReadableGvaBlob(const std::vector<MmcMemBlobPtr> &blobs, MmcMemBlobPtr &selectedBlob)
{
    selectedBlob = nullptr;
    if (blobs.size() != kSingleBlobCount && blobs.size() != kSsdRewarmBlobCount) {
        return MMC_UNMATCHED_STATE;
    }

    size_t gvaReadableBlobCount = 0;
    for (const auto &blob : blobs) {
        if (blob == nullptr) {
            return MMC_UNMATCHED_STATE;
        }

        MediaType mediaType = static_cast<MediaType>(blob->Type());
        if (mediaType == MEDIA_SSD) {
            continue;
        }

        if (!IsGvaReadableMedia(mediaType)) {
            return MMC_UNMATCHED_STATE;
        }
        ++gvaReadableBlobCount;
        selectedBlob = blob;
    }

    if (gvaReadableBlobCount != kSingleBlobCount || selectedBlob->State() != READABLE) {
        return MMC_UNMATCHED_STATE;
    }
    return MMC_OK;
}

void FillSingleBlobQueryInfo(const MmcMemObjMetaPtr &objMeta, const MmcMemBlobPtr &blob, MemObjQueryInfo &queryInfo)
{
    queryInfo.blobs_.clear();
    queryInfo.blobs_.reserve(kSingleBlobCount);
    queryInfo.blobs_.push_back(blob->GetDesc());
    queryInfo.numBlobs_ = static_cast<uint8_t>(queryInfo.blobs_.size());
    queryInfo.size_ = objMeta->Size();
    queryInfo.valid_ = true;
}

} // namespace

Result MmcMetaManager::Get(const std::string &key, uint64_t operateId, MmcBlobFilterPtr filterPtr,
                           MmcMemMetaDesc &objMeta)
{
    MmcMemObjMetaPtr memObj;
    TP_TRACE_BEGIN(TP_MMC_META_GET_LOOKUP_MAP);
    auto ret = metaContainer_->Get(key, memObj);
    TP_TRACE_END(TP_MMC_META_GET_LOOKUP_MAP, ret);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("Get key: " << key << " failed. ErrCode: " << ret);
        return ret;
    }

    TP_TRACE_BEGIN(TP_MMC_META_GET_PROMOTE_LRU);
    ret = PromoteOnRead(key);
    TP_TRACE_END(TP_MMC_META_GET_PROMOTE_LRU, ret);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("Get key: " << key << " Promote failed. ErrCode: " << ret);
        return ret;
    }

    TP_TRACE_BEGIN(TP_MMC_META_GET_FILL_METAOBJ);
    ret = ResolveAndFillMetaDesc(key, operateId, filterPtr, memObj, objMeta);
    TP_TRACE_END(TP_MMC_META_GET_FILL_METAOBJ, ret);
    if (ret == MMC_OK && objMeta.numBlobs_ != 0U) {
        TouchPrefixNode(key);
    }
    return ret;
}

struct BlobClassification {
    MmcMemBlobPtr upperBlob;
    MmcMemBlobPtr lowerBlob;
    MmcMemBlobPtr pendingBlob;
};

static void ClassifyBlob(const MmcMemBlobPtr &blob, BlobClassification &result)
{
    MediaType type = static_cast<MediaType>(blob->Type());
    bool isLowestTier = (MoveDown(type) == MEDIA_NONE);
    if (isLowestTier) {
        if (blob->State() == READABLE && result.lowerBlob == nullptr) {
            result.lowerBlob = blob;
        }
    } else if (type != MEDIA_NONE) {
        const auto state = blob->State();
        if (state == READABLE) {
            result.upperBlob = blob;
            return;
        }
        if (state == ALLOCATED && result.pendingBlob == nullptr) {
            result.pendingBlob = blob;
        }
    }
}

static BlobClassification ClassifyBlobs(const MmcMemObjMetaPtr &objMeta, MmcBlobFilterPtr filter = nullptr,
                                        const std::function<bool(uint32_t)> &skipRank = nullptr)
{
    BlobClassification result{};
    for (auto &blob : objMeta->GetBlobs(filter)) {
        if (blob == nullptr) {
            continue;
        }
        if (skipRank != nullptr && skipRank(blob->Rank())) {
            continue; // rank no longer available for external reading
        }
        ClassifyBlob(blob, result);
        if (result.upperBlob != nullptr) {
            break;
        }
    }
    return result;
}

static Result WaitPendingRewarm(const std::string &key, const MmcMemObjMetaPtr &memObj, MmcBlobFilterPtr filterPtr,
                                MmcMemBlobPtr &selectedBlob, BlobClassification &classified,
                                std::unique_lock<std::mutex> &guard, const MmcMetaExtConfig &extConfig)
{
    auto timeout = std::chrono::milliseconds(extConfig.pendingWaitTimeoutMs);
    MMC_LOG_DEBUG("rewarm in progress for key " << key << ", waiting " << timeout.count() << "ms");
    TP_TRACE_BEGIN(TP_MMC_META_GET_WAIT_REWARM);
    bool waitOk = memObj->WaitUntil(guard, timeout, [&classified, &memObj, &filterPtr]() {
        classified = ClassifyBlobs(memObj, filterPtr);
        return classified.upperBlob != nullptr || classified.pendingBlob == nullptr;
    });
    TP_TRACE_END(TP_MMC_META_GET_WAIT_REWARM, waitOk ? MMC_OK : MMC_TIMEOUT);
    if (!waitOk || classified.upperBlob == nullptr) {
        MMC_LOG_ERROR("rewarm wait failed for key " << key << ", waitOk=" << waitOk
                                                    << ", timeoutMs=" << timeout.count());
        return waitOk ? MMC_ERROR : MMC_TIMEOUT;
    }
    selectedBlob = classified.upperBlob;
    return MMC_OK;
}

Result MmcMetaManager::TryRewarmForGet(const std::string &key, uint64_t operateId, const MmcMemObjMetaPtr &memObj,
                                       MmcMemBlobPtr &lowerBlob, std::unique_lock<std::mutex> &guard,
                                       MmcMemBlobPtr &selectedBlob)
{
    MediaType srcMedia = static_cast<MediaType>(lowerBlob->Type());
    MediaType dstMedia = MoveUp(srcMedia);
    if (dstMedia == MEDIA_HBM || dstMedia == MEDIA_NONE) {
        MMC_LOG_WARN("Get: skip rewarm, src=" << srcMedia << ", dst=" << dstMedia << ", key=" << key);
        selectedBlob = lowerBlob;
        return MMC_OK;
    }

    uint32_t opRankId = GetRankIdByOperateId(operateId);
    uint32_t opSeq = GetSequenceByOperateId(operateId);
    auto ret = lowerBlob->UpdateState(key, opRankId, opSeq, MMC_READ_START);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("lowerBlob UpdateState MMC_READ_START failed, key=" << key << ", ret=" << ret);
        return ret;
    }

    MmcMemBlobPtr dstBlob = nullptr;
    TP_TRACE_BEGIN(TP_MMC_META_REWARM);
    auto rewarmRet = RewarmBlob(key, memObj, guard, lowerBlob->GetDesc(), dstMedia, dstBlob);
    TP_TRACE_END(TP_MMC_META_REWARM, rewarmRet);
    auto finishRet = lowerBlob->UpdateState(key, opRankId, opSeq, MMC_READ_FINISH);
    if (finishRet != MMC_OK) {
        MMC_LOG_WARN("Failed to release SSD read lease after rewarm, key=" << key << ", ret=" << finishRet);
    }
    MMC_LOG_DEBUG("Get: rewarm try for key " << key << ", src=" << srcMedia << ", dst=" << dstMedia
                                             << ", ret=" << rewarmRet);
    if (rewarmRet != MMC_OK || dstBlob == nullptr) {
        MMC_LOG_ERROR("rewarm failed for key " << key << ", ret=" << rewarmRet);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(lowerBlob->GetDesc().rank_);
        return MMC_ERROR;
    }
    selectedBlob = dstBlob;
    return MMC_OK;
}

static bool IsStorageHit(const BlobClassification &blobs)
{
    return blobs.upperBlob == nullptr && ((blobs.lowerBlob != nullptr && blobs.lowerBlob->Type() == MEDIA_SSD) ||
                                          (blobs.pendingBlob != nullptr && blobs.pendingBlob->IsRewarmOrigin()));
}

static bool ShouldWaitForRewarm(const BlobClassification &blobs, bool separated)
{
    return blobs.upperBlob == nullptr && blobs.pendingBlob != nullptr &&
           (blobs.lowerBlob != nullptr || (separated && blobs.pendingBlob->IsRewarmOrigin()));
}

static void FillObjectAttributes(const MmcMemObjMetaPtr &memObj, MmcMemMetaDesc &objMeta)
{
    objMeta.priority_ = memObj->Priority();
    objMeta.size_ = memObj->Size();
}

static void RecordGetHit(const MmcMemBlobPtr &selectedBlob, const MmcMemBlobPtr &lowerBlob, bool storageHit)
{
    if (storageHit) {
        const uint32_t rank = lowerBlob != nullptr ? lowerBlob->GetDesc().rank_ : selectedBlob->GetDesc().rank_;
        MmcMetaMetricManager::GetInstance().IncrementGetHitSsdCounter(rank);
        MmcMetaMetricManager::GetInstance().IncrementRewarmBytes(selectedBlob->Size(), rank);
    } else {
        MmcMetaMetricManager::GetInstance().IncrementGetHitDramCounter(selectedBlob->GetDesc().rank_);
    }
}

static Result FillReadableBlob(const std::string &key, uint64_t operateId, const MmcMemBlobPtr &selectedBlob,
                               MmcMemMetaDesc &objMeta)
{
    uint32_t opRankId = GetRankIdByOperateId(operateId);
    uint32_t opSeq = GetSequenceByOperateId(operateId);
    auto ret = selectedBlob->UpdateState(key, opRankId, opSeq, MMC_READ_START);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("update key " << key << " blob state failed with error: " << ret);
        return ret;
    }
    objMeta.blobs_.push_back(selectedBlob->GetDesc());
    objMeta.numBlobs_ = objMeta.blobs_.size();
    return MMC_OK;
}

static void DiscardUnavailableBlob(MmcMemBlobPtr &blob, const MmcGlobalAllocatorPtr &allocator)
{
    if (blob != nullptr && allocator->IsUnavailable(blob->Rank())) {
        blob = nullptr;
    }
}

Result MmcMetaManager::ResolveAndFillMetaDesc(const std::string &key, uint64_t operateId, MmcBlobFilterPtr filterPtr,
                                              const MmcMemObjMetaPtr &memObj, MmcMemMetaDesc &objMeta)
{
    MMC_LOG_DEBUG("ResolveAndFillMetaDesc key=" << key);

    std::unique_lock<std::mutex> guard(memObj->Mutex());
    auto classified =
        ClassifyBlobs(memObj, filterPtr, [this](uint32_t rank) { return globalAllocator_->IsUnavailable(rank); });
    DiscardUnavailableBlob(classified.upperBlob, globalAllocator_);
    DiscardUnavailableBlob(classified.lowerBlob, globalAllocator_);
    auto selectedBlob = classified.upperBlob;
    auto lowerBlob = classified.lowerBlob;
    auto pendingBlob = classified.pendingBlob;
    // 按本次查询路径分类；历史上从 SSD 回温的 READABLE Blob 仍属于内存命中。
    const bool storageHit = IsStorageHit(classified);
    if (ShouldWaitForRewarm(classified, IsSsdMetadataSeparated())) {
        auto waitRet = WaitPendingRewarm(key, memObj, filterPtr, selectedBlob, classified, guard, extConfig_);
        if (waitRet != MMC_OK) {
            return waitRet;
        }
    }

    if (selectedBlob == nullptr && pendingBlob != nullptr) {
        MMC_LOG_WARN("key " << key << " has ALLOCATED blob without lower tier companion, write in progress");
        FillObjectAttributes(memObj, objMeta);
        objMeta.numBlobs_ = 0;
        return MMC_OK;
    }

    if (selectedBlob == nullptr && lowerBlob != nullptr) {
        auto ret = TryRewarmForGet(key, operateId, memObj, lowerBlob, guard, selectedBlob);
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("rewarm failed for key=" << key << ", ret=" << ret);
            return ret;
        }
    }
    FillObjectAttributes(memObj, objMeta);
    if (selectedBlob == nullptr) {
        MMC_LOG_WARN("Get: no blob available for key " << key);
        objMeta.numBlobs_ = 0;
        return MMC_OK;
    }
    const auto ret = FillReadableBlob(key, operateId, selectedBlob, objMeta);
    if (ret == MMC_OK) {
        RecordGetHit(selectedBlob, lowerBlob, storageHit);
    }
    return ret;
}

std::vector<std::future<void>> MmcMetaManager::SubmitRewarmGroups(GetByRankContext &context, bool attachReadLease)
{
    // Submit only actual restoration work to the pool. Condition variable waiters could otherwise
    // queue ahead of producers under concurrent BatchGet and prevent restoration from running.
    std::vector<std::future<void>> rewarmFutures;
    for (auto &[rank, group] : context.rankGroups) {
        RewarmGroupContext rewarmContext{context.opRankId, context.opSeq, context.keys, context.objs, context.objMetas};
        auto future = rewarmThreadPool_->Enqueue([this, rank, &group, rewarmContext, attachReadLease]() {
            RewarmRankGroup(rank, group, rewarmContext, attachReadLease);
        });
        if (!future.valid()) {
            MMC_LOG_ERROR("submit rewarm task failed, rollback pending entries, rank=" << rank);
            for (auto index : group) {
                RollbackPendingRewarm(context.keys[index], context.objs[index], context.opRankId, context.opSeq);
            }
            continue;
        }
        rewarmFutures.emplace_back(std::move(future));
    }
    return rewarmFutures;
}

Result MmcMetaManager::GetByRank(const std::vector<std::string> &keys, uint64_t operateId,
                                 std::vector<MmcMemMetaDesc> &objMetas, const std::vector<uint64_t> &sizes,
                                 bool attachReadLease, uint16_t targetMediaType, uint8_t readerSlot)
{
    const size_t keyCount = keys.size();
    objMetas.resize(keyCount);

    if (keyCount == 0) {
        return MMC_OK;
    }
    if (!sizes.empty() && sizes.size() != keyCount) {
        MMC_LOG_ERROR("GetByRank storage size mismatch, keys=" << keyCount << ", sizes=" << sizes.size());
        return MMC_INVALID_PARAM;
    }
    CheckAndEvict(MEDIA_DRAM, 0);
    GetByRankContext context(keys, operateId, objMetas, sizes);
    context.targetMediaType = targetMediaType;
    context.slot = readerSlot;
    TP_TRACE_BEGIN(TP_MMC_META_BATCH_GET_CLASSIFY);
    ClassifyAndGroupMetaKeys(context);
    Result classifyRet = MMC_OK;
    if (IsSsdMetadataSeparated()) {
        classifyRet = ClassifyStorageMisses(context);
    }
    TP_TRACE_END(TP_MMC_META_BATCH_GET_CLASSIFY, classifyRet);
    auto rewarmFutures = SubmitRewarmGroups(context, attachReadLease);
    if (attachReadLease) {
        AttachReadLocks(context);
    }

    // pending key 在当前请求线程内等待，并共享同一个截止时间。这样既不会占用回暖 worker，
    // 也不会让包含多个 pending key 的 BatchGet 把 300ms 超时逐 key 串行累加。
    const auto pendingDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(extConfig_.pendingWaitTimeoutMs);
    for (auto index : context.pendingWaitList) {
        PendingWaitAndFill(context.keys, context.objs, context.opRankId, context.opSeq, context.objMetas, index,
                           attachReadLease, pendingDeadline);
    }

    for (auto &f : rewarmFutures) {
        try {
            f.get();
        } catch (const std::exception &e) {
            MMC_LOG_WARN("GetByRank future failed: " << e.what());
        }
    }
    if (classifyRet == MMC_OK) {
        for (size_t index = 0; index < keyCount; ++index) {
            if (objMetas[index].numBlobs_ != 0U) {
                TouchPrefixNode(keys[index]);
            }
        }
    }
    return classifyRet;
}

bool MmcMetaManager::ClassifyExistingRewarm(size_t index, GetByRankContext &context)
{
    if (!RefreshAndPromoteMeta(index, context)) {
        return false;
    }
    ClassifyAndGroupMetaKey(index, context);
    return true;
}

void MmcMetaManager::PublishPendingRewarm(size_t index, const MmcMemObjMetaPtr &memObj,
                                          std::vector<MmcMemBlobPtr> &newBlobs, GetByRankContext &context)
{
    const auto &key = context.keys[index];
    const auto pendingBlob = newBlobs.front();
    const auto blobRank = pendingBlob->GetDesc().rank_;
    auto ret = metaContainer_->Insert(memObj->Key(), memObj);
    if (ret != MMC_OK) {
        // Inserting failed path with Alloc: first unify exits and exits to remove blob, avoid meta ⁇ blob two-way strong reference leaks
        {
            std::unique_lock<std::mutex> detachGuard(memObj->Mutex());
            memObj->DetachBlobs(nullptr);
        }
        pendingBlob->UpdateState(key, blobRank, 0, MMC_WRITE_FAIL);
        globalAllocator_->Free(newBlobs);
        if (!ClassifyExistingRewarm(index, context)) {
            MMC_LOG_WARN("Separated rewarm meta insert failed, key=" << key << ", ret=" << ret);
            MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(blobRank);
        }
        return;
    }
    // Release success: index attached; rank reject chaining and rollback container entries and space when stop
    ret = memObj->AttachLinkedBlobs();
    if (ret != MMC_OK) {
        (void)metaContainer_->EraseIfMatch(memObj->Key(), memObj);
        pendingBlob->UpdateState(key, blobRank, 0, MMC_WRITE_FAIL);
        globalAllocator_->Free(newBlobs);
        MMC_LOG_WARN("Separated rewarm rollback: rank stopped before index attach, key=" << key);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(blobRank);
        return;
    }

    context.objs[index] = memObj;
    MmcMetaMetricManager::GetInstance().IncrementRewarmBytesCurrent(pendingBlob->Size(), pendingBlob->GetDesc().rank_);
    context.rankGroups[blobRank].push_back(index);
}

void MmcMetaManager::PrepareBatchRewarmBlob(size_t index, const StorageObjectInfo &info, const AllocOptions &allocOpt,
                                            GetByRankContext &context)
{
    const std::string &key = context.keys[index];
    MmcMemMetaDesc &objMeta = context.objMetas[index];
    if (objMeta.numBlobs_ != 0 && !objMeta.blobs_.empty()) {
        return;
    }
    if (ClassifyExistingRewarm(index, context)) {
        return;
    }

    if (allocOpt.preparationResult_ != MMC_OK) {
        MMC_LOG_WARN("Prepare storage Session allocation failed, ret:" << allocOpt.preparationResult_ << ".");
        return;
    }
    auto memObj = NewMemObjMeta(key);
    if (memObj == nullptr) {
        MMC_LOG_WARN("Separated rewarm failed to create meta, key=" << key << ".");
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(context.opRankId);
        return;
    }
    memObj->SetSessionId(info.sessionId);
    const uint64_t storageSize = info.size;
    // Let the allocator choose the DRAM blob rank and invoke UBSIO on that same rank.
    std::vector<MmcMemBlobPtr> newBlobs;
    Result ret = AllocWithNodeFallback(allocOpt, newBlobs);
    if (ret != MMC_OK || newBlobs.empty()) {
        MMC_LOG_WARN("Separated rewarm DRAM alloc failed for key=" << key << ", size=" << storageSize
                                                                   << ", ret=" << ret);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(context.opRankId);
        return;
    }

    auto pendingBlob = newBlobs.front();
    const uint32_t blobRank = pendingBlob->GetDesc().rank_;
    pendingBlob->SetRewarmOrigin();
    ret = pendingBlob->UpdateState(key, blobRank, 0, MMC_ALLOCATED_OK);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Separated rewarm ALLOCATED_OK failed for key=" << key << ", ret=" << ret);
        globalAllocator_->Free(newBlobs);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(blobRank);
        return;
    }

    // With attachToIndex=false defer indexing in-flight objects until publication. See AttachLinkedBlobs.
    if (memObj->AddBlob(pendingBlob, false) != MMC_OK) {
        pendingBlob->UpdateState(key, blobRank, 0, MMC_WRITE_FAIL);
        globalAllocator_->Free(newBlobs);
        MMC_LOG_WARN("Separated rewarm failed to add blob, key=" << key << ".");
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(blobRank);
        return;
    }
    PublishPendingRewarm(index, memObj, newBlobs, context);
}

void MmcMetaManager::PrepareRewarmTask(const std::string &key, size_t index, const MmcMemObjMetaPtr &memObj,
                                       const MmcMemBlobPtr &srcBlob, GetByRankContext &context)
{
    auto readRet = srcBlob->UpdateState(key, context.opRankId, context.opSeq, MMC_READ_START);
    if (readRet != MMC_OK) {
        MMC_LOG_WARN("key: " << key << " srcBlob READ_START failed (rewarm), ret=" << readRet);
        return;
    }

    MediaType dstMedia = MoveUp(static_cast<MediaType>(srcBlob->Type()));
    AllocOptions allocOpt(srcBlob->Size(), 1, static_cast<uint16_t>(dstMedia), {srcBlob->GetDesc().rank_},
                          ALLOC_FORCE_BY_RANK);
    std::vector<MmcMemBlobPtr> newBlobs;
    auto allocRet = globalAllocator_->Alloc(allocOpt, newBlobs);
    if (allocRet != MMC_OK || newBlobs.empty()) {
        MMC_LOG_WARN("key: " << key << " rewarm alloc failed, ret=" << allocRet);
        (void)srcBlob->UpdateState(key, context.opRankId, context.opSeq, MMC_READ_FINISH);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(srcBlob->GetDesc().rank_);
        return;
    }

    newBlobs[0]->SetRewarmOrigin();
    auto statusRet = newBlobs[0]->UpdateState(key, srcBlob->GetDesc().rank_, 0, MMC_ALLOCATED_OK);
    if (statusRet != MMC_OK) {
        MMC_LOG_WARN("key: " << key << " rewarm ALLOCATED_OK failed, ret=" << statusRet);
        globalAllocator_->Free(newBlobs);
        (void)srcBlob->UpdateState(key, context.opRankId, context.opSeq, MMC_READ_FINISH);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(srcBlob->GetDesc().rank_);
        return;
    }

    auto addRet = memObj->AddBlob(newBlobs[0]);
    if (addRet != MMC_OK) {
        MMC_LOG_WARN("key: " << key << " rewarm AddBlob failed, ret=" << addRet);
        globalAllocator_->Free(newBlobs);
        (void)srcBlob->UpdateState(key, context.opRankId, context.opSeq, MMC_READ_FINISH);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(srcBlob->GetDesc().rank_);
        return;
    }

    MmcMetaMetricManager::GetInstance().IncrementRewarmBytesCurrent(newBlobs[0]->Size(), newBlobs[0]->GetDesc().rank_);
    context.rankGroups[srcBlob->GetDesc().rank_].push_back(index);
}

bool MmcMetaManager::CanDirectRead(uint32_t readerRank, uint32_t owner, uint8_t readerSlot, uint8_t &slot) const
{
    return readerSlot != 0 && metaNetServer_ != nullptr && metaNetServer_->IsSameNode(readerRank, owner) &&
           SelectDirectStorage(owner, readerSlot, slot);
}

void MmcMetaManager::ClassifyAndGroupMetaKey(size_t index, GetByRankContext &context)
{
    if (ClassifyMetaBlobs(index, context)) {
        return;
    }
    // An empty object may have been recreated. Recheck once after unlocking and promote and renew its replacement.
    if (RefreshAndPromoteMeta(index, context) && ClassifyMetaBlobs(index, context)) {
        return;
    }
    MMC_LOG_WARN("key " << context.keys[index] << " exists but has no blob, respond as unmatched");
}

bool MmcMetaManager::ClassifyMetaBlobs(size_t index, GetByRankContext &context)
{
    const auto &key = context.keys[index];
    const auto &memObj = context.objs[index];
    std::unique_lock<std::mutex> guard(memObj->Mutex());
    MmcBlobFilterPtr filterPtr = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, MEDIA_NONE, NONE);
    auto blobs = memObj->GetBlobs(filterPtr);
    if (blobs.empty()) {
        return false;
    }

    auto classified =
        ClassifyBlobs(memObj, filterPtr, [this](uint32_t rank) { return globalAllocator_->IsUnavailable(rank); });
    auto &selectedBlob = classified.upperBlob;
    auto &pendingBlob = classified.pendingBlob;
    auto &lowerBlob = classified.lowerBlob;

    if (selectedBlob != nullptr) {
        context.objMetas[index].FillFrom(memObj, selectedBlob);
        context.deferredLockList.push_back(index);
        return true;
    } else if (pendingBlob != nullptr) {
        // rewarm already in progress by another thread, wait concurrently
        context.pendingWaitList.push_back(index);
        return true;
    } else if (lowerBlob == nullptr) {
        return true;
    }

    MediaType srcMedia = static_cast<MediaType>(lowerBlob->Type());
    MediaType dstMedia = MoveUp(srcMedia);
    if (dstMedia == MEDIA_HBM || dstMedia == MEDIA_NONE) {
        context.objMetas[index].FillFrom(memObj, lowerBlob);
        context.deferredLockList.push_back(index);
        return true;
    }

    if (srcMedia == MEDIA_SSD && static_cast<MediaType>(context.targetMediaType) == MEDIA_HBM &&
        CanDirectRead(context.opRankId, lowerBlob->GetDesc().rank_, context.slot, context.objMetas[index].fileSlot)) {
        context.objMetas[index].FillFrom(memObj, lowerBlob);
        context.deferredLockList.push_back(index);
        return true;
    }

    PrepareRewarmTask(key, index, memObj, lowerBlob, context);
    return true;
}

bool MmcMetaManager::RefreshAndPromoteMeta(size_t index, GetByRankContext &context)
{
    const auto &key = context.keys[index];
    MmcMemObjMetaPtr fresh;
    // Skip persistent SSD misses and the same already promoted empty object.
    if (metaContainer_->Get(key, fresh) != MMC_OK || fresh == context.objs[index]) {
        return false;
    }
    // Mappings can change after lookup. Classify the object captured in the promotion critical section.
    metaContainer_->PromoteEntries({{key, &fresh}});
    if (fresh == nullptr) {
        return false;
    }
    context.objs[index] = std::move(fresh);
    return true;
}

void MmcMetaManager::ClassifyAndGroupMetaKeys(GetByRankContext &context)
{
    // PromoteEntries fills context.objs[i] and promotes hits in one segmented operation, replacing per-key
    // Get and Promote and reducing O(N) read and write lock acquisitions to O(1) per segment.
    // Use 512 keys per segment to shorten lock holds and reduce eviction between hits and classification.
    constexpr size_t kPromoteBatchSize = 512;
    using PromoteEntry = MmcMetaContainer<std::string_view, MmcMemObjMetaPtr>::PromoteEntry;
    std::vector<PromoteEntry> entries;
    entries.reserve(std::min(kPromoteBatchSize, context.keys.size()));
    for (size_t start = 0; start < context.keys.size(); start += kPromoteBatchSize) {
        const size_t end = std::min(start + kPromoteBatchSize, context.keys.size());
        entries.clear();
        for (size_t i = start; i < end; ++i) {
            // Borrow context.keys via string_view without copying. Write hits through value.
            entries.push_back({context.keys[i], &context.objs[i]});
        }
        metaContainer_->PromoteEntries(entries);
        // Classify after releasing shard locks because it may lock objects or allocate restoration space.
        for (size_t i = start; i < end; ++i) {
            if (context.objs[i] != nullptr) {
                ClassifyAndGroupMetaKey(i, context);
            } else if (IsSsdMetadataSeparated()) {
                // Collect SSD-only keys missing from separate-mode metadata for one UBSIO query.
                context.missingIndexes.push_back(i);
            }
        }
    }
}

Result MmcMetaManager::ClassifyStorageMisses(GetByRankContext &context)
{
    if (context.missingIndexes.empty()) {
        return MMC_OK;
    }

    std::vector<std::string> missingKeys;
    missingKeys.reserve(context.missingIndexes.size());
    for (size_t index : context.missingIndexes) {
        missingKeys.push_back(context.keys[index]);
    }
    std::vector<Result> results(missingKeys.size(), MMC_OK);
    std::vector<StorageObjectInfo> infos;
    if (context.storageInfos.empty()) {
        const auto result =
            BatchStorageStatRpc(BatchStorageStatRequest(std::move(missingKeys)), results, infos, context.opRankId);
        if (result != MMC_OK) {
            return result;
        }
    } else {
        infos.reserve(context.missingIndexes.size());
        for (size_t index : context.missingIndexes) {
            infos.push_back(context.storageInfos[index]);
        }
    }
    const auto options = PrepareStorageAllocations(infos);
    for (size_t index = 0; index < context.missingIndexes.size(); ++index) {
        const size_t keyIndex = context.missingIndexes[index];
        if (results[index] != MMC_OK) {
            continue;
        }
        if (!context.sizes.empty() && context.sizes[keyIndex] != infos[index].size) {
            MMC_LOG_WARN("Storage object size changed before rewarm, item:" << keyIndex << ".");
            continue;
        }
        PrepareBatchRewarmBlob(keyIndex, infos[index], options[index], context);
    }
    return MMC_OK;
}

Result MmcMetaManager::SendBatchRpc(uint32_t rank, BatchRpcData &batch, std::vector<bool> &copyOk)
{
    if (batch.keys.empty()) {
        return MMC_OK;
    }
    if (metaNetServer_.Get() == nullptr) {
        MMC_LOG_ERROR("metaNetServer_ is null, rank=" << rank);
        return MMC_ERROR;
    }

    // move 前先拷出 groupIndices，用于回填逐 key 结果
    std::vector<size_t> groupIndices = batch.groupIndices;
    BatchBlobCopyRequest request(std::move(batch.keys), std::move(batch.srcBlobs), std::move(batch.dstBlobs));
    BatchBlobCopyResponse batchResp;
    auto ret = metaNetServer_->SyncCall(rank, request, batchResp, TIMEOUT_SECOND);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("batch RPC to rank " << rank << " failed, ret=" << ret);
        return ret;
    }
    if (batchResp.results_.size() != groupIndices.size()) {
        MMC_LOG_ERROR("batch RPC resp size mismatch, rank=" << rank << ", expect=" << groupIndices.size()
                                                            << ", got=" << batchResp.results_.size());
        return MMC_ERROR;
    }
    // 逐 key 回填：批量整体成功不代表每个 key 都成功
    for (size_t bi = 0; bi < groupIndices.size(); ++bi) {
        if (batchResp.results_[bi] == MMC_OK) {
            copyOk[groupIndices[bi]] = true;
        } else {
            MMC_LOG_WARN("copy failed for groupIndex=" << groupIndices[bi] << ", rank=" << rank
                                                       << ", ret=" << batchResp.results_[bi]);
        }
    }
    return MMC_OK;
}

void MmcMetaManager::FinalizeRolledBackBlobs(const std::string &key, const MmcMemObjMetaPtr &memObj,
                                             std::vector<MmcMemBlobPtr> &blobs, std::unique_lock<std::mutex> &guard)
{
    guard.unlock();
    memObj->FinalizeBlobs(key, globalAllocator_, blobs, false);
    const Result eraseRet = metaContainer_->EraseIfEmpty(key, [&memObj, &guard](const MmcMemObjMetaPtr &current) {
        if (current.Get() != memObj.Get()) {
            return false;
        }
        guard.lock();
        return current->NumBlobs() == 0;
    });
    if (eraseRet == MMC_OK) {
        RemovePrefixNodeIfMatch(key, memObj);
    }
    if (!guard.owns_lock()) {
        guard.lock();
    }
}

void MmcMetaManager::RollbackEntry(const std::string &key, const MmcMemObjMetaPtr &memObj, const MmcMemBlobPtr &srcBlob,
                                   const MmcMemBlobPtr &dstBlob, uint32_t opRankId, uint32_t opSeq)
{
    if (memObj == nullptr) {
        MMC_LOG_ERROR("rewarm rollback: memObj is null, key=" << key);
        return;
    }
    std::unique_lock<std::mutex> guard(memObj->Mutex(), std::adopt_lock);
    if (dstBlob != nullptr && dstBlob->State() == ALLOCATED) {
        const uint32_t failRank = srcBlob != nullptr ? srcBlob->GetDesc().rank_ : dstBlob->GetDesc().rank_;
        Result failRet = dstBlob->UpdateState(key, failRank, 0, MMC_WRITE_FAIL);
        if (failRet != MMC_OK) {
            MMC_LOG_WARN("Failed to abort pending rewarm blob for key=" << key << ", ret=" << failRet);
        }
    }
    MmcBlobFilterPtr rbFilter =
        dstBlob != nullptr
            ? MmcMakeRef<MmcBlobFilter>(dstBlob->GetDesc().rank_, static_cast<MediaType>(dstBlob->Type()), NONE)
            : nullptr;
    auto blobs = rbFilter != nullptr ? memObj->DetachBlobs(rbFilter) : std::vector<MmcMemBlobPtr>{};
    FinalizeRolledBackBlobs(key, memObj, blobs, guard);
    memObj->NotifyReadable();

    if (srcBlob != nullptr) {
        auto finishRet = srcBlob->UpdateState(key, opRankId, opSeq, MMC_READ_FINISH);
        if (finishRet != MMC_OK) {
            MMC_LOG_WARN("Failed to release SSD read lease during rewarm rollback, key=" << key
                                                                                         << ", ret=" << finishRet);
        }
    }

    MMC_LOG_DEBUG("rollback failed rewarm for key=" << key);
    guard.release();
}

void MmcMetaManager::RollbackPendingRewarm(const std::string &key, const MmcMemObjMetaPtr &memObj, uint32_t opRankId,
                                           uint32_t opSeq)
{
    if (memObj == nullptr) {
        MMC_LOG_ERROR("rollback pending rewarm failed, memObj is null, key=" << key);
        return;
    }

    std::unique_lock<std::mutex> guard(memObj->Mutex());
    auto classified = ClassifyBlobs(memObj);
    RollbackEntry(key, memObj, classified.lowerBlob, classified.pendingBlob, opRankId, opSeq);
    if (classified.lowerBlob != nullptr) {
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(classified.lowerBlob->GetDesc().rank_);
    } else if (classified.pendingBlob != nullptr) {
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(classified.pendingBlob->GetDesc().rank_);
    }
}

static void ReleaseRewarmReadLease(const MmcMemBlobPtr &srcBlob, const std::string &key, const RewarmCtx &ctx,
                                   const char *context)
{
    if (srcBlob != nullptr) {
        auto finishRet = srcBlob->UpdateState(key, ctx.opRankId, ctx.opSeq, MMC_READ_FINISH);
        if (finishRet != MMC_OK) {
            MMC_LOG_WARN("Failed to release SSD read lease " << context << ", key=" << key << ", ret=" << finishRet);
        }
    }
}

Result MmcMetaManager::ApplyRewarm(const std::string &key, const MmcMemObjMetaPtr &memObj, const MmcMemBlobPtr &srcBlob,
                                   const MmcMemBlobDesc &srcDesc, const MmcMemBlobPtr &dstBlob, const RewarmCtx &ctx,
                                   MmcMemMetaDesc &objMeta, bool attachReadLease)
{
    if (memObj == nullptr || dstBlob == nullptr || (srcBlob == nullptr && !IsSsdMetadataSeparated())) {
        MMC_LOG_ERROR("rewarm apply: memObj or dstBlob is null, key=" << key);
        return MMC_ERROR;
    }
    std::unique_lock<std::mutex> guard(memObj->Mutex(), std::adopt_lock);
    Result ret = dstBlob->UpdateState(key, srcDesc.rank_, 0, MMC_WRITE_OK);
    const char *failure = nullptr;
    if (ret != MMC_OK) {
        MMC_LOG_WARN("WRITE_OK failed for key=" << key << ", ret=" << ret);
        failure = "after WRITE_OK failed";
    } else {
        memObj->NotifyReadable();
        if (attachReadLease) {
            ret = dstBlob->UpdateState(key, ctx.opRankId, ctx.opSeq, MMC_READ_START);
            if (ret != MMC_OK) {
                MMC_LOG_WARN("READ_START failed after WRITE_OK for key=" << key << ", ret=" << ret);
                failure = "after READ_START failed";
            }
        }
    }
    if (failure != nullptr) {
        auto rbFilter = MmcMakeRef<MmcBlobFilter>(dstBlob->GetDesc().rank_, ctx.dstMedia, NONE);
        auto blobs = memObj->DetachBlobs(rbFilter);
        FinalizeRolledBackBlobs(key, memObj, blobs, guard);
        ReleaseRewarmReadLease(srcBlob, key, ctx, failure);
        memObj->NotifyReadable();
        guard.release();
        return ret;
    }
    ReleaseRewarmReadLease(srcBlob, key, ctx, "after rewarm");
    // 保留源 SSD blob 作为冗余副本，若 DRAM 被淘汰则无需重复 CopyBlob
    objMeta.FillFromMeta(memObj, {dstBlob->GetDesc()});

    guard.unlock();
    (void)metaContainer_->InsertLru(key, ctx.dstMedia);
    if (TreeEvictionEnabled()) {
        (void)metaContainer_->MarkEvictionReadyIfMatch(key, memObj);
    }
    guard.lock();
    MmcMetaMetricManager::GetInstance().IncrementRewarmCounter(srcDesc.rank_);
    if (attachReadLease) {
        MmcMetaMetricManager::GetInstance().IncrementGetHitSsdCounter(srcDesc.rank_);
    }
    MmcMetaMetricManager::GetInstance().IncrementRewarmBytes(srcDesc.size_, srcDesc.rank_);
    guard.release();
    return MMC_OK;
}

bool MmcMetaManager::PrepareRankRewarm(uint32_t rank, size_t index, const RewarmGroupContext &context,
                                       PreparedRewarm &item)
{
    auto &memObj = context.objs[index];
    if (memObj == nullptr) {
        MMC_LOG_WARN("rewarm: memObj lost for key=" << context.keys[index] << ", rank=" << rank);
        return false;
    }

    std::unique_lock<std::mutex> guard(memObj->Mutex());
    auto classified = ClassifyBlobs(memObj);
    if (classified.lowerBlob == nullptr && !IsSsdMetadataSeparated()) {
        MMC_LOG_WARN("rewarm: source blob lost for key=" << context.keys[index] << ", rank=" << rank);
        RollbackEntry(context.keys[index], memObj, nullptr, classified.pendingBlob, context.opRankId, context.opSeq);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(rank);
        return false;
    }
    if (classified.pendingBlob == nullptr) {
        MMC_LOG_WARN("rewarm: pending blob lost for key=" << context.keys[index] << ", rank=" << rank);
        return false;
    }

    item.src = classified.lowerBlob;
    item.dst = classified.pendingBlob;
    item.srcDesc = item.src != nullptr
                       ? item.src->GetDesc()
                       : MmcMemBlobDesc(item.dst->GetDesc().rank_, UINT64_MAX, item.dst->Size(), MEDIA_SSD, READABLE);
    item.dstDesc = item.dst->GetDesc();
    return true;
}

void MmcMetaManager::FinishRankRewarm(size_t index, const RewarmGroupContext &context, const PreparedRewarm &item,
                                      const RewarmCtx &ctx, bool attachReadLease)
{
    auto &memObj = context.objs[index];
    std::unique_lock<std::mutex> guard(memObj->Mutex());
    auto classified = ClassifyBlobs(memObj);
    const bool srcChanged =
        classified.lowerBlob == nullptr ? !IsSsdMetadataSeparated() : classified.lowerBlob->GetDesc() != item.srcDesc;
    const bool dstChanged = classified.pendingBlob == nullptr || classified.pendingBlob->GetDesc() != item.dstDesc;
    if (srcChanged || dstChanged) {
        MMC_LOG_ERROR("rewarm finalize: blobs changed for key=" << context.keys[index] << ", srcChanged=" << srcChanged
                                                                << ", dstChanged=" << dstChanged);
        if (dstChanged && item.src != nullptr) {
            (void)item.src->UpdateState(context.keys[index], context.opRankId, context.opSeq, MMC_READ_FINISH);
        } else if (!dstChanged) {
            RollbackEntry(context.keys[index], memObj, item.src, item.dst, context.opRankId, context.opSeq);
        }
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(item.srcDesc.rank_);
        return;
    }

    if (!item.copied) {
        RollbackEntry(context.keys[index], memObj, classified.lowerBlob, classified.pendingBlob, context.opRankId,
                      context.opSeq);
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(item.srcDesc.rank_);
        return;
    }

    Result ret = ApplyRewarm(context.keys[index], memObj, classified.lowerBlob, item.srcDesc, classified.pendingBlob,
                             ctx, context.objMetas[index], attachReadLease);
    if (ret != MMC_OK) {
        MmcMetaMetricManager::GetInstance().IncrementRewarmFailCounter(item.srcDesc.rank_);
    }
}

void MmcMetaManager::RewarmRankGroup(uint32_t rank, const std::vector<size_t> &indices,
                                     const RewarmGroupContext &context, bool attachReadLease)
{
    size_t groupSize = indices.size();
    if (groupSize == 0) {
        return;
    }
    std::vector<PreparedRewarm> items(groupSize);
    BatchRpcData batch;
    batch.keys.reserve(groupSize);
    batch.srcBlobs.reserve(groupSize);
    batch.dstBlobs.reserve(groupSize);
    batch.groupIndices.reserve(groupSize);
    for (size_t j = 0; j < groupSize; ++j) {
        auto &item = items[j];
        if (PrepareRankRewarm(rank, indices[j], context, item)) {
            batch.keys.push_back(context.keys[indices[j]]);
            batch.srcBlobs.push_back(item.srcDesc);
            batch.dstBlobs.push_back(item.dstDesc);
            batch.groupIndices.push_back(j);
        }
    }
    std::vector<bool> copyOk(groupSize, false);
    TP_TRACE_BEGIN(TP_MMC_META_BATCH_GET_REWARM_RPC);
    Result rpcRet = SendBatchRpc(rank, batch, copyOk);
    TP_TRACE_END(TP_MMC_META_BATCH_GET_REWARM_RPC, rpcRet);

    const auto srcMedia = static_cast<MediaType>(items.front().srcDesc.mediaType_);
    RewarmCtx ctx{context.opRankId, context.opSeq, srcMedia, MoveUp(srcMedia)};

    if (rpcRet != MMC_OK) {
        MMC_LOG_ERROR("batch RPC failed for rank=" << rank << ", ret=" << rpcRet);
    }

    TP_TRACE_BEGIN(TP_MMC_META_BATCH_GET_REWARM_FINALIZE);
    for (const auto j : batch.groupIndices) {
        items[j].copied = rpcRet == MMC_OK && copyOk[j];
        FinishRankRewarm(indices[j], context, items[j], ctx, attachReadLease);
    }
    TP_TRACE_END(TP_MMC_META_BATCH_GET_REWARM_FINALIZE, MMC_OK);
}

void MmcMetaManager::AttachReadLocks(GetByRankContext &context)
{
    TP_TRACE_BEGIN(TP_MMC_META_BATCH_GET_READ_START);
    for (auto index : context.deferredLockList) {
        const auto &key = context.keys[index];
        const auto &memObj = context.objs[index];
        auto &objMeta = context.objMetas[index];
        // Clears the metadata that are filled in during the group phase, and then produces the return result after you have read the lease.
        objMeta.blobs_.clear();
        objMeta.numBlobs_ = 0;
        objMeta.fileSlot = 0;
        objMeta.ssdRouteUnavailable = false;
        if (memObj == nullptr) {
            MMC_LOG_WARN("GetByRank: deferred memObj lost for key=" << key);
            continue;
        }

        // Re-select a readable copy with an object lock, with priority given to the upper medium.
        std::unique_lock<std::mutex> guard(memObj->Mutex());
        auto classified = ClassifyBlobs(memObj);
        auto &blob = classified.upperBlob != nullptr ? classified.upperBlob : classified.lowerBlob;
        if (blob == nullptr) {
            MMC_LOG_WARN("GetByRank: no readable blob for deferred key=" << key);
            continue;
        }

        const auto rank = blob->Rank();
        const bool isSsd = blob->Type() == MEDIA_SSD;
        uint8_t fileSlot = 0;
        // After grouping, a copy of the DRAM may be phased out.
        // If only SSD is available, read directly only when the target is HBM and the slot route is valid.
        if (isSsd &&
            (context.targetMediaType != MEDIA_HBM || !CanDirectRead(context.opRankId, rank, context.slot, fileSlot))) {
            objMeta.ssdRouteUnavailable = true;
            MMC_LOG_DEBUG("SSD direct route unavailable, key=" << key << ", owner=" << rank
                                                               << ", reader=" << context.opRankId
                                                               << ", readerSlot=" << static_cast<uint32_t>(context.slot)
                                                               << ", targetMedia=" << context.targetMediaType);
            continue;
        }
        auto ret = blob->UpdateState(key, context.opRankId, context.opSeq, MMC_READ_START);
        if (ret != MMC_OK) {
            MMC_LOG_WARN("GetByRank: deferred READ_START failed for key=" << key << ", ret=" << ret);
            continue;
        }

        objMeta.FillFrom(memObj, blob);
        objMeta.fileSlot = fileSlot;
        auto &metrics = MmcMetaMetricManager::GetInstance();
        if (isSsd) {
            metrics.IncrementGetHitSsdCounter(rank);
        } else {
            metrics.IncrementGetHitDramCounter(rank);
        }
    }
    TP_TRACE_END(TP_MMC_META_BATCH_GET_READ_START, MMC_OK);
}

void MmcMetaManager::PendingWaitAndFill(const std::vector<std::string> &keys, const std::vector<MmcMemObjMetaPtr> &objs,
                                        uint32_t opRankId, uint32_t opSeq, std::vector<MmcMemMetaDesc> &objMetas,
                                        size_t index, bool attachReadLease,
                                        const std::chrono::steady_clock::time_point &deadline)
{
    auto &memObj = objs[index];
    if (memObj == nullptr) {
        MMC_LOG_ERROR("pending wait: memObj is null, key=" << keys[index]);
        return;
    }
    std::unique_lock<std::mutex> guard(memObj->Mutex());
    auto classified = ClassifyBlobs(memObj);
    if (classified.upperBlob == nullptr) {
        const auto now = std::chrono::steady_clock::now();
        if (now < deadline) {
            memObj->WaitUntil(guard, deadline - now, [&classified, &memObj]() {
                classified = ClassifyBlobs(memObj);
                return classified.upperBlob != nullptr || classified.pendingBlob == nullptr;
            });
        }
    }

    if (classified.upperBlob != nullptr) {
        if (attachReadLease) {
            auto readRet = classified.upperBlob->UpdateState(keys[index], opRankId, opSeq, MMC_READ_START);
            if (readRet != MMC_OK) {
                MMC_LOG_WARN("key: " << keys[index] << " pending rewarm READ_START failed, ret=" << readRet);
                return;
            }
            const uint32_t rank = classified.upperBlob->GetDesc().rank_;
            MmcMetaMetricManager::GetInstance().IncrementGetHitDramCounter(rank);
        }
        objMetas[index].FillFromMeta(memObj, {classified.upperBlob->GetDesc()});
    } else {
        MMC_LOG_WARN("key: " << keys[index] << " pending rewarm timeout or no readable blob, pendingState="
                             << (classified.pendingBlob != nullptr ? static_cast<int>(classified.pendingBlob->State())
                                                                   : static_cast<int>(REMOVING)));
    }
}

Result MmcMetaManager::ExistKeyCore(const std::string &key, MmcMemObjMetaPtr &memObj, MmcMemBlobPtr &upperBlob,
                                    MmcMemBlobPtr &lowerBlob)
{
    auto ret = metaContainer_->Get(key, memObj);
    if (ret != MMC_OK) {
        if (ret == MMC_UNMATCHED_KEY) {
            MMC_LOG_DEBUG("Not exist, key:" << key << " ret:" << ret);
        } else {
            MMC_LOG_ERROR("Failed to get key:" << key << " ret:" << ret);
        }
        return ret;
    }

    // Callers handle promotion. ExistKey calls Promote for individual keys.
    // Batches use BatchExist PromoteEntries to avoid per-key write locks. Keep only read-only Get and ClassifyBlobs here.

    // 在持有锁的单次遍历内完成分类并返回上层/低层可读 blob，
    // 调用方据此判断预取资格，无需再次加锁或再次读 blobs。
    std::unique_lock<std::mutex> guard(memObj->Mutex());
    auto classified = ClassifyBlobs(memObj);
    upperBlob = classified.upperBlob;
    lowerBlob = classified.lowerBlob;
    if (upperBlob == nullptr && lowerBlob == nullptr) {
        MMC_LOG_DEBUG("Key is exist but do not have readable blob key:" << key);
        return MMC_UNMATCHED_KEY;
    }
    return MMC_OK;
}

Result MmcMetaManager::ExistKey(const std::string &key)
{
    MmcMemObjMetaPtr memObj;
    MmcMemBlobPtr upperBlob;
    MmcMemBlobPtr lowerBlob;
    auto ret = ExistKeyCore(key, memObj, upperBlob, lowerBlob);
    if (ret != MMC_OK) {
        return ret;
    }

    // Keep the cold thermal adjustment for a single key query: exist hit average immediately after get, advance Promote helps reduce the probability of being phased out before getting
    (void)PromoteOnRead(key);

    // 预取：如果 key 仅存在于低层介质，无上层 READABLE blob 则触发预取
    if (extConfig_.prefetchEnabled && upperBlob == nullptr && lowerBlob != nullptr) {
        MMC_LOG_DEBUG("ExistKey triggering prefetch for key " << key);
        Result prefetchRet = AsyncPrefetchKeys({key});
        if (prefetchRet != MMC_OK) {
            MMC_LOG_WARN("Failed to submit prefetch for key " << key << ", ret: " << prefetchRet);
        }
    }

    return MMC_OK;
}

Result MmcMetaManager::BatchExist(const std::vector<std::string> &keys, std::vector<Result> &results)
{
    results.assign(keys.size(), MMC_UNMATCHED_KEY);
    std::vector<std::string> prefetchCandidates;
    using PromoteEntry = MmcMetaContainer<std::string_view, MmcMemObjMetaPtr>::PromoteEntry;
    std::vector<PromoteEntry> hits;
    for (size_t i = 0; i < keys.size(); ++i) {
        MmcMemObjMetaPtr memObj;
        MmcMemBlobPtr upperBlob;
        MmcMemBlobPtr lowerBlob;
        Result ret = ExistKeyCore(keys[i], memObj, upperBlob, lowerBlob);
        results[i] = ret;
        if (ret == MMC_OK) {
            // Borrow keys[i] as string_view for the synchronous call, avoiding existKeys copies and existKeyViews.
            hits.push_back({keys[i]});
            if (extConfig_.prefetchEnabled && upperBlob == nullptr && lowerBlob != nullptr) {
                prefetchCandidates.push_back(keys[i]);
            }
        }
    }

    // Batch-up cold heat: a lock-to-lock treatment of all hits, key-to-key, O(N) sublock application/release
    if (!hits.empty()) {
        metaContainer_->PromoteEntries(hits);
    }

    // 聚合预取：命中的低层介质 key 由同一后台任务按 rank 批量回温。
    if (!prefetchCandidates.empty()) {
        Result prefetchRet = AsyncPrefetchKeys(prefetchCandidates);
        if (prefetchRet != MMC_OK) {
            MMC_LOG_WARN("Failed to submit batch prefetch, key count=" << prefetchCandidates.size()
                                                                       << ", ret: " << prefetchRet);
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::PromoteKey(const std::string &key)
{
    return metaContainer_->Promote(key);
}

Result MmcMetaManager::BatchPromote(const std::vector<std::string> &keys, std::vector<Result> &results)
{
    // Huge batches under one lruLock_ write lock increase tail latency as measured in #813.
    // Match GetByRank by submitting 512 keys per segment for shorter critical sections.
    constexpr size_t kPromoteBatchSize = 512;
    using PromoteEntry = MmcMetaContainer<std::string_view, MmcMemObjMetaPtr>::PromoteEntry;
    results.resize(keys.size());
    std::vector<PromoteEntry> entries;
    entries.reserve(std::min(kPromoteBatchSize, keys.size()));
    for (size_t i = 0; i < keys.size(); ++i) {
        // Borrow keys as string_view without copies and write per-key statuses through result.
        entries.push_back({keys[i], nullptr, &results[i]});
        if (entries.size() == kPromoteBatchSize || i + 1 == keys.size()) {
            metaContainer_->PromoteEntries(entries);
            entries.clear();
        }
    }
    return MMC_OK;
}

void MmcMetaManager::CheckAndEvict(MediaType media, uint64_t wantAllocSize)
{
    auto evictWatermarks = GetEvictWatermark();
    std::vector<uint16_t> nowMemoryThresholds;
    const auto needEvictList =
        globalAllocator_->GetNeedEvictList(evictWatermarks, nowMemoryThresholds, media, wantAllocSize);
    if (needEvictList.empty()) {
        return;
    }
    bool expected = false;
    // 与碎片强制淘汰（AllocWithForceEvict）互斥：共用 evictCheck_ 单飞行，强制淘汰进行中时跳过本轮
    if (!evictCheck_.compare_exchange_strong(expected, true)) {
        watermarkEvictionSkippedCount_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    watermarkEvictionStartedCount_.fetch_add(1, std::memory_order_relaxed);
    const auto evictLockStart = std::chrono::steady_clock::now();

    using MoveFunc =
        std::function<EvictResult(const std::string_view &, const MmcMemObjMetaPtr &, MediaType)>;
    using PreferredKeyProvider = std::function<std::vector<std::string_view>(MediaType, size_t)>;
    MoveFunc moveFunc = [this](const std::string_view &key, const MmcMemObjMetaPtr &objMeta,
                               MediaType srcMediaType) -> EvictResult {
        return EvictCallBackFunction(std::string(key), objMeta, srcMediaType);
    };
    PreferredKeyProvider preferredKeyProvider;
    std::function<void(size_t, size_t, size_t)> preferredEvictionReporter;

    if (extConfig_.prefixEvictionEnabled && !TreeEvictionEnabled()) {
        // Returned string_views point into this map. The map is shared by the provider, validator and reporter and is
        // kept intact until the synchronous preferred-candidate pass has completed.
        auto preferredCandidates = std::make_shared<std::unordered_map<std::string, PrefixTreeCandidate>>();
        const MoveFunc baseMoveFunc = moveFunc;
        moveFunc = [this, preferredCandidates, baseMoveFunc](const std::string_view &key,
                                                              const MmcMemObjMetaPtr &objMeta,
                                                              MediaType srcMediaType) -> EvictResult {
            const std::string ownedKey(key);
            const auto candidate = preferredCandidates->find(ownedKey);
            if (candidate != preferredCandidates->end() &&
                !prefixTreeIndex_.IsCurrentReadyLeaf(candidate->second)) {
                return EvictResult::FAIL;
            }
            return baseMoveFunc(key, objMeta, srcMediaType);
        };
        preferredKeyProvider = [this, preferredCandidates](MediaType mediaType, size_t targetCount) {
            std::vector<std::string_view> keys;
            if (targetCount == 0U) {
                return keys;
            }
            constexpr size_t kPrefixCandidateMultiplier = 4U;
            const size_t maxTargetCount = std::numeric_limits<size_t>::max() / kPrefixCandidateMultiplier;
            const size_t attemptLimit = targetCount > maxTargetCount ? std::numeric_limits<size_t>::max()
                                                                     : targetCount * kPrefixCandidateMultiplier;
            keys.reserve(targetCount);
            preferredCandidates->clear();
            std::vector<PrefixTreeCandidate> deferredCandidates;
            for (size_t attempt = 0; attempt < attemptLimit && keys.size() < targetCount; ++attempt) {
                PrefixTreeCandidate candidate;
                if (!prefixTreeIndex_.PopLeafCandidate(candidate)) {
                    break;
                }
                if (metaContainer_->GetMediaType(candidate.key) != mediaType ||
                    preferredCandidates->find(candidate.key) != preferredCandidates->end()) {
                    deferredCandidates.emplace_back(std::move(candidate));
                    continue;
                }
                const auto inserted = preferredCandidates->emplace(candidate.key, std::move(candidate));
                keys.emplace_back(inserted.first->first);
            }
            for (const auto &candidate : deferredCandidates) {
                prefixTreeIndex_.RequeueCandidate(candidate);
            }
            PublishPrefixTreeMetrics();
            return keys;
        };
        preferredEvictionReporter = [this, preferredCandidates](size_t attempted, size_t succeeded,
                                                                 size_t lruFallback) {
            for (const auto &entry : *preferredCandidates) {
                prefixTreeIndex_.RequeueCandidate(entry.second);
            }
            preferredCandidates->clear();
            PublishPrefixTreeMetrics();
            auto &metricManager = MmcMetaMetricManager::GetInstance();
            metricManager.IncrementPrefixEvictionAttemptCounter(attempted);
            metricManager.IncrementPrefixEvictionSuccessCounter(succeeded);
            metricManager.IncrementPrefixEvictionLruFallbackCounter(lruFallback);
        };
    }

    auto evictFuture = threadPool_->Enqueue(
        [this, evictLockStart](const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarksL,
            const std::vector<MediaType> &needEvictListL, const std::vector<uint16_t> &thresholds,
            const MoveFunc &moveFuncL, const PreferredKeyProvider &preferredKeyProviderL,
            const std::function<void(size_t, size_t, size_t)> &preferredEvictionReporterL) {
            metaContainer_->MultiLevelElimination(evictWatermarksL, needEvictListL, thresholds, moveFuncL,
                                                  evictYieldInterval_, evictYieldDurationUs_, preferredKeyProviderL,
                                                  preferredEvictionReporterL);
            RecordElapsedUs(evictLockStart, watermarkEvictionDurationUs_);
            evictCheck_.store(false);
        },
        evictWatermarks, needEvictList, nowMemoryThresholds, moveFunc, preferredKeyProvider,
        preferredEvictionReporter);
    if (!evictFuture.valid()) {
        MMC_LOG_ERROR("submit evict task failed");
        RecordElapsedUs(evictLockStart, watermarkEvictionDurationUs_);
        evictCheck_.store(false);
    }
}

Result MmcMetaManager::GetEvictionSelectionBenchmarkCacheState(MediaType media,
                                                                EvictionSelectionBenchmarkCacheState &state)
{
    state = {};
    if (media >= MEDIA_NONE || media == MEDIA_SSD || metaContainer_ == nullptr) {
        return MMC_INVALID_PARAM;
    }

    std::vector<std::string> keys;
    metaContainer_->GetAllKeys(keys);
    state.keyCount = keys.size();
    for (const auto &key : keys) {
        MmcMemObjMetaPtr objMeta;
        if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
            return MMC_ERROR;
        }
        std::lock_guard<std::mutex> guard(objMeta->Mutex());
        for (const auto &blob : objMeta->GetBlobs()) {
            if (blob == nullptr || blob->Type() != media) {
                continue;
            }
            state.residentBytes += blob->AllocSize();
            if (blob->State() == READABLE) {
                ++state.readableBlobCount;
            } else if (blob->State() == ALLOCATED) {
                ++state.allocatedBlobCount;
            }
            if (blob->UseCount() != 0U) {
                ++state.activeLeaseCount;
                if (blob->State() == ALLOCATED) {
                    ++state.outstandingWriteLeaseCount;
                }
            }
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::RunEvictionSelectionBenchmark(const EvictionSelectionBenchmarkOptions &options,
                                                      EvictionSelectionBenchmarkStats &stats)
{
    stats = {};
    if (options.media >= MEDIA_NONE || options.media == MEDIA_SSD || options.targetBytes == 0U ||
        options.targetKeyCount == 0U || options.targetBytes % options.targetKeyCount != 0U ||
        metaContainer_ == nullptr || globalAllocator_ == nullptr) {
        return MMC_INVALID_PARAM;
    }
    if (options.mode == EvictionSelectionBenchmarkMode::PREFIX_LEAF && !extConfig_.prefixEvictionEnabled) {
        // Configuration D deliberately maintains the index but must stay on LRU.
        return MMC_INVALID_PARAM;
    }

    EvictionSelectionBenchmarkCacheState initialState;
    MMC_RETURN_ERROR(GetEvictionSelectionBenchmarkCacheState(options.media, initialState),
                     "Unable to inspect controlled eviction benchmark state");
    if (initialState.outstandingWriteLeaseCount != 0U) {
        MMC_LOG_ERROR("Controlled eviction benchmark requires no outstanding write leases");
        return MMC_UNMATCHED_STATE;
    }
    stats.initialResidentBytes = initialState.residentBytes;
    stats.targetBytes = options.targetBytes;

    bool expected = false;
    const auto lockWaitStart = std::chrono::steady_clock::now();
    if (!evictCheck_.compare_exchange_strong(expected, true)) {
        stats.evictLockWaitDurationUs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - lockWaitStart)
                .count());
        return MMC_ERROR;
    }
    stats.evictLockWaitDurationUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - lockWaitStart)
            .count());
    const auto totalStart = std::chrono::steady_clock::now();
    const PrefixTreeIndexStats prefixBefore = prefixTreeIndex_.GetStats();
    const CapacityEvictionStats callbackBefore = GetCapacityEvictionStats();
    const uint64_t freeBefore = globalAllocator_->GetFreeSpace(options.media);
    const uint64_t bytesPerTargetKey = options.targetBytes / options.targetKeyCount;

    while (stats.releasedBytes < options.targetBytes) {
        const uint64_t remainingKeys = options.targetKeyCount > stats.keysReleased
                                           ? options.targetKeyCount - stats.keysReleased
                                           : 1U;
        const size_t requestedCandidates = static_cast<size_t>(remainingKeys);
        std::vector<std::string> keys;
        std::unordered_map<std::string, PrefixTreeCandidate> prefixCandidates;
        std::vector<PrefixTreeCandidate> prefixCandidatesToRequeue;

        const auto selectionStart = std::chrono::steady_clock::now();
        if (options.mode == EvictionSelectionBenchmarkMode::PREFIX_LEAF) {
            constexpr size_t kPrefixCandidateMultiplier = 4U;
            const size_t maxRequested = std::numeric_limits<size_t>::max() / kPrefixCandidateMultiplier;
            const size_t inspectionLimit = requestedCandidates > maxRequested
                                               ? std::numeric_limits<size_t>::max()
                                               : requestedCandidates * kPrefixCandidateMultiplier;
            keys.reserve(requestedCandidates);
            for (size_t inspected = 0; inspected < inspectionLimit && keys.size() < requestedCandidates; ++inspected) {
                PrefixTreeCandidate candidate;
                bool popped = false;
                const auto heapStart = std::chrono::steady_clock::now();
                popped = prefixTreeIndex_.PopLeafCandidate(candidate);
                stats.prefixHeapOperationDurationUs += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - heapStart)
                        .count());
                if (!popped) {
                    break;
                }
                const auto validationStart = std::chrono::steady_clock::now();
                const bool currentReadyLeaf = prefixTreeIndex_.IsCurrentReadyLeaf(candidate);
                stats.candidateValidationDurationUs += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                                          validationStart)
                        .count());
                if (!currentReadyLeaf || metaContainer_->GetMediaType(candidate.key) != options.media) {
                    prefixCandidatesToRequeue.emplace_back(std::move(candidate));
                    continue;
                }
                keys.emplace_back(candidate.key);
                prefixCandidates.emplace(candidate.key, std::move(candidate));
            }
        }

        // LRU is the complete selection path for B/D and the fallback for C.
        if (options.mode == EvictionSelectionBenchmarkMode::LRU || keys.size() < requestedCandidates) {
            const size_t remaining = requestedCandidates - keys.size();
            const auto lruStart = std::chrono::steady_clock::now();
            const auto lruCandidates = metaContainer_->GetEvictCandidateKeys(options.media, remaining + keys.size());
            stats.lruCandidateEnumerationDurationUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - lruStart)
                    .count());
            for (const auto &key : lruCandidates) {
                if (keys.size() >= requestedCandidates) {
                    break;
                }
                if (prefixCandidates.find(key) == prefixCandidates.end()) {
                    keys.push_back(key);
                }
            }
            if (options.mode == EvictionSelectionBenchmarkMode::PREFIX_LEAF && !lruCandidates.empty()) {
                ++stats.lruFallbacks;
            }
        }
        stats.candidateSelectionDurationUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - selectionStart)
                .count());

        if (keys.empty()) {
            break;
        }

        std::vector<std::string_view> keyViews;
        keyViews.reserve(keys.size());
        for (const auto &key : keys) {
            keyViews.emplace_back(key);
        }
        const auto callbackStart = std::chrono::steady_clock::now();
        const size_t released = metaContainer_->EvictPreferredCandidates(
            keyViews,
            [this, &prefixCandidates](const std::string_view &key, const MmcMemObjMetaPtr &objMeta,
                                      MediaType srcMedia) -> EvictResult {
                const std::string ownedKey(key);
                const auto prefixCandidate = prefixCandidates.find(ownedKey);
                if (prefixCandidate != prefixCandidates.end() &&
                    !prefixTreeIndex_.IsCurrentReadyLeaf(prefixCandidate->second)) {
                    return EvictResult::FAIL;
                }
                return EvictCallBackFunction(ownedKey, objMeta, srcMedia);
            },
            options.media, 0U, 0U);
        const auto callbackElapsed = std::chrono::steady_clock::now() - callbackStart;
        (void)callbackElapsed; // Callback-only time is read from EvictCallBackFunction's independent instrumentation.
        stats.keysAttempted += keys.size();
        stats.keysReleased += released;
        stats.failedReleases += keys.size() - released;

        if (!prefixCandidates.empty() || !prefixCandidatesToRequeue.empty()) {
            const auto requeueStart = std::chrono::steady_clock::now();
            for (const auto &entry : prefixCandidates) {
                prefixTreeIndex_.RequeueCandidate(entry.second);
            }
            for (const auto &candidate : prefixCandidatesToRequeue) {
                prefixTreeIndex_.RequeueCandidate(candidate);
            }
            stats.candidateRequeues += prefixCandidates.size() + prefixCandidatesToRequeue.size();
            stats.candidateRequeueDurationUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - requeueStart)
                    .count());
        }

        const uint64_t expectedReleasedBytes = stats.keysReleased >= options.targetKeyCount
                                                   ? options.targetBytes
                                                   : stats.keysReleased * bytesPerTargetKey;
        const auto releaseWaitStart = std::chrono::steady_clock::now();
        const auto releaseDeadline = releaseWaitStart +
                                     std::chrono::milliseconds(EVICTION_SELECTION_BENCHMARK_RELEASE_WAIT_TIMEOUT_MS);
        do {
            const uint64_t freeNow = globalAllocator_->GetFreeSpace(options.media);
            stats.releasedBytes = freeNow >= freeBefore ? freeNow - freeBefore : 0U;
            if (stats.releasedBytes >= expectedReleasedBytes || std::chrono::steady_clock::now() >= releaseDeadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (true);
        stats.asyncReleaseWaitDurationUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - releaseWaitStart)
                .count());
        if (released == 0U || stats.releasedBytes < expectedReleasedBytes) {
            break;
        }
    }

    const PrefixTreeIndexStats prefixAfter = prefixTreeIndex_.GetStats();
    const CapacityEvictionStats callbackAfter = GetCapacityEvictionStats();
    const auto totalEnd = std::chrono::steady_clock::now();
    stats.totalWallTimeUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(totalEnd - totalStart).count());
    stats.evictLockHoldDurationUs = stats.totalWallTimeUs;
    stats.evictionCallbackDurationUs =
        callbackAfter.evictionCallbackDurationUs - callbackBefore.evictionCallbackDurationUs;
    stats.callbackObjectLockWaitDurationNs = callbackAfter.evictionCallbackObjectLockWaitDurationNs -
                                              callbackBefore.evictionCallbackObjectLockWaitDurationNs;
    stats.callbackObjectLockHoldDurationNs = callbackAfter.evictionCallbackObjectLockHoldDurationNs -
                                              callbackBefore.evictionCallbackObjectLockHoldDurationNs;
    stats.heapPushes = prefixAfter.heapPushCount - prefixBefore.heapPushCount;
    stats.heapPops = prefixAfter.heapPopCount - prefixBefore.heapPopCount;
    stats.staleHeapPops = prefixAfter.staleHeapPopCount - prefixBefore.staleHeapPopCount;
    stats.candidateValidations = prefixAfter.candidateValidationCount - prefixBefore.candidateValidationCount;
    stats.prefixShardLockWaitDurationNs = prefixAfter.shardLockWaitDurationNs - prefixBefore.shardLockWaitDurationNs;
    stats.prefixShardLockHoldDurationNs = prefixAfter.shardLockHoldDurationNs - prefixBefore.shardLockHoldDurationNs;
    stats.prefixHeapLockWaitDurationNs = prefixAfter.heapLockWaitDurationNs - prefixBefore.heapLockWaitDurationNs;
    stats.prefixHeapLockHoldDurationNs = prefixAfter.heapLockHoldDurationNs - prefixBefore.heapLockHoldDurationNs;
    // The controlled benchmark population creates exactly one blob per key.
    stats.blobsReleased = stats.keysReleased;
    stats.targetReached = stats.releasedBytes >= options.targetBytes;
    evictCheck_.store(false, std::memory_order_relaxed);
    return stats.targetReached ? MMC_OK : MMC_ERROR;
}

Result MmcMetaManager::AllocWithForceEvict(const AllocOptions &allocOpt, MediaType media,
                                           const std::vector<uint32_t> &fragmentedRanks, Result originRet,
                                           std::vector<MmcMemBlobPtr> &blobs)
{
    // 与 CheckAndEvict 互斥（共用 evictCheck_ 单飞行）：同一时刻仅一个淘汰在执行，
    // 常规淘汰进行中时本次直接返回原始失败，调用方重试即可
    bool expected = false;
    if (!evictCheck_.compare_exchange_strong(expected, true)) {
        fragmentationEvictionSkippedCount_.fetch_add(1, std::memory_order_relaxed);
        return originRet;
    }
    fragmentationEvictionStartedCount_.fetch_add(1, std::memory_order_relaxed);
    // RAII 保证任何退出路径（含异常）都恢复单飞行标志，避免标志卡死后所有淘汰失效
    struct EvictFlagGuard {
        std::atomic<bool> &flag_;
        std::atomic<uint64_t> &durationUs_;
        std::chrono::steady_clock::time_point start_{std::chrono::steady_clock::now()};
        ~EvictFlagGuard()
        {
            RecordElapsedUs(start_, durationUs_);
            flag_.store(false);
        }
    } flagGuard{evictCheck_, fragmentationEvictionDurationUs_};

    Result ret = originRet;
    // 同步强制淘汰后重试分配：失败后最多再重试一次，仍失败则终止，
    // 避免逐轮清空整个介质缓存造成无意义的数据丢失（如超过任一 rank 的总容量）
    for (uint64_t retry = 0; retry <= FORCE_EVICT_MAX_RETRY_COUNT; ++retry) {
        // 同步 force evict 释放耗时：从上一次分配失败到本次释放结束（下一次分配开始前）
        TP_TRACE_BEGIN(TP_MMC_META_FORCE_EVICT_RELEASE);
        const size_t releasedCount = ForceEvictForFragmentation(media, fragmentedRanks, allocOpt.blobSize_);
        TP_TRACE_END(TP_MMC_META_FORCE_EVICT_RELEASE, MMC_OK);
        // 无可释放的 key 时终止重试
        if (releasedCount == 0) {
            break;
        }
        ret = AllocWithNodeFallback(allocOpt, blobs);
        if (ret == MMC_OK) {
            break;
        }
        MMC_LOG_WARN("AllocWithForceEvict times" << retry << ", media: " << media
                                                 << ", blobSize: " << allocOpt.blobSize_);
    }
    return ret;
}

bool MmcMetaManager::ForceReleaseFragmentationPass(MediaType media, size_t fetchCount, size_t releaseTarget,
                                                   const std::vector<uint32_t> &candidateRanks, bool pinnedFallback,
                                                   std::unordered_set<std::string> &attemptedKeys,
                                                   size_t &releasedCount, size_t &fallbackReleased, bool &pinFallback)
{
    bool usedFallback = false;
    size_t firstLivePinned = 0;
    const auto keys = metaContainer_->GetEvictCandidateKeys(media, fetchCount, &usedFallback, candidateRanks,
                                                            pinnedFallback, &firstLivePinned);
    pinFallback = pinFallback || usedFallback;
    const size_t releasedBefore = releasedCount;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (releasedCount >= releaseTarget) {
            break;
        }
        if (attemptedKeys.insert(keys[i]).second &&
            ForceReleaseKey(keys[i], media, candidateRanks, i >= firstLivePinned) == ForceReleaseResult::SUCCESS) {
            ++releasedCount;
        }
    }
    if (usedFallback) {
        fallbackReleased += releasedCount - releasedBefore;
    }
    return usedFallback;
}

Result MmcMetaManager::AllocWithCapacityEvict(const AllocOptions &allocOpt, MediaType media,
                                              const std::vector<uint32_t> &targetRanks, Result originRet,
                                              std::vector<MmcMemBlobPtr> &blobs)
{
    capacityEvictionAttemptCount_.fetch_add(1, std::memory_order_relaxed);
    AtomicDurationGuard totalDuration(capacityEvictionTotalDurationUs_);
    if (media == MEDIA_NONE || media == MEDIA_SSD || targetRanks.empty() ||
        !globalAllocator_->GetMediaLocations(MoveDown(media)).empty()) {
        capacityEvictionPreconditionRejectedCount_.fetch_add(1, std::memory_order_relaxed);
        return originRet;
    }

    bool expected = false;
    bool acquiredEvictFlag = false;
    const auto evictLockWaitStart = std::chrono::steady_clock::now();
    for (uint32_t retry = 0; retry < CAPACITY_EVICT_WAIT_RETRY_COUNT; ++retry) {
        if (evictCheck_.compare_exchange_strong(expected, true)) {
            acquiredEvictFlag = true;
            break;
        }
        expected = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(CAPACITY_EVICT_WAIT_DURATION_MS));
    }
    const auto evictLockWaitDuration = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - evictLockWaitStart);
    capacityEvictLockWaitDurationUs_.fetch_add(static_cast<uint64_t>(evictLockWaitDuration.count()),
                                               std::memory_order_relaxed);
    if (!acquiredEvictFlag) {
        capacityEvictionLockTimeoutCount_.fetch_add(1, std::memory_order_relaxed);
        return originRet;
    }
    capacityEvictionLockAcquiredCount_.fetch_add(1, std::memory_order_relaxed);
    struct EvictFlagGuard {
        std::atomic<bool> &flag_;
        std::atomic<uint64_t> &holdDurationUs_;
        std::chrono::steady_clock::time_point start_{std::chrono::steady_clock::now()};
        ~EvictFlagGuard()
        {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start_);
            holdDurationUs_.fetch_add(static_cast<uint64_t>(elapsed.count()), std::memory_order_relaxed);
            flag_.store(false);
        }
    } flagGuard{evictCheck_, capacityEvictLockHoldDurationUs_};

    const size_t candidateCount = metaContainer_->GetKeyCount(media);
    if (candidateCount == 0U) {
        capacityEvictionNoCandidateCount_.fetch_add(1, std::memory_order_relaxed);
        return originRet;
    }

    std::unordered_set<std::string> attemptedKeys;
    Result ret = originRet;
    size_t prefixAttempted = 0;
    size_t prefixReleased = 0;
    if (extConfig_.prefixEvictionEnabled && !TreeEvictionEnabled()) {
        AtomicDurationGuard prefixDuration(capacityEvictionPrefixDurationUs_);
        const size_t candidateLimit = std::min(candidateCount, CAPACITY_PREFIX_CANDIDATE_LIMIT);
        size_t remainingHeapPops = CAPACITY_PREFIX_CANDIDATE_LIMIT;
        std::vector<PrefixTreeCandidate> deferredCandidates;
        deferredCandidates.reserve(candidateLimit);
        for (size_t index = 0; index < candidateLimit && remainingHeapPops != 0U; ++index) {
            PrefixTreeCandidate candidate;
            size_t heapPops = 0;
            bool foundCandidate = false;
            {
                AtomicDurationGuard heapPopDuration(capacityHeapPopDurationUs_);
                foundCandidate = prefixTreeIndex_.PopLeafCandidate(candidate, remainingHeapPops, &heapPops);
            }
            remainingHeapPops -= std::min(remainingHeapPops, heapPops);
            capacityPrefixHeapInspectionCount_.fetch_add(heapPops, std::memory_order_relaxed);
            if (!foundCandidate) {
                break;
            }
            capacityPrefixCandidatePopCount_.fetch_add(1, std::memory_order_relaxed);
            if (metaContainer_->GetMediaType(candidate.key) != media) {
                deferredCandidates.push_back(std::move(candidate));
                continue;
            }
            // Validate and act immediately. Collecting every leaf first creates a long race window in which ordinary
            // reads update accessSequence and invalidate the whole collected batch.
            bool isCurrentReadyLeaf = false;
            {
                AtomicDurationGuard validationDuration(capacityCandidateValidationDurationUs_);
                isCurrentReadyLeaf = prefixTreeIndex_.IsCurrentReadyLeaf(candidate);
            }
            if (!isCurrentReadyLeaf) {
                capacityPrefixCandidateInvalidCount_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            attemptedKeys.emplace(candidate.key);
            ++prefixAttempted;
            capacityPrefixReleaseAttemptCount_.fetch_add(1, std::memory_order_relaxed);
            ForceReleaseResult releaseResult = ForceReleaseResult::OTHER_ERROR;
            {
                AtomicDurationGuard forceReleaseDuration(capacityForceReleaseDurationUs_);
                releaseResult = ForceReleaseKey(candidate.key, media, targetRanks);
            }
            if (releaseResult != ForceReleaseResult::SUCCESS) {
                deferredCandidates.push_back(std::move(candidate));
                continue;
            }

            ++prefixReleased;
            capacityPrefixReleaseSuccessCount_.fetch_add(1, std::memory_order_relaxed);
            capacityAllocationRetryCount_.fetch_add(1, std::memory_order_relaxed);
            ret = globalAllocator_->Alloc(allocOpt, blobs);
            if (ret == MMC_OK) {
                capacityAllocationRetrySuccessCount_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
        {
            AtomicDurationGuard requeueDuration(capacityCandidateRequeueDurationUs_);
            for (const auto &candidate : deferredCandidates) {
                prefixTreeIndex_.RequeueCandidate(candidate);
            }
        }
        capacityPrefixCandidateRequeueCount_.fetch_add(deferredCandidates.size(), std::memory_order_relaxed);
    }
    if (prefixAttempted != 0U) {
        auto &metricManager = MmcMetaMetricManager::GetInstance();
        metricManager.IncrementPrefixEvictionAttemptCounter(prefixAttempted);
        metricManager.IncrementPrefixEvictionSuccessCounter(prefixReleased);
    }
    if (ret == MMC_OK) {
        capacityPrefixAllocationSuccessCount_.fetch_add(1, std::memory_order_relaxed);
        return ret;
    }

    capacityLruFallbackAttemptCount_.fetch_add(1, std::memory_order_relaxed);
    AtomicDurationGuard lruDuration(capacityEvictionLruDurationUs_);
    const size_t candidateBatchCount =
        TreeEvictionEnabled() ? std::min(candidateCount, CAPACITY_PREFIX_CANDIDATE_LIMIT) : candidateCount;
    do {
        size_t newlyAttempted = 0;
        const auto candidates = metaContainer_->GetEvictCandidateKeys(media, candidateBatchCount);
        for (const auto &key : candidates) {
            if (!attemptedKeys.emplace(key).second) {
                continue;
            }
            ++newlyAttempted;
            capacityLruReleaseAttemptCount_.fetch_add(1, std::memory_order_relaxed);
            ForceReleaseResult releaseResult = ForceReleaseResult::OTHER_ERROR;
            {
                AtomicDurationGuard forceReleaseDuration(capacityForceReleaseDurationUs_);
                releaseResult = ForceReleaseKey(key, media, targetRanks);
            }
            if (releaseResult != ForceReleaseResult::SUCCESS) {
                continue;
            }
            capacityLruReleaseSuccessCount_.fetch_add(1, std::memory_order_relaxed);
            if (extConfig_.prefixEvictionEnabled && !TreeEvictionEnabled()) {
                MmcMetaMetricManager::GetInstance().IncrementPrefixEvictionLruFallbackCounter(1U);
            }
            capacityAllocationRetryCount_.fetch_add(1, std::memory_order_relaxed);
            ret = globalAllocator_->Alloc(allocOpt, blobs);
            if (ret == MMC_OK) {
                capacityAllocationRetrySuccessCount_.fetch_add(1, std::memory_order_relaxed);
                capacityLruAllocationSuccessCount_.fetch_add(1, std::memory_order_relaxed);
                return ret;
            }
        }
        // Tree removal can expose a parent as a new medium-local leaf. Pull another snapshot until no unseen leaf is
        // available. LRU/FIFO already return their complete candidate population in one call.
        if (!TreeEvictionEnabled() || newlyAttempted == 0U) {
            break;
        }
    } while (attemptedKeys.size() < candidateCount);
    capacityEvictionExhaustedFailureCount_.fetch_add(1, std::memory_order_relaxed);
    return originRet;
}

CapacityEvictionStats MmcMetaManager::GetCapacityEvictionStats() const
{
    CapacityEvictionStats stats;
    stats.attemptCount = capacityEvictionAttemptCount_.load(std::memory_order_relaxed);
    stats.preconditionRejectedCount = capacityEvictionPreconditionRejectedCount_.load(std::memory_order_relaxed);
    stats.lockAcquiredCount = capacityEvictionLockAcquiredCount_.load(std::memory_order_relaxed);
    stats.lockTimeoutCount = capacityEvictionLockTimeoutCount_.load(std::memory_order_relaxed);
    stats.noCandidateCount = capacityEvictionNoCandidateCount_.load(std::memory_order_relaxed);
    stats.prefixAllocationSuccessCount = capacityPrefixAllocationSuccessCount_.load(std::memory_order_relaxed);
    stats.lruFallbackAttemptCount = capacityLruFallbackAttemptCount_.load(std::memory_order_relaxed);
    stats.lruAllocationSuccessCount = capacityLruAllocationSuccessCount_.load(std::memory_order_relaxed);
    stats.exhaustedFailureCount = capacityEvictionExhaustedFailureCount_.load(std::memory_order_relaxed);
    stats.allocationRetryCount = capacityAllocationRetryCount_.load(std::memory_order_relaxed);
    stats.allocationRetrySuccessCount = capacityAllocationRetrySuccessCount_.load(std::memory_order_relaxed);
    stats.prefixCandidatePopCount = capacityPrefixCandidatePopCount_.load(std::memory_order_relaxed);
    stats.prefixHeapInspectionCount = capacityPrefixHeapInspectionCount_.load(std::memory_order_relaxed);
    stats.prefixCandidateInvalidCount = capacityPrefixCandidateInvalidCount_.load(std::memory_order_relaxed);
    stats.prefixCandidateRequeueCount = capacityPrefixCandidateRequeueCount_.load(std::memory_order_relaxed);
    stats.prefixReleaseAttemptCount = capacityPrefixReleaseAttemptCount_.load(std::memory_order_relaxed);
    stats.prefixReleaseSuccessCount = capacityPrefixReleaseSuccessCount_.load(std::memory_order_relaxed);
    stats.lruReleaseAttemptCount = capacityLruReleaseAttemptCount_.load(std::memory_order_relaxed);
    stats.lruReleaseSuccessCount = capacityLruReleaseSuccessCount_.load(std::memory_order_relaxed);
    stats.missingKeyCount = forceReleaseMissingKeyCount_.load(std::memory_order_relaxed);
    stats.rankMediaMismatchCount = forceReleaseRankMediaMismatchCount_.load(std::memory_order_relaxed);
    stats.activeWriteLeaseCount = forceReleaseActiveWriteLeaseCount_.load(std::memory_order_relaxed);
    stats.activeReadLeaseCount = forceReleaseActiveReadLeaseCount_.load(std::memory_order_relaxed);
    stats.blobReleaseFailureCount = forceReleaseBlobFailureCount_.load(std::memory_order_relaxed);
    stats.successfulReleaseCount = forceReleaseSuccessCount_.load(std::memory_order_relaxed);
    stats.otherErrorCount = forceReleaseOtherErrorCount_.load(std::memory_order_relaxed);
    stats.totalDurationUs = capacityEvictionTotalDurationUs_.load(std::memory_order_relaxed);
    stats.prefixDurationUs = capacityEvictionPrefixDurationUs_.load(std::memory_order_relaxed);
    stats.lruDurationUs = capacityEvictionLruDurationUs_.load(std::memory_order_relaxed);
    stats.heapPopDurationUs = capacityHeapPopDurationUs_.load(std::memory_order_relaxed);
    stats.candidateValidationDurationUs =
        capacityCandidateValidationDurationUs_.load(std::memory_order_relaxed);
    stats.candidateRequeueDurationUs = capacityCandidateRequeueDurationUs_.load(std::memory_order_relaxed);
    stats.forceReleaseDurationUs = capacityForceReleaseDurationUs_.load(std::memory_order_relaxed);
    stats.evictLockWaitDurationUs = capacityEvictLockWaitDurationUs_.load(std::memory_order_relaxed);
    stats.evictLockHoldDurationUs = capacityEvictLockHoldDurationUs_.load(std::memory_order_relaxed);
    stats.forceReleaseObjectLockWaitDurationNs =
        forceReleaseObjectLockWaitDurationNs_.load(std::memory_order_relaxed);
    stats.forceReleaseObjectLockScopeDurationNs =
        forceReleaseObjectLockScopeDurationNs_.load(std::memory_order_relaxed);
    stats.evictionCallbackCount = evictionCallbackCount_.load(std::memory_order_relaxed);
    stats.evictionCallbackDurationUs = evictionCallbackDurationUs_.load(std::memory_order_relaxed);
    stats.evictionCallbackObjectLockWaitDurationNs =
        evictionCallbackObjectLockWaitDurationNs_.load(std::memory_order_relaxed);
    stats.evictionCallbackObjectLockHoldDurationNs =
        evictionCallbackObjectLockHoldDurationNs_.load(std::memory_order_relaxed);
    stats.watermarkEvictionStartedCount = watermarkEvictionStartedCount_.load(std::memory_order_relaxed);
    stats.watermarkEvictionSkippedCount = watermarkEvictionSkippedCount_.load(std::memory_order_relaxed);
    stats.watermarkEvictionDurationUs = watermarkEvictionDurationUs_.load(std::memory_order_relaxed);
    stats.fragmentationEvictionStartedCount = fragmentationEvictionStartedCount_.load(std::memory_order_relaxed);
    stats.fragmentationEvictionSkippedCount = fragmentationEvictionSkippedCount_.load(std::memory_order_relaxed);
    stats.fragmentationEvictionDurationUs = fragmentationEvictionDurationUs_.load(std::memory_order_relaxed);
    stats.defragEvictionStartedCount = defragEvictionStartedCount_.load(std::memory_order_relaxed);
    stats.defragEvictionSkippedCount = defragEvictionSkippedCount_.load(std::memory_order_relaxed);
    stats.defragEvictionDurationUs = defragEvictionDurationUs_.load(std::memory_order_relaxed);
    return stats;
}

size_t MmcMetaManager::ForceEvictForFragmentation(MediaType media, const std::vector<uint32_t> &fragmentedRanks,
                                                  uint64_t wantAllocSize)
{
    if (media == MEDIA_NONE || media == MEDIA_SSD) {
        MMC_LOG_WARN("ForceEvictForFragmentation skip, invalid media: " << media);
        return 0;
    }
    if (fragmentedRanks.empty()) {
        MMC_LOG_WARN("ForceEvictForFragmentation skip, no fragmented rank on media: " << media);
        return 0;
    }
    std::vector<uint32_t> candidateRanks;
    const auto drainingRanks = globalAllocator_->GetDrainingRanks();
    std::copy_if(fragmentedRanks.begin(), fragmentedRanks.end(), std::back_inserter(candidateRanks),
                 [&drainingRanks](uint32_t rank) { return drainingRanks.count(rank) == 0; });
    if (candidateRanks.empty()) {
        MMC_LOG_DEBUG("ForceEvictForFragmentation skip, all fragmented ranks are draining, media: " << media);
        return 0;
    }

    const size_t totalKeys = metaContainer_->GetKeyCount(media);
    if (totalKeys == 0U) {
        MMC_LOG_WARN("ForceEvictForFragmentation skip, no keys on media: " << media);
        return 0;
    }
    const size_t releaseTarget =
        std::max(totalKeys * FORCE_EVICT_RELEASE_PERCENT / FORCE_EVICT_PERCENT_DENOM, static_cast<size_t>(1));
    const size_t fetchCount = std::min(releaseTarget * FORCE_EVICT_FETCH_MULTIPLIER, totalKeys);
    size_t releasedCount = 0;
    std::unordered_set<std::string> attemptedKeys;
    size_t fallbackReleased = 0;
    bool pinFallback = false;

    auto runPasses = [&](bool pinnedOnly) {
        bool usedFallback = false;
        do {
            const size_t attemptsBefore = attemptedKeys.size();
            usedFallback = ForceReleaseFragmentationPass(media, fetchCount, releaseTarget, candidateRanks, pinnedOnly,
                                                         attemptedKeys, releasedCount, fallbackReleased, pinFallback) ||
                           usedFallback;
            // Removing a Tree leaf may expose its parent. Legacy containers already enumerate their complete
            // candidate population in one pass.
            if (!TreeEvictionEnabled() || releasedCount >= releaseTarget ||
                attemptedKeys.size() == attemptsBefore) {
                break;
            }
        } while (attemptedKeys.size() < totalKeys);
        return usedFallback;
    };

    const bool usedFallback = runPasses(false);
    if (!usedFallback && releasedCount < releaseTarget) {
        (void)runPasses(true);
    }

    MMC_LOG_INFO("ForceEvictForFragmentation media: "
                 << media << ", wantAllocSize: " << wantAllocSize << ", totalKeys: " << totalKeys
                 << ", releaseTarget: " << releaseTarget << ", released: " << releasedCount
                 << ", fragmentedRanks.size: " << candidateRanks.size() << ", pinFallback=" << pinFallback
                 << ", fallbackReleased=" << fallbackReleased);
    return releasedCount;
}

static bool HasBlobOnMedia(const MmcMemObjMetaPtr &objMeta, MediaType media)
{
    MmcBlobFilterPtr anyStateFilter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, media, NONE);
    return (anyStateFilter != nullptr) && !objMeta->GetBlobs(anyStateFilter).empty();
}

MmcMetaManager::ForceReleaseResult MmcMetaManager::ForceReleaseKey(const std::string &key, MediaType media,
                                                                   const std::vector<uint32_t> &targetRanks,
                                                                   bool allowPinned)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        RecordForceReleaseResult(ForceReleaseResult::MISSING_KEY);
        return ForceReleaseResult::MISSING_KEY;
    }

    MmcBlobFilterPtr mediaFilter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, media, NONE);
    if (mediaFilter == nullptr) {
        MMC_LOG_ERROR("ForceReleaseKey create filter failed, key=" << key);
        RecordForceReleaseResult(ForceReleaseResult::OTHER_ERROR);
        return ForceReleaseResult::OTHER_ERROR;
    }

    bool shouldErase = false;
    bool hasSameMediaBlob = false;
    Result freeResult = MMC_OK;
    {
        const auto objectLockWaitStart = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> guard(objMeta->Mutex());
        const auto objectLockWaitDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - objectLockWaitStart);
        forceReleaseObjectLockWaitDurationNs_.fetch_add(static_cast<uint64_t>(objectLockWaitDuration.count()),
                                                        std::memory_order_relaxed);
        AtomicNanosecondDurationGuard objectLockScopeDuration(forceReleaseObjectLockScopeDurationNs_);
        if (!allowPinned && objMeta->IsSoftPinned()) {
            RecordForceReleaseResult(ForceReleaseResult::OTHER_ERROR);
            return ForceReleaseResult::OTHER_ERROR;
        }

        const auto mediaBlobs = objMeta->GetBlobs(mediaFilter);
        uint32_t evictRank = UINT32_MAX;
        uint32_t idleAllocatedRank = UINT32_MAX;
        BlobState evictState = READABLE;
        bool hasTargetBlob = false;
        bool hasActiveWriteLease = false;
        for (const auto &blob : mediaBlobs) {
            if (blob == nullptr ||
                std::find(targetRanks.begin(), targetRanks.end(), blob->Rank()) == targetRanks.end()) {
                continue;
            }
            hasTargetBlob = true;
            if (blob->State() == READABLE) {
                evictRank = blob->Rank();
                evictState = READABLE;
                break;
            }
            hasActiveWriteLease = hasActiveWriteLease || (blob->State() == ALLOCATED && blob->UseCount() > 0U);
            if (blob->State() == ALLOCATED && blob->UseCount() == 0U && idleAllocatedRank == UINT32_MAX) {
                idleAllocatedRank = blob->Rank();
            }
        }
        if (evictRank == UINT32_MAX && !hasActiveWriteLease && idleAllocatedRank != UINT32_MAX) {
            evictRank = idleAllocatedRank;
            evictState = ALLOCATED;
        }
        if (evictRank == UINT32_MAX) {
            const ForceReleaseResult result = !hasTargetBlob
                                                  ? ForceReleaseResult::RANK_MEDIA_MISMATCH
                                                  : (hasActiveWriteLease ? ForceReleaseResult::ACTIVE_WRITE_LEASE
                                                                         : ForceReleaseResult::OTHER_ERROR);
            RecordForceReleaseResult(result);
            return result;
        }

        MmcBlobFilterPtr srcFilter = MmcMakeRef<MmcBlobFilter>(evictRank, media, evictState);
        if (srcFilter == nullptr) {
            MMC_LOG_ERROR("ForceReleaseKey create src filter failed, key=" << key);
            RecordForceReleaseResult(ForceReleaseResult::OTHER_ERROR);
            return ForceReleaseResult::OTHER_ERROR;
        }
        if (CheckActiveLease(key, objMeta, srcFilter)) {
            RecordForceReleaseResult(ForceReleaseResult::ACTIVE_READ_LEASE);
            return ForceReleaseResult::ACTIVE_READ_LEASE;
        }
        MmcMetaMetricManager::GetInstance().IncrementEvictCounter(evictRank);
        freeResult = DoRemoveBlobs(key, objMeta, srcFilter, false);
        shouldErase = (objMeta->NumBlobs() == 0U);
        if (!shouldErase) {
            hasSameMediaBlob = HasBlobOnMedia(objMeta, media);
        }
    }

    SyncContainerAfterForceRelease(key, media, shouldErase, hasSameMediaBlob, objMeta);
    if (freeResult != MMC_OK) {
        RecordForceReleaseResult(ForceReleaseResult::BLOB_RELEASE_FAILURE);
        return ForceReleaseResult::BLOB_RELEASE_FAILURE;
    }
    RecordForceReleaseResult(ForceReleaseResult::SUCCESS);
    return ForceReleaseResult::SUCCESS;
}

void MmcMetaManager::SyncContainerAfterForceRelease(const std::string &key, MediaType media, bool shouldErase,
                                                    bool hasSameMediaBlob, const MmcMemObjMetaPtr &objMeta)
{
    if (shouldErase) {
        const Result eraseRet = metaContainer_->EraseIfEmpty(key, [](const MmcMemObjMetaPtr &meta) {
            std::unique_lock<std::mutex> guard(meta->Mutex());
            return meta->NumBlobs() == 0U;
        });
        if (eraseRet == MMC_OK) {
            RemovePrefixNodeIfMatch(key, objMeta);
        }
    } else if (!hasSameMediaBlob) {
        (void)metaContainer_->InsertLru(key, MEDIA_NONE);
    }
}

void MmcMetaManager::RecordForceReleaseResult(ForceReleaseResult result)
{
    switch (result) {
        case ForceReleaseResult::MISSING_KEY:
            forceReleaseMissingKeyCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ForceReleaseResult::RANK_MEDIA_MISMATCH:
            forceReleaseRankMediaMismatchCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ForceReleaseResult::ACTIVE_WRITE_LEASE:
            forceReleaseActiveWriteLeaseCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ForceReleaseResult::ACTIVE_READ_LEASE:
            forceReleaseActiveReadLeaseCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ForceReleaseResult::BLOB_RELEASE_FAILURE:
            forceReleaseBlobFailureCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ForceReleaseResult::SUCCESS:
            forceReleaseSuccessCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ForceReleaseResult::OTHER_ERROR:
            forceReleaseOtherErrorCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        default:
            break;
    }
}

size_t MmcMetaManager::ExpireSoftPins()
{
    bool expected = false;
    if (!softPinExpireCheck_.compare_exchange_strong(expected, true)) {
        return 0;
    }
    struct ResetOnExit {
        std::atomic<bool> &active;
        /**
         * @brief Reset softPinExpireCheck_ on leaving ExpireSoftPins so the next scan can run.
         */
        ~ResetOnExit()
        {
            active.store(false);
        }
    } reset{softPinExpireCheck_};

    const size_t expired = metaContainer_->ExpirePinned(SoftPinNowMs());
    if (expired > 0) {
        MMC_LOG_DEBUG("Soft pin TTL sweep: expired=" << expired);
    }
    return expired;
}

void MmcMetaManager::DefragEvict()
{
    // defragCheck_ 防止碎片整理定时任务自身并发
    bool expected = false;
    if (!defragCheck_.compare_exchange_strong(expected, true)) {
        MMC_LOG_WARN("DefragEvict skip: previous defrag task still running");
        return;
    }
    MMC_LOG_DEBUG("DefragEvict begin: regular/force eviction in progress");
    // 投递异步任务前同步检测：仅当存在碎片化（多段空闲且不可用空闲占比超阈值）的
    // (media, loc) 时才执行异步整理，无碎片时不空转线程池
    std::vector<std::pair<MediaType, std::vector<MmcLocation>>> defragLocs = DetectDefragLocs();
    if (defragLocs.empty()) {
        MMC_LOG_DEBUG("DefragEvict skip: no fragmented address space");
        defragCheck_.store(false);
        return;
    }

    // 实际释放前与水位淘汰（CheckAndEvict）/强制淘汰（AllocWithForceEvict）互斥：
    // 共用 evictCheck_ 单飞行；检测阶段仅读全局分配器无需互斥，进入释放环节才争用
    bool evictExpected = false;
    if (!evictCheck_.compare_exchange_strong(evictExpected, true)) {
        defragEvictionSkippedCount_.fetch_add(1, std::memory_order_relaxed);
        MMC_LOG_WARN("DefragEvict skip: regular/force eviction in progress");
        defragCheck_.store(false);
        return;
    }
    defragEvictionStartedCount_.fetch_add(1, std::memory_order_relaxed);
    const auto evictLockStart = std::chrono::steady_clock::now();

    size_t totalFragmentedLocs = 0;
    for (const auto &defragLoc : defragLocs) {
        totalFragmentedLocs += defragLoc.second.size();
    }
    MMC_LOG_INFO("DefragEvict start: fragmented media groups: " << defragLocs.size()
                                                                << ", fragmented locs: " << totalFragmentedLocs);

    auto future = threadPool_->Enqueue([this, defragLocs = std::move(defragLocs), evictLockStart]() {
        // 碎片化的 (media, loc) 已同步检测得出，media 与 loc 作为入参逐组整理
        for (const auto &defragLoc : defragLocs) {
            DefragEvictForMedia(defragLoc.first, defragLoc.second);
        }
        RecordElapsedUs(evictLockStart, defragEvictionDurationUs_);
        defragCheck_.store(false);
        evictCheck_.store(false);
    });
    if (!future.valid()) {
        MMC_LOG_ERROR("submit defrag evict task failed");
        RecordElapsedUs(evictLockStart, defragEvictionDurationUs_);
        defragCheck_.store(false);
        evictCheck_.store(false);
    }
}

std::vector<std::pair<MediaType, std::vector<MmcLocation>>> MmcMetaManager::DetectDefragLocs()
{
    // 同步碎片检测：逐介质枚举已挂载 location，取空闲段快照按碎片浪费率判断
    // （不可用空闲占比超阈值且至少两段空闲才值得整理），结果按介质分组，无碎片时为空
    const uint64_t maxAlignedSize = globalAllocator_->GetMaxAlignedSize();
    const uint64_t minUsableBlockSize = maxAlignedSize != 0 ? maxAlignedSize : DEFRAG_EVICT_MIN_USABLE_BLOCK_SIZE;
    MMC_LOG_DEBUG("DetectDefragLocs: maxAlignedSize: " << maxAlignedSize
                                                       << ", minUsableBlockSize: " << minUsableBlockSize);
    std::vector<std::pair<MediaType, std::vector<MmcLocation>>> defragLocs;
    for (MediaType media = MEDIA_HBM; media != MEDIA_NONE; media = MoveDown(media)) {
        if (media == MEDIA_SSD) {
            continue;
        }
        std::vector<MmcLocation> fragmentedLocs;
        for (const auto &loc : globalAllocator_->GetMediaLocations(media)) {
            const auto freeSegments = globalAllocator_->GetFreeSegments(loc);
            uint64_t fragmentedRate = 0;
            if (IsDefragWorthy(freeSegments, fragmentedRate, defragEvictThreshold_.load(std::memory_order_relaxed),
                               minUsableBlockSize)) {
                fragmentedLocs.push_back(loc);
            }
            MMC_LOG_DEBUG("DetectDefragLocs: fragmented loc, media: " << media << ", rank: " << loc.rank_
                                                                      << ", freeSegments: " << freeSegments.size()
                                                                      << ", fragmentedRate: " << fragmentedRate << "%");
        }
        if (!fragmentedLocs.empty()) {
            defragLocs.emplace_back(media, std::move(fragmentedLocs));
        }
    }
    return defragLocs;
}

void MmcMetaManager::DefragEvictForMedia(MediaType media, const std::vector<MmcLocation> &locs)
{
    if (media == MEDIA_NONE || media == MEDIA_SSD) {
        return;
    }

    // 冷 key 候选池与 5% 释放目标按介质计算（rank 循环外只取一次），复用容器现有 LRU 原语
    std::unordered_set<std::string> coldKeys;
    size_t releaseTarget = 0;
    if (!GetDefragColdKeys(media, coldKeys, releaseTarget)) {
        return;
    }

    MMC_LOG_INFO("DefragEvictForMedia start: media: " << media << ", fragmented locs: " << locs.size() << ", coldKeys: "
                                                      << coldKeys.size() << ", releaseTarget: " << releaseTarget);

    // 逐 (rank, media) 分配器整理：不同 rank 的 gva 地址空间独立，不可跨 rank 归并。
    // locs 为同步检测判碎片化的地址空间
    const auto drainingRanks = globalAllocator_->GetDrainingRanks();
    for (const auto &loc : locs) {
        // Rank in the air is getting off the line right now, and there's no need to clean up any more of its fragments; it's also a way to avoid robbing Key with Drain.
        if (drainingRanks.find(loc.rank_) != drainingRanks.end()) {
            MMC_LOG_DEBUG("DefragEvictForMedia skip draining rank: " << loc.rank_ << ", media: " << media);
            continue;
        }
        DefragEvictForRank(media, loc, coldKeys, releaseTarget);
    }
}

bool MmcMetaManager::GetDefragColdKeys(MediaType media, std::unordered_set<std::string> &coldKeys,
                                       size_t &releaseTarget)
{
    const size_t totalKeys = metaContainer_->GetKeyCount(media);
    const size_t coldCount =
        std::max(totalKeys * DEFRAG_EVICT_CANDIDATE_PERCENT / DEFRAG_EVICT_PERCENT_DENOM, static_cast<size_t>(1));
    size_t firstLivePinned = 0;
    auto coldKeyVec = metaContainer_->GetEvictCandidateKeys(media, coldCount, nullptr, {}, false, &firstLivePinned);
    coldKeyVec.resize(firstLivePinned);
    coldKeys.reserve(coldKeyVec.size());
    coldKeys.insert(std::make_move_iterator(coldKeyVec.begin()), std::make_move_iterator(coldKeyVec.end()));
    if (coldKeys.empty()) {
        MMC_LOG_DEBUG("DefragEvictForMedia skip: no cold key, media: " << media);
        return false;
    }
    releaseTarget =
        std::max(totalKeys * DEFRAG_EVICT_RELEASE_PERCENT / DEFRAG_EVICT_PERCENT_DENOM, static_cast<size_t>(1));
    MMC_LOG_INFO("GetDefragColdKeys media: " << media << ", totalKeys: " << totalKeys << ", coldCount: " << coldCount
                                             << ", releaseTarget: " << releaseTarget);
    return true;
}

static bool MatchesDefragLocation(const MmcMemBlobPtr &blob, MediaType media, uint32_t rank)
{
    return blob != nullptr && static_cast<MediaType>(blob->Type()) == media && blob->Rank() == rank;
}

static bool HasDefragLocation(const MmcMemObjMetaPtr &objMeta, MediaType media, uint32_t rank)
{
    if (objMeta == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> objGuard(objMeta->Mutex());
    for (const auto &blob : objMeta->GetBlobs()) {
        if (MatchesDefragLocation(blob, media, rank)) {
            return true;
        }
    }
    return false;
}

bool MmcMetaManager::BuildDefragBlobIndex(MediaType media, uint32_t rank,
                                          const std::unordered_set<std::string> &coldKeys,
                                          std::vector<DefragBlobEntry> &blobIdx,
                                          std::unordered_map<uint32_t, std::string> &coldKeyCopies)
{
    // Two stages of construction to avoid the locking of shared containers over time:
    //   Stage 1 (can be parallel): Read-only filtering out the key "there is blob in the media, rank" address space.
    //     (b) The result is a parallel collection of the container by the shell, which is combined by a single thread and does not write any state of sharing within the term;
    //   Stage 2 (one-way): assign number to the key of the order, register the cardKeyCopies, fill the blobIdx.
    // The cold key string must be taken out by copy in the reading lock of Stage 1 (meached holding a key copy),
    // Otherwise the IterateIf lock is released and the key in the reference container is suspended.
    std::map<std::string, MmcMemObjMetaPtr> matched;
    metaContainer_->IterateIf(
        [media, rank](std::string_view, const MmcMemObjMetaPtr &objMeta) {
            return HasDefragLocation(objMeta, media, rank);
        },
        matched);
    uint32_t keyCount = 0;
    for (const auto &item : matched) {
        const std::string &key = item.first;
        const MmcMemObjMetaPtr &objMeta = item.second;
        const bool isCold = coldKeys.count(key) > 0;
        std::vector<DefragBlobEntry> entries;
        {
            std::lock_guard<std::mutex> objGuard(objMeta->Mutex());
            for (const auto &blob : objMeta->GetBlobs()) {
                if (MatchesDefragLocation(blob, media, rank)) {
                    entries.push_back({blob->Gva(), MmcBlobAllocator::AllocSizeAlignUp(blob->Size()), keyCount,
                                       isCold && blob->State() == READABLE});
                }
            }
        }
        if (entries.empty()) {
            continue; // Stage 1 sifted, theoretically non-occupying; defense blob removed between two steps.
        }
        if (isCold) {
            coldKeyCopies.emplace(keyCount, key);
        }
        blobIdx.insert(blobIdx.end(), entries.begin(), entries.end());
        ++keyCount;
    }

    // metaMap_ 为 unordered_map，遍历序任意：PickDefragWindow 契约要求 blobIdx 按 gva 升序
    std::sort(blobIdx.begin(), blobIdx.end(),
              [](const DefragBlobEntry &l, const DefragBlobEntry &r) { return l.gva_ < r.gva_; });
    if (blobIdx.empty()) {
        MMC_LOG_DEBUG("DefragEvictForMedia skip: no blob in address space, media: " << media << ", rank: " << rank);
        return false;
    }
    return true;
}

void MmcMetaManager::DefragEvictForRank(MediaType media, MmcLocation loc,
                                        const std::unordered_set<std::string> &coldKeys, size_t releaseTarget)
{
    // 检测与投递之间存在时滞，重新预判碎片状态：已消除（单段连续或不可用空闲
    // 占比已降至阈值以下）则跳过该地址空间
    // 可用块阈值优先取分配器历史上出现过的最大对齐分配块（字节），无历史记录（0）时回退默认 3MB
    const uint64_t maxAlignedSize = globalAllocator_->GetMaxAlignedSize();
    const uint64_t minUsableBlockSize = maxAlignedSize != 0 ? maxAlignedSize : DEFRAG_EVICT_MIN_USABLE_BLOCK_SIZE;
    MMC_LOG_INFO("DefragEvictForRank: media: " << media << ", rank: " << loc.rank_ << ", maxAlignedSize: "
                                               << maxAlignedSize << ", minUsableBlockSize: " << minUsableBlockSize);
    const auto freeSegments = globalAllocator_->GetFreeSegments(loc);
    uint64_t beforeFragmentedRate = 0;
    if (!IsDefragWorthy(freeSegments, beforeFragmentedRate, defragEvictThreshold_.load(std::memory_order_relaxed),
                        minUsableBlockSize)) {
        MMC_LOG_DEBUG("DefragEvictForRank skip: no longer fragmented, media: " << media << ", rank: " << loc.rank_);
        return;
    }

    // blob 索引构建在 manager 层完成（此处 Value=MmcMemObjMetaPtr，可安全解引用 GetBlobs()/Mutex()）
    std::vector<DefragBlobEntry> blobIdx;
    std::unordered_map<uint32_t, std::string> coldKeyCopies;
    if (!BuildDefragBlobIndex(media, loc.rank_, coldKeys, blobIdx, coldKeyCopies)) {
        return;
    }

    const auto bestKeyIdx = PickDefragWindow(freeSegments, blobIdx, releaseTarget);
    if (bestKeyIdx.empty()) {
        MMC_LOG_DEBUG("DefragEvictForMedia: no releasable consecutive window, media: "
                      << media << ", rank: " << loc.rank_ << ", coldKeys: " << coldKeys.size()
                      << ", blobs: " << blobIdx.size());
        return;
    }

    std::vector<std::string_view> targets;
    targets.reserve(bestKeyIdx.size());
    // coldKeyCopies owns keys through synchronous eviction. Multiple windows can select one key.
    for (const uint32_t idx : bestKeyIdx) {
        targets.emplace_back(coldKeyCopies.at(idx));
    }

    MMC_LOG_INFO("DefragEvict media: " << media << ", rank: " << loc.rank_ << ", freeSegments: " << freeSegments.size()
                                       << ", fragmentedRate: " << beforeFragmentedRate << "%"
                                       << ", coldKeys: " << coldKeys.size() << ", blobs: " << blobIdx.size()
                                       << ", releaseTarget: " << releaseTarget
                                       << ", selected consecutive keys: " << targets.size());

    // 与 CheckAndEvict 同构：复用 EvictCallBackFunction 做 move-down
    auto moveFunc = [this](std::string_view key, const MmcMemObjMetaPtr &objMeta,
                           MediaType srcMediaType) -> EvictResult {
        return this->EvictCallBackFunction(std::string(key), objMeta, srcMediaType);
    };
    const size_t evicted =
        metaContainer_->EvictDefragTargets(targets, moveFunc, media, evictYieldInterval_, evictYieldDurationUs_);
    const auto freeSegmentsAfter = globalAllocator_->GetFreeSegments(loc);
    const uint64_t afterFragmentedRate = GetDefragWastePercent(freeSegmentsAfter, minUsableBlockSize);
    MMC_LOG_INFO("DefragEvict done: media: " << media << ", rank: " << loc.rank_ << ", targets: " << targets.size()
                                             << ", evicted: " << evicted << ", fragmentedRate: " << afterFragmentedRate
                                             << "%");
}

// Shuffle session ranks lazily one node at a time to avoid unnecessary multi-node shuffles.
Result MmcMetaManager::AllocWithNodeFallback(const AllocOptions &options, std::vector<MmcMemBlobPtr> &blobs)
{
    if (options.sessionNodeEnds_.empty()) {
        return globalAllocator_->Alloc(options, blobs);
    }

    AllocOptions attempt{options.blobSize_, options.numBlobs_, options.mediaType_, {}, options.flags_};
    attempt.sessionId_ = options.sessionId_;
    for (size_t nodeEnd : options.sessionNodeEnds_) {
        const size_t offset = attempt.preferredRank_.size();
        attempt.preferredRank_.insert(attempt.preferredRank_.end(), options.preferredRank_.begin() + offset,
                                      options.preferredRank_.begin() + nodeEnd);
        if (offset != 0) {
            std::shuffle(attempt.preferredRank_.begin() + offset, attempt.preferredRank_.end(), gExpandRanksRng);
        }
        // Retain earlier nodes so replicas can span nodes; only the final exhaustion logs a warning.
        attempt.sessionNodeProbe_ = nodeEnd != options.preferredRank_.size();
        const auto ret = globalAllocator_->Alloc(attempt, blobs);
        if (ret != MMC_ERROR) {
            return ret;
        }
    }

    return MMC_ERROR;
}

Result MmcMetaManager::RetryFragmentedAlloc(const std::string &key, const AllocOptions &allocOpt, Result ret,
                                            std::vector<MmcMemBlobPtr> &blobs)
{
    // Fragmentation can leave usage below threshold but no contiguous free block large enough.
    // Force synchronous eviction and retry allocation in the same call as soon as cleanup completes.
        // Memory fragmentation scenario: Water levels are normal, but the requested size exceeds the largest single contiguous free block currently available in the system.
        // Perform synchronous forced eviction and retry the allocation within the same call to ensure success immediately after cleanup.
    MediaType media = static_cast<MediaType>(allocOpt.mediaType_);
    if (media == MEDIA_NONE) {
        media = globalAllocator_->GetTopLayerMediumType();
    }
    if (media != MEDIA_NONE && media != MEDIA_SSD && globalAllocator_->IsFragmentation(media, allocOpt.blobSize_)) {
        // Check fragmentation per rank. ArrangeLocality or RandomAssign can fail on any rank.
        // Check every mounted rank on this medium because preferredRank_ may miss the actual failure.
            // Check for fragments rank by rank: Allocation—following ArrangeLocality or RandomAssign—may fail on any rank;
            // preferredRank_ does not reflect the actual rank where the failure occurred, so all ranks where the medium is mounted must be checked.
        auto fragmentedRanks = globalAllocator_->GetFragmentedRanks(media, allocOpt.blobSize_);
        if (!fragmentedRanks.empty()) {
            MMC_LOG_WARN("Alloc failed by fragmentation, media: "
                         << media << ", wantSize: " << allocOpt.blobSize_
                         << ", maxContiguousFree: " << globalAllocator_->GetMaxContiguousFreeSize(media)
                         << ", fragmentedRanks: " << fragmentedRanks.size() << ", trigger force evict");
            ret = AllocWithForceEvict(allocOpt, media, fragmentedRanks, ret, blobs);
            if (ret == MMC_OK) {
                MMC_LOG_INFO("Alloc succeed after force evict, key=" << key);
            }
        }
    }
    return ret;
}

Result MmcMetaManager::GrantAllocLeases(const MmcMemObjMetaPtr &tempMetaObj, const std::vector<MmcMemBlobPtr> &blobs,
                                        uint64_t operateId, uint64_t leaseTtlMs)
{
    const auto &key = tempMetaObj->Key();
    const uint64_t actualLeaseTtlMs = leaseTtlMs == 0 ? defaultTtlMs_.load(std::memory_order_relaxed) : leaseTtlMs;
    MMC_LOG_DEBUG("Alloc key=" << key << ", leaseTtlMs=" << leaseTtlMs
                               << ", defaultTtlMs_=" << defaultTtlMs_.load(std::memory_order_relaxed)
                               << ", actualLeaseTtlMs=" << actualLeaseTtlMs);
    const uint32_t opRankId = GetRankIdByOperateId(operateId);
    const uint32_t opSeq = GetSequenceByOperateId(operateId);
    for (auto &blob : blobs) {
        blob->SetDefaultLeaseTtlMs(actualLeaseTtlMs);
        MMC_LOG_DEBUG("Blob allocated, key=" << key << ", size=" << blob->Size() << ", rank=" << blob->Rank());
        // Set attachToIndex=false before Insert and link after publication. See AttachLinkedBlobs.
        tempMetaObj->AddBlob(blob, false);
        // Establish the write lease before publishing the object to the eviction container.
        auto leaseRet = blob->UpdateState(key, opRankId, opSeq, MMC_ALLOCATED_OK);
        if (leaseRet != MMC_OK) {
            MMC_LOG_WARN("Alloc: grant write lease failed, key=" << key << ", ret=" << leaseRet);
            return leaseRet;
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::PublishAllocatedBlobs(const MmcMemObjMetaPtr &tempMetaObj, std::vector<MmcMemBlobPtr> &blobs)
{
    const auto &key = tempMetaObj->Key();
    // Recheck before publication because the rank may have become unavailable during lease setup.
    for (const auto &blob : blobs) {
        if (blob != nullptr && globalAllocator_->IsUnavailable(blob->Rank())) {
            MMC_LOG_WARN("Alloc rejected before publish: rank " << blob->Rank() << " is unavailable, key=" << key);
            {
                std::unique_lock<std::mutex> detachGuard(tempMetaObj->Mutex());
                tempMetaObj->DetachBlobs(nullptr);
            }
            globalAllocator_->Free(blobs);
            return static_cast<Result>(MMC_NOT_ENOUGH_MEMORY);
        }
    }
    auto ret = metaContainer_->Insert(tempMetaObj->Key(), tempMetaObj);
    if (ret != MMC_OK) {
        // On insertion failure detach through the common path to release reverse indexes and blob owner references.
        // Otherwise strong meta and blob references form a cycle. Return space only after detaching.
        {
            std::unique_lock<std::mutex> detachGuard(tempMetaObj->Mutex());
            tempMetaObj->DetachBlobs(nullptr);
        }
        globalAllocator_->Free(blobs);
        if (ret != MMC_DUPLICATED_OBJECT) {
            MMC_LOG_ERROR("Fail to insert " << key << " into MmcMetaContainer. ret:" << ret);
        }
    } else {
        // After publication, link the index. Attach first checks whether the blob rank stopped.
        // If stopped, roll back the entry and space to avoid returning an unmounted segment.
        ret = tempMetaObj->AttachLinkedBlobs();
        if (ret != MMC_OK) {
            (void)metaContainer_->EraseIfMatch(tempMetaObj->Key(), tempMetaObj);
            globalAllocator_->Free(blobs);
            MMC_LOG_ERROR("Alloc rollback: rank stopped before index attach, key=" << key);
        }
    }
    return ret;
}

static void FillAllocatedMeta(const MmcMemObjMetaPtr &tempMetaObj, uint64_t operateId, bool repeated,
                              MmcMemMetaDesc &objMeta)
{
    const auto &key = tempMetaObj->Key();
    const auto opRankId = GetRankIdByOperateId(operateId);
    const auto opSeq = GetSequenceByOperateId(operateId);
    std::unique_lock<std::mutex> guard(tempMetaObj->Mutex());
    for (auto &blob : tempMetaObj->GetBlobs()) {
        if (blob != nullptr && repeated && blob->Type() != MEDIA_SSD) {
            auto leaseRet = blob->UpdateState(key, opRankId, opSeq, MMC_REPEAT_ALLOC);
            if (leaseRet != MMC_OK) {
                MMC_LOG_WARN("Alloc: grant write lease failed, key=" << key << ", ret=" << leaseRet);
            }
        }
    }
    FillObjectAttributes(tempMetaObj, objMeta);
    tempMetaObj->GetBlobsDesc(objMeta.blobs_);
    objMeta.numBlobs_ = objMeta.blobs_.size();
}

Result MmcMetaManager::AllocateWritableBlobs(const std::string &key, const AllocOptions &allocOpt,
                                             std::vector<MmcMemBlobPtr> &blobs)
{
    MMC_LOG_DEBUG("Blob allocating key=" << key << ", " << allocOpt);
    Result ret = AllocWithNodeFallback(allocOpt, blobs);
    if (ret != MMC_OK) {
        globalAllocator_->Free(blobs);
        ret = RetryFragmentedAlloc(key, allocOpt, ret, blobs);
        if (ret != MMC_OK) {
            if (ret == MMC_NOT_ENOUGH_MEMORY) {
                // Drain/weak capacity is a regular path to try again. The entrance is already in WARN, do not repeat ERRO
                MMC_LOG_DEBUG("Alloc " << allocOpt.blobSize_ << " failed, ret:" << ret);
            } else {
                MMC_LOG_ERROR("Alloc " << allocOpt.blobSize_ << " failed, ret:" << ret);
            }
            return ret;
        }
    }

    // Started: refused to be posted on an unusable rank, immediately returned the occupied space,
    // Avoiding the "indexing trail and alloc hanging in" and thus eliminating the need for a full-scale bottom-scan.
    for (const auto &blob : blobs) {
        if (blob != nullptr && globalAllocator_->IsUnavailable(blob->Rank())) {
            MMC_LOG_WARN("Alloc rejected: rank " << blob->Rank() << " is unavailable, key=" << key);
            globalAllocator_->Free(blobs);
            return static_cast<Result>(MMC_NOT_ENOUGH_MEMORY);
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::Alloc(const std::string &key, const AllocOptions &allocOpt, uint64_t operateId,
                             uint64_t leaseTtlMs, MmcMemMetaDesc &objMeta)
{
    MmcMemObjMetaPtr tempMetaObj = NewMemObjMeta(key, allocOpt.sessionId_);
    if (tempMetaObj == nullptr) {
        MMC_LOG_ERROR("Fail to malloc tempMetaObj");
        return MMC_MALLOC_FAILED;
    }

    std::vector<MmcMemBlobPtr> blobs;
    auto ret = AllocateWritableBlobs(key, allocOpt, blobs);
    if (ret != MMC_OK) {
        return ret;
    }

    ret = GrantAllocLeases(tempMetaObj, blobs, operateId, leaseTtlMs);
    if (ret != MMC_OK) {
        globalAllocator_->Free(blobs);
        return ret;
    }

    ret = PublishAllocatedBlobs(tempMetaObj, blobs);
    const bool repeated = ret == MMC_DUPLICATED_OBJECT && (allocOpt.flags_ & ALLOC_FLAGS_GVA_MALLOC_MASK);
    if (repeated) {
        tempMetaObj = nullptr;
        auto repRet = metaContainer_->Get(key, tempMetaObj);
        if (repRet != MMC_OK || tempMetaObj == nullptr) {
            MMC_LOG_ERROR("Unexcept error! key: " << key << " not find in MmcMetaContainer. ret:" << repRet);
            return MMC_ERROR;
        }
    } else if (ret != MMC_OK) {
        return ret;
    }

    FillAllocatedMeta(tempMetaObj, operateId, repeated, objMeta);
    return MMC_OK;
}

static Result UpdateBlobState(const std::string &key, const MmcMemBlobPtr &blob, uint32_t opRankId, uint32_t opSeq,
                              BlobActionResult actRet)
{
    MMC_LOG_DEBUG("UpdateState: updating blob, key=" << key << ", gva=" << blob->Gva()
                                                     << ", curState=" << static_cast<uint32_t>(blob->State())
                                                     << ", newState=" << static_cast<uint32_t>(actRet));
    auto ret = blob->UpdateState(key, opRankId, opSeq, actRet);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("UpdateState: blob UpdateState failed, key="
                      << key << ", gva=" << blob->Gva() << ", rank=" << opRankId << ", seq=" << opSeq
                      << ", curState=" << static_cast<uint32_t>(blob->State())
                      << ", action=" << static_cast<uint32_t>(actRet) << ", ret=" << ret);
    }
    return ret;
}

Result MmcMetaManager::RemoveFailedWrite(const std::string &key, const MmcLocation &loc)
{
    MMC_LOG_DEBUG("UpdateState: WRITE_FAIL for key=" << key << ", loc=" << loc << ", removing key");
    const auto ret = Remove(key);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("UpdateState: Failed remove key " << key << ", ret: " << ret);
    }
    return ret;
}

Result MmcMetaManager::UpdateState(const std::string &key, const MmcLocation &loc, const BlobActionResult &actRet,
                                    uint64_t operateId)
{
    uint32_t opRankId = GetRankIdByOperateId(operateId);
    uint32_t opSeq = GetSequenceByOperateId(operateId);
    MMC_LOG_DEBUG("UpdateState enter, key=" << key << ", loc=" << loc << ", action=" << static_cast<uint32_t>(actRet)
                                            << ", opRank=" << opRankId << ", opSeq=" << opSeq);

    if (actRet == MMC_WRITE_FAIL) {
        return RemoveFailedWrite(key, loc);
    }

    MmcMemObjMetaPtr metaObj;
    // when update state, do not update the lru
    Result result = MMC_OK;
    auto ret = metaContainer_->Get(key, metaObj);
    if (ret != MMC_OK || metaObj == nullptr) {
        MMC_LOG_DEBUG("UpdateState: Cannot find " << key << " memObjMeta! ret:" << ret
                                                  << ", action:" << static_cast<uint32_t>(actRet) << ", loc=" << loc);
        return MMC_UNMATCHED_KEY;
    }
    MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(loc.rank_, loc.mediaType_, NONE);
    std::vector<std::pair<uint32_t, uint16_t>> storedBlobs;
    {
        std::unique_lock<std::mutex> guard(metaObj->Mutex());

        std::vector<MmcMemBlobPtr> blobs = metaObj->GetBlobs(filter);

        if (blobs.empty()) {
            MMC_LOG_WARN("UpdateState: no matching blobs for key=" << key << ", loc=" << loc
                                                                   << ", action=" << static_cast<uint32_t>(actRet));
        }

        for (auto blob : blobs) {
            if (UpdateBlobState(key, blob, opRankId, opSeq, actRet) != MMC_OK) {
                result = MMC_ERROR;
                continue;
            }
            if (blob->State() == READABLE) {
                metaObj->NotifyReadable();
            }
            if (actRet == MMC_WRITE_OK) {
                storedBlobs.emplace_back(blob->Rank(), blob->Type());
            }
        }
    }
    // 回调在 metaObj 锁外发布，避免持锁调用外部回调
    for (const auto &b : storedBlobs) {
        KvEventStored(key, b.first, b.second);
    }
    if (actRet == MMC_WRITE_OK && result == MMC_OK && !storedBlobs.empty()) {
        if (TreeEvictionEnabled()) {
            const Result treeRet = metaContainer_->MarkEvictionReadyIfMatch(key, metaObj);
            if (treeRet != MMC_OK && treeRet != MMC_OBJECT_NOT_EXISTS && treeRet != MMC_UNMATCHED_KEY) {
                MMC_LOG_WARN("UpdateState: unable to mark tree node ready, key=" << key << ", ret=" << treeRet);
            }
        } else if (PrefixIndexMaintenanceEnabled()) {
            uint64_t generation = 0;
            const Result prefixRet = prefixTreeIndex_.MarkReady(key, generation);
            if (prefixRet != MMC_OK && prefixRet != MMC_OBJECT_NOT_EXISTS) {
                MMC_LOG_WARN("UpdateState: unable to mark prefix node ready, key=" << key << ", ret=" << prefixRet);
            }
        }
    }
    MMC_LOG_DEBUG("UpdateState exit, key=" << key << ", loc=" << loc << ", action=" << static_cast<uint32_t>(actRet)
                                            << ", result=" << result);
    return result;
}

Result MmcMetaManager::RegisterPrefixPending(const std::string &key, const std::string &parentKey)
{
    if (!TreeEvictionEnabled() && !PrefixIndexMaintenanceEnabled()) {
        return MMC_OK;
    }
    MmcMemObjMetaPtr meta;
    const Result getRet = metaContainer_->Get(key, meta);
    if (getRet != MMC_OK || meta == nullptr) {
        return getRet == MMC_OK ? MMC_UNMATCHED_KEY : getRet;
    }

    if (TreeEvictionEnabled()) {
        const Result treeRet = metaContainer_->RegisterEvictionParentIfMatch(key, meta, parentKey);
        if (treeRet == MMC_UNMATCHED_STATE) {
            MMC_LOG_WARN("RegisterPrefixPending: preserving first parent for tree key="
                         << key << ", requested parent=" << parentKey);
            return MMC_OK;
        }
        return treeRet;
    }

    std::lock_guard<std::mutex> lock(prefixTreeRegistrationMutex_);
    const auto existing = prefixTreeRegistrations_.find(key);
    if (existing != prefixTreeRegistrations_.end() && existing->second.meta.Get() == meta.Get()) {
        return MMC_OK;
    }
    if (existing != prefixTreeRegistrations_.end()) {
        const Result removeRet = prefixTreeIndex_.RemoveIfGeneration(key, existing->second.generation);
        if (removeRet != MMC_OK && removeRet != MMC_OBJECT_NOT_EXISTS && removeRet != MMC_UNMATCHED_STATE) {
            MMC_LOG_WARN("RegisterPrefixPending: unable to replace stale node, key=" << key << ", ret=" << removeRet);
        }
        prefixTreeRegistrations_.erase(existing);
    }

    PrefixTreeRegistration registration;
    const Result registerRet = prefixTreeIndex_.RegisterPending(key, parentKey, registration);
    if (registerRet != MMC_OK) {
        return registerRet;
    }
    if (registration.status == PrefixTreeRegistrationStatus::PARENT_CONFLICT) {
        MMC_LOG_WARN("RegisterPrefixPending: preserving first parent for key=" << key << ", requested parent="
                                                                                 << parentKey);
    }
    prefixTreeRegistrations_.emplace(key, PrefixTreeRegistrationEntry{meta, registration.generation});
    PublishPrefixTreeMetrics();
    return MMC_OK;
}

void MmcMetaManager::TouchPrefixNode(const std::string &key)
{
    if (TreeEvictionEnabled() || !PrefixIndexMaintenanceEnabled()) {
        return;
    }
    const Result ret = prefixTreeIndex_.Touch(key);
    if (ret != MMC_OK && ret != MMC_OBJECT_NOT_EXISTS && ret != MMC_UNMATCHED_STATE) {
        MMC_LOG_WARN("TouchPrefixNode: unable to touch key=" << key << ", ret=" << ret);
    }
}

void MmcMetaManager::RemovePrefixNodeIfMatch(const std::string &key, const MmcMemObjMetaPtr &expected)
{
    // The tree container updates its structural state atomically with metadata removal.
    if (TreeEvictionEnabled() || !PrefixIndexMaintenanceEnabled() || expected == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(prefixTreeRegistrationMutex_);
    const auto registration = prefixTreeRegistrations_.find(key);
    if (registration == prefixTreeRegistrations_.end() || registration->second.meta.Get() != expected.Get()) {
        return;
    }
    const Result ret = prefixTreeIndex_.RemoveIfGeneration(key, registration->second.generation);
    if (ret != MMC_OK && ret != MMC_OBJECT_NOT_EXISTS && ret != MMC_UNMATCHED_STATE) {
        MMC_LOG_WARN("RemovePrefixNodeIfMatch: unable to remove key=" << key << ", ret=" << ret);
    }
    prefixTreeRegistrations_.erase(registration);
    PublishPrefixTreeMetrics();
}

void MmcMetaManager::PublishPrefixTreeMetrics() const
{
    // Prefix-tree metrics are observability only. Computing orphan count requires walking the index, so doing it for
    // every allocation/removal turns an O(1) lifecycle update into an O(nodes) hot-path operation.
    if (prefixTreeMetricUpdateCount_.fetch_add(1, std::memory_order_relaxed) %
            PREFIX_TREE_METRIC_PUBLISH_INTERVAL !=
        0U) {
        return;
    }
    const PrefixTreeIndexStats stats = prefixTreeIndex_.GetStats();
    MmcMetaMetricManager::GetInstance().SetPrefixTreeStats(stats.nodeCount, stats.orphanCount,
                                                            stats.parentConflictCount, stats.staleHeapPopCount,
                                                            stats.leafCandidateCount);
}

bool MmcMetaManager::CheckActiveLease(const std::string &key, const MmcMemObjMetaPtr &meta,
                                      const MmcBlobFilterPtr &filter)
{
    // 契约：调用方必须已持有 meta->Mutex()，因此 GetBlobs 遍历是安全的
    bool hasActiveLease = false;
    uint32_t leaseUseCount = 0;
    uint64_t leaseRemainTtlMs = 0;
    const char *leaseType = "read";
    for (const auto &blob : meta->GetBlobs(filter)) {
        if (blob != nullptr && blob->UseCount() > 0) {
            hasActiveLease = true;
            leaseUseCount = blob->UseCount();
            leaseRemainTtlMs = blob->LeaseTimeoutTtlMs();
            leaseType = (blob->State() == ALLOCATED) ? "write" : "read";
            break;
        }
    }
    if (hasActiveLease) {
        MMC_LOG_WARN("Remove key=" << key << " with active " << leaseType << " lease, useCount=" << leaseUseCount
                                   << ", remainTtlMs=" << leaseRemainTtlMs);
    }
    return hasActiveLease;
}

void MmcMetaManager::PushRemoveList(const std::string &key, const MmcMemObjMetaPtr &meta,
                                    const MmcBlobFilterPtr &filter, bool triggerSsdPreFree)
{
    bool hasActiveLease = CheckActiveLease(key, meta, filter);

    TP_TRACE_RECORD(TP_MMC_META_EVICT_DELETE_COUNT, 1000ULL, hasActiveLease ? -1 : 0);
    const MmcThreadPoolPtr &pool = hasActiveLease ? removeThreadPool_ : threadPool_;

    auto future = pool->Enqueue(
        [this](const std::string keyL, const MmcMemObjMetaPtr metaL, MmcBlobFilterPtr filterL,
               bool triggerSsdPreFreeL) {
            std::unique_lock<std::mutex> guard(metaL->Mutex());
            DoRemoveBlobs(keyL, metaL, filterL, triggerSsdPreFreeL);
            return MMC_OK;
        },
        key, meta, filter, triggerSsdPreFree);
    if (!future.valid()) {
        // 异步入队失败（线程池已停止）：调用方已持锁，直接同步执行
        DoRemoveBlobs(key, meta, filter, triggerSsdPreFree);
    }
}

Result MmcMetaManager::DoRemoveBlobs(const std::string &key, const MmcMemObjMetaPtr &meta,
                                     const MmcBlobFilterPtr &filter, bool triggerSsdPreFree)
{
    // 契约：调用方必须已持有 meta->Mutex()（异步 lambda 内自行加锁，同步兜底由调用方持锁）
    auto blobs = meta->DetachBlobs(filter);
    std::unique_lock<std::mutex> adoptGuard(meta->Mutex(), std::adopt_lock);
    adoptGuard.unlock();
    const Result freeResult = meta->FinalizeBlobs(key, globalAllocator_, blobs, true, triggerSsdPreFree);
    adoptGuard.lock();
    adoptGuard.release();
    for (const auto &blob : blobs) {
        KvEventRemoved(key, blob->Rank(), blob->Type());
    }
    // 不在此处 Erase：容器层删除由各调用方负责（evict 外层/Remove/RemoveAll 已完成容器删除），
    // 异步重复 Erase 既有 ABA 风险（可能删掉并发重建的新对象），
    // 也会与 evict 外层/EraseAll 持有的容器写锁形成自死锁，此处只需释放 blob
    return freeResult;
}

Result MmcMetaManager::BlobDeleteRpc(const std::string &key, const MmcMemBlobDesc &blob)
{
    if (metaNetServer_.Get() == nullptr) {
        MMC_LOG_WARN("metaNetServer_ is null, skip BlobDelete RPC for key: " << key);
        return MMC_ERROR;
    }
    BlobDeleteRequest req(key, blob.rank_, blob);
    BlobDeleteResponse resp;
    Result ret = metaNetServer_->SyncCall(blob.rank_, req, resp, TIMEOUT_SECOND);
    if (ret != MMC_OK || resp.ret_ != MMC_OK) {
        MMC_LOG_ERROR("failed to delete blob by RPC for key: " << key << ", rank: " << blob.rank_ << ", ret: " << ret
                                                               << ", resp: " << resp.ret_);
        return MMC_ERROR;
    }
    MMC_LOG_DEBUG("Deleted blob via RPC successfully, key=" << key << ", rank=" << blob.rank_);
    return MMC_OK;
}

Result MmcMetaManager::RemoveSsdBlob(const std::string &key, uint32_t rank)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("RemoveSsdBlob: key=" << key << " not found");
        return MMC_UNMATCHED_KEY;
    }
    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    MmcBlobFilterPtr ssdFilter = MmcMakeRef<MmcBlobFilter>(rank, MEDIA_SSD, NONE);
    if (ssdFilter == nullptr) {
        MMC_LOG_ERROR("RemoveSsdBlob: create filter failed for key=" << key);
        return MMC_MALLOC_FAILED;
    }
    auto blobs = objMeta->DetachBlobs(ssdFilter);
    guard.unlock();
    objMeta->FinalizeBlobs(key, globalAllocator_, blobs, false);
    for (const auto &blob : blobs) {
        KvEventRemoved(key, blob->Rank(), blob->Type());
    }
    guard.lock();
    MMC_LOG_DEBUG("RemoveSsdBlob: key=" << key << ", rank=" << rank);
    if (objMeta->NumBlobs() == 0) {
        guard.unlock();
        const Result eraseRet = metaContainer_->EraseIfEmpty(key, [](const MmcMemObjMetaPtr &meta) {
            std::unique_lock<std::mutex> lock(meta->Mutex());
            return meta->NumBlobs() == 0;
        });
        if (eraseRet == MMC_OK) {
            RemovePrefixNodeIfMatch(key, objMeta);
            MMC_LOG_DEBUG("RemoveSsdBlob: key=" << key << " fully removed (no remaining blobs)");
        } else if (eraseRet == MMC_UNMATCHED_KEY) {
            MMC_LOG_DEBUG("RemoveSsdBlob: key=" << key << " already removed");
        } else {
            MMC_LOG_WARN("RemoveSsdBlob: skip erasing key=" << key << ", eraseRet=" << eraseRet);
        }
    }
    return MMC_OK;
}

std::string MmcMetaManager::GetObjectSessionId(const std::string &key, const MmcMemBlobDesc &source)
{
    MmcMemObjMetaPtr object;
    if (metaContainer_->Get(key, object) != MMC_OK || object == nullptr) {
        return {};
    }
    std::lock_guard<std::mutex> guard(object->Mutex());
    for (const auto &blob : object->GetBlobs()) {
        if (blob->GetDesc() == source) {
            return object->SessionId();
        }
    }
    return {};
}

Result MmcMetaManager::AcquireBackupReadLease(const std::string &key, const MmcMemBlobDesc &source,
                                              BackupReadLease &lease)
{
    if (source.mediaType_ != MEDIA_DRAM) {
        return MMC_INVALID_PARAM;
    }
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        return MMC_UNMATCHED_KEY;
    }
    std::lock_guard<std::mutex> guard(objMeta->Mutex());
    for (const auto &blob : objMeta->GetBlobs()) {
        if (blob->GetDesc() != source || blob->State() != READABLE) {
            continue;
        }
        // Use an internal rank and the existing sequence generator to avoid sharing client lease IDs.
        const uint32_t sequence = GetSequenceByOperateId(GenerateOperateId(K_BACKUP_LEASE_RANK_ID));
        BackupReadLease acquiredLease{key, objMeta, sequence};
        Result ret = blob->UpdateState(key, K_BACKUP_LEASE_RANK_ID, sequence, MMC_READ_START);
        if (ret == MMC_OK) {
            lease = std::move(acquiredLease);
        }
        return ret;
    }
    return MMC_UNMATCHED_STATE;
}

void MmcMetaManager::ReleaseBackupReadLease(const BackupReadLease &lease)
{
    if (lease.object == nullptr) {
        return;
    }
    // Release through the original object even if the key was removed or recreated.
    std::lock_guard<std::mutex> guard(lease.object->Mutex());
    for (const auto &blob : lease.object->GetBlobs()) {
        // Only release this operation's lease from a readable blob still owned by the object.
        if (blob->Type() != MEDIA_DRAM || blob->State() != READABLE ||
            !blob->HasLease(K_BACKUP_LEASE_RANK_ID, lease.sequence)) {
            continue;
        }
        Result ret = blob->UpdateState(lease.key, K_BACKUP_LEASE_RANK_ID, lease.sequence, MMC_READ_FINISH);
        if (ret != MMC_OK) {
            MMC_LOG_WARN("Release backup read lease failed, key=" << lease.key << ", ret=" << ret);
        }
        return;
    }
}

Result MmcMetaManager::AddSsdBlob(const std::string &key, const MmcMemBlobDesc &desc)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("Key not found for adding SSD blob, key=" << key);
        return MMC_UNMATCHED_KEY;
    }
    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    // SSD 副本不走 allocator 释放，无切块语义，allocSize 显式置 0
    auto ssdBlob = MmcMakeRef<MmcMemBlob>(desc.rank_, 0, desc.size_, MEDIA_SSD, READABLE, 0,
                                          defaultTtlMs_.load(std::memory_order_relaxed));
    if (ssdBlob == nullptr) {
        MMC_LOG_ERROR("Failed to create SSD blob, key=" << key);
        return MMC_MALLOC_FAILED;
    }
    Result ret = objMeta->AddBlob(ssdBlob);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("Failed to add SSD blob to meta object, key=" << key << ", ret=" << ret);
        return ret;
    }
    guard.unlock();
    KvEventStored(key, desc.rank_, ssdBlob->Type());
    MMC_LOG_DEBUG("Added SSD blob, key=" << key << ", rank=" << desc.rank_ << ", size=" << desc.size_);
    return MMC_OK;
}

bool MmcMetaManager::TryLazyRemove(const std::string &key, Result &ret)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("LazyRemove: key=" << key << " not found");
        ret = MMC_UNMATCHED_KEY;
        return true;
    }
    if (objMeta->IsSoftPinned()) {
        ret = MMC_OBJECT_SOFT_PINNED;
        return true;
    }
    const Result demoteRet = metaContainer_->DemoteIfMatch(key, objMeta);
    if (demoteRet == MMC_OK) {
        MMC_LOG_DEBUG("LazyRemove: key=" << key << " marked lazy, FIFO eviction order");
        ret = MMC_OK;
        return true;
    }
    if (demoteRet == MMC_OBJECT_SOFT_PINNED) {
        ret = demoteRet;
        return true;
    }
    if (demoteRet == MMC_SKIPPED) {
        // Key is outside the memory LRU (SSD-only parked or migrating): natural eviction cannot reach it; delete fully
        // now
        // to avoid reporting success without ever releasing resources.
        MMC_LOG_DEBUG("LazyRemove: key=" << key << " has no memory-tier LRU entry, fallback to immediate remove");
        return false;
    }
    if (demoteRet == MMC_UNMATCHED_KEY) {
        // Concurrent deletion/recreation between Get and Demote: target object is gone; return a miss.
        // Do not proceed to immediate deletion (which could delete the new object) or alter the new object's eviction
        // state.
        MMC_LOG_DEBUG("LazyRemove: key=" << key << " was removed or replaced concurrently");
        ret = MMC_UNMATCHED_KEY;
        return true;
    }
    MMC_LOG_WARN("LazyRemove: Demote failed for key=" << key << ", ret=" << demoteRet
                                                      << ", falling back to immediate remove");
    return false;
}

bool MmcMetaManager::TryKeepSsdRemove(const std::string &key, Result &ret, RemoveOutcome *outcome,
                                      MmcMemObjMetaPtr &examinedObj)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("KeepSsdRemove: key=" << key << " not found");
        ret = MMC_UNMATCHED_KEY;
        return true;
    }
    if (objMeta->IsSoftPinned()) {
        ret = MMC_OBJECT_SOFT_PINNED;
        return true;
    }
    examinedObj = objMeta;
    MmcBlobFilterPtr memFilter;
    bool hasSsdBlob = false;
    bool hasMemBlob = false;
    ret = PrepareKeepSsdBlobs(key, objMeta, memFilter, hasSsdBlob, hasMemBlob);
    if (ret != MMC_OK) {
        return true;
    }
    if (!hasSsdBlob) {
        // No SSD replica: fall back to ordinary deletion, bound to the examined object version (examinedObj).
        // Otherwise deletion/recreation after Get could cause key-based deletion to remove the new object and its SSD
        // replica.
        MMC_LOG_DEBUG("KeepSsdRemove: key=" << key << " has no SSD blob, fallback to full remove");
        return false;
    }
    // Retain SSD metadata: park the key outside memory LRU (SSD parked state); asynchronously release only non-SSD
    // blobs.
    // Use identity checking: deletion/recreation after Get must not cause parking to affect the new object.
    const Result lruRet = metaContainer_->InsertLruIfMatch(key, objMeta, MEDIA_SSD);
    if (lruRet != MMC_OK) {
        // Concurrent Erase/recreation: target object is gone; return without freeing blobs through stale objMeta
        // or changing the new object's LRU state.
        MMC_LOG_WARN("KeepSsdRemove: InsertLru failed for key=" << key << ", ret=" << lruRet);
        ret = lruRet;
        return true;
    }
    {
        // PushRemoveList requires the object lock: CheckActiveLease must traverse blobs without lock contention,
        // and DoRemoveBlobs takes over this lock for synchronous execution if enqueueing fails.
        std::unique_lock<std::mutex> guard(objMeta->Mutex());
        if (objMeta->IsSoftPinned()) {
            ret = MMC_OBJECT_SOFT_PINNED;
            return true;
        }
        PushRemoveList(key, objMeta, memFilter, false);
    }
    if (!hasMemBlob && outcome != nullptr) {
        // No memory-tier data remains to release (typically SSD-only); this request makes no actual change.
        *outcome = RemoveOutcome::kNoop;
    }
    MMC_LOG_DEBUG("KeepSsdRemove: key=" << key << " demoted to SSD-only");
    ret = MMC_OK;
    return true;
}

Result MmcMetaManager::EraseAndRemove(const std::string &key)
{
    MmcMemObjMetaPtr objMeta;
    auto ret = metaContainer_->Erase(key, objMeta);
    if (ret != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("Erase returned null objMeta for key: " << key);
        return ret;
    }
    RemovePrefixNodeIfMatch(key, objMeta);
    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    PushRemoveList(key, objMeta, nullptr, true);
    return MMC_OK;
}

Result MmcMetaManager::EraseAndRemoveIfMatch(const std::string &key, const MmcMemObjMetaPtr &expected)
{
    if (expected == nullptr) {
        MMC_LOG_DEBUG("EraseAndRemoveIfMatch: null expected object for key: " << key);
        return MMC_UNMATCHED_KEY;
    }
    auto ret = metaContainer_->EraseIfMatch(key, expected);
    if (ret != MMC_OK) {
        // Key was deleted/recreated after Get: target object is gone; do not delete the new object by key.
        MMC_LOG_DEBUG("EraseIfMatch failed for key: " << key << ", ret=" << ret);
        return ret;
    }
    RemovePrefixNodeIfMatch(key, expected);
    std::unique_lock<std::mutex> guard(expected->Mutex());
    PushRemoveList(key, expected, nullptr, true);
    return MMC_OK;
}

Result MmcMetaManager::Remove(const std::string &key, uint32_t flags, RemoveOutcome *outcome)
{
    if (outcome != nullptr) {
        *outcome = RemoveOutcome::kRemoved;
    }
    constexpr uint32_t knownRemoveFlags = MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD;
    if ((flags & ~knownRemoveFlags) != 0) {
        MMC_LOG_ERROR("Remove: unknown flags=" << flags << " for key=" << key);
        return MMC_INVALID_PARAM;
    }
    Result ret = MMC_ERROR;
    const bool lazyFlag = (flags & MMC_REMOVE_FLAG_LAZY) != 0;
    const bool keepSsdFlag = (flags & MMC_REMOVE_FLAG_KEEP_SSD) != 0;
    if (lazyFlag && TryLazyRemove(key, ret)) {
        if (ret == MMC_OK && outcome != nullptr) {
            *outcome = RemoveOutcome::kMarkedLazy;
        }
        return ret;
    }
    // KEEP_SSD retains SSD only for immediate removal, including SSD-only fallback when LAZY cannot demote.
    if (keepSsdFlag) {
        MmcMemObjMetaPtr examinedObj;
        if (TryKeepSsdRemove(key, ret, outcome, examinedObj)) {
            return ret;
        }
        // No SSD replica: ordinary deletion (no SSD data involved), bound to the examined object version.
        return EraseAndRemoveIfMatch(key, examinedObj);
    }
    return EraseAndRemove(key);
}

Result MmcMetaManager::RemoveAll()
{
    auto removeFunc = [this](std::string_view key, const MmcMemObjMetaPtr &objMeta) -> void {
        if (objMeta == nullptr) {
            MMC_LOG_ERROR("objMeta is null in RemoveAll for key: " << key);
            return;
        }
        RemovePrefixNodeIfMatch(std::string(key), objMeta);
        std::unique_lock<std::mutex> guard(objMeta->Mutex());
        this->PushRemoveList(std::string(key), objMeta, nullptr, true);
    };

    MMC_RETURN_ERROR(metaContainer_->EraseAll(removeFunc), "RemoveAll: Fail to erase all from container!");

    MMC_LOG_INFO("Removed all keys");
    return MMC_OK;
}

Result MmcMetaManager::SoftPinAdd(const std::vector<std::string> &keys, std::vector<Result> &results,
                                  uint64_t requestId, uint64_t ttlMs, uint32_t retryTimeoutMs)
{
    return ExecuteSoftPinRequest(SOFT_PIN_ADD, keys, results, requestId, ttlMs, retryTimeoutMs);
}

Result MmcMetaManager::SoftPinDec(const std::vector<std::string> &keys, std::vector<Result> &results,
                                  uint64_t requestId, uint64_t ttlMs, uint32_t retryTimeoutMs)
{
    return ExecuteSoftPinRequest(SOFT_PIN_DEC, keys, results, requestId, ttlMs, retryTimeoutMs);
}

Result MmcMetaManager::ApplySoftPinToObject(const MmcMemObjMetaPtr &objMeta, bool add,
                                            const MmcBlobFilterPtr &readableMemory, uint64_t ttlMs)
{
    std::lock_guard<std::mutex> guard(objMeta->Mutex());
    if (!add) {
        return objMeta->DecSoftPinRef(SoftPinNowMs()) ? MMC_OK : MMC_UNMATCHED_STATE;
    }
    const auto blobs = objMeta->GetBlobs(readableMemory);
    const bool hasAvailableReplica = std::any_of(blobs.begin(), blobs.end(), [this](const MmcMemBlobPtr &blob) {
        return blob != nullptr && (globalAllocator_ == nullptr || !globalAllocator_->IsUnavailable(blob->Rank()));
    });
    if (!hasAvailableReplica) {
        return MMC_UNMATCHED_STATE;
    }
    return objMeta->AddSoftPinRef(SoftPinNowMs(), ttlMs);
}

Result MmcMetaManager::ApplySoftPinBatch(SoftPinOp op, const std::vector<std::string> &keys,
                                         std::vector<Result> &results, uint64_t ttlMs)
{
    const bool add = op == SOFT_PIN_ADD;
    MmcBlobFilterPtr readableMemory;
    if (add) {
        readableMemory = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, MEDIA_SSD, READABLE, true);
        if (readableMemory == nullptr) {
            results.assign(keys.size(), MMC_MALLOC_FAILED);
            return MMC_OK;
        }
    }
    auto update = [this, add, &readableMemory, ttlMs](const MmcMemObjMetaPtr &objMeta) -> Result {
        return ApplySoftPinToObject(objMeta, add, readableMemory, ttlMs);
    };
    results.clear();
    results.reserve(keys.size());
    for (const auto &key : keys) {
        MmcMemObjMetaPtr objMeta;
        const auto ret = metaContainer_->Get(key, objMeta);
        results.push_back(ret == MMC_OK && objMeta != nullptr
                              ? metaContainer_->UpdateIfMatch(key, objMeta, update, add, add)
                              : MMC_OBJECT_NOT_EXISTS);
    }
    return MMC_OK;
}

void MmcMetaManager::PruneSoftPinCacheLocked(uint64_t nowMs)
{
    auto it = softPinCacheOrder_.begin();
    while (it != softPinCacheOrder_.end() && it->first <= nowMs) {
        auto entry = softPinCache_.find(it->second);
        softPinStoredResults_ -= entry->second.results.size();
        softPinCache_.erase(entry);
        it = softPinCacheOrder_.erase(it);
    }
}

Result MmcMetaManager::ReplaySoftPinCacheEntry(const SoftPinCacheEntry &entry, SoftPinOp op, uint64_t ttlMs,
                                               size_t keyCount, uint64_t hash, std::vector<Result> &results)
{
    if (op != entry.op || ttlMs != entry.ttlMs || keyCount != entry.keyCount || hash != entry.keysHash) {
        return MMC_INVALID_PARAM;
    }
    if (entry.results.empty()) {
        results.assign(entry.keyCount, entry.uniformResult);
    } else {
        results = entry.results;
    }
    return entry.ret;
}

void MmcMetaManager::StoreSoftPinCacheEntryLocked(uint64_t requestId, SoftPinOp op, uint64_t hash, uint64_t ttlMs,
                                                  uint32_t retryTimeoutMs, const std::vector<Result> &results,
                                                  Result ret)
{
    const Result first = results.empty() ? MMC_OK : results.front();
    const bool uniform = std::all_of(results.begin(), results.end(), [first](Result value) { return value == first; });
    softPinCache_.emplace(requestId, SoftPinCacheEntry{op, hash, ttlMs, results.size(), first,
                                                       uniform ? std::vector<Result>{} : results, ret});
    softPinStoredResults_ += uniform ? 0 : results.size();
    // Short budgets cover only quick failures like disconnects. Longer ones cover an additional full RPC timeout.
    const auto retryMs = std::min<uint32_t>(retryTimeoutMs, MAX_RETRY_MS);
    const auto window = retryMs + kSoftPinTransitMarginMs + (retryMs < kSoftPinRpcTimeoutMs ? 0 : kSoftPinRpcTimeoutMs);
    softPinCacheOrder_.emplace(SoftPinNowMs() + window, requestId);
}

Result MmcMetaManager::ExecuteSoftPinRequest(SoftPinOp op, const std::vector<std::string> &keys,
                                             std::vector<Result> &results, uint64_t requestId, uint64_t ttlMs,
                                             uint32_t retryTimeoutMs)
{
    results.clear();
    MMC_VALIDATE_RETURN(BatchSoftPinRequest::ValidKeys(keys), "Invalid soft pin batch", MMC_INVALID_PARAM);
    if (requestId == 0) {
        return ApplySoftPinBatch(op, keys, results, ttlMs);
    }
    const uint64_t hash = HashKeys(keys);
    // Serialize lookup, mutation and publication so concurrent retries observe the same outcome.
    std::lock_guard<std::mutex> guard(softPinCacheMutex_);
    PruneSoftPinCacheLocked(SoftPinNowMs());
    auto it = softPinCache_.find(requestId);
    if (it != softPinCache_.end()) {
        return ReplaySoftPinCacheEntry(it->second, op, ttlMs, keys.size(), hash, results);
    }
    // Reserve worst-case mixed result space before mutation. Empty and single-key batches need no quota.
    if (softPinCache_.size() >= kSoftPinRequestCacheCapacity ||
        (keys.size() > 1 && keys.size() > kSoftPinCacheMaxStoredResults - softPinStoredResults_)) {
        MMC_LOG_WARN("SoftPin idempotency cache full (" << softPinCache_.size() << "/" << kSoftPinRequestCacheCapacity
                                                        << "), rejecting requestId=" << requestId);
        results.assign(keys.size(), MMC_EXCEED_CAPACITY);
        return MMC_EXCEED_CAPACITY;
    }
    const Result ret = ApplySoftPinBatch(op, keys, results, ttlMs);
    StoreSoftPinCacheEntryLocked(requestId, op, hash, ttlMs, retryTimeoutMs, results, ret);
    return ret;
}

Result MmcMetaManager::Mount(const MmcLocation &loc, const MmcLocalMemlInitInfo &localMemInitInfo,
                             std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList, bool enableMaxValueMode,
                             const SessionRebuildHints &sessionIds)
{
    Result ret = MountAllocatorOnly(loc, localMemInitInfo, blobList, enableMaxValueMode);
    if (ret != MMC_OK) {
        return ret;
    }
    if (!blobList.empty()) {
        ret = RebuildMeta(blobList, sessionIds);
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("rebuild meta failed, loc rank: " << loc.rank_ << " mediaType_: " << loc.mediaType_);
            return ret;
        }
    }
    // Restore rank availability only after rebuild succeeds. On failure await registration or ClearResource unmount.
    globalAllocator_->ClearUnavailable(loc.rank_);
    return MMC_OK;
}

Result MmcMetaManager::MountAllocatorOnly(const MmcLocation &loc, const MmcLocalMemlInitInfo &localMemInitInfo,
                                          std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                          bool enableMaxValueMode)
{
    Result ret = globalAllocator_->Mount(loc, localMemInitInfo, enableMaxValueMode);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("allocator mount failed, loc rank: " << loc.rank_ << " mediaType_: " << loc.mediaType_);
        return ret;
    }

    if (blobList.empty()) {
        // Empty batches start only the allocator. Mount enables the rank after storage mode selection.
        return globalAllocator_->Start(loc);
    }
    ret = globalAllocator_->BuildFromBlobs(loc, blobList);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("build from blobs failed, loc rank: " << loc.rank_ << " mediaType_: " << loc.mediaType_);
        return ret;
    }
    // Mount calls RebuildMeta centrally so a failed rebuild cannot expose an allocator without metadata.
    return MMC_OK;
}

bool MmcMetaManager::ShouldRestoreSessions(const StorageOptions &storageOptions) const
{
    // A storage rank reports its mode before Mount publishes it. A memory-only rank can reconnect first.
    return storageOptions.storageEnabled
               ? storageOptions.ssdMetadataSeparated
               : !ssdMetadataSeparationResolved_.load(std::memory_order_acquire) || IsSsdMetadataSeparated();
}

Result MmcMetaManager::ValidateAndFilterMountRequest(const std::vector<MmcLocation> &locs,
                                                     const std::vector<MmcLocalMemlInitInfo> &localMemInitInfos,
                                                     std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                                     const StorageOptions &storageOptions)
{
    if (locs.size() != localMemInitInfos.size()) {
        MMC_LOG_ERROR("Mount: loc size:" << locs.size() << " != localMemInitInfo size:" << localMemInitInfos.size());
        return MMC_INVALID_PARAM;
    }
    if (locs.empty() && !blobList.empty()) {
        // Reject blobList without allocator media to avoid orphan metadata that medium-based cleanup cannot reach.
        MMC_LOG_ERROR("Mount rejected: empty locs with non-empty blobList, blobNum:" << blobList.size());
        return MMC_INVALID_PARAM;
    }
    if (storageOptions.storageEnabled && storageOptions.ssdMetadataSeparated) {
        // separated 模式只重建内存层元数据，SSD 文件及其生命周期由 UBSIO 管理。
        blobList.erase(std::remove_if(blobList.begin(), blobList.end(),
                                      [](const auto &entry) {
                                          return static_cast<MediaType>(entry.second.mediaType_) == MEDIA_SSD;
                                      }),
                       blobList.end());
    }
    return MMC_OK;
}

Result MmcMetaManager::MountLocsAndRebuildMeta(const std::vector<MmcLocation> &locs,
                                               const std::vector<MmcLocalMemlInitInfo> &localMemInitInfos,
                                               std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                               bool enableMaxValueMode, const SessionRebuildHints &sessionIds,
                                               bool &metaRebuilt, uint32_t &mountedCount)
{
    Result ret = MMC_OK;
    uint32_t i = 0;
    for (; i < locs.size(); i++) {
        ret = MountAllocatorOnly(locs[i], localMemInitInfos[i], blobList, enableMaxValueMode);
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("Mount failed ret:" << ret << " loc rank:" << locs[i].rank_
                                              << " mediaType_: " << locs[i].mediaType_);
            break;
        }
    }
    mountedCount = i;
    if (ret == MMC_OK && !locs.empty() && !blobList.empty()) {
        // Rebuild once by descriptor rank and medium. Per-location rebuilds duplicate work and leave stale blobs.
        metaRebuilt = true;
        ret = RebuildMeta(blobList, sessionIds);
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("rebuild meta failed, loc rank: " << locs.front().rank_ << ", locNum:" << locs.size());
        }
    }
    // Mount enables the rank only after storage mode selection succeeds.
    return ret;
}

Result MmcMetaManager::ResolveStorageModeOnMount(const std::vector<MmcLocation> &locs,
                                                 const StorageOptions &storageOptions)
{
    // Atomically establish separate mode on first successful storage mount. BmRegister prechecks cannot settle conflicts.
    std::lock_guard<std::mutex> guard(ssdMutex_);
    if (ssdMetadataSeparationResolved_.load(std::memory_order_acquire) &&
        ssdMetadataSeparated_.load(std::memory_order_acquire) != storageOptions.ssdMetadataSeparated) {
        MMC_LOG_ERROR("Conflicting SSD metadata separation mode, current="
                      << ssdMetadataSeparated_.load(std::memory_order_acquire)
                      << ", reported=" << storageOptions.ssdMetadataSeparated << ", rank=" << locs.front().rank_);
        return MMC_INVALID_PARAM;
    }
    ssdMetadataSeparated_.store(storageOptions.ssdMetadataSeparated, std::memory_order_release);
    ssdMetadataSeparationResolved_.store(true, std::memory_order_release);
    storageRanks_.insert_or_assign(locs.front().rank_, storageOptions.slot);
    MMC_LOG_TRACE("Storage enabled for rank=" << locs.front().rank_
                                              << ", separated=" << storageOptions.ssdMetadataSeparated);
    return MMC_OK;
}

void MmcMetaManager::RollbackFailedMount(const std::vector<MmcLocation> &locs,
                                         const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                         uint32_t mountedCount, bool metaRebuilt)
{
    MMC_LOG_WARN("Unable to mount locs partially, unmounting mounted locs...");
    // A rejected mode or failed rebuild may already have inserted SSD blobs in combined mode.
    // SSD lacks allocator segments and locs, so per-location Unmount misses it. Clean it explicitly here.
    const bool hasSsdDescs = std::any_of(blobList.begin(), blobList.end(), [](const auto &entry) {
        return static_cast<MediaType>(entry.second.mediaType_) == MEDIA_SSD;
    });
    if (metaRebuilt && hasSsdDescs) {
        (void)RemoveBlobs(locs.front().rank_, MEDIA_SSD);
    }
    for (uint32_t idx = mountedCount; idx > 0; idx--) {
        auto unmountRet = Unmount(locs[idx - 1]);
        if (unmountRet != MMC_OK) {
            MMC_LOG_ERROR("Unmount failed ret:" << unmountRet << " loc rank:" << locs[idx - 1].rank_
                                                << " mediaType_: " << locs[idx - 1].mediaType_);
        }
    }
}

Result MmcMetaManager::Mount(const std::vector<MmcLocation> &locs,
                             const std::vector<MmcLocalMemlInitInfo> &localMemInitInfos,
                             std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                             const StorageOptions &storageOptions, bool enableMaxValueMode,
                             const SessionRebuildHints &sessionIds)
{
    Result ret = ValidateAndFilterMountRequest(locs, localMemInitInfos, blobList, storageOptions);
    if (ret != MMC_OK) {
        return ret;
    }
    const bool keepSessions = ShouldRestoreSessions(storageOptions);
    const SessionRebuildHints emptySessions;
    const auto &rebuildSessions = keepSessions ? sessionIds : emptySessions;
    bool metaRebuilt = false;
    uint32_t mountedCount = 0;
    ret = MountLocsAndRebuildMeta(locs, localMemInitInfos, blobList, enableMaxValueMode, rebuildSessions, metaRebuilt,
                                  mountedCount);
    if (ret == MMC_OK && storageOptions.storageEnabled && !locs.empty()) {
        ret = ResolveStorageModeOnMount(locs, storageOptions);
    }
    if (ret != MMC_OK) {
        RollbackFailedMount(locs, blobList, mountedCount, metaRebuilt);
        return ret;
    }
    // Wait for rebuild and mode selection before exposing a rank to avoid partial mounts during rollback.
    for (const MmcLocation &mountedLoc : locs) {
        globalAllocator_->ClearUnavailable(mountedLoc.rank_);
    }
    return MMC_OK;
}

MmcMemObjMetaPtr MmcMetaManager::NewMemObjMeta(const std::string &key, const std::string &sessionId)
{
    auto objMeta = MmcMakeRef<MmcMemObjMeta>();
    if (objMeta != nullptr) {
        objMeta->SetRankBlobIndex(&blobIndex_);
        objMeta->SetKey(key);
        if (!sessionId.empty() && IsSsdMetadataSeparated()) {
            objMeta->SetSessionId(sessionId);
        }
    }
    return objMeta;
}

bool MmcMetaManager::MergeRebuiltBlob(const std::string &key, const MmcMemBlobPtr &blobPtr)
{
    // Merge under the container lock. An empty object could otherwise disappear between Get and object locking,
    // leaking inaccessible blobs and space. MutateIfPresent locks shard then object to close that gap.
    return metaContainer_->MutateIfPresent(key, [this, &blobPtr](MmcMemObjMetaPtr &objMeta) {
        std::lock_guard<std::mutex> guard(objMeta->Mutex());
        if (objMeta->AddBlob(blobPtr) != MMC_OK) {
            globalAllocator_->Free(blobPtr);
        }
    }) == MMC_OK;
}

Result MmcMetaManager::RebuildBlob(const std::string &key, const MmcMemBlobDesc &desc,
                                   const SessionRebuildHints &sessionIds)
{
    BlobState state = (desc.state_ == NONE ? READABLE : desc.state_);
    MmcMemBlobPtr blobPtr =
        MmcMakeRef<MmcMemBlob>(desc.rank_, desc.gva_, desc.size_, static_cast<MediaType>(desc.mediaType_), state,
                               desc.allocSize_, defaultTtlMs_.load(std::memory_order_relaxed));
    if (blobPtr == nullptr) {
        MMC_LOG_ERROR("Failed to create blob while rebuilding meta, key: " << key);
        return MMC_MALLOC_FAILED;
    }
    if (MergeRebuiltBlob(key, blobPtr)) {
        return MMC_OK;
    }
    MmcMemObjMetaPtr newMeta = NewMemObjMeta(key);
    if (newMeta != nullptr) {
        const auto session = sessionIds.find(key);
        if (session != sessionIds.end()) {
            newMeta->SetSessionId(session->second);
        }
        auto ret = newMeta->AddBlob(blobPtr, false); // Set attachToIndex=false and link after publication. See AttachLinkedBlobs.
        if (ret != MMC_OK) {
            globalAllocator_->Free(blobPtr);
            MMC_LOG_ERROR("Failed to add blob while rebuilding meta, key: " << key << ", ret: " << ret);
            return ret;
        }
        ret = metaContainer_->Insert(newMeta->Key(), newMeta);
        if (ret == MMC_OK) {
            ret = newMeta->AttachLinkedBlobs();
            if (ret != MMC_OK) {
                (void)metaContainer_->EraseIfMatch(newMeta->Key(), newMeta);
                globalAllocator_->Free(blobPtr);
                return ret;
            }
            if (TreeEvictionEnabled()) {
                (void)metaContainer_->MarkEvictionReadyIfMatch(newMeta->Key(), newMeta);
            }
            return MMC_OK;
        }
        // Inserting a competition failed: first unify the entry and exit to remove the blob (release the reverse index and blob->owner both-directionally).
        // Allows newMeta to normalise, blobPtr to keep unconnected in order to follow the lower merge path
        {
            std::unique_lock<std::mutex> detachGuard(newMeta->Mutex());
            newMeta->DetachBlobs(nullptr);
        }
    }
    if (!MergeRebuiltBlob(key, blobPtr)) {
        globalAllocator_->Free(blobPtr);
    }
    return MMC_OK;
}

Result MmcMetaManager::RebuildMeta(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                   const SessionRebuildHints &sessionIds)
{
    // Rebuild and disconnect cleanup share shardLruThreadPool_. Full utilization delays cleanup without deadlock.
    const uint32_t shardCount = metaContainer_ == nullptr ? 1U : metaContainer_->ShardCount();
    if (blobList.size() < kRebuildMetaParallelMinEntries || shardCount < 2 || shardLruThreadPool_ == nullptr) {
        return RebuildMetaSerial(blobList, sessionIds);
    }
    std::vector<std::vector<size_t>> shardBuckets(shardCount);
    for (size_t index = 0; index < blobList.size(); index++) {
        const size_t shardIndex = metaContainer_->ShardIndexOf(blobList[index].first);
        if (shardIndex >= shardCount) {
            return RebuildMetaSerial(blobList, sessionIds);
        }
        shardBuckets[shardIndex].push_back(index);
    }
    return RunShardRebuildInParallel(blobList, shardBuckets, sessionIds);
}

namespace {
// Use RAII to finish tasks capturing stack references before exception unwinding destroys their frame.
class ShardTaskJoinGuard {
public:
    explicit ShardTaskJoinGuard(std::vector<std::pair<size_t, std::future<Result>>> &futures) : joined_(futures) {}

    ~ShardTaskJoinGuard()
    {
        for (auto &entry : joined_) {
            if (entry.second.valid()) {
                entry.second.wait(); // wait does not throw. Skip futures invalidated by get.
            }
        }
    }

private:
    std::vector<std::pair<size_t, std::future<Result>>> &joined_;
};
} // namespace

void MmcMetaManager::HarvestShardFutures(std::vector<std::pair<size_t, std::future<Result>>> &futures,
                                         std::vector<Result> &shardResults)
{
    for (auto &entry : futures) {
        try {
            (void)entry.second.get();
        } catch (const std::exception &e) {
            MMC_LOG_WARN("RebuildMeta future get failed, shard=" << entry.first << ": " << e.what());
            shardResults[entry.first] = MMC_ERROR;
        } catch (...) {
            shardResults[entry.first] = MMC_ERROR;
        }
    }
}

Result MmcMetaManager::RunShardRebuildInParallel(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                                 const std::vector<std::vector<size_t>> &shardBuckets,
                                                 const SessionRebuildHints &sessionIds)
{
    std::vector<Result> shardResults(shardBuckets.size(), MMC_OK);
    // Pair shard IDs with futures for HarvestShardFutures errors. RAII prevents use after free on unwind.
    std::vector<std::pair<size_t, std::future<Result>>> futures;
    futures.reserve(shardBuckets.size());
    ShardTaskJoinGuard joinGuard(futures);
    for (size_t shard = 0; shard < shardBuckets.size(); shard++) {
        if (shardBuckets[shard].empty()) {
            continue;
        }
        auto future = shardLruThreadPool_->Enqueue(
            [this, &blobList, &shardBuckets, &shardResults, &sessionIds, shard]() -> Result {
                try {
                    shardResults[shard] = RebuildMetaShard(blobList, shardBuckets[shard], sessionIds);
                } catch (const std::exception &e) {
                    MMC_LOG_WARN("RebuildMeta shard task failed: " << e.what());
                    shardResults[shard] = MMC_ERROR;
                } catch (...) {
                    shardResults[shard] = MMC_ERROR;
                }
                return shardResults[shard];
            });
        if (!future.valid()) {
            // If Enqueue returns an invalid future after pool stop, run this shard on the calling thread.
            shardResults[shard] = RebuildMetaShard(blobList, shardBuckets[shard], sessionIds);
            continue;
        }
        futures.emplace_back(shard, std::move(future));
    }
    HarvestShardFutures(futures, shardResults);
    for (const Result shardResult : shardResults) {
        if (shardResult != MMC_OK) {
            return shardResult;
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::RebuildMetaSerial(const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                         const SessionRebuildHints &sessionIds)
{
    std::vector<size_t> indices(blobList.size());
    std::iota(indices.begin(), indices.end(), 0);
    return RebuildMetaShard(blobList, indices, sessionIds);
}

Result MmcMetaManager::RebuildMetaShard(const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                        const std::vector<size_t> &indices, const SessionRebuildHints &sessionIds)
{
    for (const size_t index : indices) {
        const auto &[key, desc] = blobList[index];
        const Result ret = RebuildBlob(key, desc, sessionIds);
        if (ret != MMC_OK) {
            return ret;
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::RemoveBlobs(uint32_t rank, MediaType mediaType)
{
    // 该 (rank, media) 已无任何已分配 blob 时直接返回：EraseIf 是全表扫描，
    // 0G/空 rank 断链不应为此付出秒级开销。SSD 不走 allocator，由 CleanSsdBlobs 自己短路。
    if (mediaType != MEDIA_SSD && !globalAllocator_->HasAllocatedBlobs(rank, mediaType)) {
        MMC_LOG_DEBUG("RemoveBlobs skip, rank=" << rank << " media=" << static_cast<int>(mediaType)
                                                << " has no allocated blob");
        return MMC_OK;
    }
    MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(rank, mediaType, NONE);
    if (filter == nullptr) {
        MMC_LOG_ERROR("Failed to create blob filter for rank=" << rank << ", media=" << static_cast<int>(mediaType));
        return MMC_MALLOC_FAILED;
    }

    std::atomic<uint64_t> freedBlobs{0};
    std::atomic<uint64_t> erasedKeys{0};

    // Along (rank, media) the reverse index chain strip, cost O (the rank number of blobs), no more EraseIf full table scan
    DrainRankBlobIndex(rank, mediaType, filter, true, freedBlobs, erasedKeys);

    // Scanning without a full surface: rank is not available with the sign at the dry entrance - the new Alloc entrance is refused and rolls back before the channel Alloc is released.
    // If there are still very few blobs that have crossed the release check, retest the index (O (the runk blob)) instead of O (full table).
    constexpr uint32_t kResidualRetryTimes = 100;
    constexpr auto kResidualRetryInterval = std::chrono::milliseconds(10);
    if (mediaType != MEDIA_SSD) {
        for (uint32_t i = 0; i < kResidualRetryTimes && globalAllocator_->HasAllocatedBlobs(rank, mediaType); ++i) {
            std::this_thread::sleep_for(kResidualRetryInterval);
            DrainRankBlobIndex(rank, mediaType, filter, true, freedBlobs, erasedKeys);
        }
        if (globalAllocator_->HasAllocatedBlobs(rank, mediaType)) {
            MMC_LOG_ERROR("RemoveBlobs: residual allocator space after drain, rank="
                          << rank << ", media=" << static_cast<int>(mediaType)
                          << ", in-flight alloc should have been rejected; no full scan performed");
        }
    }

    KvEventCleared(rank, mediaType);
    MMC_LOG_TRACE("Remove blobs for rank=" << rank << ", media=" << static_cast<int>(mediaType) << " done, freedBlobs="
                                           << freedBlobs.load() << ", erasedKeys=" << erasedKeys.load());
    return MMC_OK;
}

void MmcMetaManager::DrainOneBlobOwner(
    const MmcMemObjMetaPtr &owner, const MmcBlobFilterPtr &filter, bool returnSpace,
    std::atomic<uint64_t> &handledBlobs, std::vector<std::pair<std::string, MmcMemObjMetaPtr>> &emptyKeys)
{
    std::unique_lock<std::mutex> guard(owner->Mutex());
    // The recognition has been completed within the loc lock.DetachBlobs Inside Unhook is waiting no-op；
    // If the other routes have been removed, we'll take them to the empty assembly, and they won't be released again.
    std::vector<MmcMemBlobPtr> detached = owner->DetachBlobs(filter);
    const bool metaEmpty = (owner->NumBlobs() == 0);
    const std::string key = owner->Key();
    guard.unlock();

    if (!detached.empty()) {
        handledBlobs += detached.size();
        if (returnSpace) {
            owner->FinalizeBlobs(key, globalAllocator_, detached, false);
        } else {
            // For a dead node, ForceUnmount releases the whole segment. Skip state changes, backup removal, and allocator release.
            detached.clear();
        }
    }
    if (metaEmpty && !key.empty()) {
        emptyKeys.emplace_back(key, owner);
    }
}

void MmcMetaManager::FlushEmptyMetaKeys(std::vector<std::pair<std::string, MmcMemObjMetaPtr>> &emptyKeys,
                                        std::atomic<uint64_t> &erasedKeys)
{
    if (emptyKeys.empty()) {
        return;
    }
    // The word follows the shard->obj locking order of the object, which corresponds to the EraseIf inside the container; the writing lock is emptied twice.
    // Avoid newly mounted blobs for the window period to be deleted
    const auto isEmpty = [](const MmcMemObjMetaPtr &current) -> bool {
        if (current == nullptr) {
            return true;
        }
        std::unique_lock<std::mutex> innerGuard(current->Mutex());
        return current->NumBlobs() == 0;
    };
    std::vector<std::string> keys;
    keys.reserve(emptyKeys.size());
    for (const auto &entry : emptyKeys) {
        keys.push_back(entry.first);
    }
    erasedKeys += metaContainer_->EraseIfEmptyBatch(keys, isEmpty);
    for (const auto &entry : emptyKeys) {
        MmcMemObjMetaPtr current;
        if (metaContainer_->Get(entry.first, current) != MMC_OK || current.Get() != entry.second.Get()) {
            RemovePrefixNodeIfMatch(entry.first, entry.second);
        }
    }
    emptyKeys.clear();
}

void MmcMetaManager::DrainRankBlobIndex(uint32_t rank, MediaType mediaType, const MmcBlobFilterPtr &filter,
                                        bool returnSpace, std::atomic<uint64_t> &handledBlobs,
                                        std::atomic<uint64_t> &erasedKeys)
{
    // Batch recognition + batch removal of empty shell: original realization of PeekHead / Unhook (loc lock) + once EraseIfEmpty
    // (Container writing locks), 25k blob, or 25k sub-container writing locks. Replace with chunk one-time loc locks to remove empty casings by batch.
    constexpr size_t kDrainChunkSize = 1024;
    std::vector<MmcMemBlobPtr> blobs;
    std::vector<MmcMemObjMetaPtr> owners;
    std::vector<std::pair<std::string, MmcMemObjMetaPtr>> emptyKeys;
    blobs.reserve(kDrainChunkSize);
    owners.reserve(kDrainChunkSize);
    emptyKeys.reserve(kDrainChunkSize);

    while (true) {
        const size_t claimed = blobIndex_.DetachChunk(rank, mediaType, kDrainChunkSize, blobs, owners);
        if (claimed == 0) {
            break;
        }
        for (size_t i = 0; i < claimed; ++i) {
            if (owners[i] == nullptr) {
                // Defensive: blob on the chain will have an owner to quote, a nududity indicates that the chain's restraints are broken, and the remnants are scanned.
                MMC_LOG_ERROR("DrainRankBlobIndex: linked blob has null owner, rank=" << rank);
                continue;
            }
            DrainOneBlobOwner(owners[i], filter, returnSpace, handledBlobs, emptyKeys);
            if (emptyKeys.size() >= kDrainChunkSize) {
                FlushEmptyMetaKeys(emptyKeys, erasedKeys);
            }
        }
        FlushEmptyMetaKeys(emptyKeys, erasedKeys);
    }
    FlushEmptyMetaKeys(emptyKeys, erasedKeys);
}

void MmcMetaManager::RemoveBlobsScanFallback(const MmcBlobFilterPtr &filter, std::atomic<uint64_t> &freedBlobs,
                                             std::atomic<uint64_t> &erasedKeys)
{
    auto matchFunc = [this, &filter, &freedBlobs, &erasedKeys](std::string_view key,
                                                               const MmcMemObjMetaPtr &objMeta) -> bool {
        if (objMeta == nullptr) {
            MMC_LOG_ERROR("objMeta is null for key:" << key);
            return false;
        }
        std::unique_lock<std::mutex> guard(objMeta->Mutex());
        auto blobs = objMeta->DetachBlobs(filter);
        guard.unlock();
        objMeta->FinalizeBlobs(std::string(key), globalAllocator_, blobs, false);
        guard.lock();
        freedBlobs += blobs.size();
        const bool shouldErase = (objMeta->NumBlobs() == 0);
        if (shouldErase) {
            ++erasedKeys;
            RemovePrefixNodeIfMatch(std::string(key), objMeta);
        }
        return shouldErase;
    };

    TP_TRACE_BEGIN(TP_MMC_META_REMOVE_BLOBS);
    metaContainer_->EraseIf(matchFunc);
    TP_TRACE_END(TP_MMC_META_REMOVE_BLOBS, MMC_OK);
}

Result MmcMetaManager::RemoveBlobsForDeadRank(uint32_t rank, MediaType mediaType)
{
    if (mediaType != MEDIA_SSD && !globalAllocator_->HasAllocatedBlobs(rank, mediaType)) {
        MMC_LOG_DEBUG("RemoveBlobsForDeadRank skip, rank=" << rank);
        return MMC_OK;
    }
    MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(rank, mediaType, NONE);
    if (filter == nullptr) {
        MMC_LOG_ERROR("Failed to create blob filter for rank=" << rank << ", media=" << static_cast<int>(mediaType));
        return MMC_MALLOC_FAILED;
    }

    std::atomic<uint64_t> droppedBlobs{0};
    std::atomic<uint64_t> erasedKeys{0};

    // Same strategy as normal break-up clean-up: go ahead (rank, media) reverse index chain drain, cost O (the rank number of blobs).
    // Death node does not migrate to the status machine, does not remove backups, does not return the partitioner (the whole section is discarded with ForceUnmount), guaranteed by returnSpace = false
    DrainRankBlobIndex(rank, mediaType, filter, false, droppedBlobs, erasedKeys);

    // If there are any residuals (and post them over-checked), then there will be no more than the following: no more than an index chain of dead nodes; and if there are any residuals (and post them over-checked), there will be no more than one person in the world.
    // Do a border retest on the index. Residual space follows ForceUnmount discards and does not leak to the next Mount.
    constexpr uint32_t kDeadResidueRetryTimes = 100;
    constexpr auto kDeadResidueRetryInterval = std::chrono::milliseconds(10);
    for (uint32_t i = 0; i < kDeadResidueRetryTimes && blobIndex_.Count(rank, mediaType) != 0; ++i) {
        std::this_thread::sleep_for(kDeadResidueRetryInterval);
        DrainRankBlobIndex(rank, mediaType, filter, false, droppedBlobs, erasedKeys);
    }
    const uint64_t drainResidue = blobIndex_.Count(rank, mediaType);
    if (drainResidue != 0) {
        MMC_LOG_ERROR("RemoveBlobsForDeadRank: index residue after drain, rank="
                      << rank << ", media=" << static_cast<int>(mediaType) << ", residue=" << drainResidue
                      << "; space will be discarded by ForceUnmount, no full scan performed");
    }

    KvEventCleared(rank, mediaType);
    MMC_LOG_TRACE("Remove blobs for dead rank=" << rank << ", media=" << static_cast<int>(mediaType)
                                                << " done, droppedBlobs=" << droppedBlobs.load()
                                                << ", erasedKeys=" << erasedKeys.load());
    return MMC_OK;
}

Result MmcMetaManager::Unmount(const MmcLocation &loc, bool deadRank)
{
    // Unreadable: Alloc arrived thereafter denied at the entrance, distributed unpublished inbound Alloc
    // Checks and rolls back and forth before posting, ensuring that no new blobs will be posted on the index at the end of the dry.
    const bool markedByThis = globalAllocator_->MarkUnavailable(loc.rank_);
    Result ret = globalAllocator_->Stop(loc);
    if (ret != MMC_OK) {
        // Restor this tag when stop failed (e. g. target medium not mounted) to avoid being wrongly shielded from the same runk other media
        if (markedByThis) {
            globalAllocator_->ClearUnavailable(loc.rank_);
        }
        return ret;
    }
    ret = deadRank ? RemoveBlobsForDeadRank(loc.rank_, loc.mediaType_) : RemoveBlobs(loc.rank_, loc.mediaType_);
    const Result removeBlobsRet = ret;
    if (removeBlobsRet != MMC_OK) {
        MMC_LOG_ERROR("Remove blobs failed for loc " << loc << ", ret=" << removeBlobsRet);
    }
    const uint64_t indexResidue = blobIndex_.Count(loc.rank_, loc.mediaType_);
    if (indexResidue != 0) {
        MMC_LOG_ERROR("Rank blob index residue after RemoveBlobs, loc " << loc << ", residue=" << indexResidue);
    }
    ret = deadRank ? globalAllocator_->ForceUnmount(loc) : globalAllocator_->Unmount(loc);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("global allocator unmount failed for loc " << loc << ", ret=" << ret);
        return ret;
    }
    if (removeBlobsRet != MMC_OK) {
        return removeBlobsRet;
    }
    std::lock_guard<std::mutex> guard(ssdMutex_);
    storageRanks_.erase(loc.rank_);
    return MMC_OK;
}

Result MmcMetaManager::EraseAllForReset()
{
    // Full invalidation drops blob references with the container as for dead ranks.
    // Skip per-key FinalizeBlobs, backup removal and KV events. Demotion will ForceUnmount
    // all allocators and the new leader handles replay.
    TP_TRACE_BEGIN(TP_MMC_META_ERASE_ALL_RESET);
    Result ret = metaContainer_->EraseAll([](std::string_view, const MmcMemObjMetaPtr &) {});
    if (ret == MMC_OK) {
        // After container cleanup, indexed blobs still hold strong owner references. Clear the index
        // to break metadata cycles and prevent stale entries draining after registration.
        blobIndex_.Clear();
        std::lock_guard<std::mutex> cacheLock(softPinCacheMutex_);
        softPinCache_.clear();
        softPinCacheOrder_.clear();
        softPinStoredResults_ = 0;
    }
    TP_TRACE_END(TP_MMC_META_ERASE_ALL_RESET, ret);
    return ret;
}

Result MmcMetaManager::GetRandomStorageRank(uint32_t preferredRank, uint32_t &storageRank) const noexcept
{
    if (!IsSsdMetadataSeparated()) {
        return MMC_INVALID_PARAM;
    }
    std::lock_guard<std::mutex> guard(ssdMutex_);
    if (storageRanks_.empty()) {
        return MMC_SSD_NOT_AVAILABLE;
    }
    const auto preferred = storageRanks_.find(preferredRank);
    if (preferred != storageRanks_.end()) {
        storageRank = preferred->first;
        return MMC_OK;
    }

    std::uniform_int_distribution<size_t> distribution(0, storageRanks_.size() - 1U);
    storageRank = std::next(storageRanks_.cbegin(), distribution(g_storageRankRng))->first;
    return MMC_OK;
}

static Result DecodeStorageStat(BatchStorageStatResponse &response, size_t count, std::vector<Result> &results,
                                std::vector<StorageObjectInfo> &infos)
{
    if (response.msgId != LM_BATCH_STORAGE_STAT_RESP || response.results_.size() != count ||
        response.sizes_.size() != count || response.sessionIds_.size() != count) {
        MMC_LOG_ERROR("Storage object response shape mismatch, count:" << count << ".");
        return MMC_ERROR;
    }
    results = std::move(response.results_);
    for (size_t index = 0; index < count; ++index) {
        if (results[index] == MMC_OK) {
            infos[index] = {response.sizes_[index], std::move(response.sessionIds_[index])};
        }
    }
    return MMC_OK;
}

Result MmcMetaManager::BatchStorageStatRpc(const BatchStorageStatRequest &request, std::vector<Result> &results,
                                           std::vector<StorageObjectInfo> &infos, uint32_t requestRank,
                                           uint32_t *storageRank)
{
    const auto &keys = request.keys_;
    results.assign(keys.size(), MMC_UNMATCHED_KEY);
    infos.assign(keys.size(), {});
    if (keys.empty()) {
        return MMC_OK;
    }
    if (metaNetServer_ == nullptr) {
        return MMC_NOT_INITIALIZED;
    }

    uint32_t statRank = UINT32_MAX;
    Result ret = GetRandomStorageRank(requestRank, statRank);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("No storage-enabled rank available for batch stat, request rank=" << requestRank << ", key count="
                                                                                       << keys.size());
        return ret;
    }
    if (storageRank != nullptr) {
        *storageRank = statRank;
    }

    BatchStorageStatResponse response;
    TP_TRACE_BEGIN(TP_MMC_META_BATCH_STORAGE_STAT);
    const auto result = metaNetServer_->SyncCall(statRank, request, response, BATCH_STORAGE_STAT_RPC_TIMEOUT_SECOND);
    TP_TRACE_END(TP_MMC_META_BATCH_STORAGE_STAT, result);
    if (result != MMC_OK) {
        return result;
    }
    return DecodeStorageStat(response, keys.size(), results, infos);
}

std::vector<AllocOptions> MmcMetaManager::PrepareStorageAllocations(const std::vector<StorageObjectInfo> &infos)
{
    std::vector<AllocOptions> options;
    options.reserve(infos.size());
    std::vector<AllocOptions> sessionOptions;
    std::vector<size_t> sessionIndexes;
    for (size_t index = 0; index < infos.size(); ++index) {
        options.emplace_back(infos[index].size, kSingleBlobCount, MEDIA_DRAM, std::vector<uint32_t>{}, 0);
        if (!infos[index].sessionId.empty()) {
            sessionIndexes.push_back(index);
            sessionOptions.push_back(options.back());
            sessionOptions.back().sessionId_ = infos[index].sessionId;
        }
    }
    if (sessionOptions.empty()) {
        return options;
    }
    if (prepareStorageAllocations_) {
        prepareStorageAllocations_(sessionOptions);
    } else {
        for (auto &option : sessionOptions) {
            option.preparationResult_ = MMC_NOT_INITIALIZED;
        }
    }
    for (size_t index = 0; index < sessionIndexes.size(); ++index) {
        options[sessionIndexes[index]] = std::move(sessionOptions[index]);
    }
    return options;
}

std::vector<MmcLocation> MmcMetaManager::GetSessionAllocationLocations(uint16_t media)
{
    auto locations = GetAllocationLocations(media);
    if (!IsSsdMetadataSeparated()) {
        return locations;
    }
    std::lock_guard<std::mutex> guard(ssdMutex_);
    if (storageRanks_.empty()) {
        return locations;
    }
    locations.erase(std::remove_if(locations.begin(), locations.end(),
                                   [this](const MmcLocation &location) {
                                       return storageRanks_.find(location.rank_) == storageRanks_.end();
                                   }),
                    locations.end());
    return locations;
}

Result MmcMetaManager::BatchLookupStorage(const std::vector<std::string> &keys, std::vector<Result> &results,
                                          std::vector<uint64_t> &sizes, uint32_t requestRank)
{
    std::vector<StorageObjectInfo> infos;
    const BatchStorageStatRequest request(keys, extConfig_.prefetchEnabled);
    const auto result = BatchStorageStatRpc(request, results, infos, requestRank);
    sizes.assign(keys.size(), 0);
    if (result != MMC_OK) {
        return result;
    }
    for (size_t index = 0; index < infos.size(); ++index) {
        sizes[index] = infos[index].size;
    }
    if (!extConfig_.prefetchEnabled) {
        return MMC_OK;
    }

    std::vector<std::string> prefetchKeys;
    std::vector<uint64_t> prefetchSizes;
    std::vector<StorageObjectInfo> prefetchInfos;
    for (size_t index = 0; index < keys.size(); ++index) {
        if (results[index] == MMC_OK) {
            prefetchKeys.push_back(keys[index]);
            prefetchSizes.push_back(infos[index].size);
            prefetchInfos.push_back(std::move(infos[index]));
        }
    }
    const auto prefetchResult = AsyncPrefetchKeys(prefetchKeys, prefetchSizes, prefetchInfos);
    if (prefetchResult != MMC_OK) {
        MMC_LOG_WARN("Storage lookup prefetch submission failed, ret:" << prefetchResult << ".");
    }
    return MMC_OK;
}

Result MmcMetaManager::CleanSsdBlobs(uint32_t rank, bool deadRank)
{
    // Clears the blob in the reverse index for registered SSD rank only.
    if (!IsSsdAvailable(rank)) {
        MMC_LOG_DEBUG("CleanSsdBlobs skip, rank=" << rank << " has no SSD registered");
        return MMC_OK;
    }
    return deadRank ? RemoveBlobsForDeadRank(rank, MEDIA_SSD) : RemoveBlobs(rank, MEDIA_SSD);
}

nlohmann::json MmcMetaManager::GetAllSegmentInfo() const
{
    return globalAllocator_->GetAllSegmentInfo();
}

std::pair<uint64_t, uint64_t> MmcMetaManager::AuditRankBlobIndex()
{
    std::atomic<uint64_t> containerBlobs{0};
    std::map<std::string, MmcMemObjMetaPtr> collected; // Count done within MatchFunc, always return false without collection
    metaContainer_->IterateIf(
        [&containerBlobs](std::string_view key, const MmcMemObjMetaPtr &objMeta) -> bool {
            if (objMeta == nullptr) {
                MMC_LOG_ERROR("AuditRankBlobIndex: null objMeta for key:" << key);
                return false;
            }
            // As agreed with BuildDefragBlobIndex: Fields of meta in container reading lock must be locked with object (shard ⁇ obj locking order)
            std::lock_guard<std::mutex> objGuard(objMeta->Mutex());
            containerBlobs.fetch_add(objMeta->NumBlobs(), std::memory_order_relaxed);
            return false;
        },
        collected);
    const uint64_t indexBlobs = blobIndex_.TotalCount();
    const uint64_t containerCount = containerBlobs.load(std::memory_order_relaxed);
    if (containerCount != indexBlobs) {
        MMC_LOG_WARN("AuditRankBlobIndex mismatch, containerBlobs="
                     << containerCount << ", indexBlobs=" << indexBlobs
                     << " (transient diffs may come from not-yet-inserted temp metas)");
    }
    return {containerCount, indexBlobs};
}

Result MmcMetaManager::PrefetchKeys(const std::vector<std::string> &keys, MediaType srcMedia, MediaType dstMedia,
                                    uint32_t flags)
{
    (void)flags;
    MMC_LOG_DEBUG("PrefetchKeys called, keys size: " << keys.size());
    if (keys.empty()) {
        MMC_LOG_INFO("PrefetchKeys: keys is empty, silently passing the function");
        return MMC_OK;
    }
    if (srcMedia != MEDIA_SSD || dstMedia != MEDIA_DRAM) {
        MMC_LOG_ERROR("PrefetchKeys: only SSD->DRAM is supported currently, srcMedia: " << srcMedia
                                                                                        << ", dstMedia: " << dstMedia);
        return MMC_INVALID_PARAM;
    }
    if (!IsAnySsdEnabled()) {
        MMC_LOG_DEBUG("PrefetchKeys: no SSD enabled, skipping prefetch");
        return MMC_OK;
    }
    std::vector<MmcMemMetaDesc> objMetas;
    Result ret = GetByRank(keys, GenerateOperateId(UINT32_MAX), objMetas, {}, false);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Batch prefetch rewarm failed, key count=" << keys.size() << ", ret=" << ret);
        return ret;
    }
    return MMC_OK;
}

void MmcMetaManager::RunQueuedPrefetch(const std::vector<std::string> &keys, const std::vector<uint64_t> &sizes,
                                       const std::vector<StorageObjectInfo> &storageInfos)
{
    auto ownedKeys = std::make_shared<std::vector<std::string>>(keys);
    auto ownedMetas = std::make_shared<std::vector<MmcMemMetaDesc>>(keys.size());
    CheckAndEvict(MEDIA_DRAM, 0);
    auto context = std::make_shared<GetByRankContext>(*ownedKeys, GenerateOperateId(UINT32_MAX), *ownedMetas, sizes);
    context->storageInfos = storageInfos;
    ClassifyAndGroupMetaKeys(*context);
    Result ret = MMC_OK;
    if (IsSsdMetadataSeparated()) {
        ret = ClassifyStorageMisses(*context);
    }
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Async prefetch classification failed, key count=" << keys.size() << ", ret=" << ret);
    }
    for (auto &[rank, group] : context->rankGroups) {
        RewarmGroupContext rewarmContext{context->opRankId, context->opSeq, context->keys, context->objs,
                                         context->objMetas};
        rewarmThreadPool_->Enqueue([this, rank, &group, context, rewarmContext, ownedKeys, ownedMetas]() mutable {
            RewarmRankGroup(rank, group, rewarmContext, false);
        });
    }
}

Result MmcMetaManager::AsyncPrefetchKeys(const std::vector<std::string> &keys, const std::vector<uint64_t> &sizes,
                                         const std::vector<StorageObjectInfo> &storageInfos)
{
    if (keys.empty()) {
        MMC_LOG_INFO("AsyncPrefetchKeys: keys is empty, silently passing the function");
        return MMC_OK;
    }
    if (!IsAnySsdEnabled()) {
        MMC_LOG_DEBUG("PrefetchKeysAsync: no SSD enabled, skipping prefetch");
        return MMC_OK;
    }
    if (!sizes.empty() && keys.size() != sizes.size()) {
        MMC_LOG_WARN("Storage prefetch input size mismatch, keys=" << keys.size() << ", sizes=" << sizes.size());
        return MMC_INVALID_PARAM;
    }
    if (!storageInfos.empty() && storageInfos.size() != keys.size()) {
        MMC_LOG_ERROR("Storage prefetch metadata count mismatch, count:" << storageInfos.size() << ".");
        return MMC_INVALID_PARAM;
    }
    auto future =
        threadPool_->Enqueue([this, keys, sizes, storageInfos]() { RunQueuedPrefetch(keys, sizes, storageInfos); });
    if (!future.valid()) {
        MMC_LOG_WARN("Failed to submit storage prefetch, key count=" << keys.size());
        return MMC_ERROR;
    }
    return MMC_OK;
}

Result MmcMetaManager::EvictKeys(std::vector<std::string> keys, MediaType srcMedia, MediaType dstMedia, uint32_t flags,
                                 size_t *evictedCount)
{
    (void)flags;
    if (evictedCount != nullptr)
        *evictedCount = 0;
    MMC_LOG_DEBUG("EvictKeys called, keys size: " << keys.size());
    if (keys.empty()) {
        MMC_LOG_INFO("EvictKeys called with empty keys");
        return MMC_INVALID_PARAM;
    }
    if (srcMedia != MEDIA_DRAM || dstMedia != MEDIA_SSD) {
        MMC_LOG_ERROR("EvictKeys: only DRAM->SSD is supported currently, srcMedia: " << srcMedia
                                                                                     << ", dstMedia: " << dstMedia);
        return MMC_INVALID_PARAM;
    }
    // The container Key is string_view: convert the string held in this function to a view (life-cycle over-cover the whole call),
    // Revert string_view to re-use the EvictCallBackFunction internal after adjusting.
    std::vector<std::string_view> keyViews;
    keyViews.reserve(keys.size());
    std::unordered_set<std::string_view> seen(keys.size());
    for (const auto &key : keys) {
        if (seen.emplace(key).second)
            keyViews.emplace_back(key);
    }
    auto moveFunc = [this](std::string_view key, const MmcMemObjMetaPtr &objMeta, MediaType mediaType) -> EvictResult {
        return this->EvictCallBackFunction(std::string(key), objMeta, mediaType);
    };
    // Expulsion results are applied inside the container lock and the last blob is removed at the same time as the key is removed.
    const size_t evicted = metaContainer_->EvictDefragTargets(keyViews, moveFunc, srcMedia);
    if (evictedCount != nullptr)
        *evictedCount = evicted;
    return MMC_OK;
}

static bool IsLayerWiseReadable(const MmcMemBlobDesc &blob)
{
    return blob.mediaType_ != MEDIA_NONE && blob.mediaType_ != MEDIA_SSD && blob.state_ == READABLE;
}

Result MmcMetaManager::Query(const std::string &key, uint64_t operateId, uint32_t flags, MemObjQueryInfo &queryInfo)
{
    (void)operateId;
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        // Separated mode keeps SSD-only keys out of the container; the caller (MetaMgrProxy) owns the
        // single storage lookup so that a batch query still costs one RPC instead of one per key.
        MMC_LOG_DEBUG("Cannot find MmcMemObjMeta with key : " << key);
        return MMC_UNMATCHED_KEY;
    }

    TP_TRACE_BEGIN(TP_MMC_META_QUERY_PROMOTE_LRU);
    auto ret = PromoteOnRead(key);
    TP_TRACE_END(TP_MMC_META_QUERY_PROMOTE_LRU, ret);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("Query key: " << key << " Promote failed. ErrCode: " << ret);
        return ret;
    }

    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    std::vector<MmcMemBlobDesc> blobs;
    objMeta->GetBlobsDesc(blobs);
    queryInfo.blobs_.clear();
    queryInfo.blobs_.reserve(std::min(blobs.size(), static_cast<size_t>(MAX_BLOB_COPIES)));
    for (const auto &blob : blobs) {
        if (queryInfo.blobs_.size() >= MAX_BLOB_COPIES) {
            MMC_LOG_WARN("Query blob count reached MAX_BLOB_COPIES cap: " << MAX_BLOB_COPIES << ", truncating");
            break;
        }
        if ((flags & GET_KEY_INFO_FOR_LAYER_WISE) != 0 && !IsLayerWiseReadable(blob)) {
            MMC_LOG_DEBUG("Skip blob, key : " << key << ", blob type : " << blob.mediaType_
                                              << ", state : " << blob.state_);
            continue;
        }
        queryInfo.blobs_.push_back(blob);
    }
    queryInfo.numBlobs_ = static_cast<uint8_t>(queryInfo.blobs_.size());
    queryInfo.size_ = queryInfo.blobs_.size() == 0 ? 0 : objMeta->Size();
    queryInfo.valid_ = !queryInfo.blobs_.empty();
    return MMC_OK;
}

Result MmcMetaManager::AddLease(const std::string &key, uint64_t operateId, uint64_t leaseTtlMs,
                                MemObjQueryInfo &queryInfo)
{
    const uint64_t actualLeaseTtlMs = leaseTtlMs == 0 ? defaultTtlMs_.load(std::memory_order_relaxed) : leaseTtlMs;
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("Cannot find MmcMemObjMeta with key : " << key);
        return MMC_UNMATCHED_KEY;
    }

    TP_TRACE_BEGIN(TP_MMC_META_ADD_LEASE_PROMOTE_LRU);
    auto ret = PromoteOnRead(key);
    TP_TRACE_END(TP_MMC_META_ADD_LEASE_PROMOTE_LRU, ret);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("AddLease key: " << key << " Promote failed. ErrCode: " << ret);
        return ret;
    }

    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    std::vector<MmcMemBlobPtr> blobs = objMeta->GetBlobs();
    MmcMemBlobPtr selectedBlob = nullptr;
    ret = SelectReadableGvaBlob(blobs, selectedBlob);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("AddLease requires one readable GVA blob, optionally with one SSD blob, key:"
                      << key << ", blobNum:" << blobs.size());
        return ret;
    }

    uint32_t opRankId = GetRankIdByOperateId(operateId);
    uint32_t opSeq = GetSequenceByOperateId(operateId);
    ret = selectedBlob->ExtendLease(opRankId, opSeq, actualLeaseTtlMs);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("AddLease failed for key:" << key << ", ret:" << ret << ", leaseTtlMs:" << actualLeaseTtlMs);
        return ret;
    }

    FillSingleBlobQueryInfo(objMeta, selectedBlob, queryInfo);
    return MMC_OK;
}

Result MmcMetaManager::RemoveLease(const std::string &key, uint64_t operateId)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta == nullptr) {
        MMC_LOG_DEBUG("Cannot find MmcMemObjMeta with key : " << key);
        return MMC_UNMATCHED_KEY;
    }

    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    std::vector<MmcMemBlobPtr> blobs = objMeta->GetBlobs();
    MmcMemBlobPtr selectedBlob = nullptr;
    Result ret = SelectReadableGvaBlob(blobs, selectedBlob);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("RemoveLease requires one readable GVA blob, optionally with one SSD blob, key:"
                      << key << ", blobNum:" << blobs.size());
        return ret;
    }

    uint32_t opRankId = GetRankIdByOperateId(operateId);
    uint32_t opSeq = GetSequenceByOperateId(operateId);
    ret = selectedBlob->UpdateState(key, opRankId, opSeq, MMC_READ_FINISH);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("RemoveLease failed for key:" << key << ", ret:" << ret);
        return ret;
    }
    return MMC_OK;
}

Result MmcMetaManager::GetAllKeys(std::vector<std::string> &keys)
{
    MMC_VALIDATE_RETURN(metaContainer_ != nullptr, "meta container not initialized! ", MMC_NOT_INITIALIZED);

    metaContainer_->GetAllKeys(keys);
    return MMC_OK;
}

Result MmcMetaManager::GetKeyCount(size_t &count)
{
    MMC_VALIDATE_RETURN(metaContainer_ != nullptr, "meta container not initialized! ", MMC_NOT_INITIALIZED);

    count = metaContainer_->GetKeyCount();
    return MMC_OK;
}

Result MmcMetaManager::GetLruShardCount(uint32_t &count)
{
    MMC_VALIDATE_RETURN(metaContainer_ != nullptr, "meta container not initialized! ", MMC_NOT_INITIALIZED);

    count = metaContainer_->ShardCount();
    return MMC_OK;
}

Result MmcMetaManager::AllocCopyDestination(const std::string &key, const MmcMemBlobDesc &srcBlob,
                                            const MmcLocation &dstLoc, MmcMemBlobPtr &blob)
{
    std::vector<MmcMemBlobPtr> blobs;
    AllocOptions allocOpt{};
    allocOpt.blobSize_ = srcBlob.size_;
    allocOpt.numBlobs_ = 1;
    allocOpt.mediaType_ = dstLoc.mediaType_;
    allocOpt.preferredRank_.clear();
    allocOpt.preferredRank_.push_back(dstLoc.rank_);
    allocOpt.flags_ = dstLoc.rank_ == UINT32_MAX ? 0 : ALLOC_FORCE_BY_RANK;

    TP_TRACE_BEGIN(TP_MMC_META_MOVEBLOB_ALLOC);
    Result ret = globalAllocator_->Alloc(allocOpt, blobs);
    TP_TRACE_END(TP_MMC_META_MOVEBLOB_ALLOC, ret);
    if (ret != MMC_OK || blobs.empty()) {
        MMC_LOG_WARN("alloc failed, ret=" << ret << ", key=" << key << ", dst=" << dstLoc);
        // Retain original error code: drain relies on MMC_NOT_ENOUGH_MEMORY (-3016) to judge "Retry the target"
        return ret != MMC_OK ? ret : static_cast<Result>(MMC_MALLOC_FAILED);
    }
    blob = blobs.front();
    return MMC_OK;
}

Result MmcMetaManager::CopyBlob(const std::string &key, const MmcMemObjMetaPtr &objMeta, const MmcMemBlobDesc &srcBlob,
                                const MmcLocation &dstLoc)
{
    if (objMeta == nullptr) {
        MMC_LOG_ERROR("objMeta is null");
        return MMC_INVALID_PARAM;
    }
    MmcMemBlobPtr blob;
    auto ret = AllocCopyDestination(key, srcBlob, dstLoc, blob);
    if (ret != MMC_OK) {
        return ret;
    }
    MmcMemBlobDesc blobDesc = blob->GetDesc();

    if (metaNetServer_.Get() == nullptr) {
        MMC_LOG_ERROR("metaNetServer_ is null, key=" << key);
        globalAllocator_->Free(blob);
        return MMC_ERROR;
    }

    BlobCopyRequest request{key, srcBlob, blobDesc};
    Response response;
    TP_TRACE_BEGIN(TP_MMC_META_MOVEBLOB_RPC);
    ret = metaNetServer_->SyncCall(request.dstBlob_.rank_, request, response, TIMEOUT_SECOND);
    TP_TRACE_END(TP_MMC_META_MOVEBLOB_RPC, ret);

    if (ret != MMC_OK || response.ret_ != MMC_OK) {
        MMC_LOG_ERROR("RPC failed, key=" << key << ", srcRank=" << request.srcBlob_.rank_ << ", dstRank="
                                         << request.dstBlob_.rank_ << ", ret=" << ret << ", resp=" << response.ret_);
        globalAllocator_->Free(blob);
        return MMC_ERROR;
    }

    ret = blob->UpdateState(key, dstLoc.rank_, 0, MMC_WRITE_OK);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("UpdateState WRITE_OK failed, key=" << key << ", ret=" << ret);
        globalAllocator_->Free(blob);
        return MMC_ERROR;
    }

    ret = objMeta->AddBlob(blob);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("AddBlob failed, key=" << key << ", ret=" << ret);
        globalAllocator_->Free(blob);
        return MMC_ERROR;
    }

    if (!objMeta->SessionId().empty()) {
        const auto backupResult = blob->Backup(key);
        if (backupResult != MMC_OK) {
            MMC_LOG_WARN("Backup Session memory copy failed, ret:" << backupResult << ".");
        }
    }
    // The event was released by the caller after the release of the objMeta lock (Enqueue will block when the publisher queue is full)
    MMC_LOG_DEBUG("copy ok, key=" << key << ", dstRank=" << blobDesc.rank_ << ", size=" << blobDesc.size_);
    return MMC_OK;
}

namespace {

Result GetMoveBlobSrcDesc(const std::string &key, const MmcMemObjMetaPtr &objMeta, const MmcLocation &src,
                          MmcMemBlobDesc &outDesc)
{
    MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(src.rank_, src.mediaType_, READABLE);
    if (filter == nullptr) {
        MMC_LOG_ERROR("Fail to malloc filter");
        return MMC_MALLOC_FAILED;
    }
    std::vector<MmcMemBlobDesc> blobsDesc;
    objMeta->GetBlobsDesc(blobsDesc, filter);
    if (blobsDesc.empty()) {
        MMC_LOG_WARN("blob for " << src << " is empty with key : " << key << "," << objMeta);
        return MMC_UNMATCHED_KEY;
    }
    outDesc = blobsDesc[0];
    return MMC_OK;
}

} // namespace

Result MmcMetaManager::MoveBlob(const std::string &key, const MmcLocation &src, const MmcLocation &dst, bool updateLru)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK) {
        MMC_LOG_WARN("Cannot find MmcMemObjMeta with key : " << key);
        return MMC_UNMATCHED_KEY;
    }

    TP_TRACE_BEGIN(TP_MMC_META_MOVEBLOB);
    {
        std::unique_lock<std::mutex> guard(objMeta->Mutex());
        MmcMemBlobDesc srcDesc;
        Result ret = GetMoveBlobSrcDesc(key, objMeta, src, srcDesc);
        if (ret != MMC_OK) {
            TP_TRACE_END(TP_MMC_META_MOVEBLOB, ret);
            return ret;
        }

        TP_TRACE_BEGIN(TP_MMC_META_MOVEBLOB_COPY);
        ret = CopyBlob(key, objMeta, srcDesc, dst);
        TP_TRACE_END(TP_MMC_META_MOVEBLOB_COPY, ret);

        if (ret != MMC_OK) {
            MMC_LOG_WARN("key: " << key << " copy blob failed, ret " << ret);

            TP_TRACE_END(TP_MMC_META_MOVEBLOB, ret);
            return ret;
        }

        MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(src.rank_, src.mediaType_, NONE);
        if (filter == nullptr) {
            MMC_LOG_ERROR("Fail to malloc filter");
            TP_TRACE_END(TP_MMC_META_MOVEBLOB, MMC_MALLOC_FAILED);
            return MMC_MALLOC_FAILED;
        }

        auto blobs = objMeta->DetachBlobs(filter);
        guard.unlock();
        objMeta->FinalizeBlobs(key, globalAllocator_, blobs);
        guard.lock();
        MMC_LOG_TRACE("move " << key << " from " << src << " to " << dst << " " << srcDesc << ", " << objMeta);
        guard.unlock();
        for (const auto &blob : blobs) {
            if (blob != nullptr) {
                KvEventRemoved(key, blob->Rank(), blob->Type());
            }
        }
        KvEventStored(key, dst.rank_, dst.mediaType_);
    }
    if (updateLru) {
        metaContainer_->InsertLru(key, dst.mediaType_);
    }
    TP_TRACE_END(TP_MMC_META_MOVEBLOB, MMC_OK);
    return MMC_OK;
}

namespace {
struct DrainEvictionGuard {
    std::atomic<bool> &flag;
    ~DrainEvictionGuard()
    {
        flag.store(false);
    }
};

/* Drain only migrates memory layer: HBM / DRAM; SSD does not migrate according to phase I of the design */
inline bool IsDrainMigratableMedia(MediaType mediaType)
{
    return mediaType == MEDIA_HBM || mediaType == MEDIA_DRAM;
}
} // namespace

std::vector<uint32_t> MmcMetaManager::GetDrainingRanks() const
{
    if (globalAllocator_ == nullptr) {
        return {};
    }
    const auto draining = globalAllocator_->GetDrainingRanks();
    std::vector<uint32_t> ranks(draining.begin(), draining.end());
    std::sort(ranks.begin(), ranks.end());
    return ranks;
}

static bool GetDrainReleaseSize(const std::vector<MmcMemBlobPtr> &blobs, const MmcBlobFilterPtr &filter,
                                uint64_t &releasedBytes)
{
    for (const auto &blob : blobs) {
        if (!blob->MatchFilter(filter)) {
            continue;
        }
        if (blob->UseCount() > 0 && blob->LeaseTimeoutTtlMs() > 0) {
            return false;
        }
        releasedBytes += MmcBlobAllocator::AllocSizeAlignUp(std::max(blob->Size(), blob->AllocSize()));
    }
    return true;
}

static bool IsReadableOnDrainRank(const MmcMemBlobPtr &blob, MediaType media, const std::unordered_set<uint32_t> &ranks)
{
    return blob->Type() == media && blob->State() == READABLE && ranks.count(blob->Rank()) != 0;
}

std::pair<uint64_t, bool> MmcMetaManager::ReleaseKeyForDrain(const std::string &key, MediaType media,
                                                             const std::unordered_set<uint32_t> &ranks,
                                                             bool allowPinned)
{
    MmcMemObjMetaPtr obj;
    if (metaContainer_->Get(key, obj) != MMC_OK || obj == nullptr) {
        return {};
    }

    std::unique_lock<std::mutex> guard(obj->Mutex());
    if (!allowPinned && obj->IsSoftPinned()) {
        return {};
    }
    const auto blobs = obj->GetBlobs();
    const auto first = std::find_if(blobs.begin(), blobs.end(), [&](const MmcMemBlobPtr &blob) {
        return IsReadableOnDrainRank(blob, media, ranks);
    });
    if (first == blobs.end()) {
        return {};
    }
    // Each cold key releases only one readable copy on runk, and other runk copies are kept.
    const auto rank = (*first)->Rank();
    auto filter = MmcMakeRef<MmcBlobFilter>(rank, media, READABLE);
    if (filter == nullptr) {
        MMC_LOG_ERROR("Drain failed to create eviction filter, key=" << key);
        return {};
    }
    uint64_t releasedBytes = 0;
    if (!GetDrainReleaseSize(blobs, filter, releasedBytes)) {
        return {};
    }
    MmcMetaMetricManager::GetInstance().IncrementEvictCounter(rank);
    DoRemoveBlobs(key, obj, filter, false);

    const auto remaining = obj->GetBlobs();
    guard.unlock();
    return SyncContainerAfterDrainRelease(key, obj, media, remaining, releasedBytes);
}

std::pair<uint64_t, bool> MmcMetaManager::SyncContainerAfterDrainRelease(const std::string &key,
                                                                         const MmcMemObjMetaPtr &obj, MediaType media,
                                                                         const std::vector<MmcMemBlobPtr> &remaining,
                                                                         uint64_t releasedBytes)
{
    // Release the key lock before returning to the container and follow the order in which the container is locked.
    if (remaining.empty()) {
        const auto ret = metaContainer_->EraseIfEmpty(key, [&](const MmcMemObjMetaPtr &current) {
            std::lock_guard<std::mutex> lock(current->Mutex());
            return current == obj && current->NumBlobs() == 0;
        });
        if (ret == MMC_OK) {
            RemovePrefixNodeIfMatch(key, obj);
        }
        return {releasedBytes, ret == MMC_OK};
    }
    if (std::none_of(remaining.begin(), remaining.end(),
                     [media](const MmcMemBlobPtr &blob) { return blob->Type() == media; })) {
        metaContainer_->RemoveFromLru(key, media);
    }
    return {releasedBytes, false};
}

void MmcMetaManager::ReleaseDrainCandidate(const std::string &key, MediaType media,
                                           const std::unordered_set<uint32_t> &ranks, bool allowPinned,
                                           bool usedFallback, std::unordered_set<std::string> &attemptedKeys,
                                           DrainEvictionResult &released)
{
    if (!attemptedKeys.insert(key).second) {
        return;
    }
    const auto [bytes, removed] = ReleaseKeyForDrain(key, media, ranks, allowPinned);
    if (bytes == 0) {
        return;
    }
    released.RecordRelease(key, bytes, removed);
    if (usedFallback) {
        ++released.fallbackKeys;
        released.fallbackBytes += bytes;
    }
}

bool MmcMetaManager::ReleaseDrainCandidateBatch(const std::vector<std::string> &coldKeys, size_t firstLivePinned,
                                                MediaType media, const std::unordered_set<uint32_t> &ranks,
                                                uint64_t targetBytes, const MmcDrainStats &stats, bool usedFallback,
                                                std::unordered_set<std::string> &attemptedKeys,
                                                DrainEvictionResult &released)
{
    for (size_t i = 0; i < coldKeys.size(); ++i) {
        if (stats.cancelRequested.load()) {
            return true;
        }
        ReleaseDrainCandidate(coldKeys[i], media, ranks, i >= firstLivePinned, usedFallback, attemptedKeys, released);
        if (released.bytes >= targetBytes) {
            return true;
        }
    }
    return false;
}

void MmcMetaManager::ForceEvictDrainPass(MediaType media, const std::unordered_set<uint32_t> &ranks,
                                         const std::vector<uint32_t> &targetRanks, size_t totalKeys,
                                         size_t initialWindow, uint64_t targetBytes, const MmcDrainStats &stats,
                                         bool pinnedFallback, std::unordered_set<std::string> &attemptedKeys,
                                         DrainEvictionResult &released)
{
    size_t window = std::min(totalKeys, initialWindow);
    while (window > 0 && targetBytes > 0 && !stats.cancelRequested.load()) {
        bool usedFallback = false;
        size_t firstLivePinned = 0;
        const auto coldKeys = metaContainer_->GetEvictCandidateKeys(media, window, &usedFallback, targetRanks,
                                                                    pinnedFallback, &firstLivePinned);
        // The container can select pinned fallback automatically when no ordinary candidates remain.
        if (usedFallback && !pinnedFallback) {
            break;
        }
        released.pinFallback = released.pinFallback || usedFallback;
        if (ReleaseDrainCandidateBatch(coldKeys, firstLivePinned, media, ranks, targetBytes, stats, usedFallback,
                                       attemptedKeys, released)) {
            return;
        }
        if (coldKeys.size() < window || window == totalKeys) {
            break;
        }
        window += std::min(window, totalKeys - window);
    }
}

DrainEvictionResult MmcMetaManager::ForceEvictForDrain(MediaType media, const std::vector<uint32_t> &dstRanks,
                                                       uint64_t targetBytes, const MmcDrainStats &stats)
{
    auto ranks = globalAllocator_->GetDrainingRanks();
    // Cold source copies can be phased out directly.
    const auto frozen = [&ranks](uint32_t rank) { return ranks.count(rank) != 0; };
    if (targetBytes == 0 || std::all_of(dstRanks.begin(), dstRanks.end(), frozen)) {
        return {};
    }
    ranks.insert(dstRanks.begin(), dstRanks.end());
    const std::vector<uint32_t> targetRanks(ranks.begin(), ranks.end());

    const size_t totalKeys = metaContainer_->GetKeyCount(media);
    const size_t initialWindow = std::max<size_t>(1, static_cast<size_t>(totalKeys * kDrainInitialWindowRatio));
    std::unordered_set<std::string> attemptedKeys;
    DrainEvictionResult released;
    for (bool pinnedFallback : {false, true}) {
        ForceEvictDrainPass(media, ranks, targetRanks, totalKeys, initialWindow, targetBytes, stats, pinnedFallback,
                            attemptedKeys, released);
        if (stats.cancelRequested.load() || released.bytes >= targetBytes) {
            return released;
        }
    }
    if (released.keys == 0 && totalKeys > 0 && targetBytes > 0 && !stats.cancelRequested.load()) {
        MMC_LOG_INFO("drain: no releasable candidate, drainId=" << stats.id << ", media=" << media
                                                                << ", totalKeys=" << totalKeys);
    }
    return released;
}

Result MmcMetaManager::PrepareDrainSourceRanks(const std::vector<uint32_t> &srcRanks,
                                               const std::vector<uint32_t> &dstRanks,
                                               std::unordered_set<uint32_t> &effectiveSrcSet)
{
    if (srcRanks.empty()) {
        MMC_LOG_ERROR("drain: empty source ranks");
        return MMC_INVALID_PARAM;
    }
    if (globalAllocator_.Get() == nullptr || metaContainer_ == nullptr) {
        MMC_LOG_ERROR("drain: allocator or container is null");
        return MMC_ERROR;
    }

    const std::unordered_set<uint32_t> srcSet(srcRanks.begin(), srcRanks.end());
    for (const auto rank : dstRanks) {
        if (srcSet.find(rank) != srcSet.end()) {
            MMC_LOG_WARN("drain: dst rank " << rank << " is also a source rank");
            return MMC_INVALID_PARAM;
        }
    }

    /* The entrance to the strip is closed: drawing Ranks... belongs to allocator... and "receiving" the semantics of the atoms it provides.
     * Finish check-then-act - The same rank is only taken by a Drain and has been jumped directly in the drawing collection.
     * To avoid two requests seeing "no one driving" and moving the same copies again.
     * Note: dst hit driving not here to refuse -- Alloc will fail because of that runk driving,
     * Let's try it again. Logically. */
    const auto effectiveSrc = globalAllocator_->TryStartDraining(srcRanks);
    effectiveSrcSet = std::unordered_set<uint32_t>(effectiveSrc.begin(), effectiveSrc.end());
    if (effectiveSrc.empty()) {
        MMC_LOG_INFO("drain: all source ranks are already draining by another drain, nothing to do");
        return MMC_OK;
    }

    /* Freezes the round-trip metadata backup for source rank: LS local blobMap_ saves metadata for reconnecting.
     *    Clears the queue to be sent and waits for an on-going assignment, followed by a backup ADD/REMOVE to the rank.
     *    Also avoid sending META_BACKUP_REMOVE after migration leading to the LS newspaper "backup return key not found". */
    const auto backupMgr = MMCMetaBackUpMgrFactory::GetInstance();
    if (backupMgr != nullptr) {
        for (const auto rank : effectiveSrc) {
            if (!backupMgr->DrainRank(rank)) {
                MMC_LOG_WARN("Drain: wait backup drain timeout, rank=" << rank);
            }
        }
    }

    /* Water level reconciliation: drinking rank has been removed from the "distributable pool" and the occupancy rate may have crossed the line in an instant.
     *    (a) Actively kick a step phase-out (CheckAndEvict internal water level first, direct return without crossing the line);
     *    Cross-line only Enqueue is a phase-out mission shared with evict_check-cycle missions)
     *    The first target allocation during the migration is triggered by a collision -3016, which can only wait for 5s backstage tick or business flow. */
    CheckAndEvict(MEDIA_NONE, 0);
    return MMC_OK;
}

static bool IsDrainSourceBlob(const MmcMemBlobPtr &blob, const std::unordered_set<uint32_t> &srcRanks)
{
    return blob != nullptr && srcRanks.count(blob->Rank()) != 0 &&
           IsDrainMigratableMedia(static_cast<MediaType>(blob->Type()));
}

static std::vector<MmcMemBlobPtr> SnapshotDrainBlobs(const MmcMemObjMetaPtr &obj)
{
    if (obj == nullptr) {
        return {};
    }
    std::lock_guard<std::mutex> guard(obj->Mutex());
    return obj->GetBlobs();
}

std::vector<DrainBlobTask> MmcMetaManager::CollectDrainTasks(const std::unordered_set<uint32_t> &srcRanks,
                                                             MmcDrainStats &stats)
{
    std::map<std::string, MmcMemObjMetaPtr> matched;
    metaContainer_->IterateIf(
        [&srcRanks](std::string_view, const MmcMemObjMetaPtr &obj) {
            const auto blobs = SnapshotDrainBlobs(obj);
            return std::any_of(blobs.begin(), blobs.end(),
                               [&srcRanks](const MmcMemBlobPtr &blob) { return IsDrainSourceBlob(blob, srcRanks); });
        },
        matched);

    std::vector<DrainBlobTask> blobTasks;
    uint32_t keyIdx = 0;
    for (const auto &entry : matched) {
        const uint32_t curKeyIdx = keyIdx++;
        for (const auto &blob : SnapshotDrainBlobs(entry.second)) {
            if (!IsDrainSourceBlob(blob, srcRanks)) {
                // SSD copies are not part of the migration of this characteristic, nor are they part of the "key" statistical calculator: Direct neglect.
                continue;
            }
            blobTasks.push_back(DrainBlobTask{
                entry.first, MmcLocation(blob->Rank(), static_cast<MediaType>(blob->Type())), blob->Size(), curKeyIdx});
        }
    }
    stats.totalKeys = static_cast<uint64_t>(matched.size());
    stats.totalBlobs = static_cast<uint64_t>(blobTasks.size());
    return blobTasks;
}

DrainTargetsByMedia MmcMetaManager::PrepareDrainTargetRanks(const std::unordered_set<uint32_t> &srcRanks,
                                                            const std::vector<uint32_t> &dstRanks)
{
    DrainTargetsByMedia dstByMedia;
    const std::unordered_set<uint32_t> dstSet(dstRanks.begin(), dstRanks.end());
    const auto drainingRanks = globalAllocator_->GetDrainingRanks();
    for (const auto media : {MEDIA_HBM, MEDIA_DRAM}) {
        std::vector<uint32_t> candidates;
        const auto locations = globalAllocator_->GetMediaLocations(media);
        for (const auto &loc : locations) {
            if (srcRanks.find(loc.rank_) != srcRanks.end()) {
                // This time, the source rank to empty cannot be targeted to avoid moving data back to the source node.
                continue;
            }
            if (drainingRanks.find(loc.rank_) != drainingRanks.end()) {
                // The rank, which is already in the condition of draining, no longer receives the new distribution and cannot carry the migration data.
                continue;
            }
            if (!dstSet.empty() && dstSet.find(loc.rank_) == dstSet.end()) {
                // When a visible target is specified, only rank is allowed to move to the specified pool.
                continue;
            }
            candidates.push_back(loc.rank_);
        }
        dstByMedia[static_cast<uint16_t>(media)] = std::move(candidates);
    }
    return dstByMedia;
}

static DrainKeyOutcome GetDrainMoveOutcome(const DrainBlobTask &blobTask, Result ret, uint32_t dstRank,
                                           uint32_t attempts)
{
    if (ret == MMC_OK) {
        return DRAIN_KEY_SUCCESS;
    }
    if (ret == MMC_UNMATCHED_KEY) {
        return DRAIN_KEY_SKIPPED;
    }
    if (ret == MMC_NOT_ENOUGH_MEMORY) {
        MMC_LOG_WARN("drain: destination allocation retries exhausted, key="
                     << blobTask.key << ", src=" << blobTask.src.rank_ << ", lastDst=" << dstRank
                     << ", attempts=" << attempts);
        return DRAIN_KEY_OOM;
    }
    MMC_LOG_WARN("drain: move failed, key=" << blobTask.key << ", src=" << blobTask.src.rank_ << ", dst=" << dstRank
                                            << ", ret=" << ret << ", attempts=" << attempts);
    return DRAIN_KEY_FAILED;
}

DrainKeyOutcome MmcMetaManager::DoDrainBlobTask(const DrainBlobTask &blobTask, std::vector<uint32_t> &candidates)
{
    Result ret = MMC_TARGET_DRAINING;
    uint32_t dstRank = UINT32_MAX;
    uint32_t attempts = 0;
    while (!candidates.empty() && attempts < kDrainDstMaxAttempts) {
        const size_t dstIndex = std::uniform_int_distribution<size_t>(0, candidates.size() - 1)(g_drainDstRng);
        dstRank = candidates[dstIndex];
        ret = MMC_TARGET_DRAINING;
        if (!globalAllocator_->IsDraining(dstRank)) {
            ret = MoveBlob(blobTask.key, blobTask.src, MmcLocation(dstRank, blobTask.src.mediaType_),
                           /*updateLru=*/false);
        }
        // The pre-screening to pre-allocation targets may also be frozen at a time when there is insufficient space for targeted distribution to return.
        if (ret == MMC_TARGET_DRAINING || (ret == MMC_NOT_ENOUGH_MEMORY && globalAllocator_->IsDraining(dstRank))) {
            candidates[dstIndex] = candidates.back();
            candidates.pop_back();
            ret = MMC_TARGET_DRAINING;
            continue;
        }
        ++attempts;
        if (ret != MMC_NOT_ENOUGH_MEMORY) {
            break;
        }
        MMC_LOG_WARN("drain: dst rank " << dstRank << " has no space, attempt " << attempts << "/"
                                        << kDrainDstMaxAttempts << ", key=" << blobTask.key);
    }
    return GetDrainMoveOutcome(blobTask, ret, dstRank, attempts);
}

void MmcMetaManager::DrainWorker(const std::vector<DrainBlobTask *> &pending, std::atomic<uint64_t> &cursor,
                                 DrainTargetsByMedia workerDstByMedia, MmcDrainStats &stats)
{
    // Each worker independently removes the frozen target, followed by the key selects directly from the remaining rank.
    for (;;) {
        // cancel takes effect only at the blob boundary: do not interrupt the ongoing MoveBlob and avoid a semi-transfer status
        if (stats.cancelRequested.load(std::memory_order_relaxed)) {
            return;
        }
        const uint64_t index = cursor.fetch_add(1);
        if (index >= pending.size()) {
            return;
        }
        auto &blobTask = *pending[index];
        const auto mediaKey = static_cast<uint16_t>(blobTask.src.mediaType_);
        auto iter = workerDstByMedia.find(mediaKey);
        if (iter == workerDstByMedia.end() || iter->second.empty()) {
            blobTask.outcome = DRAIN_KEY_FAILED;
            MMC_LOG_WARN("drain: no destination for media " << mediaKey << ", key=" << blobTask.key);
            continue;
        }
        blobTask.outcome = DoDrainBlobTask(blobTask, iter->second);
        if (blobTask.outcome == DRAIN_KEY_SUCCESS) {
            stats.movedBlobs++;
            stats.movedBytes += blobTask.size;
        }
    }
}

Result MmcMetaManager::RunDrainRoundInParallel(const std::vector<DrainBlobTask *> &pending,
                                               const DrainTargetsByMedia &dstByMedia, uint32_t concurrency,
                                               MmcDrainStats &stats)
{
    std::atomic<uint64_t> cursor{0};
    const size_t workers = std::min({static_cast<size_t>(std::max(1U, concurrency)), pending.size(), DRAIN_POOL_BASE});
    std::vector<std::future<void>> futures;
    for (size_t i = 0; i < workers; ++i) {
        auto future = drainThreadPool_->Enqueue([&]() { DrainWorker(pending, cursor, dstByMedia, stats); });
        if (!future.valid()) {
            break;
        }
        futures.emplace_back(std::move(future));
    }
    for (auto &future : futures) {
        future.get();
    }
    if (futures.size() != workers) {
        MMC_LOG_ERROR("Drain worker submission failed, drainId=" << stats.id);
        return MMC_ERROR;
    }
    return MMC_OK;
}

void MmcMetaManager::SummarizeDrainKeys(const std::vector<DrainBlobTask> &blobTasks, MmcDrainStats &stats)
{
    // Each Blob participates in the aggregation only with the final results. The snapshot disappears without a Blob mission's key count skiped.
    std::vector<DrainKeyOutcome> keyOutcome(stats.totalKeys.load(), DRAIN_KEY_PLANNED);
    for (const auto &task : blobTasks) {
        const auto outcome = task.outcome == DRAIN_KEY_PLANNED ? DRAIN_KEY_CANCELLED : task.outcome;
        keyOutcome[task.keyIdx] = std::max(keyOutcome[task.keyIdx], outcome);
    }

    /* Successful, evicted, skipped, failed, OOM and cancelled keys partition totalKeys.
       Count each key once because keyOutcome records the most severe outcome across replicas. */
    std::array<uint64_t, DRAIN_KEY_CANCELLED + 1> counts{};
    for (auto outcome : keyOutcome) {
        ++counts[outcome];
    }
    stats.successfulKeys.store(counts[DRAIN_KEY_SUCCESS]);
    stats.evictedKeys.store(counts[DRAIN_KEY_EVICTED]);
    stats.skippedKeys.store(counts[DRAIN_KEY_PLANNED] + counts[DRAIN_KEY_SKIPPED]);
    stats.failedKeys.store(counts[DRAIN_KEY_FAILED]);
    stats.oomKeys.store(counts[DRAIN_KEY_OOM]);
    stats.cancelledKeys.store(counts[DRAIN_KEY_CANCELLED]);
}

bool MmcMetaManager::TryAcquireDrainEviction(const MmcDrainStats &stats)
{
    // The water level phase-out may be queuing in a linear pool.
    constexpr auto waitLimit = std::chrono::seconds(1);
    constexpr auto pollInterval = std::chrono::milliseconds(20);
    const auto deadline = std::chrono::steady_clock::now() + waitLimit;
    while (!stats.cancelRequested.load() && std::chrono::steady_clock::now() < deadline) {
        bool expected = false;
        if (evictCheck_.compare_exchange_strong(expected, true)) {
            return true;
        }
        std::this_thread::sleep_for(pollInterval);
    }
    return false;
}

std::unordered_set<std::string> MmcMetaManager::EvictForDrainRetry(const std::vector<DrainBlobTask *> &pending,
                                                                   const DrainTargetsByMedia &dstByMedia,
                                                                   const MmcDrainStats &stats, size_t round,
                                                                   std::array<bool, MEDIA_NONE> &finalRetry)
{
    if (!TryAcquireDrainEviction(stats)) {
        if (stats.cancelRequested.load()) {
            return {};
        }
        MMC_LOG_INFO("drain: force eviction busy, last retry, drainId=" << stats.id << ", round=" << round);
        finalRetry[MEDIA_HBM] = finalRetry[MEDIA_DRAM] = true;
        return {};
    }
    std::unordered_set<std::string> removedKeys;
    DrainEvictionGuard flagGuard{evictCheck_};
    for (const auto media : {MEDIA_HBM, MEDIA_DRAM}) {
        uint64_t oomBytes = 0;
        for (const auto *task : pending) {
            if (task->src.mediaType_ == media) {
                oomBytes += task->size;
            }
        }
        if (oomBytes == 0 || stats.cancelRequested.load()) {
            continue;
        }
        const uint64_t headroom = static_cast<uint64_t>(std::ceil(oomBytes * kDrainOomHeadroomRatio));
        const uint64_t targetBytes = oomBytes + std::min(headroom, UINT64_MAX - oomBytes);
        auto released = ForceEvictForDrain(media, dstByMedia.at(media), targetBytes, stats);
        MMC_LOG_INFO("drain: drainId=" << stats.id << ", round=" << round << ", media=" << media
                                       << ", oomBytes=" << oomBytes << ", targetBytes=" << targetBytes
                                       << ", releasedKeys=" << released.keys << ", releasedBytes=" << released.bytes
                                       << ", pinFallback=" << released.pinFallback << ", fallbackKeys="
                                       << released.fallbackKeys << ", fallbackBytes=" << released.fallbackBytes);
        finalRetry[media] = (released.keys == 0);
        removedKeys.merge(released.removedKeys);
    }
    return removedKeys;
}

void MmcMetaManager::MarkEvictedDrainKeys(std::vector<DrainBlobTask> &blobTasks,
                                          const std::unordered_set<std::string> &removedKeys)
{
    if (removedKeys.empty()) {
        return;
    }
    for (auto &task : blobTasks) {
        if (task.outcome == DRAIN_KEY_SUCCESS && removedKeys.count(task.key) != 0) {
            task.outcome = DRAIN_KEY_EVICTED;
        }
    }
}

Result MmcMetaManager::RunDrainRounds(std::vector<DrainBlobTask> &blobTasks, const DrainTargetsByMedia &dstByMedia,
                                      uint32_t concurrency, MmcDrainStats &stats)
{
    std::vector<DrainBlobTask *> pending;
    pending.reserve(blobTasks.size());
    for (auto &task : blobTasks) {
        pending.push_back(&task);
    }
    // First round with all Blobs in the migration snapshot. Only Blobs of OOM will be kept after each round, using the medium in the target rank and
    // When a medium does not release space, it will be able to re-test the Blobs.
    // The medium will only try another round; when waiting for other phase-out times, all Blobs will be waiting to try again only another round. The task is cancelled or the queue is empty.
    std::array<bool, MEDIA_NONE> finalRetry{};
    for (size_t round = 1; !pending.empty() && !stats.cancelRequested.load(); ++round) {
        const auto movedBefore = stats.movedBlobs.load();
        if (RunDrainRoundInParallel(pending, dstByMedia, concurrency, stats) != MMC_OK) {
            return MMC_ERROR;
        }
        const auto attempted = pending.size();
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [](const DrainBlobTask *task) { return task->outcome != DRAIN_KEY_OOM; }),
                      pending.end());
        MMC_LOG_INFO("drain: drainId=" << stats.id << ", round=" << round << ", scheduledBlobs=" << attempted
                                       << ", movedBlobs=" << stats.movedBlobs.load() - movedBefore
                                       << ", oomBlobs=" << pending.size());
        // Retry when release is zero: the phase-out may have released space or the source copy has been deleted.
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&](const DrainBlobTask *task) { return finalRetry[task->src.mediaType_]; }),
                      pending.end());
        // The remaining copies are still to be tried again; when the next attempt is blocked, the final result is cancelled.
        for (auto *task : pending) {
            task->outcome = DRAIN_KEY_PLANNED;
        }
        if (pending.empty() || stats.cancelRequested.load()) {
            break;
        }
        const auto removedKeys = EvictForDrainRetry(pending, dstByMedia, stats, round, finalRetry);
        MarkEvictedDrainKeys(blobTasks, removedKeys);
    }
    return MMC_OK;
}

static void FinishDrain(MmcDrainStats &stats)
{
    const bool cancelled = stats.cancelRequested.load(std::memory_order_relaxed);
    if (cancelled) {
        // Cancellation stops workers early, leaving unmoved replicas intact without rolling back transfers.
        // Keep normal accounting and final logs but record CANCELLED.
        MMC_LOG_INFO("drain: cancelled by request, remaining tasks are left on source ranks");
    }
    MMC_LOG_INFO(
        "drain: done, keys=" << stats.totalKeys.load() << "(successful=" << stats.successfulKeys.load()
                             << ", evicted=" << stats.evictedKeys.load() << ", skipped=" << stats.skippedKeys.load()
                             << ", failed=" << stats.failedKeys.load() << ", oom=" << stats.oomKeys.load()
                             << "), blobs=" << stats.totalBlobs.load() << ", movedBlobs=" << stats.movedBlobs.load()
                             << ", bytes=" << stats.movedBytes.load() << ", cancelled=" << (cancelled ? 1 : 0));
    // A completed drain returns HTTP success with failures and skips in stats, including failed_keys and oom_keys.
    // Callers need these counts to distinguish capacity issues from structural failures.
    stats.status.store(cancelled ? MmcDrainStats::CANCELLED : MmcDrainStats::DONE);
}

Result MmcMetaManager::Drain(const std::vector<uint32_t> &dstRanks, const std::vector<uint32_t> &srcRanks,
                             uint32_t concurrency, const std::shared_ptr<MmcDrainStats> &stats)
{
    if (stats->cancelRequested.load()) {
        stats->status.store(MmcDrainStats::CANCELLED);
        return MMC_OK;
    }
    std::unordered_set<uint32_t> effectiveSrcSet;
    const Result ret = PrepareDrainSourceRanks(srcRanks, dstRanks, effectiveSrcSet);
    if (ret != MMC_OK) {
        stats->status.store(MmcDrainStats::FAILED);
        return ret;
    }
    if (effectiveSrcSet.empty()) {
        stats->status.store(MmcDrainStats::DONE);
        return MMC_OK;
    }

    auto blobTasks = CollectDrainTasks(effectiveSrcSet, *stats);
    MMC_LOG_INFO("drain: snapshot keys=" << stats->totalKeys.load() << ", blobs=" << stats->totalBlobs.load()
                                         << ", srcRanks=" << effectiveSrcSet.size());
    if (blobTasks.empty()) {
        // The key of the mission disappeared before the build: all counted skipped (does not move anything, nor fails)
        stats->skippedKeys.store(stats->totalKeys.load());
        stats->status.store(MmcDrainStats::DONE);
        return MMC_OK;
    }

    const auto dstByMedia = PrepareDrainTargetRanks(effectiveSrcSet, dstRanks);
    if (dstByMedia.at(MEDIA_HBM).empty() && dstByMedia.at(MEDIA_DRAM).empty()) {
        MMC_LOG_WARN("drain: no available destination rank");
        stats->status.store(MmcDrainStats::FAILED);
        return MMC_ERROR;
    }

    if (RunDrainRounds(blobTasks, dstByMedia, concurrency, *stats) != MMC_OK) {
        stats->status.store(MmcDrainStats::FAILED);
        return MMC_ERROR;
    }
    SummarizeDrainKeys(blobTasks, *stats);
    FinishDrain(*stats);
    return MMC_OK;
}

Result MmcMetaManager::SubmitDrain(const std::vector<uint32_t> &dstRanks, const std::vector<uint32_t> &srcRanks,
                                   uint32_t concurrency, std::string &drainId)
{
    auto stats = std::make_shared<MmcDrainStats>();
    stats->id = GenerateUUID();
    std::lock_guard<std::mutex> guard(drainStatsMutex_);
    if (!acceptingDrainJobs_) {
        return MMC_NOT_INITIALIZED;
    }
    drainStats_.push_back(stats);
    auto future = threadPool_->Enqueue(
        [this, dstRanks, srcRanks, concurrency, stats]() { (void)Drain(dstRanks, srcRanks, concurrency, stats); });
    if (future.valid()) {
        drainId = stats->id;
        return MMC_OK;
    }
    drainStats_.pop_back();
    return MMC_ERROR;
}

std::vector<std::shared_ptr<MmcDrainStats>> MmcMetaManager::GetDrainStats() const
{
    std::lock_guard<std::mutex> statsGuard(drainStatsMutex_);
    return drainStats_;
}

std::shared_ptr<MmcDrainStats> MmcMetaManager::GetDrainStats(const std::string &drainId) const
{
    std::lock_guard<std::mutex> statsGuard(drainStatsMutex_);
    for (const auto &stats : drainStats_) {
        if (stats != nullptr && stats->id == drainId) {
            return stats;
        }
    }
    return nullptr;
}

Result MmcMetaManager::CancelDrain(const std::string &drainId)
{
    const auto stats = GetDrainStats(drainId);
    if (stats == nullptr) {
        MMC_LOG_WARN("CancelDrain: drain job not found, drainId=" << drainId);
        return MMC_UNMATCHED_KEY;
    }
    const auto current = stats->status.load(std::memory_order_relaxed);
    if (current == MmcDrainStats::DONE || current == MmcDrainStats::FAILED || current == MmcDrainStats::CANCELLED) {
        MMC_LOG_WARN("CancelDrain: job already finished, drainId=" << drainId << ", status=" << current);
        return MMC_ERROR;
    }
    stats->cancelRequested.store(true, std::memory_order_relaxed);
    MMC_LOG_INFO("CancelDrain: cancel requested, drainId=" << drainId);
    return MMC_OK;
}

Result MmcMetaManager::ReplicateBlob(const std::string &key, const MmcLocation &loc)
{
    MmcMemObjMetaPtr objMeta;
    if (metaContainer_->Get(key, objMeta) != MMC_OK || objMeta.Get() == nullptr) {
        MMC_LOG_ERROR("Cannot find MmcMemObjMeta with key : " << key);
        return MMC_UNMATCHED_KEY;
    }
    Result ret = MMC_OK;
    {
        std::unique_lock<std::mutex> guard(objMeta->Mutex());
        std::vector<MmcMemBlobDesc> blobsDesc;
        MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, MEDIA_NONE, READABLE);
        objMeta->GetBlobsDesc(blobsDesc, filter);
        if (blobsDesc.empty()) {
            MMC_LOG_ERROR("blob is empty with key : " << key);
            return MMC_UNMATCHED_KEY;
        }
        ret = CopyBlob(key, objMeta, blobsDesc[0], loc);
    }
    if (ret == MMC_OK) {
        KvEventStored(key, loc.rank_, loc.mediaType_);
    }
    return ret;
}

namespace {

bool HasRemainingBlobsAfterEvict(const MmcMemObjMetaPtr &objMeta, const MmcBlobFilterPtr &srcFilter, MediaType dstMedia)
{
    // filter 为 nullptr 时 MatchFilter 恒命中，即全部 blob 都会被释放，对应无剩余（REMOVE）
    auto blobs = objMeta->GetBlobs();

    for (auto &blob : blobs) {
        if (blob == nullptr) {
            continue;
        }
        // 与异步 FreeBlobs 使用同一过滤语义：命中的 blob 才会被释放，其余视为保留
        if (blob->MatchFilter(srcFilter)) {
            continue;
        }

        MMC_LOG_DEBUG("HasRemainingBlobsAfterEvict remaining blob media="
                      << static_cast<int>(blob->Type()) << " rank=" << blob->Rank() << " srcMedia="
                      << static_cast<int>(srcFilter->mediaType_) << " dstMedia=" << static_cast<int>(dstMedia));
        return true;
    }
    return false;
}

} // namespace

EvictResult MmcMetaManager::EvictRemoveSrc(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                                           const MmcBlobFilterPtr &srcFilter, MediaType dstMedium)
{
    PushRemoveList(key, objMeta, srcFilter, false);
    return HasRemainingBlobsAfterEvict(objMeta, srcFilter, dstMedium) ? EvictResult::MOVE_DOWN : EvictResult::REMOVE;
}

EvictResult MmcMetaManager::EvictRemoveSrc(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                                           MediaType srcMediaType, MediaType dstMedium)
{
    MmcBlobFilterPtr srcFilter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, srcMediaType, NONE);
    if (srcFilter == nullptr) {
        MMC_LOG_ERROR("Evict skip key=" << key << " from " << srcMediaType << ", create filter failed");
        return EvictResult::FAIL;
    }
    return EvictRemoveSrc(key, objMeta, srcFilter, dstMedium);
}

EvictResult MmcMetaManager::DispatchMoveBlob(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                                             const MmcBlobFilterPtr &srcFilter, const MmcLocation &src,
                                             const MmcLocation &dst, MediaType srcMediaType, MediaType dstMedium)
{
    auto future = threadPool_->Enqueue(
        [this, objMeta, srcFilter](const std::string keyL, const MmcLocation srcL, const MmcLocation dstL) {
            auto ret = MoveBlob(keyL, srcL, dstL);
            if (ret != MMC_OK) {
                // 池线程内未持有 memObj 锁，fallback 需自行加锁
                std::unique_lock<std::mutex> guard(objMeta->Mutex());
                PushRemoveList(keyL, objMeta, srcFilter, false);
                MMC_LOG_WARN("key: " << keyL << " move blob from " << srcL << " to " << dstL
                                     << " not successful: " << ret << ", remove src blob");
            }
            return ret;
        },
        key, src, dst);
    if (!future.valid()) {
        MMC_LOG_WARN("key: " << key << " move blob from " << src << " to " << dst << " not successful");
        return EvictRemoveSrc(key, objMeta, srcFilter, dstMedium);
    }
    return EvictResult::MOVE_DOWN;
}

static bool IsPreferredEvictionSource(const MmcMemBlobPtr &candidate, const MmcMemBlobPtr &current)
{
    if (candidate->State() == READABLE) {
        return current == nullptr || current->State() != READABLE;
    }
    return candidate->State() == ALLOCATED && current == nullptr;
}

// Under object lock prefer the first readable source. Reclaim expired writes unless any source lease is active.
static MmcMemBlobPtr FindEvictionSource(const MmcMemObjMeta &objMeta, MediaType srcMediaType)
{
    MmcMemBlobPtr source;
    for (const auto &blob : objMeta.GetBlobs()) {
        if (blob == nullptr || blob->Type() != srcMediaType)
            continue;
        if (blob->UseCount() > 0 && blob->LeaseTimeoutTtlMs() > 0)
            return nullptr;
        if (IsPreferredEvictionSource(blob, source)) {
            source = blob;
        }
    }
    return source;
}

EvictResult MmcMetaManager::EvictCallBackFunction(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                                                    MediaType srcMediaType)
{
    evictionCallbackCount_.fetch_add(1, std::memory_order_relaxed);
    AtomicDurationGuard callbackDuration(evictionCallbackDurationUs_);
    if (objMeta == nullptr) {
        MMC_LOG_ERROR("objMeta is null");
        return EvictResult::FAIL;
    }

    const auto trackRemoval = [this, &key, &objMeta](EvictResult result) {
        if (result == EvictResult::REMOVE) {
            // The container erases this exact object immediately after its callback returns REMOVE. Remove only the
            // matching generation so a delayed eviction cannot affect a recreated key.
            RemovePrefixNodeIfMatch(key, objMeta);
        }
        return result;
    };

    TP_TRACE_BEGIN(TP_MMC_META_EVICT);

    const auto objectLockWaitStart = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> guard(objMeta->Mutex());
    const auto source = FindEvictionSource(*objMeta.Get(), srcMediaType);
    if (source == nullptr) {
        MMC_LOG_DEBUG("Evict skip key=" << key << " from " << srcMediaType << ", no eligible source or active lease");
        TP_TRACE_END(TP_MMC_META_EVICT, MMC_OK);
        return EvictResult::FAIL;
    }

    MediaType dstMedium = MoveDown(srcMediaType);
    if (source->State() == ALLOCATED) {
        // ALLOCATED-only blobs (write not finished or WRITE_OK lost) cannot be evicted through the
        // READABLE path; skipping would block LRU eviction for every key.
        MMC_LOG_WARN("Evict ALLOCATED-only key=" << key << " from " << srcMediaType << ", remove unreadable blob");
        TP_TRACE_END(TP_MMC_META_EVICT, MMC_OK);
        return trackRemoval(EvictRemoveSrc(key, objMeta, srcMediaType, dstMedium));
    }
    MmcBlobFilterPtr srcFilter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, srcMediaType, READABLE);
    if (srcFilter == nullptr) {
        MMC_LOG_ERROR("Evict skip key=" << key << " from " << srcMediaType << ", create filter failed");
        TP_TRACE_END(TP_MMC_META_EVICT, MMC_MALLOC_FAILED);
        return EvictResult::FAIL;
    }
    MmcMetaMetricManager::GetInstance().IncrementEvictCounter(source->Rank());

    uint64_t freeSize = globalAllocator_->GetFreeSpace(dstMedium);
    if (freeSize < objMeta->Size()) {
        MMC_LOG_DEBUG("Evict REMOVE key=" << key << " from " << srcMediaType << " reason=no_space, freeSize="
                                           << freeSize << ", need=" << objMeta->Size());
        TP_TRACE_END(TP_MMC_META_EVICT, MMC_OK);
        return trackRemoval(EvictRemoveSrc(key, objMeta, srcFilter, dstMedium));
    }

    MmcLocation src{UINT32_MAX, srcMediaType};
    MmcLocation dst{UINT32_MAX, dstMedium};
    TP_TRACE_END(TP_MMC_META_EVICT, MMC_OK);
    return trackRemoval(DispatchMoveBlob(key, objMeta, srcFilter, src, dst, srcMediaType, dstMedium));
}

Result MmcMetaManager::RewarmAllocBlob(const std::string &key, const MmcMemBlobDesc &srcDesc, MediaType dstMediaType,
                                       const MmcMemObjMetaPtr &objMeta, MmcMemBlobPtr &outBlob, MmcMemBlobDesc &outDesc)
{
    AllocOptions allocOpt{};
    allocOpt.blobSize_ = srcDesc.size_;
    allocOpt.numBlobs_ = 1;
    allocOpt.mediaType_ = dstMediaType;
    allocOpt.flags_ = (dstMediaType == MEDIA_HBM) ? 0 : ALLOC_FORCE_BY_RANK;
    if (dstMediaType != MEDIA_HBM) {
        allocOpt.preferredRank_.push_back(srcDesc.rank_);
    }

    std::vector<MmcMemBlobPtr> newBlobs;
    CheckAndEvict(dstMediaType, srcDesc.size_);
    TP_TRACE_BEGIN(TP_MMC_META_REWARM_ALLOC_BLOB);
    auto ret = globalAllocator_->Alloc(allocOpt, newBlobs);
    TP_TRACE_END(TP_MMC_META_REWARM_ALLOC_BLOB, ret);
    if (ret != MMC_OK || newBlobs.empty()) {
        MMC_LOG_ERROR("alloc failed for rewarm, dstMedia=" << dstMediaType << ", key=" << key << ", ret=" << ret);
        return MMC_MALLOC_FAILED;
    }

    ret = objMeta->AddBlob(newBlobs[0]);
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("AddBlob failed for rewarm, key=" << key << ", ret=" << ret);
        globalAllocator_->Free(newBlobs);
        return MMC_ERROR;
    }
    newBlobs[0]->SetRewarmOrigin();
    outBlob = newBlobs[0];
    outDesc = newBlobs[0]->GetDesc();
    MmcMetaMetricManager::GetInstance().IncrementRewarmBytesCurrent(newBlobs[0]->Size(), outDesc.rank_);
    return MMC_OK;
}

void MmcMetaManager::RewarmFinalize(const std::string &key, const MmcMemBlobPtr &blob, MediaType dstMediaType,
                                    uint32_t srcRank)
{
    metaContainer_->InsertLru(key, dstMediaType);
    MmcMetaMetricManager::GetInstance().IncrementRewarmCounter(srcRank);
    MMC_LOG_TRACE("rewarmed key=" << key << " to " << dstMediaType << ", size=" << blob->Size());
}

Result MmcMetaManager::RewarmBlob(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                                  std::unique_lock<std::mutex> &guard, const MmcMemBlobDesc &srcDesc,
                                  MediaType dstMediaType, MmcMemBlobPtr &dstBlob)
{
    if (!IsSsdAvailable(srcDesc.rank_)) {
        return MMC_SSD_NOT_AVAILABLE;
    }
    MmcMemBlobPtr newBlob;
    MmcMemBlobDesc dstDesc;
    auto ret = RewarmAllocBlob(key, srcDesc, dstMediaType, objMeta, newBlob, dstDesc);
    if (ret != MMC_OK) {
        return ret;
    }
    auto rollback = [&](uint32_t rollbackRank) {
        RollbackRewarmObject(key, objMeta, guard, rollbackRank, dstMediaType, globalAllocator_);
    };

    if (metaNetServer_.Get() == nullptr) {
        MMC_LOG_WARN("metaNetServer_ is null, cannot copy blob for rewarm, key=" << key);
        MMC_LOG_WARN("rolling back rewarm, key=" << key);
        rollback(dstDesc.rank_);
        return MMC_ERROR;
    }

    BatchBlobCopyRequest request{{key}, {srcDesc}, {dstDesc}};
    BatchBlobCopyResponse response;
    TP_TRACE_BEGIN(TP_MMC_META_REWARM_COPY_BLOB);
    ret = metaNetServer_->SyncCall(dstDesc.rank_, request, response, TIMEOUT_SECOND);
    TP_TRACE_END(TP_MMC_META_REWARM_COPY_BLOB, ret);
    if (ret != MMC_OK || response.results_.size() != kSingleBlobCount || response.results_[0] != MMC_OK) {
        MMC_LOG_ERROR("batch copy RPC failed for rewarm, key=" << key << ", ret=" << ret);
        MMC_LOG_WARN("rolling back rewarm, key=" << key);
        rollback(dstDesc.rank_);
        return MMC_ERROR;
    }

    ret = newBlob->UpdateState(key, srcDesc.rank_, 0, MMC_WRITE_OK);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Unable to UpdateState WRITE_OK for rewarm, key=" << key << ", ret=" << ret);
        rollback(newBlob->GetDesc().rank_);
        return MMC_ERROR;
    }
    // key 级：回温目标 blob 已 READABLE，唤醒等待本 key 的并发 Get()
    objMeta->NotifyReadable();
    dstBlob = newBlob;

    guard.unlock();
    RewarmFinalize(key, newBlob, dstMediaType, srcDesc.rank_);
    guard.lock();

    return MMC_OK;
}

// ---------------------------------------------------------------------------
// rank registry
// ---------------------------------------------------------------------------
void MmcMetaManager::RemoveBackendRankLocked(const std::string &backendId, uint32_t rank)
{
    auto oldIt = backendIdRankMap_.find(backendId);
    if (oldIt != backendIdRankMap_.end()) {
        oldIt->second.erase(rank);
        if (oldIt->second.empty()) {
            backendIdRankMap_.erase(oldIt);
            backendIdRoleMap_.erase(backendId);
        }
    }
}

void MmcMetaManager::AddBackendRankLocked(const std::string &backendId, const std::string &role, uint32_t rank)
{
    if (backendId.empty()) {
        return;
    }
    backendIdRankMap_[backendId].insert(rank);
    if (role.empty()) {
        return;
    }
    // Roles must agree within a backendId. Warn on conflicts and keep the first role
    // so a default writer client cannot silently turn a memory node into a writer.
    auto ins = backendIdRoleMap_.emplace(backendId, role);
    if (!ins.second && ins.first->second != role) {
        MMC_LOG_WARN("ALLOC_LOCAL_FIRST: backendId[" << backendId << "] role conflict: keep [" << ins.first->second
                                                     << "], ignore [" << role << "] from rank " << rank);
    }
}

Result MmcMetaManager::RegisterRank(uint32_t rank, const std::string &nodeLabel, const std::string &backendId,
                                    const std::vector<uint16_t> &mediaTypes, bool storageEnabled,
                                    const std::string &role)
{
    if (rank == UINT32_MAX) {
        MMC_LOG_ERROR("RegisterRank invalid rank: " << rank);
        return MMC_INVALID_PARAM;
    }
    if (rank >= rankCapacity_) {
        MMC_LOG_ERROR("RegisterRank rejected: rank " << rank << " exceeds rank state table capacity " << rankCapacity_);
        return MMC_INVALID_PARAM;
    }
    std::unique_lock<std::shared_mutex> guard(rankRegistryMutex_);
    auto &info = rankRegistry_[rank];
    const std::string oldBackendId = info.backendId;
    info.rank = rank;
    info.nodeLabel = nodeLabel;
    info.backendId = backendId;
    info.role = role;
    info.mediaTypes.clear();
    for (const auto media : mediaTypes) {
        if (static_cast<int>(media) < MEDIA_NONE) {
            info.mediaTypes.insert(media);
        }
    }
    info.storageEnabled = storageEnabled;

    // A two-way table: rank switch backId (for IP/reconfiguration/reconnection) removes the old reverse map.
    // Otherwise, the same rank will hang on two backIds, the distribution table double-counting, and the flow of writing continues to bias backId.
    if (!oldBackendId.empty() && oldBackendId != backendId) {
        RemoveBackendRankLocked(oldBackendId, rank);
    }
    AddBackendRankLocked(backendId, role, rank);
    RebuildWriteDistributionTable();

    MMC_LOG_TRACE("RegisterRank rank=" << rank << ", node_label=" << nodeLabel << ", backend_id=" << backendId
                                       << ", role=" << role << ", media_count=" << info.mediaTypes.size()
                                       << ", storage_enabled=" << storageEnabled);
    return MMC_OK;
}

Result MmcMetaManager::UnregisterRank(uint32_t rank)
{
    std::unique_lock<std::shared_mutex> guard(rankRegistryMutex_);
    auto it = rankRegistry_.find(rank);
    if (it == rankRegistry_.end()) {
        return MMC_OK;
    }
    // Freezes the entire registration period of the rank. 0Gwriter has no medium to unmount, and must be unfrozen before the number is returned.
    if (globalAllocator_ != nullptr) {
        globalAllocator_->StopDraining({rank});
        globalAllocator_->ClearUnavailable(rank);
    }
    MMC_LOG_TRACE("UnregisterRank rank=" << rank << ", node_label=" << it->second.nodeLabel);
    const std::string backendId = it->second.backendId;
    rankRegistry_.erase(it);
    if (!backendId.empty()) {
        RemoveBackendRankLocked(backendId, rank);
    }
    RebuildWriteDistributionTable();
    return MMC_OK;
}

std::string MmcMetaManager::GetBackendId(uint32_t rank) const
{
    std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
    auto it = rankRegistry_.find(rank);
    return it == rankRegistry_.end() ? std::string() : it->second.backendId;
}

Result MmcMetaManager::ResolveRanksByNodeLabel(const std::string &nodeLabel, std::vector<uint32_t> &ranks) const
{
    ranks.clear();
    if (nodeLabel.empty()) {
        return MMC_INVALID_PARAM;
    }
    {
        std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
        for (const auto &[rank, info] : rankRegistry_) {
            if (!info.nodeLabel.empty() && info.nodeLabel == nodeLabel) {
                ranks.push_back(rank);
            }
        }
    }
    std::sort(ranks.begin(), ranks.end());
    return ranks.empty() ? MMC_OBJECT_NOT_EXISTS : MMC_OK;
}

Result MmcMetaManager::GetRegisteredRanks(std::vector<uint32_t> &ranks) const
{
    ranks.clear();
    std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
    ranks.reserve(rankRegistry_.size());
    for (const auto &[rank, info] : rankRegistry_) {
        (void)info;
        ranks.push_back(rank);
    }
    std::sort(ranks.begin(), ranks.end());
    return MMC_OK;
}

Result MmcMetaManager::GetRegisteredMediaTypes(uint32_t rank, std::vector<uint16_t> &mediaTypes) const
{
    std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
    auto it = rankRegistry_.find(rank);
    if (it == rankRegistry_.end()) {
        // Leave input unchanged for unregistered ranks. Callers handle the returned error.
        return MMC_UNMATCHED_KEY;
    }
    mediaTypes.clear();
    mediaTypes.reserve(it->second.mediaTypes.size());
    mediaTypes.assign(it->second.mediaTypes.begin(), it->second.mediaTypes.end());
    std::sort(mediaTypes.begin(), mediaTypes.end());
    return MMC_OK;
}

// ---------------------------------------------------------------------------
// kv_event
// ---------------------------------------------------------------------------
void MmcMetaManager::SetKvEventPublishActive(bool active)
{
    std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
    kvEvents_.SetPublishActive(active);
}

bool MmcMetaManager::KvEventsEnabled() const
{
    std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
    return kvEvents_.Enabled();
}

kv_event::KvEventStats MmcMetaManager::GetKvEventStats() const
{
    std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
    return kvEvents_.GetStats();
}

void MmcMetaManager::PublishClearedForAllRanks()
{
    std::vector<uint32_t> ranks;
    (void)GetRegisteredRanks(ranks);
    std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
    for (const auto rank : ranks) {
        kvEvents_.PublishCleared(rank);
    }
    MMC_LOG_TRACE("Published kv_event cleared for " << ranks.size() << " ranks");
}

Result MmcMetaManager::UpdateConfig(uint64_t leaseTtlMs, uint16_t evictThresholdHigh, uint16_t evictThresholdLow)
{
    const uint64_t newLeaseTtlMs = leaseTtlMs == 0 ? MMC_DATA_TTL_MS : leaseTtlMs;
    if (evictThresholdHigh <= evictThresholdLow) {
        MMC_LOG_ERROR("invalid evict thresholds, high=" << evictThresholdHigh << ", low=" << evictThresholdLow
                                                        << ", high must be greater than low");
        return MMC_INVALID_PARAM;
    }
    if (newLeaseTtlMs == 0) {
        MMC_LOG_ERROR("invalid leaseTtlMs, must be greater than 0, got " << leaseTtlMs);
        return MMC_INVALID_PARAM;
    }

    if (defaultTtlMs_.load(std::memory_order_relaxed) != newLeaseTtlMs) {
        MMC_LOG_TRACE("meta leaseTtlMs hot-reloaded from " << defaultTtlMs_.load(std::memory_order_relaxed) << " to "
                                                           << newLeaseTtlMs);
        defaultTtlMs_.store(newLeaseTtlMs, std::memory_order_relaxed);
    }
    const auto newThresholds = PackEvictThresholds(evictThresholdHigh, evictThresholdLow);
    const auto oldThresholds = evictThresholds_.load(std::memory_order_relaxed);
    if (oldThresholds != newThresholds) {
        MMC_LOG_TRACE("meta evict thresholds hot-reloaded from " << (oldThresholds >> kEvictThresholdShift) << "/"
                                                                 << static_cast<uint16_t>(oldThresholds) << " to "
                                                                 << evictThresholdHigh << "/" << evictThresholdLow);
        evictThresholds_.store(newThresholds, std::memory_order_relaxed);
    }
    return MMC_OK;
}

Result MmcMetaManager::UpdateDefragEvictThreshold(uint16_t defragEvictThreshold)
{
    if (defragEvictThreshold < MIN_DEFRAG_EVICT_THRESHOLD || defragEvictThreshold > MAX_DEFRAG_EVICT_THRESHOLD) {
        MMC_LOG_ERROR("invalid defrag evict waste percent threshold, value=" << defragEvictThreshold << ", must be in ["
                                                                             << MIN_DEFRAG_EVICT_THRESHOLD << ", "
                                                                             << MAX_DEFRAG_EVICT_THRESHOLD << "]");
        return MMC_INVALID_PARAM;
    }
    if (defragEvictThreshold_.load(std::memory_order_relaxed) != defragEvictThreshold) {
        MMC_LOG_TRACE("meta defragEvictThreshold hot-reloaded from "
                      << defragEvictThreshold_.load(std::memory_order_relaxed) << " to " << defragEvictThreshold);
        defragEvictThreshold_.store(defragEvictThreshold, std::memory_order_relaxed);
    }
    return MMC_OK;
}

std::string MmcMetaManager::GetBackendRole(const std::string &backendId) const
{
    std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
    auto it = backendIdRoleMap_.find(backendId);
    return (it != backendIdRoleMap_.end()) ? it->second : std::string();
}

std::vector<uint32_t> MmcMetaManager::GetRanksForBackendId(const std::string &backendId) const
{
    std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
    std::vector<uint32_t> ranks;
    auto it = backendIdRankMap_.find(backendId);
    if (it != backendIdRankMap_.end()) {
        ranks.assign(it->second.begin(), it->second.end());
    }
    return ranks;
}

void MmcMetaManager::RebuildWriteDistributionTable()
{
    // Caller needs to hold a rankRegistryMutex_writing lock
    TP_TRACE_BEGIN(TP_MMC_META_BUILD_DIST_TABLE);
    std::vector<std::string> writeBackendIds;
    std::vector<std::string> memoryBackendIds;
    for (const auto &entry : backendIdRoleMap_) {
        if (entry.second == "writer") {
            writeBackendIds.push_back(entry.first);
        } else if (entry.second == "memory") {
            memoryBackendIds.push_back(entry.first);
        } else {
            MMC_LOG_WARN("ALLOC_LOCAL_FIRST: unrecognized role [" << entry.second << "] for backendId [" << entry.first
                                                                  << "], fall back to writer");
            writeBackendIds.push_back(entry.first);
        }
    }
    std::sort(writeBackendIds.begin(), writeBackendIds.end());
    std::sort(memoryBackendIds.begin(), memoryBackendIds.end());
    std::vector<std::string> allBackendIds = writeBackendIds;
    allBackendIds.insert(allBackendIds.end(), memoryBackendIds.begin(), memoryBackendIds.end());
    writeDistributionTable_ = BuildBackendDistribution(allBackendIds, writeBackendIds, memoryBackendIds);
    MMC_LOG_DEBUG("ALLOC_LOCAL_FIRST: rebuilt write distribution table, writers="
                  << writeBackendIds.size() << ", memorys=" << memoryBackendIds.size());
    TP_TRACE_END(TP_MMC_META_BUILD_DIST_TABLE, MMC_OK);
}

std::string MmcMetaManager::SelectTargetBackendForRank(uint32_t callerRank)
{
    static thread_local std::mt19937 targetBackendRng(std::random_device{}());
    std::string callerBackendId;
    {
        std::shared_lock<std::shared_mutex> guard(rankRegistryMutex_);
        auto it = rankRegistry_.find(callerRank);
        if (it == rankRegistry_.end() || it->second.backendId.empty()) {
            MMC_LOG_DEBUG("ALLOC_LOCAL_FIRST: caller rank " << callerRank << " has no backendId");
            return std::string();
        }
        callerBackendId = it->second.backendId;
        auto roleIt = backendIdRoleMap_.find(callerBackendId);
        if (roleIt != backendIdRoleMap_.end() && roleIt->second != "writer") {
            MMC_LOG_DEBUG("ALLOC_LOCAL_FIRST: caller backendId " << callerBackendId << " is not writer");
            return std::string();
        }
        for (const auto &dist : writeDistributionTable_) {
            if (dist.writerBackendId_ == callerBackendId) {
                const BackendTarget *target = PickTargetByWeight(dist, targetBackendRng);
                return (target == nullptr) ? std::string() : target->backendId_;
            }
        }
    }
    return std::string();
}

void MmcMetaManager::ExpandLocalFirstRanks(AllocOptions &options, uint32_t callerRank)
{
    if ((options.flags_ & 0xFF) != ALLOC_LOCAL_FIRST) {
        return;
    }
    static thread_local std::mt19937 expandRanksRng(std::random_device{}());
    TP_TRACE_BEGIN(TP_MMC_META_LOCAL_FIRST_EXPAND_RANK);
    const std::string targetBackendId = SelectTargetBackendForRank(callerRank);
    // Filling local debug fields (fellback logs), not participating in network sequencing
    options.callerRank_ = callerRank;
    options.targetBackendId_ = targetBackendId;
    if (targetBackendId.empty()) {
        MMC_LOG_ERROR("ALLOC_LOCAL_FIRST: no target backendId for caller rank " << callerRank
                                                                                << ", falling back to ALLOC_ARRANGE");
        options.flags_ = (options.flags_ & ~0xFF) | ALLOC_ARRANGE;
        TP_TRACE_END(TP_MMC_META_LOCAL_FIRST_EXPAND_RANK, MMC_ERROR);
        return;
    }
    std::vector<uint32_t> targetRanks = GetRanksForBackendId(targetBackendId);
    std::shuffle(targetRanks.begin(), targetRanks.end(), expandRanksRng);
    options.preferredRank_ = std::move(targetRanks);
    MMC_LOG_DEBUG("ALLOC_LOCAL_FIRST: caller rank " << callerRank << ", target backendId[" << targetBackendId
                                                    << "], ranks=" << targetRanks.size());
    TP_TRACE_END(TP_MMC_META_LOCAL_FIRST_EXPAND_RANK, MMC_OK);
}

} // namespace mmc
} // namespace ock
