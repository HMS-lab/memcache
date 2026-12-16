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
#ifndef MEM_FABRIC_MMC_GLOBAL_ALLOCATOR_H
#define MEM_FABRIC_MMC_GLOBAL_ALLOCATOR_H

#include "nlohmann/json.hpp"

#include "mmc_blob_allocator.h"
#include "mmc_locality_strategy.h"
#include "mmc_read_write_lock.h"
#include "mmc_meta_metric_manager.h"

namespace ock {
namespace mmc {

constexpr int LEVEL_BASE = 100;

using MmcMemPoolInitInfo = std::map<MmcLocation, MmcLocalMemlInitInfo>;

inline std::ostream &operator<<(std::ostream &os, const std::vector<MmcMemBlobPtr> &vec)
{
    os << ", Rank[";
    for (size_t i = 0; i < vec.size(); ++i) {
        if (i > 0) {
            os << ", ";
        }
        os << vec[i]->Rank();
    }
    os << "]";
    return os;
}

class MmcGlobalAllocator : public MmcReferable {
public:
    explicit MmcGlobalAllocator(uint32_t rankCapacity = MMC_DEFAULT_META_RANK_CAPACITY)
        : drainingFlags_(rankCapacity), unavailableFlags_(rankCapacity)
    {}

    /**
     * @brief
     * Implements the blob allocation strategy.
     * @param allocOpt
     * 1. When preferredRank is empty (in practice, there is at least one local rank), numBlobs can be any value
     *    <= MAX_BLOB_COPIES.
     * 2. When preferredRank is nonempty, ranks must be unique, and the number of ranks must be <= numBlobs.
     * 3. When preferredRank contains more than one rank, allocation is always forced. For example:
     *    with replicaNum=4 and preferredLocalServiceIDs=[0,1], allocate one replica on each of ranks 0 and 1.
     *    Allocate the remaining two replicas using the default strategy, excluding ranks already allocated to.
     * @param blobs
     * @return Result
     */
    Result Alloc(const AllocOptions &allocOpt, std::vector<MmcMemBlobPtr> &blobs)
    {
        // ALLOC_LOCAL_FIRST: preferredRank_ contains candidate local ranks; numBlobs >= preferredRank_.size() is not
        // required.
        bool isLocalFirst = (allocOpt.flags_ & 0xFF) == ALLOC_LOCAL_FIRST;
        const bool isSession = (allocOpt.flags_ & 0xFFU) == ALLOC_SESSION_AFFINITY;
        if (!HasValidPreferredRanks(allocOpt, isLocalFirst, isSession)) {
            return MMC_ERROR;
        }

        AllocOptions allocReq = allocOpt;
        if (allocReq.mediaType_ == MEDIA_NONE) {
            allocReq.mediaType_ = static_cast<uint16_t>(GetTopLayerMediumType());
        }
        std::unordered_set<uint32_t> excludeRanks;
        if (HasExcludedForcedRank(allocReq, excludeRanks)) {
            return MMC_NOT_ENOUGH_MEMORY;
        }
        if (isSession) {
            globalAllocLock_.LockRead();
            const auto ret = InnerAlloc(allocReq, blobs, excludeRanks);
            globalAllocLock_.UnlockRead();
            if (ret != MMC_OK) {
                Free(blobs);
            }
            return ret;
        }
        // For ALLOC_LOCAL_FIRST, HandleAlloc expanded preferredRank_ to all ranks on this node.
        if (isLocalFirst) {
            return AllocLocalFirst(allocReq, blobs, excludeRanks);
        }
        if (allocReq.preferredRank_.size() <= 1u) {
            return AllocSingleCandidate(allocReq, blobs, excludeRanks);
        }
        return AllocPreferredRanks(allocReq, blobs, excludeRanks);
    }

    void Free(std::vector<MmcMemBlobPtr> &blobs) noexcept
    {
        for (const auto &blob : blobs) {
            Free(blob);
        }
        blobs.clear();
    }

    Result Free(const MmcMemBlobPtr &blob)
    {
        if (blob == nullptr) {
            MMC_LOG_ERROR("Free blob failed, blob is nullptr");
            return MMC_INVALID_PARAM;
        }
        if (blob->Type() == MEDIA_SSD) {
            MMC_LOG_DEBUG("Free SSD blob (UBS IO managed), skipping allocator release, blob: " << blob->GetDesc());
            return MMC_OK;
        }
        globalAllocLock_.LockRead();
        const MmcLocation location{blob->Rank(), static_cast<MediaType>(blob->Type())};
        const auto iter = allocators_.find(location);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Free blob failed, location not found, rank: " << location.rank_
                                                                         << ", mediaType: " << location.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Free blob failed, allocator is nullptr");
            return MMC_ERROR;
        }
        Result ret = allocator->Release(blob);
        if (ret == MMC_OK && static_cast<int>(location.mediaType_) < MEDIA_NONE) {
            SubSat(usedSize_[location.mediaType_], blob->AllocSize());
        }
        globalAllocLock_.UnlockRead();
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("Free blob failed, blob: " << blob->GetDesc());
        }
        return ret;
    };

    Result Mount(const MmcLocation &loc, const MmcLocalMemlInitInfo &localMemInitInfo, bool enableMaxValueMode = false)
    {
        if (loc.rank_ >= drainingFlags_.size()) {
            MMC_LOG_ERROR("rank " << loc.rank_ << " exceeds rank state table size " << drainingFlags_.size()
                                  << ", reject mount");
            return MMC_INVALID_PARAM;
        }
        globalAllocLock_.LockWrite();
        auto iter = allocators_.find(loc);
        if (iter != allocators_.end()) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_INFO("not need mount at the existing position, loc: " << loc);
            return MMC_OK;
        }

        MMC_LOG_INFO("GlobalAllocator Mount " << loc << " enableMaxValueMode:" << enableMaxValueMode);
        auto allocator = MmcBlobAllocator::Create(loc, localMemInitInfo, enableMaxValueMode, &maxAlignedSize_);
        if (allocator == nullptr) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Failed to create blob allocator, loc: " << loc);
            return MMC_MALLOC_FAILED;
        }
        allocators_.emplace(loc, allocator);
        enableMaxValueMode_.store(enableMaxValueMode, std::memory_order_relaxed);
        if (static_cast<int>(loc.mediaType_) < MEDIA_NONE) {
            totalSize_[loc.mediaType_].fetch_add(allocator->GetUsageInfo().first, std::memory_order_relaxed);
        }

        MMC_LOG_TRACE("Mount bm on " << loc << ", capacity:" << localMemInitInfo.capacity_ << "  successfully");
        globalAllocLock_.UnlockWrite();
        return MMC_OK;
    }

    Result Start(const MmcLocation &loc)
    {
        globalAllocLock_.LockRead();
        const auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("location not found, rank: " << loc.rank_ << ", mediaType: " << loc.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Start failed, allocator is nullptr");
            return MMC_ERROR;
        }
        allocator->Start();
        globalAllocLock_.UnlockRead();
        return MMC_OK;
    }

    Result Stop(const MmcLocation &loc)
    {
        globalAllocLock_.LockRead();
        const auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("location not found, rank: " << loc.rank_ << ", mediaType: " << loc.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Stop failed, allocator is nullptr");
            return MMC_ERROR;
        }
        allocator->Stop();
        MMC_LOG_TRACE("Stop one bm successfully, loc: " << loc);
        globalAllocLock_.UnlockRead();
        return MMC_OK;
    }

    Result Unmount(const MmcLocation &loc)
    {
        globalAllocLock_.LockWrite();
        auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Cannot find the given {rank:" << loc.rank_ << ", type:" << loc.mediaType_
                                                         << "} in the mem pool");
            return MMC_INVALID_PARAM;
        }
        if (iter->second == nullptr) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Unmount failed, allocator is nullptr");
            return MMC_ERROR;
        }
        if (!iter->second->CanUnmount()) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Cannot unmount the given {rank:" << loc.rank_ << ", type:" << loc.mediaType_
                                                            << "}  in the mem pool, space is in use");
            return MMC_INVALID_PARAM;
        }
        if (static_cast<int>(loc.mediaType_) < MEDIA_NONE) {
            const auto usage = iter->second->GetUsageInfo();
            SubSat(totalSize_[loc.mediaType_], usage.first);
            SubSat(usedSize_[loc.mediaType_], usage.second);
        }
        allocators_.erase(iter);
        MMC_LOG_DEBUG("Unmount one bm successfully, loc: " << loc);
        globalAllocLock_.UnlockWrite();
        return MMC_OK;
    }

    // Dead node cleanup: discard the entire allocator without checking allocatedSize_==0.
    Result ForceUnmount(const MmcLocation &loc)
    {
        globalAllocLock_.LockWrite();
        auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockWrite();
            return MMC_OK;
        }
        // For dead nodes, RemoveBlobsForDeadRank discards blobs without calling Free, so usedSize_ still includes
        // this rank's usage. Subtract the allocator's actual capacity and usage, as in Unmount, to prevent Mount
        // from counting them again after reconnection.
        if (static_cast<int>(loc.mediaType_) < MEDIA_NONE && iter->second != nullptr) {
            const auto usage = iter->second->GetUsageInfo();
            SubSat(totalSize_[loc.mediaType_], usage.first);
            SubSat(usedSize_[loc.mediaType_], usage.second);
        }
        allocators_.erase(iter);
        globalAllocLock_.UnlockWrite();
        MMC_LOG_WARN("ForceUnmount bm for dead rank, loc: " << loc);
        return MMC_OK;
    }

    Result BuildFromBlobs(const MmcLocation &location, std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList)
    {
        globalAllocLock_.LockRead();
        const auto iter = allocators_.find(location);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Build from blobs failed, location not found, rank: " << location.rank_ << ", mediaType: "
                                                                                << location.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("BuildFromBlobs failed, allocator is nullptr");
            return MMC_ERROR;
        }
        const bool needUpdateUsage = static_cast<int>(location.mediaType_) < MEDIA_NONE;
        const uint64_t usedBefore = needUpdateUsage ? allocator->GetUsageInfo().second : 0;
        Result ret = allocator->BuildFromBlobs(blobList);
        if (ret == MMC_OK && needUpdateUsage) {
            const uint64_t usedAfter = allocator->GetUsageInfo().second;
            if (usedAfter > usedBefore) {
                usedSize_[location.mediaType_].fetch_add(usedAfter - usedBefore, std::memory_order_relaxed);
            }
        }
        globalAllocLock_.UnlockRead();
        return ret;
    }

    // Check whether (rank, media) still has allocated blobs to allow an early exit before disconnection cleanup.
    bool HasAllocatedBlobs(uint32_t rank, MediaType media)
    {
        globalAllocLock_.LockRead();
        auto iter = allocators_.find(MmcLocation{rank, media});
        bool has = (iter != allocators_.end() && iter->second != nullptr && !iter->second->CanUnmount());
        globalAllocLock_.UnlockRead();
        return has;
    }

    void GetUsedInfo(uint64_t (&totalSize)[MEDIA_NONE], uint64_t (&usedSize)[MEDIA_NONE])
    {
        // Hot path: read the approximate per-media counters instead of taking
        // the global lock and walking every rank allocator.
        for (int i = 0; i < MEDIA_NONE; ++i) {
            totalSize[i] = totalSize_[i].load(std::memory_order_relaxed);
            usedSize[i] = usedSize_[i].load(std::memory_order_relaxed);
        }

        // Draining rank does not participate in distribution (Alloc skips), but its capacity is in the counter that is still in use above.
        // If you use it directly to calculate the water level, it'll be in the middle and later stages.
        // Eviction does not start when the live ranks are full but the global watermark stays low. Writes keep failing with -3016.
        // So here's the water level of the "distributable pool" where you're taking the water and the actual occupancy from the total.
        // Use allocatedSize_ (including the actual number of applications for alignment/padding) instead of resetSize_ (the size of the logical content).
        const auto drainingRanks = GetDrainingRanks();
        if (drainingRanks.empty()) {
            return;
        }
        globalAllocLock_.LockRead();
        for (const auto &entry : allocators_) {
            const auto &location = entry.first;
            const auto &allocator = entry.second;
            if (allocator == nullptr || drainingRanks.find(location.rank_) == drainingRanks.end()) {
                continue;
            }
            const int media = static_cast<int>(location.mediaType_);
            if (media < 0 || media >= MEDIA_NONE) {
                continue;
            }
            const auto usage = allocator->GetUsageInfo(); // {capacity_, allocatedSize_}
            // The counter is similar. It's saturated, so it doesn't have to be negative.
            totalSize[media] = totalSize[media] > usage.first ? totalSize[media] - usage.first : 0;
            usedSize[media] = usedSize[media] > usage.second ? usedSize[media] - usage.second : 0;
        }
        globalAllocLock_.UnlockRead();
    }

    uint64_t GetFreeSpace(MediaType type)
    {
        if (type == MEDIA_NONE || type == MEDIA_SSD) {
            return 0;
        }
        uint64_t totalSize[MEDIA_NONE] = {0};
        uint64_t usedSize[MEDIA_NONE] = {0};
        GetUsedInfo(totalSize, usedSize);
        return totalSize[type] - usedSize[type];
    }

    /**
     * @brief Get the largest contiguous free block size across all ranks for the specified medium.
     * @param type    [in] Medium type; MEDIA_NONE indicates the top-layer medium.
     * @return Largest contiguous free block size, or 0 if no allocator is available.
     */
    uint64_t GetMaxContiguousFreeSize(MediaType type)
    {
        if (type == MEDIA_NONE) {
            type = GetTopLayerMediumType();
        }
        if (type == MEDIA_NONE || type == MEDIA_SSD) {
            return 0;
        }
        globalAllocLock_.LockRead();
        uint64_t maxFreeSize = 0;
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != type || allocator == nullptr) {
                continue;
            }
            maxFreeSize = std::max(maxFreeSize, allocator->GetMaxContiguousFreeSize());
        }
        globalAllocLock_.UnlockRead();
        return maxFreeSize;
    }

    /**
     * @brief Get the total free space and largest contiguous free block size for the specified location.
     * @param loc    [in] Location (rank + medium).
     * @return (total free space, largest contiguous free block size), or (0, 0) if the location does not exist.
     */
    std::pair<uint64_t, uint64_t> GetLocFreeSummary(const MmcLocation &loc)
    {
        if (loc.mediaType_ == MEDIA_NONE || loc.mediaType_ == MEDIA_SSD) {
            return {0, 0};
        }
        globalAllocLock_.LockRead();
        std::pair<uint64_t, uint64_t> freeSummary{0, 0};
        const auto iter = allocators_.find(loc);
        if (iter != allocators_.end() && iter->second != nullptr) {
            const auto usage = iter->second->GetUsageInfo();
            freeSummary.first = usage.first - usage.second;
            freeSummary.second = iter->second->GetMaxContiguousFreeSize();
        }
        globalAllocLock_.UnlockRead();
        return freeSummary;
    }

    /**
     * @brief Get a snapshot of free address ranges in the specified location's allocator addressTree
     *        (absolute GVA addresses).
     * @param loc    [in] Location (rank + medium).
     * @return List of free address ranges, or an empty list if the location does not exist.
     */
    std::vector<SpaceRange> GetFreeSegments(const MmcLocation &loc)
    {
        if (loc.mediaType_ == MEDIA_NONE || loc.mediaType_ == MEDIA_SSD) {
            return {};
        }
        globalAllocLock_.LockRead();
        std::vector<SpaceRange> segments;
        const auto iter = allocators_.find(loc);
        if (iter != allocators_.end() && iter->second != nullptr) {
            segments = iter->second->GetFreeSegments();
        }
        globalAllocLock_.UnlockRead();
        return segments;
    }

    /**
     * @brief List all mounted locations (rank + medium) for the specified medium in map order (ascending rank).
     * @param type    [in] Medium type.
     * @return List of locations, or an empty list if no allocators are mounted.
     */
    std::vector<MmcLocation> GetMediaLocations(MediaType type)
    {
        std::vector<MmcLocation> locations;
        if (type == MEDIA_NONE || type == MEDIA_SSD) {
            return locations;
        }
        globalAllocLock_.LockRead();
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ == type && allocator != nullptr) {
                locations.push_back(loc);
            }
        }
        globalAllocLock_.UnlockRead();
        return locations;
    }

    /**
     * @brief Check whether allocation failed due to fragmentation: total free space is sufficient, but the request
     *        exceeds the largest contiguous free block in the system.
     * @param media       [in] Medium type; MEDIA_NONE indicates the top-layer medium.
     * @param wantSize    [in] Requested blob data size.
     * @return true if fragmentation is the cause and forced eviction can free enough contiguous memory for the request.
     */
    bool IsFragmentation(MediaType media, uint64_t wantSize)
    {
        if (media == MEDIA_NONE) {
            media = GetTopLayerMediumType();
        }
        if (media == MEDIA_NONE || media == MEDIA_SSD) {
            return false;
        }
        auto alignedSize = MmcBlobAllocator::AllocSizeAlignUp(wantSize);
        // In max mode, use the largest historical aligned size to match MmcBlobAllocator::Alloc.
        if (enableMaxValueMode_.load(std::memory_order_relaxed)) {
            alignedSize = std::max(alignedSize, GetMaxAlignedSize());
        }
        // Insufficient total free space means capacity exhaustion, not fragmentation. Handle it through normal
        // watermark eviction, which can move data to a lower-layer medium. Forced eviction discards data directly
        // and should not be triggered by insufficient capacity.
        if (GetFreeSpace(media) < alignedSize) {
            return false;
        }
        bool hasFragmentedRank = false;
        globalAllocLock_.LockRead();
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != media || allocator == nullptr) {
                continue;
            }
            auto [total, used] = allocator->GetUsageInfo();
            uint64_t freeSpace = (total >= used) ? (total - used) : 0;
            if (freeSpace < alignedSize) {
                continue;
            }
            if (allocator->IsFragmentedFor(alignedSize)) {
                hasFragmentedRank = true;
            } else if (allocator->CanAlloc(wantSize)) {
                globalAllocLock_.UnlockRead();
                return false;
            }
        }
        globalAllocLock_.UnlockRead();
        return hasFragmentedRank;
    }

    /**
     * @brief Get ranks on the specified medium that cannot satisfy the request due to fragmentation, to restrict
     *        the target ranks for forced eviction. Each rank has an independent GVA address space; freeing memory
     *        on another rank cannot create contiguous memory on the rank where allocation failed.
     *        Alloc can fail on any rank through ArrangeLocality/RandomAssign, so check all mounted ranks.
     * @param media          [in] Medium type; MEDIA_NONE indicates the top-layer medium.
     * @param wantSize       [in] Requested blob data size.
     * @return Fragmented ranks (total free space >= request, but largest contiguous free block < request or slab
     *         class cannot satisfy it), or an empty list if no ranks are fragmented.
     */
    std::vector<uint32_t> GetFragmentedRanks(MediaType media, uint64_t wantSize)
    {
        if (media == MEDIA_NONE) {
            media = GetTopLayerMediumType();
        }
        if (media == MEDIA_NONE || media == MEDIA_SSD) {
            return {};
        }
        auto alignedSize = MmcBlobAllocator::AllocSizeAlignUp(wantSize);
        if (enableMaxValueMode_.load(std::memory_order_relaxed)) {
            alignedSize = std::max(alignedSize, GetMaxAlignedSize());
        }
        std::vector<uint32_t> ranks;
        globalAllocLock_.LockRead();
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != media || allocator == nullptr) {
                continue;
            }
            auto [total, used] = allocator->GetUsageInfo();
            uint64_t freeSpace = (total >= used) ? (total - used) : 0;
            // Skip ranks with insufficient total free space: evicting a few keys cannot resolve capacity exhaustion.
            if (freeSpace >= alignedSize && allocator->IsFragmentedFor(alignedSize)) {
                ranks.push_back(loc.rank_);
            }
        }
        globalAllocLock_.UnlockRead();
        return ranks;
    }

    MediaType GetTopLayerMediumType()
    {
        MediaType result = MEDIA_NONE;
        globalAllocLock_.LockRead();
        for (const auto &[location, allocator] : allocators_) {
            result = location.mediaType_;
            break;
        }
        globalAllocLock_.UnlockRead();
        return result;
    }

    bool IsAboveUsageRatio(MediaType type, uint16_t watermark)
    {
        if (type == MEDIA_NONE || type == MEDIA_SSD || watermark == 0) {
            return false;
        }
        globalAllocLock_.LockRead();
        uint64_t total = 0;
        uint64_t used = 0;
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != type || allocator == nullptr) {
                continue;
            }
            auto [t, u] = allocator->GetUsageInfo();
            total += t;
            used += u;
        }
        globalAllocLock_.UnlockRead();
        if (total == 0) {
            return false;
        }
        if (used > std::numeric_limits<uint64_t>::max() / LEVEL_BASE) {
            MMC_LOG_ERROR("overflow in IsAboveUsageRatio: used=" << used << ", LEVEL_BASE=" << LEVEL_BASE);
            return false;
        }
        return (used * LEVEL_BASE / total) >= watermark;
    }

    std::vector<MediaType> GetNeedEvictList(const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarks,
                                            std::vector<uint16_t> &nowMemoryThresholds, MediaType media,
                                            uint64_t wantAllocSize)
    {
        if (media == MEDIA_NONE) {
            media = GetTopLayerMediumType();
        }
        std::vector<MediaType> results;
        uint64_t totalSize[MEDIA_NONE] = {0};
        uint64_t usedSize[MEDIA_NONE] = {0};
        GetUsedInfo(totalSize, usedSize);
        for (int i = MEDIA_NONE - 1; i >= 0; i--) {
            if (static_cast<MediaType>(i) == MEDIA_SSD) {
                continue;
            }
            uint16_t level = evictWatermarks[i].first;
            if (usedSize[i] > std::numeric_limits<uint64_t>::max() / LEVEL_BASE ||
                (level != 0 && (totalSize[i] > std::numeric_limits<uint64_t>::max() / level))) {
                MMC_LOG_ERROR("overflow: usedSize: " << usedSize[i] << ", LEVEL_BASE: " << LEVEL_BASE
                                                     << ", totalSize: " << totalSize[i] << ", level: " << level);
                continue;
            }
            if (usedSize[i] * LEVEL_BASE > totalSize[i] * level) {
                uint16_t nowMemoryThreshold = usedSize[i] * LEVEL_BASE / totalSize[i];
                results.push_back(static_cast<MediaType>(i));
                nowMemoryThresholds.push_back(nowMemoryThreshold);
                MMC_LOG_DEBUG("Medium " << static_cast<MediaType>(i) << " need evict, usedSize: " << usedSize[i]
                                        << ", totalSize: " << totalSize[i]);
            } else {
                if (media == static_cast<MediaType>(i) && (totalSize[i] - usedSize[i] < wantAllocSize)) {
                    MMC_LOG_WARN("Medium " << static_cast<MediaType>(i)
                                           << " need evict, but the alloc size of req is greater than remain, and it "
                                              "does not meet the conditions of high evict level , the "
                                              "elimination cannot be triggered, usedSize: "
                                           << usedSize[i] << ", totalSize: " << totalSize[i]
                                           << ", wantAllocSize: " << wantAllocSize);
                }
            }
        }
        return results;
    }

    nlohmann::json GetAllSegmentInfo()
    {
        globalAllocLock_.LockRead();
        nlohmann::json segmentArray = nlohmann::json::array();
        for (const auto &[fst, snd] : allocators_) {
            const auto &allocator = snd;
            if (allocator == nullptr) {
                MMC_LOG_ERROR("allocator is nullptr");
                continue;
            }
            segmentArray.push_back(allocator->GetInfo());
        }
        globalAllocLock_.UnlockRead();
        return segmentArray;
    }

    uint64_t GetMaxAlignedSize() const
    {
        return maxAlignedSize_.load(std::memory_order_relaxed);
    }

    /**
     * @brief set a shipment of runks as draining: drain these runks no longer participate in distribution (Alloc skips)
     * @param ranks [in] rank list, repeat/do not exist safe
     */
    void StartDraining(const std::vector<uint32_t> &ranks)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        for (const auto rank : ranks) {
            SetRankFlag(drainingFlags_, rank);
        }
    }

    /**
     * @brief atoms collects a shipment of runks to be drain: return to what is really received this time (not previously in the draining collection).
     *        The same rank is only taken from the same caller to avoid moving the same copies.
     *        semantic equivalent to "rinding rank + mark them as drawing", but check with mark
     *        Finish within the same lock and there are no windows that read the old collection on both calls.
     */
    std::vector<uint32_t> TryStartDraining(const std::vector<uint32_t> &ranks)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        std::vector<uint32_t> claimed;
        claimed.reserve(ranks.size());
        for (const auto rank : ranks) {
            if (IsRankFlagSet(unavailableFlags_, rank)) {
                continue; // Entered unmounted process, no longer used as a migration source
            }
            if (SetRankFlag(drainingFlags_, rank)) {
                claimed.push_back(rank);
            }
        }
        return claimed;
    }

    /**
     * @brief clears the driving tag for the specified rank
     */
    void StopDraining(const std::vector<uint32_t> &ranks)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        for (const auto rank : ranks) {
            ClearRankFlag(drainingFlags_, rank);
        }
    }

    /**
     * @brief whether or not it is in the drawing state
     */
    bool IsDraining(uint32_t rank) const
    {
        return IsRankFlagSet(drainingFlags_, rank);
    }

    /**
     * @brief Current drawing rank snapshot (used when drinking source selected)
     */
    std::unordered_set<uint32_t> GetDrainingRanks() const
    {
        std::unordered_set<uint32_t> ranks;
        for (size_t rank = 0; rank < drainingFlags_.size(); ++rank) {
            if (drainingFlags_[rank].load(std::memory_order_relaxed)) {
                ranks.insert(rank);
            }
        }
        return ranks;
    }

    /**
     * @brief tag rank unread/written: new Alloc refused at the entrance when the call was unloaded.
     *        Alloc was assigned to check and roll back twice before the release; it was not cleared until the rank remount.
     * @return true means this new insertion (recovered when the caller fails to roll back)
     */
    bool MarkUnavailable(uint32_t rank)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        return SetRankFlag(unavailableFlags_, rank);
    }

    /**
     * @brief rank resumes read-and-writable after re-registration (Mount successfully)
     */
    void ClearUnavailable(uint32_t rank)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        ClearRankFlag(unavailableFlags_, rank);
    }

    /**
     * @brief rank entered the dry/ unmount process (not read/writeable)
     */
    bool IsUnavailable(uint32_t rank) const
    {
        return IsRankFlagSet(unavailableFlags_, rank);
    }

private:
    bool HasValidPreferredRanks(const AllocOptions &allocOpt, bool isLocalFirst, bool isSession) const
    {
        std::unordered_set<uint32_t> uniqueRanks(allocOpt.preferredRank_.begin(), allocOpt.preferredRank_.end());
        if ((!isLocalFirst && !isSession && allocOpt.numBlobs_ < allocOpt.preferredRank_.size()) ||
            uniqueRanks.size() != allocOpt.preferredRank_.size()) {
            MMC_LOG_ERROR("Invalid alloc option: " << allocOpt);
            return false;
        }
        return true;
    }

    Result AllocSingleCandidate(const AllocOptions &allocReq, std::vector<MmcMemBlobPtr> &blobs,
                                std::unordered_set<uint32_t> &excludeRanks)
    {
        globalAllocLock_.LockRead();
        auto ret = InnerAlloc(allocReq, blobs, excludeRanks);
        globalAllocLock_.UnlockRead();
        if (ret != MMC_OK) {
            Free(blobs);
            if (ret == MMC_NOT_ENOUGH_MEMORY) {
                // Capacity failure is retryable. Avoid ERROR because callers can retry or change targets.
                MMC_LOG_WARN("Simple alloc out of space, ret: " << ret << ", allocReq: " << allocReq);
            } else {
                MMC_LOG_ERROR("Simple alloc failed, ret: " << ret << ", allocReq: " << allocReq);
            }
        }
        return ret;
    }

    Result AllocPreferredRanks(const AllocOptions &allocReq, std::vector<MmcMemBlobPtr> &blobs,
                               std::unordered_set<uint32_t> &excludeRanks)
    {
        globalAllocLock_.LockRead();
        Result result{};
        for (const uint32_t rank : allocReq.preferredRank_) {
            AllocOptions tmpAllocReq = allocReq;
            tmpAllocReq.preferredRank_ = {rank};
            tmpAllocReq.numBlobs_ = 1u;
            tmpAllocReq.flags_ = static_cast<uint32_t>(ALLOC_FORCE_BY_RANK);
            if ((result = InnerAlloc(tmpAllocReq, blobs, excludeRanks)) != MMC_OK) {
                MMC_LOG_ERROR("Force alloc failed, result: " << result << ", allocReq: " << tmpAllocReq);
                globalAllocLock_.UnlockRead();
                Free(blobs);
                return result;
            }
        }
        excludeRanks.insert(allocReq.preferredRank_.begin(), allocReq.preferredRank_.end());
        if (allocReq.numBlobs_ - allocReq.preferredRank_.size() > 0) {
            AllocOptions tmpAllocReq = allocReq;
            tmpAllocReq.numBlobs_ = allocReq.numBlobs_ - allocReq.preferredRank_.size();
            tmpAllocReq.flags_ = static_cast<uint32_t>(ALLOC_RANDOM);
            if ((result = InnerAlloc(tmpAllocReq, blobs, excludeRanks)) != MMC_OK) {
                MMC_LOG_ERROR("Arrange alloc failed, result: " << result << ", allocReq: " << tmpAllocReq);
                globalAllocLock_.UnlockRead();
                Free(blobs);
                return result;
            }
        }
        globalAllocLock_.UnlockRead();
        if (blobs.size() != allocReq.numBlobs_) {
            MMC_LOG_ERROR("More alloc failed, " << allocReq << blobs);
            Free(blobs);
            return MMC_ERROR;
        }
        MMC_LOG_DEBUG("More alloc, " << allocReq << blobs);
        return MMC_OK;
    }

    Result AllocLocalFirst(const AllocOptions &allocReq, std::vector<MmcMemBlobPtr> &blobs,
                           std::unordered_set<uint32_t> &excludeRanks)
    {
        globalAllocLock_.LockRead();
        auto ret = InnerAlloc(allocReq, blobs, excludeRanks);
        if (ret == MMC_OK) {
            globalAllocLock_.UnlockRead();
            return ret;
        }
        // If all ranks on the weighted backend lack space or go offline, retry randomly across ranks.
        // We hold globalAllocLock_ for reading and Free() calls Free(blob), which takes LockRead() again.
        // A queued Mount/Unmount writer can deadlock recursive reads on nonrecursive std::shared_mutex.
        // Unlock before freeing and reacquire for fallback, as at other Free call sites.
        globalAllocLock_.UnlockRead();
        Free(blobs);
        globalAllocLock_.LockRead();
        excludeRanks.clear();
        // Exclude draining ranks even on random fallback to avoid writing back to the source.
        AllocOptions randomReq = allocReq;
        randomReq.flags_ = static_cast<uint32_t>(ALLOC_RANDOM);
        randomReq.preferredRank_.clear();
        MmcMetaMetricManager::GetInstance().IncrementLocalFirstFallbackCounter();
        MMC_LOG_WARN("ALLOC_LOCAL_FIRST: target backendId[" << allocReq.targetBackendId_ << "] alloc failed for "
                                                            << "callerRank=" << allocReq.callerRank_
                                                            << ", retry with ALLOC_RANDOM");
        ret = InnerAlloc(randomReq, blobs, excludeRanks);
        globalAllocLock_.UnlockRead();
        if (ret != MMC_OK) {
            Free(blobs);
            MMC_LOG_ERROR("Local first alloc failed, ret: " << ret << ", allocReq: " << allocReq);
        }
        return ret;
    }

    bool HasExcludedForcedRank(const AllocOptions &allocReq, const std::unordered_set<uint32_t> &excludeRanks)
    {
        // MmcLocalityStrategy::ForceAssign lacks excludeRanks, so reject excluded targets here.
        // InnerAlloc filters ARRANGE, RANDOM and LOCAL_FIRST candidates using excludeRanks.
        // Rejecting a whole request here would lose good local ranks when only one is draining.
        if ((allocReq.flags_ & 0xFF) == ALLOC_FORCE_BY_RANK && !allocReq.preferredRank_.empty()) {
            for (const auto rank : allocReq.preferredRank_) {
                if (IsRankExcluded(rank, excludeRanks)) {
                    // Drain workers change targets only for capacity error -3016. Return it instead of MMC_ERROR
                    // so another drain marking the destination mid-migration redirects the copy
                    // and prevents stranded data on a draining rank.
                    MMC_LOG_WARN("Alloc rejected: rank " << rank << " is draining, req: " << allocReq);
                    return true;
                }
            }
        }
        return false;
    }

    static bool IsRankFlagSet(const std::vector<std::atomic<bool>> &flags, uint32_t rank)
    {
        return rank < flags.size() && flags[rank].load(std::memory_order_acquire);
    }

    static bool SetRankFlag(std::vector<std::atomic<bool>> &flags, uint32_t rank)
    {
        if (rank >= flags.size()) {
            MMC_LOG_ERROR("rank " << rank << " exceeds rank state table size " << flags.size()
                                  << ", drain/unavailable state is not recorded");
            return false;
        }
        return !flags[rank].exchange(true, std::memory_order_acq_rel);
    }

    static void ClearRankFlag(std::vector<std::atomic<bool>> &flags, uint32_t rank)
    {
        if (rank >= flags.size()) {
            MMC_LOG_ERROR("rank " << rank << " exceeds rank state table size " << flags.size() << ", clear is ignored");
            return;
        }
        flags[rank].store(false, std::memory_order_release);
    }

    bool IsRankExcluded(uint32_t rank, const std::unordered_set<uint32_t> &excludeRanks) const
    {
        if (excludeRanks.find(rank) != excludeRanks.end()) {
            return true;
        }
        if (rank < drainingFlags_.size() && drainingFlags_[rank].load(std::memory_order_relaxed)) {
            return true;
        }
        return rank < unavailableFlags_.size() && unavailableFlags_[rank].load(std::memory_order_relaxed);
    }

    static void SubSat(std::atomic<uint64_t> &value, uint64_t delta)
    {
        uint64_t current = value.load(std::memory_order_relaxed);
        while (current >= delta && !value.compare_exchange_weak(current, current - delta, std::memory_order_relaxed)) {}
    }

    Result InnerAlloc(const AllocOptions &allocReq, std::vector<MmcMemBlobPtr> &blobs,
                      std::unordered_set<uint32_t> &excludeRanks)
    {
        if (allocators_.empty()) {
            MMC_LOG_ERROR("Alloc allocators_ is empty");
            return MMC_ERROR;
        }
        const size_t blobCountBefore = blobs.size();
        Result ret;
        switch (allocReq.flags_ & 0xFF) {
            case ALLOC_ARRANGE:
                ret = MmcLocalityStrategy::ArrangeLocality(allocators_, allocReq, blobs, excludeRanks, drainingFlags_,
                                                           unavailableFlags_);
                break;

            case ALLOC_FORCE_BY_RANK:
                ret = MmcLocalityStrategy::ForceAssign(allocators_, allocReq, blobs);
                break;

            case ALLOC_RANDOM:
                ret = MmcLocalityStrategy::RandomAssign(allocators_, allocReq, blobs, excludeRanks, drainingFlags_,
                                                        unavailableFlags_);
                break;

            case ALLOC_SESSION_AFFINITY:
            case ALLOC_LOCAL_FIRST:
                ret = MmcLocalityStrategy::AssignByRankOrder(allocators_, allocReq, blobs, excludeRanks, drainingFlags_,
                                                             unavailableFlags_);
                break;

            default:
                ret = MmcLocalityStrategy::ArrangeLocality(allocators_, allocReq, blobs, excludeRanks, drainingFlags_,
                                                           unavailableFlags_);
                break;
        }
        // Count every blob produced by this call, including partially allocated
        // blobs on failure; Alloc() frees them through Free(), which subtracts.
        for (size_t i = blobCountBefore; i < blobs.size(); ++i) {
            const auto &blob = blobs[i];
            if (blob != nullptr && static_cast<int>(blob->Type()) < MEDIA_NONE) {
                usedSize_[blob->Type()].fetch_add(blob->AllocSize(), std::memory_order_relaxed);
            }
        }
        return ret;
    }

    // Declare maxAlignedSize_ before allocators_ so blob allocators, which hold a pointer to it, are destroyed first.
    std::atomic<uint64_t> maxAlignedSize_{0};
    std::atomic<bool> enableMaxValueMode_{false};
    MmcAllocators allocators_;
    ReadWriteLock globalAllocLock_;
    mutable std::mutex drainingMutex_;
    std::vector<std::atomic<bool>> drainingFlags_;
    std::vector<std::atomic<bool>> unavailableFlags_;
    // Approximate per-media usage, updated on the allocation/free hot path so
    // watermark checks no longer need to lock and walk every rank allocator.
    std::atomic<uint64_t> usedSize_[MEDIA_NONE]{};
    std::atomic<uint64_t> totalSize_[MEDIA_NONE]{};
};

using MmcGlobalAllocatorPtr = MmcRef<MmcGlobalAllocator>;

} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_GLOBAL_ALLOCATOR_H
