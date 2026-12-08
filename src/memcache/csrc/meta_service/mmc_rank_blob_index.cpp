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
#include "mmc_rank_blob_index.h"

#include <algorithm>
#include <mutex>
#include <vector>

#include "mmc_logger.h"

namespace ock {
namespace mmc {

MmcRankBlobIndex::~MmcRankBlobIndex()
{
    // Bottom: The normal stop was emptied by MmcMetaManager::Stop; if you don't leave Stop, you have to send it back to the owner, which is quoted in the column.
    // Otherwise the chain-held owner quotes make meta/blob a reference loop leak.
    Clear();
}

bool MmcRankBlobIndex::Attach(MmcMemObjMeta *owner, const MmcMemBlobPtr &blob)
{
    if (owner == nullptr || blob == nullptr) {
        MMC_LOG_ERROR("RankBlobIndex Attach skipped: owner or blob is nullptr");
        return false;
    }
    const MmcLocation loc{blob->Rank(), static_cast<MediaType>(blob->Type())};
    LocList *list = FindOrCreateLocList(loc);
    {
        std::lock_guard<Spinlock> guard(list->lock);
        // rank stop state and drain claim to share this loc lock: it must be seen here when the lock is taken first.
        // Here you can see it when you're chained, and then you can recognize it, and there's no such thing as a strip count of 0 and then it's late.
        if (rankStoppedFn_ != nullptr && rankStoppedFn_(blob->Rank())) {
            MMC_LOG_WARN("RankBlobIndex Attach rejected: rank " << blob->Rank()
                                                                << " is stopped, blob: " << blob->GetDesc());
            return false;
        }
        // The only link-status test point: rankBlobOwner_ must share this loc lock with DetachChunk.
        // Lock-out reading will constitute a C++ data competition (the object lock cannot synchronize the lock of DetachChunk is clear in the owner).
        if (blob->InRankBlobIndex()) {
            MMC_LOG_ERROR("RankBlobIndex Attach skipped: blob already linked, blob: " << blob->GetDesc());
            return true;
        }
        // blob owns a strong quote from the own: the owner of the blob on the chain will survive (see the restraining statement on the header file chain).
        // A lock with a chain: PeekHead takes the same lock and owns the reference must be valid when blob is observed on the chain
        owner->IncreaseRef();
        blob->SetRankBlobOwner(owner);
        LinkFront(*list, blob.Get());
        list->count++;
    }
    totalCount_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MmcRankBlobIndex::Unhook(const MmcMemBlobPtr &blob)
{
    if (blob == nullptr) {
        return false;
    }
    const MmcLocation loc{blob->Rank(), static_cast<MediaType>(blob->Type())};
    LocList *list = FindLocList(loc);
    if (list == nullptr) {
        // The loc entry is created on demand and is not deleted; the missing entry may only occur after Clear (when the owner has been returned by Clear as one).
        // This is no longer locked to read rankBlobOwner_, avoiding data competition with the DetachChunk lock.
        MMC_LOG_ERROR("RankBlobIndex Unhook: loc list missing, blob: " << blob->GetDesc());
        return false;
    }
    MmcMemObjMeta *owner = nullptr;
    {
        std::lock_guard<Spinlock> guard(list->lock);
        // The only chain status determination point: read and write in the same loc lock as Attach/ DetachChunk.
        // owner must be emptied inside the lock: the lock will invalidate this judgment and may result in a chain being removed, blob, unlink, second time
        // (prev/next is empty - > Directly empty of chain head).
        if (!blob->InRankBlobIndex()) {
            return false;
        }
        Unlink(*list, blob.Get());
        list->count--;
        owner = blob->RankBlobOwner();
        blob->SetRankBlobOwner(nullptr);
    }
    totalCount_.fetch_sub(1, std::memory_order_relaxed);
    if (owner != nullptr) {
        // DecreaseRef may trigger meta resolution (other locks will be removed) and must be placed outside the loc spiral lock
        owner->DecreaseRef();
    }
    return true;
}

bool MmcRankBlobIndex::PeekHead(uint32_t rank, MediaType mediaType, MmcMemBlobPtr &blob, MmcMemObjMetaPtr &owner) const
{
    const MmcLocation loc{rank, mediaType};
    const LocList *list = FindLocList(loc);
    if (list == nullptr) {
        return false;
    }
    std::lock_guard<Spinlock> guard(list->lock);
    MmcMemBlob *head = list->head;
    if (head == nullptr) {
        return false;
    }
    blob = head;
    // The owner of blob on the chain will survive (blob with its strong reference) and forward a strong reference to the caller here
    owner = head->RankBlobOwner();
    return true;
}

size_t MmcRankBlobIndex::DetachChunk(uint32_t rank, MediaType mediaType, size_t maxCount,
                                     std::vector<MmcMemBlobPtr> &blobs, std::vector<MmcMemObjMetaPtr> &owners)
{
    blobs.clear();
    owners.clear();
    if (maxCount == 0) {
        return 0;
    }
    LocList *list = FindLocList(MmcLocation{rank, mediaType});
    if (list == nullptr) {
        return 0;
    }
    // The capacity is ready outside the lock, avoiding the distribution during the spinlock.
    blobs.reserve(maxCount);
    owners.reserve(maxCount);
    std::vector<MmcMemObjMeta *> releasedOwners;
    releasedOwners.reserve(maxCount);
    {
        std::lock_guard<Spinlock> guard(list->lock);
        const size_t want = std::min(maxCount, static_cast<size_t>(list->count));
        MmcMemBlob *node = list->head;
        for (size_t i = 0; i < want && node != nullptr; ++i) {
            MmcMemBlob *next = node->RankBlobNext();
            MmcMemObjMeta *owner = node->RankBlobOwner();
            // A strong reference (atom only self-inflicted, non-decomposition risk) in the chain to ensure that the object remains alive after being unlocked
            blobs.emplace_back(node);
            owners.emplace_back(owner);
            releasedOwners.push_back(owner);
            // Synonyms with Unhook: lock-in clear owner, lock-in check of other paths effective immediately
            node->SetRankBlobOwner(nullptr);
            node->SetRankBlobLinks(nullptr, nullptr);
            node = next;
        }
        list->head = node;
        if (node != nullptr) {
            node->SetRankBlobPrev(nullptr);
        }
        list->count -= blobs.size();
    }
    const size_t claimed = blobs.size();
    totalCount_.fetch_sub(claimed, std::memory_order_relaxed);
    // Return the owner quote originally held by the blob; may trigger the convulsion and must be outside the loc lock
    for (auto *owner : releasedOwners) {
        if (owner != nullptr) {
            owner->DecreaseRef();
        }
    }
    return claimed;
}

uint64_t MmcRankBlobIndex::Count(uint32_t rank, MediaType mediaType) const
{
    const LocList *list = FindLocList(MmcLocation{rank, mediaType});
    if (list == nullptr) {
        return 0;
    }
    std::lock_guard<Spinlock> guard(list->lock);
    return list->count;
}

void MmcRankBlobIndex::Clear()
{
    // Attach/Unhook: Write the whole swap out of the loc entry, lock out the pick-up chain,
    // Avoids blob-by-blob walking PeekHead/Unhook repeatedly fetching index locks. Then the loc entry is rebuilt as needed.
    std::map<MmcLocation, LocListPtr> detachedLists;
    mapLock_.LockWrite();
    detachedLists.swap(locLists_);
    mapLock_.UnlockWrite();

    std::vector<MmcMemObjMeta *> owners;
    uint64_t removed = 0;
    for (auto &entry : detachedLists) {
        LocList &list = *entry.second;
        MmcMemBlob *node = nullptr;
        {
            std::lock_guard<Spinlock> guard(list.lock);
            node = list.head;
            list.head = nullptr;
            list.count = 0;
        }
        // Quoted as a uniform return at the end of this function: the same owner may cross the loc, early return will allow the blob to pre-assemble the rest of the chain
        while (node != nullptr) {
            MmcMemBlob *next = node->RankBlobNext();
            MmcMemObjMeta *owner = node->RankBlobOwner();
            node->SetRankBlobOwner(nullptr);
            node->SetRankBlobLinks(nullptr, nullptr);
            if (owner != nullptr) {
                owners.push_back(owner);
            }
            ++removed;
            node = next;
        }
    }
    totalCount_.store(0, std::memory_order_relaxed);
    for (auto *owner : owners) {
        owner->DecreaseRef();
    }
    if (removed != 0) {
        MMC_LOG_INFO("RankBlobIndex cleared, detached blobs: " << removed);
    }
}

MmcRankBlobIndex::LocList *MmcRankBlobIndex::FindLocList(const MmcLocation &loc) const
{
    mapLock_.LockRead();
    auto iter = locLists_.find(loc);
    LocList *result = (iter == locLists_.end()) ? nullptr : iter->second.get();
    mapLock_.UnlockRead();
    return result;
}

MmcRankBlobIndex::LocList *MmcRankBlobIndex::FindOrCreateLocList(const MmcLocation &loc)
{
    mapLock_.LockRead();
    auto iter = locLists_.find(loc);
    if (iter != locLists_.end()) {
        LocList *result = iter->second.get();
        mapLock_.UnlockRead();
        return result;
    }
    mapLock_.UnlockRead();

    mapLock_.LockWrite();
    iter = locLists_.emplace(loc, std::make_unique<LocList>()).first;
    LocList *result = iter->second.get();
    mapLock_.UnlockWrite();
    return result;
}

void MmcRankBlobIndex::LinkFront(LocList &list, MmcMemBlob *blob)
{
    blob->SetRankBlobLinks(nullptr, list.head);
    if (list.head != nullptr) {
        list.head->SetRankBlobPrev(blob);
    }
    list.head = blob;
}

void MmcRankBlobIndex::Unlink(LocList &list, MmcMemBlob *blob)
{
    MmcMemBlob *prev = blob->RankBlobPrev();
    MmcMemBlob *next = blob->RankBlobNext();
    if (prev == nullptr) {
        list.head = next;
    } else {
        prev->SetRankBlobNext(next);
    }
    if (next != nullptr) {
        next->SetRankBlobPrev(prev);
    }
    blob->SetRankBlobLinks(nullptr, nullptr);
}

} // namespace mmc
} // namespace ock
