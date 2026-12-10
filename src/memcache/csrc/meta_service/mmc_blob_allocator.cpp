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

#include "mmc_blob_allocator.h"
#include "mmc_slab_allocator.h"

#include <numeric>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>

#include "mmc_ptracer.h"

namespace ock {
namespace mmc {
bool MmcBlobAllocator::CanAlloc(uint64_t blobSize)
{
    if (!started_) {
        MMC_LOG_WARN("Allocator rank: " << rank_ << " mediaType: " << mediaType_ << " is stopped");
        return false;
    }
    auto alignedSize = AllocSizeAlignUp(blobSize);

    spinlock_.lock();
    if (!started_) {
        spinlock_.unlock();
        MMC_LOG_WARN("Allocator rank: " << rank_ << " mediaType: " << mediaType_ << " is stopped");
        return false;
    }
    if (enableMaxValueMode_) {
        alignedSize = std::max(maxAlignedSize_->load(std::memory_order_relaxed), alignedSize);
    }
    SpaceRange anchor{0, alignedSize};
    bool exists = (sizeTree_.lower_bound(anchor) != sizeTree_.end());
    spinlock_.unlock();

    return exists;
}

MmcMemBlobPtr MmcBlobAllocator::Alloc(uint64_t blobSize)
{
    if (!started_) {
        MMC_LOG_WARN("Allocator rank: " << rank_ << " mediaType: " << mediaType_ << " is stopped");
        return nullptr;
    }
    auto alignedSize = AllocSizeAlignUp(blobSize);

    spinlock_.lock();
    if (!started_) {
        spinlock_.unlock();
        MMC_LOG_WARN("Allocator rank: " << rank_ << " mediaType: " << mediaType_ << " is stopped");
        return nullptr;
    }
    auto maxAlignedSize = maxAlignedSize_->load(std::memory_order_relaxed);
    uint64_t allocSize = enableMaxValueMode_ ? std::max(maxAlignedSize, alignedSize) : alignedSize;

    SpaceRange anchor{0, allocSize};
    auto sizePos = sizeTree_.lower_bound(anchor);
    if (sizePos == sizeTree_.end()) {
        spinlock_.unlock();
        MMC_LOG_WARN("Allocator rank: " << rank_ << " mediaType: " << mediaType_ << ", cap:" << allocatedSize_ << "/"
                                        << capacity_ << " cannot allocate with size: " << blobSize);
        return nullptr;
    }

    auto targetOffset = sizePos->offset_;
    auto targetSize = sizePos->size_;
    auto addrPos = addressTree_.find(targetOffset);
    if (addrPos == addressTree_.end()) {
        spinlock_.unlock();
        MMC_LOG_ERROR("Allocator rank: " << rank_ << " mediaType: " << mediaType_
                                         << " offset in size tree, not in address tree");
        return nullptr;
    }

    sizeTree_.erase(sizePos);
    addressTree_.erase(addrPos);
    if (targetSize > allocSize) {
        SpaceRange left{targetOffset + allocSize, targetSize - allocSize};
        addressTree_.emplace(left.offset_, left.size_);
        sizeTree_.emplace(left);
    }
    // CAS-max：只在创新高时写入，稳态零写入；并发下只增不减，不丢更新
    uint64_t currentMax = maxAlignedSize_->load(std::memory_order_relaxed);
    while (alignedSize > currentMax &&
           !maxAlignedSize_->compare_exchange_weak(currentMax, alignedSize, std::memory_order_relaxed)) {}
    allocatedSize_ += allocSize;
    requestedSize_ += blobSize;
    spinlock_.unlock();

    // 内部碎片打点：切块大小 (对齐/max模式放大后的最终切块值) 与请求大小的差值，
    // 锁外打点不延长临界区；携带值复用时间差槽位，tracer 侧聚合出次数/avg/max 分布
    uint64_t internalFragBytes = allocSize - blobSize;
    if (internalFragBytes > 0) {
        TP_TRACE_RECORD(TP_MMC_ALLOC_FRAG, internalFragBytes, 0);
    }

    MMC_LOG_DEBUG("Alloc rank=" << rank_ << ", type=" << mediaType_ << " allocated=" << blobSize
                                << " total=" << allocatedSize_ << "/" << capacity_);
    return MmcMakeRef<MmcMemBlob>(rank_, bmAddr_ + targetOffset, blobSize, mediaType_, ALLOCATED, allocSize);
}

/* Dispatcher: SEQ means allocating using Alloc in a loop, NOR means allocating
   chunkSize blocks under one lock, OPT means faster allocation -- we group them
   by size and allocate each group under one spin lock. OPT for one size is completelu
   equivalent to best-fit but two sizes of more it can alloc in different order.
*/
std::vector<MmcMemBlobPtr> MmcBlobAllocator::AllocBatch(
    const std::vector<uint64_t> &sizes,
    BatchAllocMode mode,
    size_t chunkSize)
{
    if (mode == BatchAllocMode::SEQ) {
        return AllocBatchSequential(sizes);
    }

    else if (mode == BatchAllocMode::NOR) {
        return AllocBatchNormal(sizes, chunkSize);
    }

    else {
        return AllocBatchOptimized(sizes);
    }
}

std::vector<MmcMemBlobPtr> MmcBlobAllocator::AllocBatchSequential(const std::vector<uint64_t> &sizes)
{
    std::vector<MmcMemBlobPtr> result(sizes.size());
    for (size_t i = 0; i < sizes.size(); ++i) {
        result[i] = Alloc(sizes[i]);
    }
    return result;
}

std::vector<MmcMemBlobPtr> MmcBlobAllocator::AllocBatchNormal(
    const std::vector<uint64_t> &sizes, size_t chunkSize)
{
    std::vector<MmcMemBlobPtr> result(sizes.size());

    // Chunck size 0 means allocating everything within one lock.
    if (chunkSize == 0) {
        chunkSize = sizes.size();
    }

    for (size_t begin = 0; begin < sizes.size();) {
        // Last portion might be smaller.
        const size_t end =
            begin + std::min(chunkSize, sizes.size() - begin);

        spinlock_.lock();

        if (!started_) {
            spinlock_.unlock();
            break;
        }

        for (size_t i = begin; i < end; ++i) {
            const auto blobSize = sizes[i];
            const auto allocSize = AllocSizeAlignUp(blobSize);

            if (allocSize == 0 || allocSize == UINT64_MAX) {
                continue;
            }

            auto sizePos = sizeTree_.lower_bound({0, allocSize});

            if (sizePos == sizeTree_.end()) {
                continue;
            }

            const auto targetOffset = sizePos->offset_;
            const auto targetSize = sizePos->size_;

            auto addrPos = addressTree_.find(targetOffset);

            if (addrPos == addressTree_.end()) {
                continue;
            }

            result[i] = MmcMakeRef<MmcMemBlob>(
                rank_, bmAddr_ + targetOffset, blobSize,
                mediaType_, ALLOCATED, allocSize);

            // Using extract instead of emplace because it's faster and safer.
            if (targetSize > allocSize) {
                auto sizeNode = sizeTree_.extract(sizePos);
                auto addrNode = addressTree_.extract(addrPos);

                sizeNode.value().offset_ = targetOffset + allocSize;
                sizeNode.value().size_ = targetSize - allocSize;

                addrNode.key() = targetOffset + allocSize;
                addrNode.mapped() = targetSize - allocSize;

                sizeTree_.insert(std::move(sizeNode));
                addressTree_.insert(std::move(addrNode));
            } else {
                sizeTree_.erase(sizePos);
                addressTree_.erase(addrPos);
            }

            allocatedSize_ += allocSize;
            requestedSize_ += blobSize;
        }

        spinlock_.unlock();
        begin = end;
    }

    return result;
}

// Fast best-fit allocation of blocks of the same size.
void MmcBlobAllocator::AllocBatchUniform(
    uint64_t blobSize,
    const std::vector<size_t>& indices,
    std::vector<MmcMemBlobPtr>& result)
{
    const size_t blobCount = indices.size();

    const auto allocSize = AllocSizeAlignUp(blobSize);
    if (allocSize == 0 || allocSize == UINT64_MAX) {
        return;
    }

    struct AllocGroup {
        uint64_t offset;
        size_t count;
    };

    std::vector<AllocGroup> groups;
    // To avoid reallocation under lock.
    groups.reserve(blobCount);

    spinlock_.lock();

    if (!started_) {
        spinlock_.unlock();
        return;
    }

    // Only one find as after filling this space, the next one to be found will be the next in size.
    auto it = sizeTree_.lower_bound({0, allocSize});
    // How many we have already allocated.
    size_t done = 0;

    // When it == sizeTree.end(), then there's no more space.
    // Each iteration allocated at least one block.
    // Actually the number of allocated blocks doesn't decrease after each allocation.
    while (done < blobCount && it != sizeTree_.end()) {
        auto sizePos = it++;

        const auto targetOffset = sizePos->offset_;
        const auto targetSize = sizePos->size_;

        auto addrPos = addressTree_.find(targetOffset);

        // We can't alloc anything no more.
        if (addrPos == addressTree_.end()) {
            break;
        }

        // How many blocks can be allocated.
        const size_t count = std::min<uint64_t>(
            blobCount - done, targetSize / allocSize);

        const auto consumed = count * allocSize;

        if (targetSize > consumed) {
            auto sizeNode = sizeTree_.extract(sizePos);
            auto addrNode = addressTree_.extract(addrPos);

            sizeNode.value().offset_ = targetOffset + consumed;
            sizeNode.value().size_ = targetSize - consumed;

            addrNode.key() = targetOffset + consumed;
            addrNode.mapped() = targetSize - consumed;

            sizeTree_.insert(std::move(sizeNode));
            addressTree_.insert(std::move(addrNode));
        } else {
            sizeTree_.erase(sizePos);
            addressTree_.erase(addrPos);
        }

        groups.push_back({targetOffset, count});
        done += count;
    }

    allocatedSize_ += done * allocSize;
    requestedSize_ += done * blobSize;

    spinlock_.unlock();

    // Create blob objects outside the critical section.
    size_t index = 0;

    for (const auto& group : groups) {
        for (size_t i = 0; i < group.count; ++i) {
            result[indices[index++]] = MmcMakeRef<MmcMemBlob>(
                rank_,
                bmAddr_ + group.offset + i * allocSize,
                blobSize, mediaType_, ALLOCATED, allocSize);
        }
    }
}

std::vector<MmcMemBlobPtr> MmcBlobAllocator::AllocBatchOptimized(
    const std::vector<uint64_t>& blobSizes)
{
    const size_t n = blobSizes.size();
    std::vector<MmcMemBlobPtr> result(n);

    if (n == 0) {
        return result;
    }

    uint64_t first = blobSizes.front();
    uint64_t second = first;
    bool multiple = false;

    // Detect up to two distinct sizes.
    for (auto size : blobSizes) {
        if (size == first || size == second) {
            continue;
        }
        if (second == first) {
            second = size;
        } 
        else {
            multiple = true;
            break;
        }
    }

    if (multiple) {
        // More than two distinct sizes.
        // We alloc bigger blocks first.
        std::map<uint64_t, std::vector<size_t>,
                 std::greater<uint64_t>> groups;

        for (size_t i = 0; i < n; ++i) {
            groups[blobSizes[i]].push_back(i);
        }

        for (const auto& [size, indices] : groups) {
            AllocBatchUniform(size, indices, result);
        }
    } else if (first == second) {
        // One distinct size.
        std::vector<size_t> indices(n);
        std::iota(indices.begin(), indices.end(), size_t{0});
        AllocBatchUniform(first, indices, result);
    } else {
        // Two distinct sizes.
        const auto larger = std::max(first, second);
        const auto smaller = std::min(first, second);
        std::vector<size_t> largeIndices;
        std::vector<size_t> smallIndices;

        for (size_t i = 0; i < n; ++i) {
            if (blobSizes[i] >= larger) {
                largeIndices.push_back(i);
            } else {
                smallIndices.push_back(i);
            }
        }

        AllocBatchUniform(larger, largeIndices, result);
        AllocBatchUniform(smaller, smallIndices, result);
    }

    return result;
}

Result MmcBlobAllocator::Release(const MmcMemBlobPtr &blob)
{
    if (blob == nullptr) {
        MMC_LOG_ERROR("blob is null");
        return MMC_ERROR;
    }
    auto alignedSize = AllocSizeAlignUp(blob->AllocSize());
    MMC_ASSERT_LOG_AND_RETURN(allocatedSize_ >= alignedSize,
                              "allocatedSize_ = " << allocatedSize_ << ", alignedSize = " << alignedSize, MMC_ERROR);
    MMC_ASSERT_LOG_AND_RETURN(requestedSize_ >= blob->Size(),
                              "requestedSize_ = " << requestedSize_ << ", blobSize = " << blob->Size(), MMC_ERROR);
    auto blobAddr = blob->Gva();
    if (blobAddr < bmAddr_ || blobAddr + alignedSize > bmAddr_ + capacity_) {
        MMC_LOG_ERROR("blob address not in allocator");
        return MMC_ERROR;
    }

    auto offset = blobAddr - bmAddr_;
    uint64_t finalOffset = offset;
    uint64_t finalSize = alignedSize;

    spinlock_.lock();
    auto prevAddrPos = addressTree_.lower_bound(offset);
    if (prevAddrPos != addressTree_.end() && prevAddrPos->first == offset) {
        spinlock_.unlock();
        MMC_LOG_ERROR("blob already released");
        return MMC_ERROR;
    }
    if (prevAddrPos != addressTree_.begin()) {
        --prevAddrPos;
        if (prevAddrPos->first + prevAddrPos->second > offset) {
            spinlock_.unlock();
            MMC_LOG_ERROR("blob already released");
            return MMC_ERROR;
        }
        if (prevAddrPos != addressTree_.end() &&
            prevAddrPos->first + prevAddrPos->second == offset) { // 合并前一个range
            finalOffset = prevAddrPos->first;
            finalSize += prevAddrPos->second;
            sizeTree_.erase(SpaceRange{prevAddrPos->first, prevAddrPos->second});
            addressTree_.erase(prevAddrPos);
        }
    }

    auto nextAddrPos = addressTree_.find(offset + alignedSize);
    if (nextAddrPos != addressTree_.end()) {
        finalSize += nextAddrPos->second;
        sizeTree_.erase(SpaceRange{nextAddrPos->first, nextAddrPos->second});
        addressTree_.erase(nextAddrPos);
    }

    addressTree_.emplace(finalOffset, finalSize);
    sizeTree_.emplace(SpaceRange{finalOffset, finalSize});

    allocatedSize_ -= alignedSize;
    requestedSize_ -= blob->Size();

    spinlock_.unlock();
    MMC_LOG_DEBUG("Release rank=" << rank_ << ", type=" << mediaType_ << " released=" << blob->Size()
                                  << " total=" << allocatedSize_ << "/" << capacity_);
    return MMC_OK;
}

uint64_t MmcBlobAllocator::GetMaxContiguousFreeSize()
{
    spinlock_.lock();
    // sizeTree_ 按空闲块大小升序排列，最后一个元素即最大连续空闲块
    uint64_t maxFreeSize = sizeTree_.empty() ? 0 : sizeTree_.rbegin()->size_;
    spinlock_.unlock();
    return maxFreeSize;
}

std::vector<SpaceRange> MmcBlobAllocator::GetFreeSegments()
{
    std::vector<SpaceRange> segments;
    spinlock_.lock();
    segments.reserve(addressTree_.size());
    // addressTree_ 以 offset 为 key 有序，转换回 gva 绝对地址后仍按地址升序
    for (const auto &[offset, size] : addressTree_) {
        segments.emplace_back(bmAddr_ + offset, size);
    }
    spinlock_.unlock();
    return segments;
}

Result MmcBlobAllocator::BuildFromBlobs(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList)
{
    spinlock_.lock();
    if (started_) {
        spinlock_.unlock();
        MMC_LOG_ERROR("rebuild allocator failed, rank: " << rank_ << " mediaType: " << mediaType_
                                                         << ", allocator must not started and empty");
        return MMC_ERROR;
    }

    // 处理每个已分配的blob
    for (auto it = blobList.begin(); it != blobList.end();) {
        if (it->second.rank_ != rank_) {
            MMC_LOG_WARN("rebuild blob not match, allocator rank: " << rank_ << ", blob rank: " << it->second.rank_);
            it = blobList.erase(it);
            continue;
        }

        if (it->second.mediaType_ != mediaType_) {
            MMC_LOG_DEBUG("rebuild blob not match, allocator mediaType: " << mediaType_ << ", blob mediaType: "
                                                                          << it->second.mediaType_);
            ++it;
            continue;
        }
        uint64_t gva = it->second.gva_;
        uint64_t size = it->second.size_;
        uint64_t offset = gva - bmAddr_; // 转换为分配器内部偏移

        Result res = ValidateAndAddAllocation(offset, size, it->second.allocSize_);
        if (res != MMC_OK) {
            MMC_LOG_ERROR("rebuild allocator failed, rank: " << rank_ << " mediaType: " << mediaType_
                                                             << ", blob off:" << offset << ", size: " << size);
            it = blobList.erase(it);
            continue;
        }
        // 恢复路径同步回填逻辑请求字节，保证重启后实时内部碎片口径连续
        requestedSize_ += size;
        // 按恢复数据重建历史最大对齐尺寸，避免重启后 max 模式从 0 重新爬升导致切块粒度漂移。
        // recorded 与 ValidateAndAddAllocation 的切块值严格一致，回填给 desc 作为单一真相源：
        // RebuildMeta 重建 Blob、Release 归还、后续 GetDesc 传播均使用该值，旧数据（allocSize_=0）自愈
        uint64_t recorded = std::max(AllocSizeAlignUp(it->second.allocSize_), AllocSizeAlignUp(size));
        it->second.allocSize_ = recorded;
        // CAS-max：恢复时多 rank 可并行（各持各自的锁），CAS 保证全局 max 只增不减
        uint64_t currentMax = maxAlignedSize_->load(std::memory_order_relaxed);
        while (recorded > currentMax &&
               !maxAlignedSize_->compare_exchange_weak(currentMax, recorded, std::memory_order_relaxed)) {}
        MMC_LOG_DEBUG("rebuild block successful, rank: " << it->second);
        ++it;
    }
    spinlock_.unlock();
    return MMC_OK;
}

Result MmcBlobAllocator::ValidateAndAddAllocation(uint64_t offset, uint64_t size, uint64_t allocSize)
{
    // 验证地址范围有效性
    if (offset > std::numeric_limits<uint64_t>::max() - size) {
        MMC_LOG_ERROR("blob range overflow: offset:" << offset << ", size:" << size);
        return MMC_ERROR;
    }
    if (offset >= capacity_ || (offset + size) > capacity_) {
        MMC_LOG_ERROR("Blob out of range: offset: " << offset << ", size: " << size << ", capacity: " << capacity_);
        return MMC_ERROR;
    }

    // 切块大小优先用 Desc 记录的真实值（已对齐，max 模式下大于对齐值）；防御性取较大，
    // 同时覆盖 allocSize 为 0（旧数据回退对齐值）与小于对齐值（异常数据）两种情况
    uint64_t alignedSize = std::max(AllocSizeAlignUp(allocSize), AllocSizeAlignUp(size));
    if (offset > std::numeric_limits<uint64_t>::max() - alignedSize) {
        MMC_LOG_ERROR("offset plus size overflow: offset=" << offset << ", size=" << size);
        return MMC_ERROR;
    }

    // 查找包含该分配的空闲块
    auto it = addressTree_.upper_bound(offset);
    if (it != addressTree_.begin()) {
        --it; // 回退到可能包含offset的块
    }

    if (it == addressTree_.end() || it->first > offset || (it->first + it->second) < (offset + alignedSize)) {
        MMC_LOG_ERROR("No matching free block for blob: offset=" << offset << ", size=" << size);
        return MMC_ERROR;
    }

    // 从空闲树中移除该块
    uint64_t blockOffset = it->first;
    uint64_t blockSize = it->second;
    sizeTree_.erase(SpaceRange{blockOffset, blockSize});
    addressTree_.erase(it);

    // 分割剩余空间（前部）
    if (blockOffset < offset) {
        uint64_t frontSize = offset - blockOffset;
        SpaceRange left{blockOffset, frontSize};
        addressTree_.emplace(left.offset_, left.size_);
        sizeTree_.emplace(left);
    }

    // 分割剩余空间（后部）
    uint64_t endOffset = offset + alignedSize;
    uint64_t remainingSize = (blockOffset + blockSize) - endOffset;
    if (remainingSize > 0) {
        SpaceRange left{endOffset, remainingSize};
        addressTree_.emplace(left.offset_, left.size_);
        sizeTree_.emplace(left);
    }

    // 更新已分配大小
    allocatedSize_ += alignedSize;
    return MMC_OK;
}

uint64_t MmcBlobAllocator::AllocSizeAlignUp(uint64_t size)
{
    constexpr uint64_t alignSize = 4096UL;
    if (size > UINT64_MAX - alignSize + 1UL) {
        MMC_LOG_ERROR("Invalid size: " << size << " will occur overflow");
        return UINT64_MAX;
    }
    constexpr uint64_t alignSizeMask = ~(alignSize - 1UL);
    return (size + alignSize - 1UL) & alignSizeMask;
}

MmcRef<MmcBlobAllocator> MmcBlobAllocator::Create(const MmcLocation &loc, const MmcLocalMemlInitInfo &info,
                                                  bool enableMaxValueMode, std::atomic<uint64_t> *maxAlignedSize,
                                                  bool enableSlabMode)
{
    const char *envSlab = std::getenv("MMC_ENABLE_SLAB_ALLOCATOR");
    bool useSlab = enableSlabMode || (envSlab != nullptr && std::string(envSlab) == "1");
    if (useSlab) {
        return MmcRef<MmcBlobAllocator>(
            new (std::nothrow) MmcSlabAllocator(loc.rank_, loc.mediaType_, info.bmAddr_, info.capacity_));
    }
    return MmcMakeRef<MmcBlobAllocator>(loc.rank_, loc.mediaType_, info.bmAddr_, info.capacity_, enableMaxValueMode,
                                        maxAlignedSize);
}
} // namespace mmc
} // namespace ock
