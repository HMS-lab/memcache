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

#include <cstdint>
#include <initializer_list>
#include <limits>
#include <set>

#include "gtest/gtest.h"
#include "mmc_lease_holders.h"

namespace ock {
namespace mmc {
namespace {
void ExpectHolders(const MmcLeaseHolders &holders, std::initializer_list<uint64_t> expected)
{
    std::multiset<uint64_t> visited;
    holders.ForEach([&visited](uint64_t id) { visited.insert(id); });
    EXPECT_EQ(visited, std::multiset<uint64_t>(expected));
    EXPECT_EQ(holders.Size(), expected.size());
    EXPECT_EQ(holders.Empty(), expected.size() == 0);
    for (const auto id : expected) {
        EXPECT_TRUE(holders.Contains(id)) << id;
    }
}
} // namespace

// Duplicate inserts, non-tail removals and repeated inline transitions must retain each valid 64-bit ID once.
TEST(TestMmcLeaseHolders, PreservesMembershipAcrossStorageTransitions)
{
    constexpr uint64_t zeroId = 0;
    constexpr uint64_t highId = uint64_t{1} << 32;
    constexpr uint64_t thirdId = 3;
    constexpr uint64_t fourthId = 4;
    constexpr uint64_t lastId = std::numeric_limits<uint64_t>::max();
    constexpr uint64_t unknownId = 7;
    MmcLeaseHolders holders;
    ExpectHolders(holders, {});

    ASSERT_EQ(holders.Insert(zeroId), MMC_OK);
    ASSERT_EQ(holders.Insert(highId), MMC_OK);
    ASSERT_EQ(holders.Insert(zeroId), MMC_OK);
    ExpectHolders(holders, {zeroId, highId});

    for (const auto id : {thirdId, fourthId, lastId, thirdId}) {
        ASSERT_EQ(holders.Insert(id), MMC_OK);
    }
    EXPECT_FALSE(holders.Erase(unknownId));
    ExpectHolders(holders, {zeroId, highId, thirdId, fourthId, lastId});

    ASSERT_TRUE(holders.Erase(zeroId));
    ASSERT_TRUE(holders.Erase(fourthId));
    ExpectHolders(holders, {highId, thirdId, lastId});
    ASSERT_TRUE(holders.Erase(thirdId));
    EXPECT_FALSE(holders.Contains(thirdId));
    ExpectHolders(holders, {highId, lastId});

    ASSERT_EQ(holders.Insert(zeroId), MMC_OK);
    ExpectHolders(holders, {highId, lastId, zeroId});
    for (const auto id : {highId, lastId, zeroId}) {
        ASSERT_TRUE(holders.Erase(id));
    }
    ExpectHolders(holders, {});
}
} // namespace mmc
} // namespace ock
