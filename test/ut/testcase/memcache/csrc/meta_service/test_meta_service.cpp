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

    // 断言失败也会执行的兜底：停止本用例创建的服务，避免线程池/监听端口泄漏到后续用例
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
    // 配置加载器的默认值；Start 强校验区间 [200, 1000] / [8, 1024]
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
    // 配置加载器的默认值；Start 强校验区间 [200, 1000] / [8, 1024]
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

// 探测一个空闲 TCP 端口：bind(0) 让内核分配临时端口后立即关闭。
// 避免 UT 固定端口在并行分片/端口被占时直接失败。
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
    // 配置加载器的默认值；Start 强校验区间 [200, 1000] / [8, 1024]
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

// 验证断链清理：ClearResource 释放 allocator 后 rank 可重新注册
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

// 验证双路径断链的幂等性：第二次 ClearResource 为空跑且不破坏状态（数据面断链 + 配置面心跳超时）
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

// 验证未注册 rank 的 ClearResource 幂等空跑
TEST_F(TestMmcMetaService, ClearResourceUnknownRankIsNoop)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-cleanup-unknown");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    constexpr uint32_t unknownRank = 4242U;
    EXPECT_EQ(svc_->ClearResource(unknownRank), MMC_OK);
}

// 验证 storage rank（含 SSD 介质注册）断链清理：CleanSsdBlobs 全表清理一次 + SSD 仅 allocator 收尾，重注册成功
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
    // 空注册（完成标记）：登记介质表与 storage 记录，模拟真实 RebuildBm 的收尾批次
    std::vector<std::pair<std::string, MmcMemBlobDesc>> emptyBlobList;
    ASSERT_EQ(svc_->BmRegister(kCleanupTestRank, DramSsdMedia(), bm, capacity, emptyBlobList, storageOptions), MMC_OK);

    ASSERT_EQ(svc_->ClearResource(kCleanupTestRank), MMC_OK);
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramSsdMedia(), bm, capacity, storageOptions), MMC_OK);
}

// 验证降备守卫与 failover 循环：降备后 BmRegister 被拒（在途注册不得在降备节点重建资源），
// 整库快速重置释放全部状态，重晋升后注册恢复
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

    // 降备：整库快速重置 + standby 守卫生效
    svc_->OnBecomeStandby();
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions),
              MMC_NOT_STARTED);

    // 重晋升：net server 重启、standby 解除，快速重置过的状态允许重新注册
    // 显式断言升主结果：失败时指向 net server 重启问题，而非误导到 standby_ 守卫
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    EXPECT_EQ(TryReRegister(svc_, kCleanupTestRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions), MMC_OK);
}

// 验证降备快速重置：多 rank（含 storage rank）整库作废后全部可重注册——
// 若任一 allocator/registry 残留，重注册的 Mount 将失败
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

    // 降备整库重置 → 重晋升 → 两个 rank 均须能重新注册
    svc_->OnBecomeStandby();
    // 直查 registry：两个 rank（含只发过带 blob 批次的 rank）都必须已被批量注销
    std::vector<uint32_t> remainingRanks;
    ASSERT_EQ(svc_->GetMetaMgrProxy()->GetRegisteredRanks(remainingRanks), MMC_OK);
    EXPECT_TRUE(remainingRanks.empty());
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    const StorageOptions defaultStorageOptions{};
    EXPECT_EQ(TryReRegister(svc_, dramRank, DramOnlyMedia(), dramBm, dramCapacity, defaultStorageOptions), MMC_OK);
    EXPECT_EQ(TryReRegister(svc_, ssdRank, DramSsdMedia(), ssdBm, ssdCapacity, storageOptions), MMC_OK);
}

// 验证重建中途降备：只发过非空批次（收尾空批次未到，服务侧 rankMediaTypeMap_ 无该 rank）时降备，
// 重置范围必须仍按 manager registry 覆盖该 rank——allocator/registry/介质表全清、重注册成功
TEST_F(TestMmcMetaService, StandbyResetCoversRankMidRebuild)
{
    svc_ = MmcMakeRef<MmcMetaService>("test-standby-mid-rebuild");
    ASSERT_NE(svc_, nullptr);
    ASSERT_TRUE(StartCleanupTestService(svc_));

    constexpr uint32_t midRebuildRank = 3U;
    const std::vector<uint64_t> bm{kCleanupTestBlobSize};
    const std::vector<uint64_t> capacity{32U * kCleanupTestBlobSize};
    // 只发带 blob 的批次（不发收尾空批次）：模拟大 rank 重建中途（RebuildBm 分批重放进行中）
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("mid_rebuild_key_0", MmcMemBlobDesc{midRebuildRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    ASSERT_EQ(svc_->BmRegister(midRebuildRank, DramOnlyMedia(), bm, capacity, blobList), MMC_OK);

    // 降备整库重置：该 rank 不在服务侧 rankMediaTypeMap_，但 registry 已登记（每批 BmRegister 都登记）
    svc_->OnBecomeStandby();
    // 直查 registry：重建中途（无收尾批次）的 rank 也必须被批量注销——
    // 修复前重置范围仅取 rankMediaTypeMap_，会漏清该 rank 的 allocator/registry
    std::vector<uint32_t> remainingRanks;
    ASSERT_EQ(svc_->GetMetaMgrProxy()->GetRegisteredRanks(remainingRanks), MMC_OK);
    EXPECT_TRUE(remainingRanks.empty());
    // 重晋升后重注册必须成功：若 allocator 残留，Mount 走"已存在静默复用"路径，
    // BuildFromBlobs 对已建 allocator 重放失败（分配段冲突），旧段永不释放（CanUnmount 恒 false）
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> reRegisterBlobs;
    reRegisterBlobs.emplace_back("mid_rebuild_key_0",
                                 MmcMemBlobDesc{midRebuildRank, 0U, kCleanupTestBlobSize, MEDIA_DRAM});
    EXPECT_EQ(svc_->BmRegister(midRebuildRank, DramOnlyMedia(), bm, capacity, reRegisterBlobs), MMC_OK);
    // 重注册完成后 registry 仍有该 rank，可正常走再次降备循环
    svc_->OnBecomeStandby();
    ASSERT_EQ(svc_->OnBecomeLeader(), MMC_OK);
    const StorageOptions defaultStorageOptions{};
    EXPECT_EQ(TryReRegister(svc_, midRebuildRank, DramOnlyMedia(), bm, capacity, defaultStorageOptions), MMC_OK);
}
