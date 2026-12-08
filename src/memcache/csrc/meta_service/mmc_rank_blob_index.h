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
 * @brief (rank, media) -> blob 反向索引。
 *
 * blob 由所属 MmcMemObjMeta 在 AddBlob/DetachBlobs 统一出入口挂载/摘除（见 MmcMemObjMeta::SetRankBlobIndex）；
 * 在途创建路径（容器 Insert 前）以 AddBlob(attachToIndex=false) 仅入 blobs_，发布成功后经
 * MmcMemObjMeta::AttachLinkedBlobs() 补挂——"链上 blob ⇒ 其 meta 已发布入容器"由构造保证，
 * 断链清理对本索引的可见域与旧全表扫描一致，不会触碰未发布的在途对象。
 * 使断链清理 RemoveBlobs 可以 O(该 rank 的 blob 数) 摘除目标位置的全部 blob，而不必 EraseIf 全表扫描。
 *
 * 链上约束：blob 挂在索引链上 <=> blob 仍在其 owner 的 blobs_ 列表内（且 owner 已发布）。
 * Attach 期间 blob 持有 owner 的强引用（引用计数），因此"链上 blob 的 owner 必存活"由构造保证；
 * 若出现漏摘除，后果是 meta+blob 双向强引用形成可审计的泄漏，而非野指针崩溃。
 *
 * 锁序约束（与既有规范一致：容器分片锁 -> obj 锁 -> 索引自旋锁，禁止反向）：
 * Attach/Unhook 由调用方持 obj 锁后进入；清理线程用 PeekHead 取链头强引用快照（只碰索引锁），
 * 释放索引锁后再取 obj 锁，Unhook 在 obj 锁内完成摘除，保证"从链表摘除+从 blobs_ 移除"相对正常淘汰路径原子。
 *
 * loc 条目按需创建、不随 Unmount 删除（数量以集群 rank 数为上界），避免清理与删除条目的竞态；
 * Clear（停机路径）会整体摘除 loc 条目，之后按需重建。
 */
class MmcRankBlobIndex {
public:
    MmcRankBlobIndex() = default;
    ~MmcRankBlobIndex();

    MmcRankBlobIndex(const MmcRankBlobIndex &) = delete;
    MmcRankBlobIndex &operator=(const MmcRankBlobIndex &) = delete;

    using RankStoppedFn = std::function<bool(uint32_t rank)>;

    // 注入 rank 停止状态查询：Attach 前若 blob 所属 rank 已 stop，则拒绝挂链，由调用方回滚。
    void SetRankStoppedFn(RankStoppedFn fn)
    {
        rankStoppedFn_ = std::move(fn);
    }

    /**
     * @brief 把 blob 挂到其 (rank, media) 索引链，并让 blob 持有 owner 的强引用。
     * 调用方须持有 owner 的 Mutex；blob 已在链上时记 ERROR 并跳过（防双重挂载）。
     * @return false 表示 blob 所属 rank 已 stop，未挂链，调用方须回滚
     */
    bool Attach(MmcMemObjMeta *owner, const MmcMemBlobPtr &blob);

    /**
     * @brief 从索引链摘除 blob 并释放 owner 引用；未挂载或已摘除时为 no-op（幂等）。
     * 调用方须持有该 blob 所属 meta 的 Mutex。
     * @return true 表示本次调用完成了摘除
     */
    bool Unhook(const MmcMemBlobPtr &blob);

    /**
     * @brief 取该 loc 索引链头部（最近挂载者）的强引用快照（blob 与 owner 均已加引用），不做摘除。
     * Attach 为头插，链头是最新挂载的 blob；drain 目标是清空链，与新旧顺序无关。
     * @return false 表示链为空（该 loc 无已挂载 blob）
     */
    bool PeekHead(uint32_t rank, MediaType mediaType, MmcMemBlobPtr &blob, MmcMemObjMetaPtr &owner) const;

    /**
     * @brief 批量认领：一次 loc 锁内从链头摘走至多 maxCount 个 blob，转交 blob/owner 强引用。
     * 与 Unhook 共用同一把 loc 锁和“锁内清 owner”的认领语义：认领后其它路径 Unhook 即 no-op，
     * 不会双重释放。用于断链清理，替代逐 blob 的 PeekHead + Unhook（每 blob 两次 loc 锁）。
     * @param blobs  [out] 摘出的 blob 强引用（调用方复用 vector，容量保留）
     * @param owners [out] 对应 owner 强引用，与 blobs 一一对应
     * @return 实际摘出数量，0 表示该 loc 链已空
     */
    size_t DetachChunk(uint32_t rank, MediaType mediaType, size_t maxCount, std::vector<MmcMemBlobPtr> &blobs,
                       std::vector<MmcMemObjMetaPtr> &owners);

    uint64_t Count(uint32_t rank, MediaType mediaType) const;
    uint64_t TotalCount() const
    {
        return totalCount_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 清空所有索引链并归还链上 blob 持有的 owner 强引用（Manager Stop/析构路径使用）。
     * 实现：写锁下 swap 出全部 loc 条目，逐条摘链并清空 blob 链接，最后统一归还 owner 引用；
     * 只拆链不摘 owner 的 blobs_，停机后容器析构会释放 meta/blob。
     * 调用方须保证已无并发 Attach/Unhook；loc 条目清空后按需重建。
     */
    void Clear();

private:
    struct LocList {
        mutable Spinlock lock;
        MmcMemBlob *head{nullptr};
        uint64_t count{0};
    };
    using LocListPtr = std::unique_ptr<LocList>;

    // 读多写少：查找在 read 锁下返回裸指针，条目创建后永不删除，指针在对象生命周期内稳定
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
