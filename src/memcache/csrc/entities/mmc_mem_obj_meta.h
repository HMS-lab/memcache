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
#ifndef MEM_FABRIC_MMC_MEM_OBJ_META_H
#define MEM_FABRIC_MMC_MEM_OBJ_META_H

#include <vector>
#include <atomic>
#include <mutex>
#include <list>
#include <chrono>
#include <condition_variable>
#include <string>

#include "mmc_mem_blob.h"
#include "mmc_meta_lease_manager.h"
#include "mmc_montotonic.h"
#include "mmc_msg_packer.h"
#include "mmc_ref.h"
#include "mmc_spinlock.h"
#include "mmc_global_allocator.h"

namespace ock {
namespace mmc {

class MmcMemObjMeta : public MmcReferable {
public:
    MmcMemObjMeta() = default;
    MmcMemObjMeta(uint16_t prot, uint8_t priority, std::vector<MmcMemBlobPtr> blobs, uint64_t size)
        : prot_(prot), priority_(priority)
    {
        for (auto &blob : blobs) {
            AddBlob(blob);
        }
    }
    ~MmcMemObjMeta() override = default;

    /**
     * @brief Add blob info into the mem object,
     * for replicated blob on different rank ids
     *
     * @param blob         [in] blob pointer to be added
     */
    Result AddBlob(const MmcMemBlobPtr &blob);

    /**
     * @brief Detach blobs from blobs_ list by filter (caller must hold Mutex)
     * @param filter blob filter, nullptr for all
     * @return detached blobs
     */
    std::vector<MmcMemBlobPtr> DetachBlobs(const MmcBlobFilterPtr &filter = nullptr);

    /**
     * @brief Finalize detached blobs: BackupRemove, UpdateState, Free (no lock held)
     * @param blobs blobs to finalize
     */
    Result FinalizeBlobs(const std::string &key, MmcGlobalAllocatorPtr &allocator,
                         std::vector<MmcMemBlobPtr> &blobs, bool doBackupRemove = true,
                         bool triggerSsdPreFree = false);

    /**
     * @brief Get the prot
     * @return prot
     */
    uint16_t Prot();

    /**
     * @brief Get the priority
     * @return priority
     */
    uint8_t Priority();

    /**
     * @brief Get the number of blobs
     * @return number of blobs
     */
    uint16_t NumBlobs();

    /**
     * @brief Mark SSD retention on eviction: with LAZY|KEEP_SSD, the key still receives priority lazy eviction,
     *        but eviction releases only memory-tier data and always retains the SSD replica.
     */
    void SetKeepSsdOnEvict(bool keepSsdOnEvict);

    /**
     * @brief Whether to retain the SSD replica on eviction.
     */
    bool KeepSsdOnEvict() const;

    /**
     * @brief Get blobs with filter
     * @return blobs passing the filter
     */
    std::vector<MmcMemBlobPtr> GetBlobs(const MmcBlobFilterPtr &filter = nullptr, bool revert = false);

    void GetBlobsDesc(std::vector<MmcMemBlobDesc> &blobsDesc, const MmcBlobFilterPtr &filter = nullptr,
                      bool revert = false);

    Result UpdateBlobsState(const std::string &key, const MmcBlobFilterPtr &filter, uint64_t operateId,
                            BlobActionResult actRet);

    /**
     * @brief Get the size
     * @return size
     */
    uint64_t Size();

    /**
     * @brief move to next level
     * @return size
     */
    MediaType MoveTo(bool down);

    MediaType GetBlobType();

    inline std::mutex &Mutex()
    {
        return mutex_;
    }

    // P7: 等待本 key 满足给定条件（默认等待出现任一 READABLE blob）
    template<typename Rep, typename Period, typename Predicate>
    bool WaitUntil(std::unique_lock<std::mutex> &guard, const std::chrono::duration<Rep, Period> &timeout,
                   Predicate pred)
    {
        return cv_.wait_for(guard, timeout, pred);
    }

    // P7: 通知本 key 的等待者（回温完成、状态 READABLE 等）
    void NotifyReadable()
    {
        cv_.notify_all();
    }

    friend std::ostream &operator<<(std::ostream &os, const MmcMemObjMeta &obj)
    {
        os << "MmcMemObjMeta{numBlobs=" << static_cast<int>(obj.numBlobs_) << ",size=" << obj.size_
           << ",priority=" << static_cast<int>(obj.priority_) << ",prot=" << obj.prot_ << "}";

        for (const auto &blob : obj.blobs_) {
            os << blob;
        }

        return os;
    }

    friend std::ostream &operator<<(std::ostream &os, const MmcRef<MmcMemObjMeta> &obj)
    {
        return os << *obj.Get();
    }

private:
    Result RemoveBlobs(const MmcBlobFilterPtr &filter = nullptr, bool revert = false);

private:
    /* make sure the size of this class is 64 bytes */
    uint16_t prot_{0};                    /* prot of the mem object, i.e. accessibility */
    uint8_t priority_{0};                 /* priority of the memory object, used for eviction */
    uint8_t numBlobs_{0};                 /* number of blob that the memory object, i.e. replica count */
    /* Release only memory on eviction; retain the SSD replica (LAZY|KEEP_SSD). */
    std::atomic<bool> keepSsdOnEvict_{false};
    std::list<MmcMemBlobPtr> blobs_;       /* 24 bytes */
    uint64_t size_{0};                    /* byteSize of each blob */
    std::mutex mutex_;                    /* must lock before read/write this meta */
    /* Wake concurrent Get() calls for this key on rewarming or state changes. */
    mutable std::condition_variable cv_;
};

using MmcMemObjMetaPtr = MmcRef<MmcMemObjMeta>;

struct BackupReadLease {
    std::string key;
    MmcMemObjMetaPtr object;
    uint32_t sequence{0};
};

inline uint16_t MmcMemObjMeta::Prot()
{
    return prot_;
}

inline uint8_t MmcMemObjMeta::Priority()
{
    return priority_;
}

inline void MmcMemObjMeta::SetKeepSsdOnEvict(bool keepSsdOnEvict)
{
    keepSsdOnEvict_.store(keepSsdOnEvict, std::memory_order_relaxed);
}

inline bool MmcMemObjMeta::KeepSsdOnEvict() const
{
    return keepSsdOnEvict_.load(std::memory_order_relaxed);
}

inline uint16_t MmcMemObjMeta::NumBlobs()
{
    return numBlobs_;
}

inline uint64_t MmcMemObjMeta::Size()
{
    return size_;
}

} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_MEM_OBJ_META_H
