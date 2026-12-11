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
#include <vector>

#include <gtest/gtest.h>

#include "mmc_msg_client_meta.h"
#include "mmc_msg_packer.h"

using namespace ock::mmc;

template<typename T>
static testing::AssertionResult NextWireFieldEquals(NetMsgUnpacker &reader, const T &expected)
{
    T actual{};
    if (reader.Deserialize(actual) != MMC_OK) {
        return testing::AssertionFailure() << "Could not read the next wire field";
    }
    if (actual != expected) {
        return testing::AssertionFailure()
               << "Read " << testing::PrintToString(actual) << ", expected " << testing::PrintToString(expected);
    }
    return testing::AssertionSuccess();
}

// An old single-alloc reader expects a zero uint16_t before priority and blob count.
TEST(AllocResponseCompatTest, AllocResponseKeepsLegacyProtSlot)
{
    constexpr uint8_t blobCount = 1;
    constexpr uint8_t priority = 3;
    constexpr uint64_t blobSize = 4096;
    AllocResponse response(blobCount, priority);
    response.blobs_.emplace_back(0, blobSize, blobSize, MEDIA_DRAM, ALLOCATED);

    NetMsgPacker wire;
    ASSERT_EQ(response.Serialize(wire), MMC_OK);
    NetMsgUnpacker reader(wire.String());
    ASSERT_TRUE(NextWireFieldEquals(reader, response.msgVer));
    ASSERT_TRUE(NextWireFieldEquals(reader, response.msgId));
    ASSERT_TRUE(NextWireFieldEquals(reader, response.destRankId));
    ASSERT_TRUE(NextWireFieldEquals(reader, uint16_t{0}));
    ASSERT_TRUE(NextWireFieldEquals(reader, priority));
    ASSERT_TRUE(NextWireFieldEquals(reader, blobCount));
    ASSERT_TRUE(NextWireFieldEquals(reader, response.blobs_));
    ASSERT_TRUE(NextWireFieldEquals(reader, Result{MMC_OK}));
}

// A successful and a failed batch item each retain a zero prot slot in the legacy wire order.
TEST(AllocResponseCompatTest, BatchAllocResponseKeepsPerKeyLegacyProtSlots)
{
    constexpr uint8_t priority = 3;
    constexpr uint64_t lease = 1000;
    constexpr uint64_t blobSize = 4096;
    const std::vector<uint8_t> blobCounts{1, 0};
    const std::vector<uint8_t> priorities{priority, 0};
    const std::vector<uint64_t> leases{lease, 0};
    const std::vector<std::vector<MmcMemBlobDesc>> blobs{{{0, blobSize, blobSize, MEDIA_DRAM, ALLOCATED}}, {}};
    const std::vector<Result> results{MMC_OK, MMC_UNMATCHED_KEY};
    BatchAllocResponse response(blobCounts, priorities, leases, blobs, results);
    response.fileSlots_ = {MAX_LOCAL_FILE_SLOT, 0};

    NetMsgPacker wire;
    ASSERT_EQ(response.Serialize(wire), MMC_OK);
    NetMsgUnpacker reader(wire.String());
    ASSERT_TRUE(NextWireFieldEquals(reader, response.msgVer));
    ASSERT_TRUE(NextWireFieldEquals(reader, response.msgId));
    ASSERT_TRUE(NextWireFieldEquals(reader, response.destRankId));
    ASSERT_TRUE(NextWireFieldEquals(reader, std::vector<uint16_t>{0, 0}));
    ASSERT_TRUE(NextWireFieldEquals(reader, priorities));
    ASSERT_TRUE(NextWireFieldEquals(reader, leases));
    ASSERT_TRUE(NextWireFieldEquals(reader, blobCounts));
    ASSERT_TRUE(NextWireFieldEquals(reader, blobs));
    ASSERT_TRUE(NextWireFieldEquals(reader, results));
    ASSERT_TRUE(NextWireFieldEquals(reader, response.fileSlots_));
}
