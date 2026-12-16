/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

#include "mmc_blob_allocator.h"
#include "mmc_meta_common.h"
#include "mmc_meta_service.h"
#include "mmc_ref.h"

using namespace testing;
using namespace ock::mmc;

// Test parallel cross-rank registration, same-rank exclusion and Stop waiting for in-flight registration.

constexpr uint16_t kRegTestPortBase = 31000;
constexpr uint16_t kRegTestPortStride = 20;
constexpr pid_t kRegTestPidModuloBase = 1000;
constexpr int kRegTestCandidatePortAttemptStride = 3;
constexpr int kRegTestStartRetryCount = 20;
constexpr int kRegTestDiscoveryPortOffset = 0;
constexpr int kRegTestConfigStorePortOffset = 1;
constexpr uint64_t kRegTestBaseGva = 4096;
// Exceed kRebuildMetaParallelMinEntries (4096) per rank to exercise shard parallelism from #763.
constexpr size_t kRegTestKeysPerRank = 4600;
// Reserve 5000 SIZE_32K slots for 4600 blob GVAs. The allocator tracks addresses without accessing memory.
constexpr uint64_t kRegTestSegmentCount = 5000;
constexpr uint64_t kRegTestDramCapacity = SIZE_32K * kRegTestSegmentCount;
constexpr uint32_t kRegTestRankCount = 8;
constexpr uint32_t kRegTestRankBase = 0;
constexpr uint32_t kRegTestConflictingRankPairCount = 2;
constexpr int kRegTestLogRotationFileCount = 20;
constexpr size_t kRegTestLogRotationFileSize = 2 * 1024 * 1024;
constexpr uint16_t kRegTestEvictThresholdHigh = 80U;
constexpr uint16_t kRegTestEvictThresholdLow = 60U;
constexpr uint32_t kRegTestAsyncFlushIntervalMs = 1000UL;
constexpr uint32_t kRegTestAsyncFlushBatchLimit = 8UL;
constexpr int kRegTestStopGraceMs = 50;
constexpr int kRegTestStopInFlightTimeoutMs = 60000;
constexpr uint32_t kRegTestStopProbeRank = 100;
// Dedicated rank and round limit for the bounded Stop stress test. Normally MMC_NOT_STARTED ends it.
constexpr uint32_t kRegTestStopHammerRankA = 200;
constexpr uint32_t kRegTestStopHammerRankB = 201;
constexpr uint32_t kRegTestStopHammerMaxRounds = 100000;
constexpr int64_t kRegTestStopBoundedMs = 30000;
// ClearResource removes the victim rank during concurrent registration.
constexpr uint32_t kRegTestClearVictimRank = 50;

uint16_t BuildRegTestCandidatePort(int attempt, int offset)
{
    return static_cast<uint16_t>(kRegTestPortBase + (getpid() % kRegTestPidModuloBase) * kRegTestPortStride +
                                 attempt * kRegTestCandidatePortAttemptStride + offset);
}

class MmcMetaServiceRegisterConcurrencyTest : public testing::Test {
public:
    MmcMetaServiceRegisterConcurrencyTest() = default;

    void SetUp() override
    {
        StartService();
    }

    void TearDown() override
    {
        if (metaService_.Get() != nullptr) {
            metaService_->Stop();
        }
    }

protected:
    void StartService()
    {
        for (int attempt = 0; attempt < kRegTestStartRetryCount; ++attempt) {
            const uint16_t discoveryPort = BuildRegTestCandidatePort(attempt, kRegTestDiscoveryPortOffset);
            const uint16_t configStorePort = BuildRegTestCandidatePort(attempt, kRegTestConfigStorePortOffset);

            metaService_ = MmcMakeRef<MmcMetaService>("registerConcurrencyMetaService");
            ASSERT_NE(metaService_, nullptr);

            metaServiceConfig_ = {};
            metaServiceConfig_.logLevel = INFO_LEVEL;
            metaServiceConfig_.logRotationFileSize = kRegTestLogRotationFileSize;
            metaServiceConfig_.logRotationFileCount = kRegTestLogRotationFileCount;
            metaServiceConfig_.evictThresholdHigh = kRegTestEvictThresholdHigh;
            metaServiceConfig_.evictThresholdLow = kRegTestEvictThresholdLow;
            metaServiceConfig_.haEnable = false;
            metaServiceConfig_.lruShardCount = MMC_DEFAULT_META_LRU_SHARD_COUNT;
            // Select sharding explicitly. Unset lruType defaults to single-lock LRU with ShardCount()==1.
            metaServiceConfig_.lruType = MMC_META_LRU_TYPE_SHARDED_LRU;
            metaServiceConfig_.accTlsConfig.tlsEnable = false;
            metaServiceConfig_.asyncFlushIntervalMs = kRegTestAsyncFlushIntervalMs;
            metaServiceConfig_.asyncFlushBatchLimit = kRegTestAsyncFlushBatchLimit;

            const std::string discoveryUrl = std::string("tcp://127.0.0.1:") + std::to_string(discoveryPort);
            const std::string configStoreUrl = std::string("tcp://127.0.0.1:") + std::to_string(configStorePort);
            CopyUrl(discoveryUrl, metaServiceConfig_.discoveryURL);
            CopyUrl(configStoreUrl, metaServiceConfig_.configStoreURL);

            if (metaService_->Start(metaServiceConfig_) == MMC_OK) {
                metaMgrProxy_ = metaService_->GetMetaMgrProxy();
                ASSERT_NE(metaMgrProxy_, nullptr);
                metaManager_ = metaMgrProxy_->GetMetaManager();
                ASSERT_NE(metaManager_, nullptr);
                // Require more than one shard so parallel rebuild coverage cannot silently become serial.
                uint32_t lruShardCount = 0;
                ASSERT_EQ(metaManager_->GetLruShardCount(lruShardCount), MMC_OK);
                ASSERT_GT(lruShardCount, 1U);
                return;
            }

            metaService_->Stop();
            metaService_ = nullptr;
            metaMgrProxy_ = nullptr;
            metaManager_ = nullptr;
        }
        FAIL() << "Failed to start meta service after retries";
    }

    static void CopyUrl(const std::string &url, char *dest)
    {
        for (size_t i = 0; i < url.size(); ++i) {
            dest[i] = url[i];
        }
        dest[url.size()] = '\0';
    }

    // Build rank-prefixed keys and DRAM descriptors with GVAs inside the corresponding rank segment.
    static void BuildRankBlobs(uint32_t rank, size_t keyCount,
                               std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobs)
    {
        blobs.clear();
        blobs.reserve(keyCount);
        for (size_t i = 0; i < keyCount; ++i) {
            MmcMemBlobDesc desc;
            desc.rank_ = rank;
            desc.mediaType_ = MEDIA_DRAM;
            desc.gva_ = kRegTestBaseGva + i * SIZE_32K;
            desc.size_ = SIZE_32K;
            desc.allocSize_ = SIZE_32K;
            desc.state_ = READABLE;
            blobs.emplace_back("rank" + std::to_string(rank) + "_key" + std::to_string(i), desc);
        }
    }

    Result RegisterRankWithBlobs(uint32_t rank, size_t keyCount)
    {
        // Reproduce LocalService RebuildBm with blob batches for Mount, BuildFromBlobs and RebuildMeta, then an empty batch.
        std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
        BuildRankBlobs(rank, keyCount, blobs);
        Result ret = metaService_->BmRegister(rank, {MEDIA_DRAM}, {kRegTestBaseGva}, {kRegTestDramCapacity}, blobs);
        if (ret != MMC_OK) {
            return ret;
        }
        return RegisterRankEmpty(rank);
    }

    Result RegisterRankEmpty(uint32_t rank)
    {
        std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
        return metaService_->BmRegister(rank, {MEDIA_DRAM}, {kRegTestBaseGva}, {kRegTestDramCapacity}, blobs);
    }

protected:
    mmc_meta_service_config_t metaServiceConfig_{};
    MmcMetaServicePtr metaService_;
    MmcMetaMgrProxyPtr metaMgrProxy_;
    MmcMetaManagerPtr metaManager_;
};

// Register eight ranks concurrently with 4600 blobs each. Expect MMC_OK for all and 8×4600 keys,
// all ranks registered and successful ClearResource per rank.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ConcurrentBmRegisterDifferentRanksAllSucceed)
{
    std::promise<void> ready;
    auto startGate = ready.get_future().share();
    auto registerRank = [this, startGate](uint32_t rank) {
        startGate.wait();
        return RegisterRankWithBlobs(rank, kRegTestKeysPerRank);
    };

    std::vector<std::future<Result>> futures;
    futures.reserve(kRegTestRankCount);
    for (uint32_t rank = kRegTestRankBase; rank < kRegTestRankBase + kRegTestRankCount; ++rank) {
        futures.emplace_back(std::async(std::launch::async, registerRank, rank));
    }
    ready.set_value();

    for (auto &future : futures) {
        EXPECT_EQ(future.get(), MMC_OK);
    }

    size_t keyCount = 0;
    EXPECT_EQ(metaManager_->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, kRegTestRankCount * kRegTestKeysPerRank);

    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    ASSERT_EQ(registeredRanks.size(), kRegTestRankCount);
    for (uint32_t i = 0; i < kRegTestRankCount; ++i) {
        EXPECT_EQ(registeredRanks[i], kRegTestRankBase + i);
    }

    for (uint32_t rank = kRegTestRankBase; rank < kRegTestRankBase + kRegTestRankCount; ++rank) {
        EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
    }
    std::vector<uint32_t> ranksAfterClear;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(ranksAfterClear), MMC_OK);
    EXPECT_TRUE(ranksAfterClear.empty());
    size_t keyCountAfterClear = 1; // Start nonzero to verify cleanup actually resets to zero.
    EXPECT_EQ(metaManager_->GetKeyCount(keyCountAfterClear), MMC_OK);
    EXPECT_EQ(keyCountAfterClear, 0U);
}

// Concurrent same-rank reconnects should serialize, both return MMC_OK and register once.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ConcurrentBmRegisterSameRankIsSerialized)
{
    constexpr uint32_t rank = kRegTestRankBase;
    std::promise<void> ready;
    auto startGate = ready.get_future().share();
    auto registerRank = [this, startGate, rank](uint32_t) {
        startGate.wait();
        return RegisterRankEmpty(rank);
    };

    std::vector<std::future<Result>> futures;
    futures.reserve(kRegTestConflictingRankPairCount);
    for (uint32_t i = 0; i < kRegTestConflictingRankPairCount; ++i) {
        futures.emplace_back(std::async(std::launch::async, registerRank, i));
    }
    ready.set_value();

    for (auto &future : futures) {
        EXPECT_EQ(future.get(), MMC_OK);
    }

    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    ASSERT_EQ(registeredRanks.size(), 1U);
    EXPECT_EQ(registeredRanks.front(), rank);

    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
    std::vector<uint32_t> ranksAfterClear;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(ranksAfterClear), MMC_OK);
    EXPECT_TRUE(ranksAfterClear.empty());
}

// Same-rank BmRegister rebuild and ClearResource should serialize without partial state and leave no records after cleanup.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ConcurrentRegisterAndClearSameRankEndsConsistent)
{
    constexpr uint32_t rank = kRegTestRankBase;
    std::promise<void> ready;
    auto startGate = ready.get_future().share();

    auto registerFuture = std::async(std::launch::async, [this, startGate, rank]() {
        startGate.wait();
        return RegisterRankWithBlobs(rank, kRegTestKeysPerRank);
    });
    auto clearFuture = std::async(std::launch::async, [this, startGate, rank]() {
        startGate.wait();
        return metaService_->ClearResource(rank);
    });
    ready.set_value();

    (void)registerFuture.get();
    (void)clearFuture.get();

    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    EXPECT_TRUE(registeredRanks.empty());

    // Successful re-registration proves both stripe and gate were released.
    EXPECT_EQ(RegisterRankEmpty(rank), MMC_OK);
    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
    std::vector<uint32_t> ranksAfterFinalClear;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(ranksAfterFinalClear), MMC_OK);
    EXPECT_TRUE(ranksAfterFinalClear.empty());
    size_t keyCountAfterFinalClear = 1; // Start nonzero to verify cleanup actually resets to zero.
    EXPECT_EQ(metaManager_->GetKeyCount(keyCountAfterFinalClear), MMC_OK);
    EXPECT_EQ(keyCountAfterFinalClear, 0U);
}

// Stop during large registrations on four ranks should await in-flight work before teardown,
// avoid crashes or hangs, allow MMC_OK or MMC_NOT_STARTED and reject subsequent registration.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, StopWaitsForInFlightRegisterThenRejectsNewOnes)
{
    constexpr uint32_t inFlightRankCount = 4;
    std::promise<void> ready;
    auto startGate = ready.get_future().share();
    auto registerRank = [this, startGate](uint32_t rank) {
        startGate.wait();
        return RegisterRankWithBlobs(rank, kRegTestKeysPerRank);
    };

    std::vector<std::future<Result>> futures;
    futures.reserve(inFlightRankCount);
    for (uint32_t rank = kRegTestRankBase; rank < kRegTestRankBase + inFlightRankCount; ++rank) {
        futures.emplace_back(std::async(std::launch::async, registerRank, rank));
    }
    ready.set_value();

    // Let registration threads enter Mount or RebuildMeta before concurrent Stop.
    std::this_thread::sleep_for(std::chrono::milliseconds(kRegTestStopGraceMs));
    metaService_->Stop();

    for (auto &future : futures) {
        ASSERT_TRUE(future.wait_for(std::chrono::milliseconds(kRegTestStopInFlightTimeoutMs)) ==
                    std::future_status::ready);
        const Result result = future.get();
        EXPECT_TRUE(result == MMC_OK || result == MMC_NOT_STARTED) << "result=" << result;
    }

    EXPECT_EQ(RegisterRankEmpty(kRegTestStopProbeRank), MMC_NOT_STARTED);

    // Stop is idempotent. Clear the manually stopped service to avoid redundant TearDown work.
    metaService_ = nullptr;
}

// BmRegister with blobs but no mediaType, bm or capacity should return MMC_INVALID_PARAM before Mount
// or rebuild and leave the container and registry empty.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, BmRegisterEmptyMediaWithBlobsIsRejected)
{
    constexpr uint32_t rank = kRegTestRankBase;
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    BuildRankBlobs(rank, kRegTestKeysPerRank, blobs);
    EXPECT_EQ(metaService_->BmRegister(rank, {}, {}, {}, blobs), MMC_INVALID_PARAM);

    size_t keyCount = 1; // Start nonzero to verify rejection inserted nothing.
    EXPECT_EQ(metaManager_->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    EXPECT_TRUE(registeredRanks.empty());
}

// Disconnect after a blob batch before the final empty batch. Each successful mount must record media.
// ClearResource should empty keys and registry and allow re-registration.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ClearResourceAfterBlobOnlyBatchCleansAllMedia)
{
    constexpr uint32_t rank = kRegTestRankBase;
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    BuildRankBlobs(rank, kRegTestKeysPerRank, blobs);
    // Send only the blob batch to simulate disconnect mid-recovery.
    EXPECT_EQ(metaService_->BmRegister(rank, {MEDIA_DRAM}, {kRegTestBaseGva}, {kRegTestDramCapacity}, blobs), MMC_OK);

    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);

    size_t keyCount = 1; // Start nonzero to verify cleanup actually resets to zero.
    EXPECT_EQ(metaManager_->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    EXPECT_TRUE(registeredRanks.empty());

    EXPECT_EQ(RegisterRankWithBlobs(rank, kRegTestKeysPerRank), MMC_OK);
    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
}

// Register three ranks of 4600 blobs while cleaning another. Only surviving ranks' keys should remain.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ConcurrentRegisterAndClearResourceKeepConsistency)
{
    constexpr uint32_t registerRankCount = 3;
    // Register the victim first using rank50_ to isolate its keys from concurrent registrations.
    EXPECT_EQ(RegisterRankWithBlobs(kRegTestClearVictimRank, kRegTestKeysPerRank), MMC_OK);

    std::promise<void> ready;
    auto startGate = ready.get_future().share();
    auto registerRank = [this, startGate](uint32_t rank) {
        startGate.wait();
        return RegisterRankWithBlobs(rank, kRegTestKeysPerRank);
    };
    auto clearVictim = [this, startGate]() {
        startGate.wait();
        return metaService_->ClearResource(kRegTestClearVictimRank);
    };

    std::vector<std::future<Result>> futures;
    futures.reserve(registerRankCount + 1);
    for (uint32_t rank = kRegTestRankBase; rank < kRegTestRankBase + registerRankCount; ++rank) {
        futures.emplace_back(std::async(std::launch::async, registerRank, rank));
    }
    futures.emplace_back(std::async(std::launch::async, clearVictim));
    ready.set_value();

    for (auto &future : futures) {
        EXPECT_EQ(future.get(), MMC_OK);
    }

    size_t keyCount = 0;
    EXPECT_EQ(metaManager_->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, registerRankCount * kRegTestKeysPerRank);
    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    EXPECT_EQ(registeredRanks.size(), static_cast<size_t>(registerRankCount));
    EXPECT_EQ(std::find(registeredRanks.begin(), registeredRanks.end(), kRegTestClearVictimRank),
              registeredRanks.end());
}

// Stop during two registration and cleanup loops. Reader preference could starve Stop without the stopping_ precheck.
// Expect MMC_NOT_STARTED to terminate loops, bounded Stop completion and rejection of new registrations.
TEST_F(MmcMetaServiceRegisterConcurrencyTest, StopReturnsPromptlyUnderContinuousRegistration)
{
    auto hammer = [this](uint32_t rank) {
        for (uint32_t round = 0; round < kRegTestStopHammerMaxRounds; ++round) {
            const Result ret = RegisterRankEmpty(rank);
            if (ret != MMC_OK) {
                return; // Leave the loop on MMC_NOT_STARTED after Stop or unexpected failure.
            }
            (void)metaService_->ClearResource(rank); // Clean each round to avoid accumulating keys across iterations.
        }
    };

    std::future<void> hammerA = std::async(std::launch::async, hammer, kRegTestStopHammerRankA);
    std::future<void> hammerB = std::async(std::launch::async, hammer, kRegTestStopHammerRankB);
    // Wait for at least one registration and cleanup cycle before Stop.
    std::this_thread::sleep_for(std::chrono::milliseconds(kRegTestStopGraceMs));

    const auto stopBegin = std::chrono::steady_clock::now();
    metaService_->Stop();
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stopBegin).count();

    ASSERT_EQ(hammerA.wait_for(std::chrono::milliseconds(kRegTestStopInFlightTimeoutMs)), std::future_status::ready);
    ASSERT_EQ(hammerB.wait_for(std::chrono::milliseconds(kRegTestStopInFlightTimeoutMs)), std::future_status::ready);
    hammerA.get();
    hammerB.get();

    // Stop should wait only for current work. A timeout catches regressions in the stopping_ precheck.
    EXPECT_LT(elapsedMs, kRegTestStopBoundedMs);
    EXPECT_EQ(RegisterRankEmpty(kRegTestStopProbeRank), MMC_NOT_STARTED);
    metaService_ = nullptr;
}
