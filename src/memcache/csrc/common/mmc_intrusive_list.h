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
     * @brief Check list membership using the predecessor pointer.
     * @return True if linked
     */
    bool IsLinked() const noexcept
    {
        return prev != nullptr;
    }

    /**
     * @brief Clear both pointers to mark a detached link free.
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
     * @brief Point sentinel_ both ways to itself and initialize size_ to zero.
     */
    IntrusiveList() = default;
    IntrusiveList(const IntrusiveList &) = delete;
    IntrusiveList &operator=(const IntrusiveList &) = delete;
    IntrusiveList(IntrusiveList &&) = delete;
    IntrusiveList &operator=(IntrusiveList &&) = delete;

    /**
     * @brief Get the sentinel for boundary checks and tail insertion.
     * @return Address of sentinel_
     */
    IntrusiveLink *Sentinel() noexcept
    {
        return &sentinel_;
    }
    /**
     * @brief Get the sentinel for boundary checks and tail insertion.
     * @return Address of sentinel_
     */
    const IntrusiveLink *Sentinel() const noexcept
    {
        return &sentinel_;
    }
    /**
     * @brief Check whether the node count is zero.
     * @return True if empty
     */
    bool Empty() const noexcept
    {
        return size_ == 0;
    }
    /**
     * @brief Read the maintained node count.
     * @return Linked nodes excluding the sentinel
     */
    size_t Size() const noexcept
    {
        return size_;
    }
    /**
     * @brief Get the first link after the sentinel.
     * @return First link or sentinel_ if empty
     */
    IntrusiveLink *Front() noexcept
    {
        return sentinel_.next;
    }
    /**
     * @brief Get the last link before the sentinel.
     * @return Last link or sentinel_ if empty
     */
    IntrusiveLink *Back() noexcept
    {
        return sentinel_.prev;
    }
    /**
     * @brief Get the last link before the sentinel.
     * @return Last link or sentinel_ if empty
     */
    const IntrusiveLink *Back() const noexcept
    {
        return sentinel_.prev;
    }

    /**
     * @brief Insert a detached node before pos, updating neighbors and count.
     * @param pos  [in] Insertion position, possibly the tail sentinel
     * @param node [in,out] Detached link to insert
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
     * @brief Insert a detached node at the head.
     * @param node [in,out] Detached link to insert
     */
    void PushFront(IntrusiveLink *node) noexcept
    {
        InsertBefore(Front(), node);
    }
    /**
     * @brief Append a detached node before the sentinel.
     * @param node [in,out] Detached link to insert
     */
    void PushBack(IntrusiveLink *node) noexcept
    {
        InsertBefore(Sentinel(), node);
    }

    /**
     * @brief Join neighbors, clear the removed link and decrement the count.
     * @param node [in,out] Linked node to remove
     */
    void Unlink(IntrusiveLink *node) noexcept
    {
        node->prev->next = node->next;
        node->next->prev = node->prev;
        node->Reset();
        --size_;
    }

    /**
     * @brief Detach all nodes and reset their links and the list sentinel.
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
