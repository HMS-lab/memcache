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

#ifndef MF_HYBRID_MMC_LEASE_HOLDERS_H
#define MF_HYBRID_MMC_LEASE_HOLDERS_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <variant>
#include <vector>

#include "mmc_types.h"

namespace ock {
namespace mmc {

/**
 * @brief Set of unique lease holder IDs.
 *
 * Store up to two holders inline. On overflow move all IDs to a contiguous vector.
 * Move back and free the heap at inline capacity. Lookup uses a linear scan.
 */
class MmcLeaseHolders {
public:
    static constexpr std::size_t INLINE_CAPACITY = 2;

    MmcLeaseHolders() = default;
    MmcLeaseHolders(const MmcLeaseHolders &) = delete;
    MmcLeaseHolders &operator=(const MmcLeaseHolders &) = delete;
    MmcLeaseHolders(MmcLeaseHolders &&other) noexcept;
    MmcLeaseHolders &operator=(MmcLeaseHolders &&other) noexcept;

    // Duplicates return MMC_OK. Growth exceptions propagate without losing existing IDs.
    Result Insert(uint64_t id);
    bool Erase(uint64_t id);
    bool Contains(uint64_t id) const;

    bool Empty() const
    {
        return Size() == 0;
    }

    std::size_t Size() const
    {
        if (const auto *small = std::get_if<InlineHolders>(&holders_)) {
            return small->count;
        }
        return std::get<HeapHolders>(holders_).size();
    }

    template<typename Func>
    void ForEach(Func &&func) const
    {
        const auto *ids = Data();
        const auto count = Size();
        for (std::size_t i = 0; i < count; ++i) {
            func(ids[i]);
        }
    }

private:
    struct InlineHolders {
        std::array<uint64_t, INLINE_CAPACITY> ids{};
        std::size_t count{0};
    };
    using HeapHolders = std::vector<uint64_t>;

    const uint64_t *Data() const
    {
        if (const auto *small = std::get_if<InlineHolders>(&holders_)) {
            return small->ids.data();
        }
        return std::get<HeapHolders>(holders_).data();
    }

    // Return Size() on a miss.
    std::size_t FindIndex(uint64_t id) const;

    std::variant<InlineHolders, HeapHolders> holders_{InlineHolders{}};
};

} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_LEASE_HOLDERS_H
