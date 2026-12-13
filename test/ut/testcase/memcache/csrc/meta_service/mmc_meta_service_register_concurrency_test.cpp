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

// BmRegister 并发语义回归：跨 rank 注册可并发且结果一致；同 rank 注册/清理互斥；Stop 需等在途注册排空后再 teardown

constexpr uint16_t kRegTestPortBase = 31000;
constexpr uint16_t kRegTestPortStride = 20;
constexpr pid_t kRegTestPidModuloBase = 1000;
constexpr int kRegTestCandidatePortAttemptStride = 3;
constexpr int kRegTestStartRetryCount = 20;
constexpr int kRegTestDiscoveryPortOffset = 0;
constexpr int kRegTestConfigStorePortOffset = 1;
constexpr uint64_t kRegTestBaseGva = 4096;
// 每 rank 的 blob 数须超过 kRebuildMetaParallelMinEntries(4096)，确保走 763 的分片并行重建路径
constexpr size_t kRegTestKeysPerRank = 4600;
// 容量按 5000 个 SIZE_32K 预留，覆盖 4600 个 blob 的 gva 布局（allocator 只做地址记账，不触碰真实内存）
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
// Stop 有界返回测试：持续注册锤击线程的独占 rank 与轮次上限（正常路径由 MMC_NOT_STARTED 退出）
constexpr uint32_t kRegTestStopHammerRankA = 200;
constexpr uint32_t kRegTestStopHammerRankB = 201;
constexpr uint32_t kRegTestStopHammerMaxRounds = 100000;
constexpr int64_t kRegTestStopBoundedMs = 30000;
// 并发注册 × 断链清理测试：victim rank 在并发阶段被 ClearResource 清理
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
            // 分片并行重建的覆盖前提：lruType 未设置时默认单锁 LRU，ShardCount()==1 会让分片并行路径形同虚设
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
                // 防回归守卫：容器必须真实分片（>1），否则分片并行重建 UT 全部退化为串行覆盖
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

    // 构造一个 rank 的重建批量：keys 按 rank 前缀隔离，desc 为该 rank 的 DRAM blob 且 gva 落在其地址段内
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
        // 复刻 LS 侧 RebuildBm 的真实序列：先发 blob 批（Mount + BuildFromBlobs + RebuildMeta），再发最终空批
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

// 场景：8 个 rank 并发 BmRegister（各 4600 条 blob，走分片并行重建路径）；预期：全部 MMC_OK，容器键数 = 8×4600，
// registry 含全部 rank，随后逐 rank ClearResource 均成功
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
    size_t keyCountAfterClear = 1; // 非 0 初值，验证清理后确实归零
    EXPECT_EQ(metaManager_->GetKeyCount(keyCountAfterClear), MMC_OK);
    EXPECT_EQ(keyCountAfterClear, 0U);
}

// 场景：同一 rank 两个并发 BmRegister（重连风暴模型）；预期：条带锁串行化两次注册，均 MMC_OK，registry 只登记一次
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

// 场景：同一 rank 的 BmRegister（带 blob 重建）与 ClearResource 并发；预期：串行无交错半状态，归一化后 registry 清空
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

    // 竞争后同 rank 重新注册必须成功：证明条带锁与闸门均已释放
    EXPECT_EQ(RegisterRankEmpty(rank), MMC_OK);
    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
    std::vector<uint32_t> ranksAfterFinalClear;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(ranksAfterFinalClear), MMC_OK);
    EXPECT_TRUE(ranksAfterFinalClear.empty());
    size_t keyCountAfterFinalClear = 1; // 非 0 初值，验证清理后确实归零
    EXPECT_EQ(metaManager_->GetKeyCount(keyCountAfterFinalClear), MMC_OK);
    EXPECT_EQ(keyCountAfterFinalClear, 0U);
}

// 场景：4 个 rank 带大批量 blob 并发注册进行中调用 Stop（teardown 与在途注册竞争）；预期：Stop 先等在途注册完成再拆服务，
// 无崩溃/挂死；注册结果为 MMC_OK 或 MMC_NOT_STARTED，Stop 后新注册被拒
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

    // 给注册线程时间进入 Mount/RebuildMeta，再并发 Stop
    std::this_thread::sleep_for(std::chrono::milliseconds(kRegTestStopGraceMs));
    metaService_->Stop();

    for (auto &future : futures) {
        ASSERT_TRUE(future.wait_for(std::chrono::milliseconds(kRegTestStopInFlightTimeoutMs)) ==
                    std::future_status::ready);
        const Result result = future.get();
        EXPECT_TRUE(result == MMC_OK || result == MMC_NOT_STARTED) << "result=" << result;
    }

    EXPECT_EQ(RegisterRankEmpty(kRegTestStopProbeRank), MMC_NOT_STARTED);

    // TearDown 会再次 Stop（幂等早退），这里已手动停过，置空避免重复 Stop 逻辑混淆
    metaService_ = nullptr;
}

// 场景：BmRegister 收到 mediaType/bm/capacity 为空但 blobList 非空的畸形请求；预期：入口显式拒绝 MMC_INVALID_PARAM，
// 不触发 Mount/重建，容器与 registry 均无任何残留
TEST_F(MmcMetaServiceRegisterConcurrencyTest, BmRegisterEmptyMediaWithBlobsIsRejected)
{
    constexpr uint32_t rank = kRegTestRankBase;
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    BuildRankBlobs(rank, kRegTestKeysPerRank, blobs);
    EXPECT_EQ(metaService_->BmRegister(rank, {}, {}, {}, blobs), MMC_INVALID_PARAM);

    size_t keyCount = 1; // 非 0 初值，验证拒绝后确实无插入
    EXPECT_EQ(metaManager_->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    EXPECT_TRUE(registeredRanks.empty());
}

// 场景：LS 多批恢复只完成 blob 批后 rank 断链（旧实现仅在空批登记介质）；预期：每批成功 Mount 都登记介质，
// ClearResource 后容器键归零、registry 清空，同 rank 可重新注册
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ClearResourceAfterBlobOnlyBatchCleansAllMedia)
{
    constexpr uint32_t rank = kRegTestRankBase;
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    BuildRankBlobs(rank, kRegTestKeysPerRank, blobs);
    // 只发 blob 批、不发收尾空批：模拟断链发生在多批恢复的中间
    EXPECT_EQ(metaService_->BmRegister(rank, {MEDIA_DRAM}, {kRegTestBaseGva}, {kRegTestDramCapacity}, blobs), MMC_OK);

    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);

    size_t keyCount = 1; // 非 0 初值，验证清理后确实归零
    EXPECT_EQ(metaManager_->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    std::vector<uint32_t> registeredRanks;
    EXPECT_EQ(metaManager_->GetRegisteredRanks(registeredRanks), MMC_OK);
    EXPECT_TRUE(registeredRanks.empty());

    EXPECT_EQ(RegisterRankWithBlobs(rank, kRegTestKeysPerRank), MMC_OK);
    EXPECT_EQ(metaService_->ClearResource(rank), MMC_OK);
}

// 场景：3 个 rank 并发注册（各 4600 条 blob）与另一 rank 断链清理并发；预期：互不干扰，容器键数精确等于存活 rank 键数
TEST_F(MmcMetaServiceRegisterConcurrencyTest, ConcurrentRegisterAndClearResourceKeepConsistency)
{
    constexpr uint32_t registerRankCount = 3;
    // 先顺序注册 victim rank，制造清理目标（其键前缀 rank50_ 与注册侧隔离）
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

// 场景：两个线程持续注册/清理不同 rank 时调用 Stop（glibc shared_mutex 读者优先，无 stopping_ 预检则独占等待被无限插队）
// 预期：Stop 置位 stopping_ 后锤击线程即刻 MMC_NOT_STARTED 退出，Stop 在有界时间内返回且新注册被拒
TEST_F(MmcMetaServiceRegisterConcurrencyTest, StopReturnsPromptlyUnderContinuousRegistration)
{
    auto hammer = [this](uint32_t rank) {
        for (uint32_t round = 0; round < kRegTestStopHammerMaxRounds; ++round) {
            const Result ret = RegisterRankEmpty(rank);
            if (ret != MMC_OK) {
                return; // Stop 置位后的 MMC_NOT_STARTED（或异常失败），退出锤击
            }
            (void)metaService_->ClearResource(rank); // 逐轮清理，避免键堆积影响后续轮次
        }
    };

    std::future<void> hammerA = std::async(std::launch::async, hammer, kRegTestStopHammerRankA);
    std::future<void> hammerB = std::async(std::launch::async, hammer, kRegTestStopHammerRankB);
    // 确认锤击已运转（至少一轮注册-清理），再发起 Stop
    std::this_thread::sleep_for(std::chrono::milliseconds(kRegTestStopGraceMs));

    const auto stopBegin = std::chrono::steady_clock::now();
    metaService_->Stop();
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stopBegin).count();

    ASSERT_EQ(hammerA.wait_for(std::chrono::milliseconds(kRegTestStopInFlightTimeoutMs)), std::future_status::ready);
    ASSERT_EQ(hammerB.wait_for(std::chrono::milliseconds(kRegTestStopInFlightTimeoutMs)), std::future_status::ready);
    hammerA.get();
    hammerB.get();

    // 有界性：stopping_ 预检下 Stop 只需等当前在途的一轮注册/清理；预检回归失效时此断言超时暴露
    EXPECT_LT(elapsedMs, kRegTestStopBoundedMs);
    EXPECT_EQ(RegisterRankEmpty(kRegTestStopProbeRank), MMC_NOT_STARTED);
    metaService_ = nullptr;
}
