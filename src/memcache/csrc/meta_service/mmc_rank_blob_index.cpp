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
    // 兜底：正常停机由 MmcMetaManager::Stop 清空；若未走 Stop 就析构，也要归还 owner 强引用，
    // 否则链上 blob 持有的 owner 引用会让 meta/blob 形成引用环泄漏。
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
        // rank 停止状态与 drain 认领共用这把 loc 锁：drain 先拿到锁时这里必看到已停止；
        // 这里先挂链时 drain 随后也能认领到，不存在 drain 计数为 0 之后的晚到挂链。
        if (rankStoppedFn_ != nullptr && rankStoppedFn_(blob->Rank())) {
            MMC_LOG_WARN("RankBlobIndex Attach rejected: rank " << blob->Rank()
                                                                << " is stopped, blob: " << blob->GetDesc());
            return false;
        }
        // 唯一的挂链状态判断点：rankBlobOwner_ 的读/写必须与 DetachChunk 共用这把 loc 锁，
        // 锁外读取会构成 C++ 数据竞争（对象锁无法同步 DetachChunk 的锁内清 owner）。
        if (blob->InRankBlobIndex()) {
            MMC_LOG_ERROR("RankBlobIndex Attach skipped: blob already linked, blob: " << blob->GetDesc());
            return true;
        }
        // blob 持有 owner 强引用：链上 blob 的 owner 必存活（见头文件链上约束说明）。
        // 置 owner 与挂链同处一把锁内：PeekHead 取同一把锁，观察到链上 blob 时 owner 引用必已生效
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
        // loc 条目按需创建、正常不删除；缺失只可能发生在停机 Clear 之后（此时 owner 已由 Clear 统一归还）。
        // 这里不再锁外读取 rankBlobOwner_，避免与 DetachChunk 的锁内清空形成数据竞争。
        MMC_LOG_ERROR("RankBlobIndex Unhook: loc list missing, blob: " << blob->GetDesc());
        return false;
    }
    MmcMemObjMeta *owner = nullptr;
    {
        std::lock_guard<Spinlock> guard(list->lock);
        // 唯一的挂链状态判断点：与 Attach/DetachChunk 的 owner 读写在同一条 loc 锁内。
        // owner 必须在锁内清空：锁外清会让本判断失效，进而可能对已摘链 blob 二次 Unlink
        // （prev/next 已空 -> 直接把链头置空）。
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
        // DecreaseRef 可能触发 meta 析构（会取其它锁），必须放在 loc 自旋锁外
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
    // 链上 blob 的 owner 必存活（blob 持其强引用），此处转交一份强引用给调用方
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
    // 容量在锁外备好，避免持自旋锁期间分配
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
            // 锁内转交强引用（仅原子自增，无析构风险），保证解锁后对象仍存活
            blobs.emplace_back(node);
            owners.emplace_back(owner);
            releasedOwners.push_back(owner);
            // 与 Unhook 同语义：锁内清 owner，其它路径的锁内复检立即生效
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
    // 归还 blob 原先持有的那份 owner 引用；可能触发析构，必须在 loc 锁外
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
    // 停机路径无并发 Attach/Unhook：写锁下整体 swap 出 loc 条目，锁外逐条摘链，
    // 避免逐 blob 走 PeekHead/Unhook 反复取索引锁。之后 loc 条目按需重建。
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
        // owner 引用在本函数末尾才统一归还：同一 owner 可能跨 loc，提前归还会让其余链上的 blob 提前析构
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
