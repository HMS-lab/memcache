/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef MF_HYBRID_MMC_INTRUSIVE_LIST_H
#define MF_HYBRID_MMC_INTRUSIVE_LIST_H

#include <cstddef>

namespace ock {
namespace mmc {

struct IntrusiveLink {
    IntrusiveLink *prev{nullptr};
    IntrusiveLink *next{nullptr};

    /**
     * @brief 通过前驱指针判断这一组链接是否已挂入链表。
     * @return 已挂链返回 true
     */
    bool IsLinked() const noexcept
    {
        return prev != nullptr;
    }

    /**
     * @brief 清空前驱和后继，将已摘下的链接标记为空闲。
     */
    void Reset() noexcept
    {
        prev = nullptr;
        next = nullptr;
    }
};

class IntrusiveList {
public:
    /**
     * @brief 让 sentinel_ 的 prev、next 均指向自身，并将 size_ 初始化为 0。
     */
    IntrusiveList() = default;
    IntrusiveList(const IntrusiveList &) = delete;
    IntrusiveList &operator=(const IntrusiveList &) = delete;
    IntrusiveList(IntrusiveList &&) = delete;
    IntrusiveList &operator=(IntrusiveList &&) = delete;

    /**
     * @brief 取得 IntrusiveList 的 sentinel_，用于边界判断和尾插。
     * @return sentinel_ 的地址
     */
    IntrusiveLink *Sentinel() noexcept
    {
        return &sentinel_;
    }
    /**
     * @brief 取得 IntrusiveList 的 sentinel_，用于边界判断和尾插。
     * @return sentinel_ 的地址
     */
    const IntrusiveLink *Sentinel() const noexcept
    {
        return &sentinel_;
    }
    /**
     * @brief 根据节点计数判断链表是否为空。
     * @return 空表返回 true
     */
    bool Empty() const noexcept
    {
        return size_ == 0;
    }
    /**
     * @brief 读取链表维护的节点数。
     * @return 实际挂链节点数，不含哨兵
     */
    size_t Size() const noexcept
    {
        return size_;
    }
    /**
     * @brief 取得哨兵之后的第一个链接。
     * @return 首节点链接，空表返回 sentinel_
     */
    IntrusiveLink *Front() noexcept
    {
        return sentinel_.next;
    }
    /**
     * @brief 取得哨兵之前的最后一个链接。
     * @return 尾节点链接，空表返回 sentinel_
     */
    IntrusiveLink *Back() noexcept
    {
        return sentinel_.prev;
    }
    /**
     * @brief 取得哨兵之前的最后一个链接。
     * @return 尾节点链接，空表返回 sentinel_
     */
    const IntrusiveLink *Back() const noexcept
    {
        return sentinel_.prev;
    }

    /**
     * @brief 将未挂链节点接到指定位置之前，更新相邻指针和计数。
     * @param pos  [in] 插入位置的链接，可以是尾部哨兵
     * @param node [in,out] 待插入的未挂链链接
     */
    void InsertBefore(IntrusiveLink *pos, IntrusiveLink *node) noexcept
    {
        node->prev = pos->prev;
        node->next = pos;
        pos->prev->next = node;
        pos->prev = node;
        ++size_;
    }

    /**
     * @brief 将未挂链节点插到当前队首。
     * @param node [in,out] 待插入的未挂链链接
     */
    void PushFront(IntrusiveLink *node) noexcept
    {
        InsertBefore(Front(), node);
    }
    /**
     * @brief 将未挂链节点插到哨兵之前，成为队尾。
     * @param node [in,out] 待插入的未挂链链接
     */
    void PushBack(IntrusiveLink *node) noexcept
    {
        InsertBefore(Sentinel(), node);
    }

    /**
     * @brief 接合前后邻居，清空被摘节点的链接并减少计数。
     * @param node [in,out] 待摘除的已挂链链接
     */
    void Unlink(IntrusiveLink *node) noexcept
    {
        node->prev->next = node->next;
        node->next->prev = node->prev;
        node->Reset();
        --size_;
    }

    /**
     * @brief 逐个摘下所有节点，使节点链接和链表哨兵均恢复空闲状态。
     */
    void Clear() noexcept
    {
        while (!Empty()) {
            Unlink(Front());
        }
    }

private:
    IntrusiveLink sentinel_{&sentinel_, &sentinel_};
    size_t size_{0};
};

} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_INTRUSIVE_LIST_H
