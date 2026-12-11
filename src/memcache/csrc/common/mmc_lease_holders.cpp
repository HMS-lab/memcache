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

#include "mmc_lease_holders.h"

#include <algorithm>
#include <utility>

namespace ock {
namespace mmc {

MmcLeaseHolders::MmcLeaseHolders(MmcLeaseHolders &&other) noexcept
    : holders_(std::exchange(other.holders_, InlineHolders{}))
{}

MmcLeaseHolders &MmcLeaseHolders::operator=(MmcLeaseHolders &&other) noexcept
{
    holders_ = std::exchange(other.holders_, InlineHolders{});
    return *this;
}

Result MmcLeaseHolders::Insert(uint64_t id)
{
    if (Contains(id)) {
        return MMC_OK;
    }

    if (auto *small = std::get_if<InlineHolders>(&holders_)) {
        if (small->count < INLINE_CAPACITY) {
            small->ids[small->count++] = id;
            return MMC_OK;
        }

        constexpr std::size_t INITIAL_HEAP_CAPACITY = INLINE_CAPACITY * 2;
        HeapHolders expanded;
        expanded.reserve(INITIAL_HEAP_CAPACITY);
        expanded.insert(expanded.end(), small->ids.begin(), small->ids.end());
        expanded.push_back(id);
        holders_.emplace<HeapHolders>(std::move(expanded));
    } else {
        std::get<HeapHolders>(holders_).push_back(id);
    }
    return MMC_OK;
}

bool MmcLeaseHolders::Erase(uint64_t id)
{
    const auto index = FindIndex(id);
    if (index == Size()) {
        return false;
    }
    if (auto *small = std::get_if<InlineHolders>(&holders_)) {
        small->ids[index] = small->ids[--small->count];
        return true;
    }

    auto &ids = std::get<HeapHolders>(holders_);
    ids[index] = ids.back();
    ids.pop_back();
    if (ids.size() == INLINE_CAPACITY) {
        InlineHolders small;
        small.count = ids.size();
        std::copy(ids.begin(), ids.end(), small.ids.begin());
        holders_.emplace<InlineHolders>(small);
    }
    return true;
}

bool MmcLeaseHolders::Contains(uint64_t id) const
{
    return FindIndex(id) != Size();
}

std::size_t MmcLeaseHolders::FindIndex(uint64_t id) const
{
    const auto *ids = Data();
    const auto count = Size();
    for (std::size_t i = 0; i < count; ++i) {
        if (ids[i] == id) {
            return i;
        }
    }
    return count;
}

} // namespace mmc
} // namespace ock
