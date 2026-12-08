/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#ifndef MF_HYBRID_MMC_RANK_BLOB_INDEX_H
#define MF_HYBRID_MMC_RANK_BLOB_INDEX_H

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <utility>

#include "mmc_mem_obj_meta.h"
#include "mmc_read_write_lock.h"
#include "mmc_spinlock.h"

namespace ock {
namespace mmc {

/**
 * @brief Reverse index from (rank, media) to blobs.
 *
 * The owning MmcMemObjMeta attaches and detaches blobs through AddBlob and DetachBlobs.
 * During creation, AddBlob with attachToIndex=false adds the blob only to blobs_. After the
 * metadata is inserted into the container, AttachLinkedBlobs attaches those blobs to the
 * index. This keeps unpublished objects out of disconnect cleanup, as with the old scan.
 * RemoveBlobs can remove every blob at a location in O(number of blobs on the rank).
 *
 * An indexed blob remains in the published owner's blobs_ list and holds a strong reference
 * to its owner. A missed unlink leaves a detectable reference cycle between the meta and blob.
 *
 * Acquire locks in this order: container shard, object, then index spinlock.
 * Call Attach and Unhook with the object lock held. PeekHead takes just the index lock to
 * acquire strong references. Cleanup releases that lock before taking the object lock.
 * Unhook and removal from blobs_ then occur under the object lock, atomic with respect to eviction.
 *
 * Location entries are created on demand and survive Unmount to avoid racing cleanup.
 * Clear removes all entries on shutdown. Later accesses can create them again.
 */
class MmcRankBlobIndex {
public:
    MmcRankBlobIndex() = default;
    ~MmcRankBlobIndex();

    MmcRankBlobIndex(const MmcRankBlobIndex &) = delete;
    MmcRankBlobIndex &operator=(const MmcRankBlobIndex &) = delete;

    using RankStoppedFn = std::function<bool(uint32_t rank)>;

    // Attach uses this callback to reject blobs on stopped ranks so the caller can roll back.
    void SetRankStoppedFn(RankStoppedFn fn)
    {
        rankStoppedFn_ = std::move(fn);
    }

    /**
     * @brief Attach the blob to its (rank, media) list and give it a strong owner reference.
     * Hold the owner's mutex. A duplicate attachment logs an error and leaves the list unchanged.
     * @return false if the rank has stopped. The caller must roll back.
     */
    bool Attach(MmcMemObjMeta *owner, const MmcMemBlobPtr &blob);

    /**
     * @brief Unlink the blob and release its owner reference. Already unlinked blobs are ignored.
     * Hold the owning metadata object's mutex.
     * @return true if this call unlinked the blob.
     */
    bool Unhook(const MmcMemBlobPtr &blob);

    /**
     * @brief Acquire strong references to the head blob and owner without unlinking them.
     * Attach inserts at the head. Drain removes every blob regardless of insertion order.
     * @return false if the location's list is empty.
     */
    bool PeekHead(uint32_t rank, MediaType mediaType, MmcMemBlobPtr &blob, MmcMemObjMetaPtr &owner) const;

    /**
     * @brief Detach up to maxCount blobs from the head with one location lock acquisition.
     * Like Unhook, this claims each blob by clearing its owner pointer under the same lock.
     * A later Unhook is a no-op, which prevents double release during disconnect cleanup.
     * @param blobs [out] Strong references to detached blobs. The caller can reuse this vector.
     * @param owners [out] Strong references to the corresponding owners, in the same order.
     * @return Number detached. Zero means the location's list is empty.
     */
    size_t DetachChunk(uint32_t rank, MediaType mediaType, size_t maxCount, std::vector<MmcMemBlobPtr> &blobs,
                       std::vector<MmcMemObjMetaPtr> &owners);

    uint64_t Count(uint32_t rank, MediaType mediaType) const;
    uint64_t TotalCount() const
    {
        return totalCount_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Clear the index and release all indexed blobs' owner references on shutdown.
     * Swap out location entries under the write lock, then unlink the blobs and release the
     * owner references. The container destroys the metadata and its blobs during shutdown.
     * Ensure no Attach or Unhook calls run concurrently. Location entries can be recreated later.
     */
    void Clear();

private:
    struct LocList {
        mutable Spinlock lock;
        MmcMemBlob *head{nullptr};
        uint64_t count{0};
    };
    using LocListPtr = std::unique_ptr<LocList>;

    // Look up the location under a read lock. Its pointer stays valid until the index is cleared.
    LocList *FindLocList(const MmcLocation &loc) const;
    LocList *FindOrCreateLocList(const MmcLocation &loc);

    static void LinkFront(LocList &list, MmcMemBlob *blob);
    static void Unlink(LocList &list, MmcMemBlob *blob);

    mutable ReadWriteLock mapLock_;
    std::map<MmcLocation, LocListPtr> locLists_;
    RankStoppedFn rankStoppedFn_;
    std::atomic<uint64_t> totalCount_{0};
};

} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_RANK_BLOB_INDEX_H
