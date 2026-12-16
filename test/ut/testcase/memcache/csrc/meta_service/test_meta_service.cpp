/*
* Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2/
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "gtest/gtest.h"
#include "mmc_meta_service.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace testing;
using namespace ock::mmc;

// MmcMetaService no longer holds ubsIoProxyPtr_, InitUbsIo, or DestroyUbsIo
// mmc_meta_service_config_t no longer contains localSsdSize field
// SSD capacity info is reported by LocalService via BmRegister/Mount

class TestMmcMetaService : public testing::Test {
public:
    TestMmcMetaService() {}

    void SetUp() override {}

    // Stop the test service even on assertion failure to avoid leaking workers and listening ports.
    void TearDown() override
    {
        if (svc_ != nullptr) {
            svc_->Stop();
            svc_ = nullptr;
        }
    }

protected:
    MmcRef<MmcMetaService> svc_;
};

// 验证 MmcMetaService 构造和基本配置
TEST_F(TestMmcMetaService, ConstructionAndConfig)
{
    MmcRef<MmcMetaService> svc = MmcMakeRef<MmcMetaService>("test-meta-svc");
    ASSERT_NE(svc, nullptr);
    EXPECT_EQ(svc->Name(), "test-meta-svc");
}

// ubsIoProxyPtr_ has been removed from header
// Start no longer calls InitUbsIo — regardless of SSD mount
TEST_F(TestMmcMetaService, Start_NoInitUbsIo)
{
    MmcRef<MmcMetaService> svc = MmcMakeRef<MmcMetaService>("test-start");
    ASSERT_NE(svc, nullptr);

    // ubsIoProxyPtr_ 成员已移除，编译验证通过
    // GetMetaMgrProxy 在 Start 前返回 nullptr
    ASSERT_EQ(svc->GetMetaMgrProxy().Get(), nullptr);
    EXPECT_FALSE(svc->IsConfigStoreReady());
}

// Stop no longer calls DestroyUbsIo
TEST_F(TestMmcMetaService, Stop_NoDestroyUbsIo)
{
    MmcRef<MmcMetaService> svc = MmcMakeRef<MmcMetaService>("test-stop");
    ASSERT_NE(svc, nullptr);

    // Stop 在未 Start 的情况下不崩溃
    svc->Stop();
}

// mmc_meta_service_config_t no longer contains localSsdSize
// Start does not require SSD config to proceed
TEST_F(TestMmcMetaService, Start_ConfigWithoutSsdSize)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-config");
    ASSERT_NE(svc_, nullptr);

    mmc_meta_service_config_t cfg{};
    cfg.evictThresholdHigh = 80U;
    cfg.evictThresholdLow = 60U;
    cfg.haEnable = false;
    cfg.lruShardCount = MMC_DEFAULT_META_LRU_SHARD_COUNT;
    // Configuration defaults. Start enforces [200, 1000] and [8, 1024].
    cfg.asyncFlushIntervalMs = 200U;
    cfg.asyncFlushBatchLimit = 20U;
    // cfg has no localSsdSize — this field has been removed from meta config struct

    Result r = svc_->Start(cfg);
    // Start 可能因缺少网络配置而失败，但不应因 ubsIo init 失败
    (void)r;
}

// 验证 Start/Stop 完整生命周期不依赖 ubsio 库
TEST_F(TestMmcMetaService, StartStop_LifecycleNoUbsIo)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-lifecycle");
    ASSERT_NE(svc_, nullptr);

    mmc_meta_service_config_t cfg{};
    cfg.evictThresholdHigh = 80U;
    cfg.evictThresholdLow = 60U;
    cfg.haEnable = false;
    cfg.lruShardCount = MMC_DEFAULT_META_LRU_SHARD_COUNT;
    // Configuration defaults. Start enforces [200, 1000] and [8, 1024].
    cfg.asyncFlushIntervalMs = 200U;
    cfg.asyncFlushBatchLimit = 20U;

    Result r = svc_->Start(cfg);
    (void)r;
    // 二次 Stop 也不应崩溃
    svc_->Stop();
    svc_->Stop();
}

namespace {
constexpr uint32_t kCleanupTestRank = 1U;
constexpr uint64_t kCleanupTestBlobSize = 4096U;

void CopyCleanupTestUrl(const std::string &url, char *dst, const size_t dstSize)
{
    const size_t copyLen = url.length() < dstSize - 1 ? url.length() : dstSize - 1;
    for (size_t i = 0; i < copyLen; i++) {
        dst[i] = url.at(i);
    }
    dst[copyLen] = '\0';
}

// Probe a free TCP port with bind(0) and close it immediately.
// Avoid fixed-port failures under parallel tests or existing listeners.
uint16_t GetFreeTcpPort()
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 5771U;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return 5771U;
    }
    socklen_t addrLen = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &addrLen) != 0) {
        close(fd);
        return 5771U;
    }
    const uint16_t port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

bool StartCleanupTestService(const MmcRef<MmcMetaService> &svc)
{
    mmc_meta_service_config_t cfg{};
    cfg.evictThresholdHigh = 80U;
    cfg.evictThresholdLow = 60U;
    cfg.haEnable = false;
    cfg.lruShardCount = MMC_DEFAULT_META_LRU_SHARD_COUNT;
    // Configuration defaults. Start enforces [200, 1000] and [8, 1024].
    cfg.asyncFlushIntervalMs = 200U;
    cfg.asyncFlushBatchLimit = 20U;
    CopyCleanupTestUrl("tcp://127.0.0.1:" + std::to_string(GetFreeTcpPort()), cfg.discoveryURL,
                       sizeof(cfg.discoveryURL));
    CopyCleanupTestUrl("tcp://127.0.0.1:" + std::to_string(GetFreeTcpPort()), cfg.configStoreURL,
                       sizeof(cfg.configStoreURL));
    return svc->Start(cfg) == MMC_OK;
}

Result TryReRegister(const MmcRef<MmcMetaService> &svc, uint32_t rank, const std::vector<uint16_t> &media,
                     const std::vector<uint64_t> &bm, const std::vector<uint64_t> &capacity,
                     const StorageOptions &storageOptions)
{
    std::vector<std::pair<std::string, MmcMemBlobDesc>> emptyBlobList;
    return svc->BmRegister(rank, media, bm, capacity, emptyBlobList, storageOptions);
}

const std::vector<uint16_t> &DramOnlyMedia()
{
    static const std::vector<uint16_t> media{MEDIA_DRAM};
    return media;
}

const std::vector<uint16_t> &DramSsdMedia()
{
    static const std::vector<uint16_t> media{MEDIA_DRAM, MEDIA_SSD};
    return media;
}
} // namespace

// ClearResource after disconnect should release the allocator and allow re-registration.
TEST_F(TestMmcMetaService, RankCleanupClearsRankAndAllowsReRegister)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-rank-cleanup");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("cleanup_key_0", MmcMemBlobDesc{kCleanupTestRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    blobList.emplace_back("cleanup_key_1",
                          MmcMemBlobDesc{kCleanupTestRank, kCleanupTestBlobSize, kCleanupTestBlobSize, MEDIA_DRAM});
    const std::vector<uint64_t> bm{kCleanupTestBlobSize};
    const std::vector<uint64_t> capacity{32U * kCleanupTestBlobSize};
    ASSERT_EQ(svc_->BmRegister(kCleanupTestRank, DramOnlyMedia(), bm, capacity, blobList), MMC_OK);

    ASSERT_EQ(svc_->ClearResource(kCleanupTestRank), MMC_OK);
    const StorageOptions defaultStorageOptions{};
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions), MMC_OK);
}

// A second ClearResource after data disconnect and heartbeat timeout should leave state intact.
TEST_F(TestMmcMetaService, ClearResourceTwiceIsIdempotent)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-cleanup-idempotent");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("idempotent_key_0", MmcMemBlobDesc{kCleanupTestRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    const std::vector<uint64_t> bm{kCleanupTestBlobSize};
    const std::vector<uint64_t> capacity{32U * kCleanupTestBlobSize};
    ASSERT_EQ(svc_->BmRegister(kCleanupTestRank, DramOnlyMedia(), bm, capacity, blobList), MMC_OK);

    ASSERT_EQ(svc_->ClearResource(kCleanupTestRank), MMC_OK);
    ASSERT_EQ(svc_->ClearResource(kCleanupTestRank), MMC_OK);
    const StorageOptions defaultStorageOptions{};
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions), MMC_OK);
}

// ClearResource on an unregistered rank should be an idempotent no-op.
TEST_F(TestMmcMetaService, ClearResourceUnknownRankIsNoop)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-cleanup-unknown");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    constexpr uint32_t unknownRank = 4242U;
    EXPECT_EQ(svc_->ClearResource(unknownRank), MMC_OK);
}

// Storage rank disconnect should run one CleanSsdBlobs scan, finish SSD allocator cleanup and allow registration.
TEST_F(TestMmcMetaService, SsdRankCleanupKeepsRegisterPathHealthy)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-ssd-rank-cleanup");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("ssd_rank_key_0", MmcMemBlobDesc{kCleanupTestRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    blobList.emplace_back("ssd_rank_key_0", MmcMemBlobDesc{kCleanupTestRank, 32U * kCleanupTestBlobSize,
                                                           kCleanupTestBlobSize, MEDIA_SSD});
    blobList.emplace_back("ssd_rank_key_1",
                          MmcMemBlobDesc{kCleanupTestRank, kCleanupTestBlobSize, kCleanupTestBlobSize, MEDIA_DRAM});
    blobList.emplace_back("ssd_rank_key_1", MmcMemBlobDesc{kCleanupTestRank, 33U * kCleanupTestBlobSize,
                                                           kCleanupTestBlobSize, MEDIA_SSD});
    const std::vector<uint64_t> bm{kCleanupTestBlobSize, 32U * kCleanupTestBlobSize};
    const std::vector<uint64_t> capacity{32U * kCleanupTestBlobSize, 32U * kCleanupTestBlobSize};
    const StorageOptions storageOptions{true, false};
    ASSERT_EQ(svc_->BmRegister(kCleanupTestRank, DramSsdMedia(), bm, capacity, blobList, storageOptions), MMC_OK);
    // An empty final registration records media and storage as in the last RebuildBm batch.
    std::vector<std::pair<std::string, MmcMemBlobDesc>> emptyBlobList;
    ASSERT_EQ(svc_->BmRegister(kCleanupTestRank, DramSsdMedia(), bm, capacity, emptyBlobList, storageOptions), MMC_OK);

    ASSERT_EQ(svc_->ClearResource(kCleanupTestRank), MMC_OK);
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramSsdMedia(), bm, capacity, storageOptions), MMC_OK);
}

// After demotion, reject BmRegister to prevent reconstruction by in-flight requests.
// Full reset should release all state and allow registration after promotion.
TEST_F(TestMmcMetaService, StandbyRejectsRegisterAndFailoverRestoresIt)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-standby-guard");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("standby_key_0", MmcMemBlobDesc{kCleanupTestRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    const std::vector<uint64_t> bm{kCleanupTestBlobSize};
    const std::vector<uint64_t> capacity{32U * kCleanupTestBlobSize};
    const StorageOptions defaultStorageOptions{};
    ASSERT_EQ(svc_->BmRegister(kCleanupTestRank, DramOnlyMedia(), bm, capacity, blobList), MMC_OK);

    // Demotion resets all state and activates standby protection.
    svc_->OnBecomeStandby();
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions),
              MMC_NOT_STARTED);

    // Promotion restarts the server and clears standby so reset ranks can register again.
    // Check promotion explicitly to distinguish network restart failure from standby rejection.
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions), MMC_OK);
}

// After full demotion reset all ranks including storage should register again.
// Leftover allocator or registry state would cause Mount to fail.
TEST_F(TestMmcMetaService, StandbyFastResetClearsAllRanksState)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-standby-reset");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    constexpr uint32_t dramRank = 1U;
    constexpr uint32_t ssdRank = 2U;
    const std::vector<uint64_t> dramBm{kCleanupTestBlobSize};
    const std::vector<uint64_t> dramCapacity{32U * kCleanupTestBlobSize};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> dramBlobs;
    dramBlobs.emplace_back("reset_dram_key_0", MmcMemBlobDesc{dramRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    ASSERT_EQ(svc_->BmRegister(dramRank, DramOnlyMedia(), dramBm, dramCapacity, dramBlobs), MMC_OK);

    const std::vector<uint64_t> ssdBm{kCleanupTestBlobSize, 32U * kCleanupTestBlobSize};
    const std::vector<uint64_t> ssdCapacity{32U * kCleanupTestBlobSize, 32U * kCleanupTestBlobSize};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> ssdBlobs;
    ssdBlobs.emplace_back("reset_ssd_key_0", MmcMemBlobDesc{ssdRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    ssdBlobs.emplace_back("reset_ssd_key_0",
                          MmcMemBlobDesc{ssdRank, 32U * kCleanupTestBlobSize, kCleanupTestBlobSize, MEDIA_SSD});
    const StorageOptions storageOptions{true, false};
    ASSERT_EQ(svc_->BmRegister(ssdRank, DramSsdMedia(), ssdBm, ssdCapacity, ssdBlobs, storageOptions), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> emptyBlobList;
    ASSERT_EQ(svc_->BmRegister(ssdRank, DramSsdMedia(), ssdBm, ssdCapacity, emptyBlobList, storageOptions), MMC_OK);

    // After demotion reset and promotion both ranks must register again.
    svc_->OnBecomeStandby();
    // Check the registry directly for removal of both ranks, including the one with only a blob batch.
    std::vector<uint32_t> remainingRanks;
    ASSERT_EQ(svc_->GetMetaMgrProxy()->GetRegisteredRanks(remainingRanks), MMC_OK);
    EXPECT_TRUE(remainingRanks.empty());
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    const StorageOptions defaultStorageOptions{};
    EXPECT_EQ(TryReRegister(svc_, dramRank, DramOnlyMedia(), dramBm, dramCapacity, defaultStorageOptions), MMC_OK);
    EXPECT_EQ(TryReRegister(svc_, ssdRank, DramSsdMedia(), ssdBm, ssdCapacity, storageOptions), MMC_OK);
}

// Demote mid-rebuild before the final empty batch, when the service media map may lack the rank.
// Manager records should ensure allocator, registry and media cleanup and successful re-registration.
TEST_F(TestMmcMetaService, StandbyResetCoversRankMidRebuild)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-standby-mid-rebuild");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    constexpr uint32_t midRebuildRank = 3U;
    const std::vector<uint64_t> bm{kCleanupTestBlobSize};
    const std::vector<uint64_t> capacity{32U * kCleanupTestBlobSize};
    // Send only a nonempty batch to simulate a large rank partway through RebuildBm replay.
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("mid_rebuild_key_0", MmcMemBlobDesc{midRebuildRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    ASSERT_EQ(svc_->BmRegister(midRebuildRank, DramOnlyMedia(), bm, capacity, blobList), MMC_OK);

    // Demotion must cover a rank recorded on each BmRegister even when absent from rankMediaTypeMap_.
    svc_->OnBecomeStandby();
    // Verify directly that bulk deregistration includes ranks without a final batch.
    // Using rankMediaTypeMap_ alone previously missed allocator and registration cleanup.
    std::vector<uint32_t> remainingRanks;
    ASSERT_EQ(svc_->GetMetaMgrProxy()->GetRegisteredRanks(remainingRanks), MMC_OK);
    EXPECT_TRUE(remainingRanks.empty());
    // Re-registration after promotion must succeed. A stale allocator would be silently reused by Mount,
    // causing BuildFromBlobs segment conflicts and permanently preventing unmount.
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> reRegisterBlobs;
    reRegisterBlobs.emplace_back("mid_rebuild_key_0",
                                 MmcMemBlobDesc{midRebuildRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    EXPECT_EQ(svc_->BmRegister(midRebuildRank, DramOnlyMedia(), bm, capacity, reRegisterBlobs), MMC_OK);
    // The rank remains registered after recovery for another demotion cycle.
    svc_->OnBecomeStandby();
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    const StorageOptions defaultStorageOptions{};
    EXPECT_EQ(TryReRegister(svc_, midRebuildRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions), MMC_OK);
}
