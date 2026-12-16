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

#include <chrono>
#include <future>
#include <mutex>
#include <utility>

#include "gtest/gtest.h"
#include "mmc_mem_obj_meta.h"

namespace ock {
namespace mmc {

// Readers waiting on the same key must each observe their own predicate, even after the first reader has exited.
TEST(MmcMemObjMetaWaitTest, OneReaderExitingPreservesOtherWaiter)
{
    constexpr auto completionLimit = std::chrono::seconds(3);
    constexpr auto readerTimeout = std::chrono::seconds(30);
    MmcMemObjMeta object;
    bool firstReady = false;
    bool secondReady = false;
    std::promise<void> firstEntered, secondEntered, secondRechecked;
    auto firstRegistered = firstEntered.get_future();
    auto secondRegistered = secondEntered.get_future();
    auto firstWakeSeen = secondRechecked.get_future();
    auto startReader = [&](std::promise<void> &entered, auto predicate) {
        return std::async(std::launch::async, [&, predicate = std::move(predicate)]() mutable {
            std::unique_lock<std::mutex> guard(object.Mutex());
            bool firstCheck = true;
            return object.WaitUntil(guard, readerTimeout, [&] {
                if (firstCheck) {
                    firstCheck = false;
                    entered.set_value();
                }
                return predicate();
            });
        });
    };
    auto first = startReader(firstEntered, [&] { return firstReady; });
    auto second = startReader(secondEntered, [&, reported = false]() mutable {
        if (firstReady && !secondReady && !reported) {
            reported = true;
            secondRechecked.set_value();
        }
        return secondReady;
    });

    EXPECT_EQ(firstRegistered.wait_for(completionLimit), std::future_status::ready);
    EXPECT_EQ(secondRegistered.wait_for(completionLimit), std::future_status::ready);
    {
        // Both readers announced themselves while holding this lock.
        std::lock_guard<std::mutex> guard(object.Mutex());
        firstReady = true;
        object.NotifyReadable();
    }
    EXPECT_EQ(first.wait_for(completionLimit), std::future_status::ready);
    EXPECT_EQ(firstWakeSeen.wait_for(completionLimit), std::future_status::ready);
    EXPECT_EQ(second.wait_for(std::chrono::seconds::zero()), std::future_status::timeout);
    {
        std::lock_guard<std::mutex> guard(object.Mutex());
        secondReady = true;
        object.NotifyReadable();
    }
    // Require notification to wake the remaining reader well before its own deadline.
    EXPECT_EQ(second.wait_for(completionLimit), std::future_status::ready);
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(second.get());
}

} // namespace mmc
} // namespace ock
