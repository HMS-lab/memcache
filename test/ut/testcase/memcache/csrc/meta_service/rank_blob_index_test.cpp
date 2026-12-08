/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#include "gtest/gtest.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

#include "mmc_mem_obj_meta.h"
#include "mmc_meta_manager.h"
#include "mmc_rank_blob_index.h"

using namespace testing;

namespace ock {
namespace mmc {

namespace {
constexpr uint32_t kTestRank = 7U;
constexpr uint32_t kOtherRank = 8U;
constexpr uint64_t kTestBlobSize = 4096U;
constexpr uint64_t kTestBlobAllocSize = 4096U;
constexpr uint64_t kTestGvaBase = 0x10000000ULL;
constexpr uint64_t kOtherRankGvaOffset = 0x10000000ULL; // 第二个 rank 的 GVA 基址偏移，与 kTestGvaBase 等大避免重叠
constexpr uint32_t kManagerDefaultTtlMs = 2000U;
constexpr uint16_t kEvictThresholdHigh = 70U;
constexpr uint16_t kEvictThresholdLow = 60U;
constexpr uint64_t kTestBmCapacity = 1000000U;
constexpr uint32_t kAsyncWaitTimeoutMs = 3000U;
constexpr uint32_t kAsyncPollIntervalMs = 10U;

// Remove/evict 的 blob 释放走异步池，轮询等待索引侧计数收敛
bool WaitForIndexCount(const MmcRef<MmcMetaManager> &metaMng, uint64_t expected)
{
    for (uint32_t waited = 0; waited < kAsyncWaitTimeoutMs; waited += kAsyncPollIntervalMs) {
        if (metaMng->AuditRankBlobIndex().second == expected) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kAsyncPollIntervalMs));
    }
    return metaMng->AuditRankBlobIndex().second == expected;
}

// 析构探针：用于验证索引 Clear 是否归还了链上 blob 持有的 owner 强引用
class DestructionProbeMeta : public MmcMemObjMeta {
public:
    explicit DestructionProbeMeta(bool &destroyed) : destroyed_(destroyed) {}
    ~DestructionProbeMeta() override
    {
        destroyed_ = true;
    }

private:
    bool &destroyed_;
};

constexpr uint64_t kBenchRankAddrStride = 0x1000000000ULL;

// 基准环境变量解析：非法（空/尾随字符/超范围/ERANGE）静默回退默认档位
uint32_t ParseBenchEnv(const char *name, uint32_t fallback, uint32_t lo, uint32_t hi)
{
    const char *raw = std::getenv(name);
    if (raw == nullptr) {
        return fallback;
    }
    errno = 0;
    char *end = nullptr;
    const unsigned long parsed = std::strtoul(raw, &end, 10);
    if (errno == ERANGE || end == raw || *end != '\0' || parsed < static_cast<unsigned long>(lo) ||
        parsed > static_cast<unsigned long>(hi)) {
        return fallback;
    }
    return static_cast<uint32_t>(parsed);
}

// 基准数据构建：与生产口径对齐的 sharded LRU 容器 + 每 rank 等量 key
MmcRef<MmcMetaManager> BuildBenchManager(uint32_t benchRanks, uint32_t keysPerRank, uint64_t rankCapacity,
                                         uint64_t leaseTtlMs)
{
    // 上游 #688 的 EraseIf 分片并行线程池仅在该容器生效，基准需要覆盖并行扫描后的真实对比
    auto mgr =
        MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow, MmcMetaExtConfig{}, 0,
                                   100, MMC_DEFAULT_META_LRU_SHARD_COUNT, MetaLruType::SHARDED_LRU);
    if (mgr == nullptr || mgr->Start() != MMC_OK) {
        return nullptr;
    }
    std::vector<std::pair<std::string, MmcMemBlobDesc>> emptyList;
    for (uint32_t r = 0; r < benchRanks; ++r) {
        const MmcLocation loc{r, MEDIA_DRAM};
        MmcLocalMemlInitInfo info{kTestGvaBase + r * kBenchRankAddrStride, rankCapacity};
        if (mgr->Mount(loc, info, emptyList) != MMC_OK) {
            return nullptr;
        }
    }
    const uint32_t benchKeys = benchRanks * keysPerRank;
    AllocOptions allocOpt{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FORCE_BY_RANK};
    MmcMemMetaDesc desc;
    for (uint32_t i = 0; i < benchKeys; ++i) {
        allocOpt.preferredRank_ = {i % benchRanks};
        const std::string key = "bench_key_" + std::to_string(i);
        if (mgr->Alloc(key, allocOpt, 1, leaseTtlMs, desc) != MMC_OK) {
            return nullptr;
        }
    }
    return mgr;
}

double ElapsedMs(const std::chrono::steady_clock::time_point &start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void PrintBenchReport(uint32_t benchKeys, uint32_t benchRanks, uint32_t keysPerRank, double drainMs, double scanMs)
{
    std::cout << "[BENCH] dataset: keys=" << benchKeys << " ranks=" << benchRanks << " blobs_per_rank=" << keysPerRank
              << " blob_size=" << SIZE_32K << std::endl;
    std::cout << "[BENCH] entity footprint: sizeof(MmcMemBlob)=" << sizeof(MmcMemBlob)
              << "B (index hooks +24B) sizeof(MmcMemObjMeta)=" << sizeof(MmcMemObjMeta)
              << "B; index extra ~= " << (24ULL * benchKeys / 1024 / 1024) << "MB per " << benchKeys << " blobs"
              << std::endl;
    std::cout << "[BENCH] drain(Unmount rank0): " << drainMs << " ms" << std::endl;
    std::cout << "[BENCH] scan (legacy EraseIf over " << benchKeys << " keys): " << scanMs << " ms" << std::endl;
    std::cout << "[BENCH] speedup: " << (drainMs > 0.0 ? scanMs / drainMs : 0.0) << "x" << std::endl;
}
} // namespace

class TestRankBlobIndex : public testing::Test {
public:
    void SetUp() override {}
    void TearDown() override {}

protected:
    static MmcMemBlobPtr MakeBlob(uint32_t rank, MediaType media, uint64_t gva)
    {
        return MmcMakeRef<MmcMemBlob>(rank, gva, kTestBlobSize, media, READABLE, kTestBlobAllocSize);
    }

    // 模拟 MmcMetaManager 统一创建入口：注入索引与 key 后方可 AddBlob
    static MmcMemObjMetaPtr MakeWiredMeta(MmcRankBlobIndex &index, const std::string &key)
    {
        auto meta = MmcMakeRef<MmcMemObjMeta>();
        if (meta != nullptr) {
            meta->SetRankBlobIndex(&index);
            meta->SetKey(key);
        }
        return meta;
    }

    static MmcMemObjMetaPtr MakeUnwiredMeta(const std::string &key)
    {
        auto meta = MmcMakeRef<MmcMemObjMeta>();
        if (meta != nullptr) {
            meta->SetKey(key);
        }
        return meta;
    }
};

TEST_F(TestRankBlobIndex, AttachAndUnhookViaUnifiedEntry)
{
    MmcRankBlobIndex index;
    auto meta = MakeWiredMeta(index, "key-attach");
    ASSERT_TRUE(meta != nullptr);
    auto blob = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    ASSERT_TRUE(blob != nullptr);

    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->AddBlob(blob), MMC_OK);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);
    EXPECT_EQ(index.TotalCount(), 1U);
    EXPECT_TRUE(blob->InRankBlobIndex());
    EXPECT_EQ(blob->RankBlobOwner(), meta.Get());

    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        auto detached = meta->DetachBlobs(nullptr);
        ASSERT_EQ(detached.size(), 1U);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 0U);
    EXPECT_EQ(index.TotalCount(), 0U);
    EXPECT_FALSE(blob->InRankBlobIndex());
    EXPECT_EQ(blob->RankBlobOwner(), nullptr);

    // 幂等：重复摘除不报错、不影响计数
    (void)index.Unhook(blob);
    EXPECT_EQ(index.TotalCount(), 0U);
}

// 在途创建延迟挂链：AddBlob(attachToIndex=false) 仅入 blobs_，发布补挂后才可见，重复补挂幂等
TEST_F(TestRankBlobIndex, DeferredAttachWaitsForPublish)
{
    MmcRankBlobIndex index;
    auto meta = MakeWiredMeta(index, "key-defer");
    ASSERT_TRUE(meta != nullptr);
    auto blob = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->AddBlob(blob, false), MMC_OK);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 0U);
    EXPECT_FALSE(blob->InRankBlobIndex());

    // 模拟 Insert 发布成功后的补挂
    meta->AttachLinkedBlobs();
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);
    EXPECT_TRUE(blob->InRankBlobIndex());

    // 幂等：重复补挂不双挂
    meta->AttachLinkedBlobs();
    EXPECT_EQ(index.TotalCount(), 1U);

    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->DetachBlobs(nullptr).size(), 1U);
    }
    EXPECT_EQ(index.TotalCount(), 0U);
}

TEST_F(TestRankBlobIndex, UnwiredMetaSkipsIndex)
{
    MmcRankBlobIndex index;
    auto meta = MakeUnwiredMeta("key-unwired");
    ASSERT_TRUE(meta != nullptr);
    auto blob = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    ASSERT_TRUE(blob != nullptr);

    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->AddBlob(blob), MMC_OK);
    }
    // 未注入索引：保持旧行为，不加入链表
    EXPECT_EQ(index.TotalCount(), 0U);
    EXPECT_FALSE(blob->InRankBlobIndex());
}

TEST_F(TestRankBlobIndex, DedupAddBlobDoesNotAttachSecondBlob)
{
    MmcRankBlobIndex index;
    auto meta = MakeWiredMeta(index, "key-dedup");
    ASSERT_TRUE(meta != nullptr);
    auto blob1 = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    auto blob2 = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    ASSERT_TRUE(blob1 != nullptr);
    ASSERT_TRUE(blob2 != nullptr);

    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->AddBlob(blob1), MMC_OK);
        // 同 Desc 去重路径返回 OK 但不挂接，第二个 blob 对象不得进入索引
        ASSERT_EQ(meta->AddBlob(blob2), MMC_OK);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);
    EXPECT_TRUE(blob1->InRankBlobIndex());
    EXPECT_FALSE(blob2->InRankBlobIndex());
    EXPECT_EQ(meta->NumBlobs(), 1);

    // 清理：经统一出入口摘除，解除测试结束前 meta↔blob 双向强引用
    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        auto detached = meta->DetachBlobs(nullptr);
        EXPECT_EQ(detached.size(), 1U);
    }
    EXPECT_EQ(index.TotalCount(), 0U);
}

TEST_F(TestRankBlobIndex, PeekHeadAndUnhookSnapshot)
{
    MmcRankBlobIndex index;
    auto metaA = MakeWiredMeta(index, "key-a");
    auto metaB = MakeWiredMeta(index, "key-b");
    ASSERT_TRUE(metaA != nullptr);
    ASSERT_TRUE(metaB != nullptr);
    auto blobA = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    auto blobB = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase + kTestBlobSize);
    ASSERT_TRUE(blobA != nullptr);
    ASSERT_TRUE(blobB != nullptr);

    {
        std::unique_lock<std::mutex> guard(metaA->Mutex());
        ASSERT_EQ(metaA->AddBlob(blobA), MMC_OK);
    }
    {
        std::unique_lock<std::mutex> guard(metaB->Mutex());
        ASSERT_EQ(metaB->AddBlob(blobB), MMC_OK);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 2U);

    // 链头为最后挂载的 blobB（push front），Peek 取强引用快照不做摘除
    MmcMemBlobPtr peekedBlob;
    MmcMemObjMetaPtr peekedOwner;
    ASSERT_TRUE(index.PeekHead(kTestRank, MEDIA_DRAM, peekedBlob, peekedOwner));
    EXPECT_EQ(peekedBlob.Get(), blobB.Get());
    EXPECT_EQ(peekedOwner.Get(), metaB.Get());
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 2U);

    // 快照持有强引用：外部 meta 引用释放后，peekedOwner 仍可读（链上 blob 自持 owner 引用 + 快照转交）
    ASSERT_EQ(peekedOwner->NumBlobs(), 1);
    metaB = nullptr;

    {
        std::unique_lock<std::mutex> guard(peekedOwner->Mutex());
        ASSERT_TRUE(index.Unhook(peekedBlob));
        auto detached = peekedOwner->DetachBlobs(MmcMakeRef<MmcBlobFilter>(kTestRank, MEDIA_DRAM, NONE));
        ASSERT_EQ(detached.size(), 1U);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);

    // 重复 Unhook 返回 false（已被摘除），调用方据此跳过，不得二次释放
    EXPECT_FALSE(index.Unhook(peekedBlob));

    // 继续取到 blobA 并摘除后链空
    ASSERT_TRUE(index.PeekHead(kTestRank, MEDIA_DRAM, peekedBlob, peekedOwner));
    EXPECT_EQ(peekedBlob.Get(), blobA.Get());
    EXPECT_TRUE(index.Unhook(peekedBlob));
    EXPECT_FALSE(index.PeekHead(kTestRank, MEDIA_DRAM, peekedBlob, peekedOwner));
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 0U);

    // 清理 blobA：已 Unhook 摘除，补统一出入口摘出 blobs_ 释放 owner 强引用
    {
        std::unique_lock<std::mutex> guard(metaA->Mutex());
        auto detached = metaA->DetachBlobs(nullptr);
        EXPECT_EQ(detached.size(), 1U);
    }
}

TEST_F(TestRankBlobIndex, PerLocationIsolation)
{
    MmcRankBlobIndex index;
    auto meta = MakeWiredMeta(index, "key-isolation");
    auto otherMeta = MakeWiredMeta(index, "key-isolation-2");
    ASSERT_TRUE(meta != nullptr);
    ASSERT_TRUE(otherMeta != nullptr);
    auto dramBlob = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    auto ssdBlob = MakeBlob(kTestRank, MEDIA_SSD, 0);
    auto otherRankBlob = MakeBlob(kOtherRank, MEDIA_DRAM, kTestGvaBase);
    ASSERT_TRUE(dramBlob != nullptr);
    ASSERT_TRUE(ssdBlob != nullptr);
    ASSERT_TRUE(otherRankBlob != nullptr);

    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->AddBlob(dramBlob), MMC_OK);
    }
    {
        std::unique_lock<std::mutex> guard(otherMeta->Mutex());
        ASSERT_EQ(otherMeta->AddBlob(ssdBlob), MMC_OK);
        ASSERT_EQ(otherMeta->AddBlob(otherRankBlob), MMC_OK);
    }

    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);
    EXPECT_EQ(index.Count(kTestRank, MEDIA_SSD), 1U);
    EXPECT_EQ(index.Count(kOtherRank, MEDIA_DRAM), 1U);
    EXPECT_EQ(index.Count(kOtherRank, MEDIA_SSD), 0U);

    EXPECT_EQ(index.TotalCount(), 3U);

    // 未接触过的 loc 查询安全返回 0
    EXPECT_EQ(index.Count(kOtherRank, MEDIA_HBM), 0U);
    MmcMemBlobPtr peekedBlob;
    MmcMemObjMetaPtr peekedOwner;
    EXPECT_FALSE(index.PeekHead(kOtherRank, MEDIA_HBM, peekedBlob, peekedOwner));

    // 清理：经统一出入口摘除，解除测试结束前 meta↔blob 双向强引用
    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        meta->DetachBlobs(nullptr);
    }
    {
        std::unique_lock<std::mutex> guard(otherMeta->Mutex());
        otherMeta->DetachBlobs(nullptr);
    }
    EXPECT_EQ(index.TotalCount(), 0U);
}

TEST_F(TestRankBlobIndex, ManagerLifecycleKeepsIndexConsistent)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation loc{kTestRank, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{kTestGvaBase, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {kTestRank}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc("idx_lifecycle_key_1", allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->Alloc("idx_lifecycle_key_2", allocReq, 1, 0, objMeta), MMC_OK);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 2U);
    EXPECT_EQ(audit.second, 2U);

    ASSERT_EQ(metaMng->Remove("idx_lifecycle_key_1"), MMC_OK);
    EXPECT_TRUE(WaitForIndexCount(metaMng, 1));
    ASSERT_EQ(metaMng->Remove("idx_lifecycle_key_2"), MMC_OK);
    EXPECT_TRUE(WaitForIndexCount(metaMng, 0));

    audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);

    metaMng->Stop();
}

// 关机路径：Stop 清空索引链，容器仍在时索引也不再持有 owner 强引用（否则 meta<->blob 成环泄漏）
TEST_F(TestRankBlobIndex, StopClearsIndexChains)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation loc{kTestRank, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{kTestGvaBase, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {kTestRank}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc("stop_clear_key", allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->AuditRankBlobIndex().second, 1U);

    metaMng->Stop();

    // 容器仍持有 meta 与 blob，但索引链已清空、owner 引用已归还
    EXPECT_EQ(metaMng->AuditRankBlobIndex().second, 0U);
    metaMng->Stop(); // 幂等
}

// 索引自身清理：Clear 摘链（幂等）并归还 owner 强引用，owner 可正常析构
TEST_F(TestRankBlobIndex, ClearReleasesOwnerReference)
{
    MmcRankBlobIndex index;
    bool metaDestroyed = false;
    MmcMemObjMetaPtr meta = new DestructionProbeMeta(metaDestroyed);
    ASSERT_TRUE(meta != nullptr);
    meta->SetRankBlobIndex(&index);
    meta->SetKey("key-clear");
    auto blob = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    ASSERT_TRUE(blob != nullptr);
    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        ASSERT_EQ(meta->AddBlob(blob), MMC_OK);
    }
    ASSERT_EQ(index.TotalCount(), 1U);
    meta = nullptr; // 仅剩索引持有的 owner 强引用
    EXPECT_FALSE(metaDestroyed);

    index.Clear();

    EXPECT_EQ(index.TotalCount(), 0U);
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 0U);
    EXPECT_FALSE(blob->InRankBlobIndex());
    EXPECT_EQ(blob->RankBlobOwner(), nullptr);
    EXPECT_TRUE(metaDestroyed);

    index.Clear(); // 空索引幂等
    EXPECT_EQ(index.TotalCount(), 0U);
}

TEST_F(TestRankBlobIndex, UnmountDrainsOnlyTargetRankBlobs)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation locA{0, MEDIA_DRAM};
    MmcLocation locB{1, MEDIA_DRAM};
    MmcLocalMemlInitInfo infoA{kTestGvaBase, kTestBmCapacity};
    MmcLocalMemlInitInfo infoB{kTestGvaBase + kOtherRankGvaOffset, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(locA, infoA, blobMap), MMC_OK);
    ASSERT_EQ(metaMng->Mount(locB, infoB, blobMap), MMC_OK);

    // 3 个双副本 key（rank0+rank1）+ 1 个仅 rank1 的 key
    AllocOptions dualReq{SIZE_32K, 2, MEDIA_DRAM, {0, 1}, 0};
    AllocOptions singleReq{SIZE_32K, 1, MEDIA_DRAM, {1}, 0};
    MmcMemMetaDesc objMeta;
    for (uint32_t i = 0; i < 3; ++i) {
        ASSERT_EQ(metaMng->Alloc("drain_dual_key_" + std::to_string(i), dualReq, 1, 0, objMeta), MMC_OK);
    }
    ASSERT_EQ(metaMng->Alloc("drain_single_key", singleReq, 1, 0, objMeta), MMC_OK);
    auto auditPre = metaMng->AuditRankBlobIndex();
    ASSERT_EQ(auditPre.first, 7ULL);
    ASSERT_EQ(auditPre.second, 7ULL);

    // 断链 rank0：drain 只摘 rank0 的 blob；双副本 key 保留 rank1 副本不被误删
    ASSERT_EQ(metaMng->Unmount(locA), MMC_OK);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 4U); // 3 个 rank1 副本 + 1 个仅 rank1 key
    EXPECT_EQ(audit.second, 4U);
    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->Query("drain_dual_key_0", 1, 0, queryInfo), MMC_OK);
    EXPECT_TRUE(queryInfo.valid_);
    ASSERT_EQ(queryInfo.blobs_.size(), 1U);
    EXPECT_EQ(queryInfo.blobs_[0].rank_, 1U);

    // 重复 Unmount 幂等安全（locA 分配器已卸载，drain 空链）
    MmcLocation sameLocA{0, MEDIA_DRAM};
    ASSERT_NE(metaMng->Unmount(sameLocA), MMC_OK);

    // 断链 rank1：全部 key 清空
    ASSERT_EQ(metaMng->Unmount(locB), MMC_OK);
    audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);
    ASSERT_EQ(metaMng->Query("drain_single_key", 1, 0, queryInfo), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// dead rank 快速路径：Unmount(loc, deadRank=true) 同样沿 (rank, media) 索引链 drain，
// 不归还分配器空间（整段随 ForceUnmount 丢弃）、索引零残余、另一 rank 副本不受影响，兜底全表扫描不触发
TEST_F(TestRankBlobIndex, DeadRankUnmountDrainsViaIndex)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation locA{0, MEDIA_DRAM};
    MmcLocation locB{1, MEDIA_DRAM};
    MmcLocalMemlInitInfo infoA{kTestGvaBase, kTestBmCapacity};
    MmcLocalMemlInitInfo infoB{kTestGvaBase + kOtherRankGvaOffset, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(locA, infoA, blobMap), MMC_OK);
    ASSERT_EQ(metaMng->Mount(locB, infoB, blobMap), MMC_OK);

    // 3 个双副本 key（rank0+rank1）
    AllocOptions dualReq{SIZE_32K, 2, MEDIA_DRAM, {0, 1}, 0};
    MmcMemMetaDesc objMeta;
    for (uint32_t i = 0; i < 3; ++i) {
        ASSERT_EQ(metaMng->Alloc("dead_drain_key_" + std::to_string(i), dualReq, 1, 0, objMeta), MMC_OK);
    }
    auto auditPre = metaMng->AuditRankBlobIndex();
    ASSERT_EQ(auditPre.first, 6ULL);
    ASSERT_EQ(auditPre.second, 6ULL);

    // 死 rank 断链：drain 直摘 rank0 的 3 个 blob，索引不残留（残留即触发兜底扫描路径）
    ASSERT_EQ(metaMng->Unmount(locA, true), MMC_OK);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 3U);
    EXPECT_EQ(audit.second, 3U);

    // rank1 副本保留且不再含 rank0 blob；查询不触达已随 ForceUnmount 丢弃的段
    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->Query("dead_drain_key_0", 1, 0, queryInfo), MMC_OK);
    EXPECT_TRUE(queryInfo.valid_);
    ASSERT_EQ(queryInfo.blobs_.size(), 1U);
    EXPECT_EQ(queryInfo.blobs_[0].rank_, 1U);

    metaMng->Stop();
}

TEST_F(TestRankBlobIndex, MountRebuildAttachesRestoredBlobs)
{
    // BmRegister 重建路径（RebuildMeta）创建的 meta 同样接入索引：断链 drain 可清理重建 blob
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{kTestGvaBase, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("rebuild_key_1", MmcMemBlobDesc{0, kTestGvaBase, SIZE_32K, MEDIA_DRAM});
    blobList.emplace_back("rebuild_key_2", MmcMemBlobDesc{0, kTestGvaBase + SIZE_32K, SIZE_32K, MEDIA_DRAM});
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobList), MMC_OK);

    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 2U);
    EXPECT_EQ(audit.second, 2U);

    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK);
    audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);

    metaMng->Stop();
}

// 兜底路径验证需要触达 manager 私有成员，MmcMetaManager 已声明 friend class TestRankBlobIndexFallback
class TestRankBlobIndexFallback : public testing::Test {
public:
    static auto &MetaContainer(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->metaContainer_;
    }
    static auto &GlobalAllocator(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->globalAllocator_;
    }
    // 直接执行旧全表扫描路径（EraseIf），用于与索引 drain 的基准对比
    static uint64_t ScanFallbackForBench(MmcRef<MmcMetaManager> &mgr, uint32_t rank, MediaType media)
    {
        MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(rank, media, NONE);
        if (filter == nullptr) {
            return 0;
        }
        std::atomic<uint64_t> freed{0};
        std::atomic<uint64_t> erased{0};
        mgr->RemoveBlobsScanFallback(filter, freed, erased);
        return freed.load();
    }
    // 直接调用私有 RemoveBlobs（drain 主路径），供在途创建可见性回归用例触发清理
    static Result RemoveBlobsDirect(MmcRef<MmcMetaManager> &mgr, uint32_t rank, MediaType media)
    {
        return mgr->RemoveBlobs(rank, media);
    }
    // 直接调用私有 NewMemObjMeta，构造"已取 blob、未发布"的在途中间态
    static MmcMemObjMetaPtr NewMeta(MmcRef<MmcMetaManager> &mgr, const std::string &key)
    {
        return mgr->NewMemObjMeta(key);
    }
    // drain 入口会把 rank 标记为不可用：测试里可直接驱动该状态
    static void MarkRankUnavailable(MmcRef<MmcMetaManager> &mgr, uint32_t rank)
    {
        mgr->globalAllocator_->MarkUnavailable(rank);
    }
    static void ClearRankUnavailable(MmcRef<MmcMetaManager> &mgr, uint32_t rank)
    {
        mgr->globalAllocator_->ClearUnavailable(rank);
    }
    static bool IsRankUnavailable(MmcRef<MmcMetaManager> &mgr, uint32_t rank)
    {
        return mgr->globalAllocator_->IsUnavailable(rank);
    }
};

// 迁移目标 rank 已 stop 时 AddBlob 必须回滚，CopyBlob 才能归还目标空间并保留源副本
TEST_F(TestRankBlobIndexFallback, AddBlobRejectedWhenRankStopped)
{
    constexpr uint32_t kRanks = 2U;
    constexpr uint32_t kPerRank = 10U;
    auto mgr = BuildBenchManager(kRanks, kPerRank, static_cast<uint64_t>(kPerRank) * SIZE_32K * 4ULL, 50U);
    ASSERT_TRUE(mgr != nullptr);

    const uint32_t rank = 1U;
    AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {rank}, ALLOC_FORCE_BY_RANK};
    std::vector<MmcMemBlobPtr> blobs;
    ASSERT_EQ(GlobalAllocator(mgr)->Alloc(req, blobs), MMC_OK);
    ASSERT_EQ(blobs.size(), 1U);

    auto meta = NewMeta(mgr, "copy_dst_stopped");
    ASSERT_TRUE(meta != nullptr);
    MarkRankUnavailable(mgr, rank);
    {
        std::unique_lock<std::mutex> guard(meta->Mutex());
        EXPECT_EQ(meta->AddBlob(blobs.front()), MMC_NOT_ENOUGH_MEMORY);
    }
    EXPECT_EQ(meta->NumBlobs(), 0U);
    EXPECT_FALSE(blobs.front()->InRankBlobIndex());

    ClearRankUnavailable(mgr, rank);
    EXPECT_EQ(GlobalAllocator(mgr)->Free(blobs.front()), MMC_OK);
    mgr->Stop();
}

// rank 超出状态表容量：Mount/RegisterRank 必须直接拒绝，不留下分配器或 registry 条目
TEST_F(TestRankBlobIndexFallback, MountRejectsRankBeyondCapacity)
{
    constexpr uint32_t kRankCapacity = 2U;
    auto mgr =
        MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow, MmcMetaExtConfig{}, 0,
                                   100, MMC_DEFAULT_META_LRU_SHARD_COUNT, MetaLruType::SHARDED_LRU, kRankCapacity);
    ASSERT_TRUE(mgr != nullptr);
    ASSERT_EQ(mgr->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> emptyList;
    const MmcLocalMemlInitInfo info{kTestGvaBase, SIZE_32K};
    EXPECT_EQ(mgr->Mount(MmcLocation{kRankCapacity, MEDIA_DRAM}, info, emptyList), MMC_INVALID_PARAM);
    EXPECT_FALSE(GlobalAllocator(mgr)->HasAllocatedBlobs(kRankCapacity, MEDIA_DRAM));
    EXPECT_EQ(mgr->RegisterRank(kRankCapacity, "label", "backend", {MEDIA_DRAM}, false, "memory"), MMC_INVALID_PARAM);
    EXPECT_EQ(mgr->Mount(MmcLocation{kRankCapacity - 1U, MEDIA_DRAM}, info, emptyList), MMC_OK);
    mgr->Stop();
}

// rank 已 stop 时 AttachLinkedBlobs 必须拒绝挂链并回滚，避免 drain 计数为 0 后晚到挂链
TEST_F(TestRankBlobIndexFallback, AttachRejectedWhenRankStopped)
{
    constexpr uint32_t kRanks = 2U;
    constexpr uint32_t kPerRank = 10U;
    auto mgr = BuildBenchManager(kRanks, kPerRank, static_cast<uint64_t>(kPerRank) * SIZE_32K * 4ULL, 50U);
    ASSERT_TRUE(mgr != nullptr);

    const uint32_t rank = 1U;
    AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {rank}, ALLOC_FORCE_BY_RANK};
    std::vector<MmcMemBlobPtr> blobs;
    ASSERT_EQ(GlobalAllocator(mgr)->Alloc(req, blobs), MMC_OK);
    ASSERT_EQ(blobs.size(), 1U);

    auto pending = NewMeta(mgr, "inflight_stopped");
    ASSERT_TRUE(pending != nullptr);
    ASSERT_EQ(pending->AddBlob(blobs.front(), false), MMC_OK);

    MarkRankUnavailable(mgr, rank);
    EXPECT_EQ(pending->AttachLinkedBlobs(), MMC_NOT_ENOUGH_MEMORY);
    EXPECT_EQ(pending->NumBlobs(), 0U);
    EXPECT_FALSE(blobs.front()->InRankBlobIndex());

    ClearRankUnavailable(mgr, rank);
    EXPECT_EQ(GlobalAllocator(mgr)->Free(blobs.front()), MMC_OK);
    mgr->Stop();
}

// drain/卸载入口后 rank 立即不可写：新 Alloc 在入口被拒绝，不走兜底扫描
TEST_F(TestRankBlobIndexFallback, DrainMarksRankUnavailableAndRejectsAlloc)
{
    constexpr uint32_t kRanks = 4U;
    constexpr uint32_t kPerRank = 1000U;
    auto mgr = BuildBenchManager(kRanks, kPerRank, static_cast<uint64_t>(kPerRank) * SIZE_32K * 4ULL, 50U);
    ASSERT_TRUE(mgr != nullptr);

    MarkRankUnavailable(mgr, 1);
    AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {1}, ALLOC_FORCE_BY_RANK};
    MmcMemMetaDesc desc;
    EXPECT_EQ(mgr->Alloc("unavailable_rank_key", req, 1, 50U, desc), MMC_NOT_ENOUGH_MEMORY);
    ClearRankUnavailable(mgr, 1);

    ASSERT_EQ(mgr->Unmount(MmcLocation{1, MEDIA_DRAM}, true), MMC_OK);
    EXPECT_EQ(mgr->AuditRankBlobIndex().second, static_cast<uint64_t>(kRanks - 1U) * kPerRank);
    mgr->Stop();
}

// Stop 失败（目标介质未挂载）时恢复本次标记，rank 不应一直不可用
TEST_F(TestRankBlobIndexFallback, UnmountFailedRestoresRankAvailable)
{
    constexpr uint32_t kRanks = 4U;
    constexpr uint32_t kPerRank = 1000U;
    auto mgr = BuildBenchManager(kRanks, kPerRank, static_cast<uint64_t>(kPerRank) * SIZE_32K * 4ULL, 50U);
    ASSERT_TRUE(mgr != nullptr);

    MarkRankUnavailable(mgr, 1);
    EXPECT_TRUE(IsRankUnavailable(mgr, 1));
    ClearRankUnavailable(mgr, 1);

    // HBM 未挂载：Stop 失败，本次标记必须恢复
    EXPECT_NE(mgr->Unmount(MmcLocation{1, MEDIA_HBM}), MMC_OK);
    EXPECT_FALSE(IsRankUnavailable(mgr, 1));

    // DRAM 仍可正常分配
    AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {1}, ALLOC_FORCE_BY_RANK};
    MmcMemMetaDesc desc;
    EXPECT_EQ(mgr->Alloc("dram_still_ok", req, 1, 50U, desc), MMC_OK);
    mgr->Stop();
}

// drain 期间并发 Alloc：入口拒绝 + 发布前二次检查，结束后 rank 上无索引残余
TEST_F(TestRankBlobIndexFallback, ConcurrentAllocDuringDrainLeavesNoResidue)
{
    constexpr uint32_t kRanks = 4U;
    constexpr uint32_t kPerRank = 2000U;
    auto mgr = BuildBenchManager(kRanks, kPerRank, static_cast<uint64_t>(kPerRank) * SIZE_32K * 4ULL, 50U);
    ASSERT_TRUE(mgr != nullptr);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> ok{0};
    std::atomic<uint64_t> rejected{0};
    std::vector<std::thread> workers;
    for (uint32_t t = 0; t < 4U; ++t) {
        workers.emplace_back([&, t]() {
            uint64_t i = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FORCE_BY_RANK};
                MmcMemMetaDesc desc;
                const std::string key = "drain_race_" + std::to_string(t) + "_" + std::to_string(i++);
                if (mgr->Alloc(key, req, 1, 50U, desc) == MMC_OK) {
                    ok.fetch_add(1, std::memory_order_relaxed);
                } else {
                    rejected.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ASSERT_EQ(mgr->Unmount(MmcLocation{0, MEDIA_DRAM}, true), MMC_OK);
    stop.store(true);
    for (auto &th : workers) {
        th.join();
    }
    EXPECT_EQ(mgr->AuditRankBlobIndex().second, static_cast<uint64_t>(kRanks - 1U) * kPerRank);
    std::cout << "[TEST] concurrent alloc ok=" << ok.load() << " rejected=" << rejected.load() << std::endl;
    mgr->Stop();
}

TEST_F(TestRankBlobIndexFallback, FallbackScanCleansBlobFromUnwiredMeta)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{kTestGvaBase, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    // 占用真实分配空间但 meta 未经 NewMemObjMeta 创建（模拟未接入索引的历史路径）：
    // blob 不入索引，drain 不可见。新设计不再由 RemoveBlobs 自动全表兜底，
    // 由诊断入口 RemoveBlobsScanFallback 显式清理（生产 meta 均经 NewMemObjMeta 接入索引）。
    AllocOptions allocOpt{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    std::vector<MmcMemBlobPtr> blobs;
    ASSERT_EQ(GlobalAllocator(metaMng)->Alloc(allocOpt, blobs), MMC_OK);
    ASSERT_EQ(blobs.size(), 1U);
    const std::string fallbackKey = "fallback_unwired_key";
    auto unwiredMeta = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_TRUE(unwiredMeta != nullptr);
    unwiredMeta->SetKey(fallbackKey);
    {
        std::unique_lock<std::mutex> guard(unwiredMeta->Mutex());
        ASSERT_EQ(unwiredMeta->AddBlob(blobs[0]), MMC_OK);
    }
    ASSERT_EQ(MetaContainer(metaMng)->Insert(fallbackKey, unwiredMeta), MMC_OK);
    EXPECT_EQ(metaMng->AuditRankBlobIndex().first, 1U);
    EXPECT_EQ(metaMng->AuditRankBlobIndex().second, 0U);

    // 显式调用诊断入口：兜底函数仍可用，但 RemoveBlobs/Unmount 不再自动触发它
    const uint64_t freed = ScanFallbackForBench(metaMng, 0, MEDIA_DRAM);
    EXPECT_EQ(freed, 1U);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);

    // 空间已归还，正常 Unmount 仍可成功
    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK);

    metaMng->Stop();
}

// 在途创建对 drain 结构性不可见（P1 的根因消解）：AddBlob(attachToIndex=false) 后、
// Insert 发布前，blob 不入索引链，清理完全不触碰它（GVA 不被提前回收、对账干净）；
// 发布补挂后下一轮正常回收，全程单次归还（Unmount 成功为证）。
TEST_F(TestRankBlobIndexFallback, DrainNeverSeesUnpublishedCreation)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{kTestGvaBase, kTestBmCapacity};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocOpt{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FORCE_BY_RANK};
    MmcMemMetaDesc desc;
    ASSERT_EQ(metaMng->Alloc("inflight_key_0", allocOpt, 1, 0, desc), MMC_OK);

    // 在途中间态：blob 已取、已入 blobs_，尚未 Insert 发布
    MmcMemObjMetaPtr tempMeta = NewMeta(metaMng, "inflight_key_1");
    ASSERT_TRUE(tempMeta != nullptr);
    std::vector<MmcMemBlobPtr> inflightBlobs;
    ASSERT_EQ(GlobalAllocator(metaMng)->Alloc(allocOpt, inflightBlobs), MMC_OK);
    ASSERT_FALSE(inflightBlobs.empty());
    {
        std::unique_lock<std::mutex> guard(tempMeta->Mutex());
        ASSERT_EQ(tempMeta->AddBlob(inflightBlobs[0], false), MMC_OK);
    }
    auto auditMid = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(auditMid.first, 1U);  // 容器侧仅 key_0
    EXPECT_EQ(auditMid.second, 1U); // 索引侧同样仅 key_0：在途对象不入链，瞬态差消失

    ASSERT_EQ(RemoveBlobsDirect(metaMng, 0, MEDIA_DRAM), MMC_OK);
    MemObjQueryInfo queryInfo;
    EXPECT_EQ(metaMng->Query("inflight_key_0", 1, 0, queryInfo), MMC_UNMATCHED_KEY);
    EXPECT_FALSE(inflightBlobs[0]->InRankBlobIndex());                       // 未被触碰
    EXPECT_TRUE(GlobalAllocator(metaMng)->HasAllocatedBlobs(0, MEDIA_DRAM)); // 空间未被提前回收

    // 完成发布（Insert + 挂链补做）→ 转为正常在册对象
    ASSERT_EQ(MetaContainer(metaMng)->Insert("inflight_key_1", tempMeta), MMC_OK);
    tempMeta->AttachLinkedBlobs();
    auditMid = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(auditMid.first, 1U);
    EXPECT_EQ(auditMid.second, 1U);

    ASSERT_EQ(RemoveBlobsDirect(metaMng, 0, MEDIA_DRAM), MMC_OK);
    EXPECT_FALSE(inflightBlobs[0]->InRankBlobIndex());
    EXPECT_EQ(metaMng->Query("inflight_key_1", 1, 0, queryInfo), MMC_UNMATCHED_KEY);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);
    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK); // 全部空间归还：在途 GVA 全程只归还一次
    metaMng->Stop();
}

// 断链清理性能基准：索引 drain vs 旧全表扫描（EraseIf）。
// 默认跳过，设置 MMC_BENCH_RANK_INDEX=1 启用；规模由 MMC_BENCH_RANKS / MMC_BENCH_RANK_KEYS 控制，
// 非法取值静默回退默认档位。
TEST_F(TestRankBlobIndexFallback, BenchRemoveBlobsDrainVsScan)
{
    if (std::getenv("MMC_BENCH_RANK_INDEX") == nullptr) {
        GTEST_SKIP() << "set MMC_BENCH_RANK_INDEX=1 to run rank blob index benchmark";
    }
    constexpr uint32_t kBenchKeysCap = 64000000U;
    const uint32_t benchRanks = ParseBenchEnv("MMC_BENCH_RANKS", 8U, 1U, 1024U);
    const uint32_t keysPerRank = ParseBenchEnv("MMC_BENCH_RANK_KEYS", 25000U, 2U, kBenchKeysCap / benchRanks);
    const uint32_t benchKeys = benchRanks * keysPerRank;
    // 容量放大 4 倍：水位 kept 低，构建过程不触发淘汰干扰计时
    const uint64_t rankCapacity = static_cast<uint64_t>(keysPerRank) * SIZE_32K * 4ULL;
    // 短租约 + 构建后静置：避免断链清理撞上 2s 租约到期等待污染两条路径的计时
    constexpr uint64_t kBenchLeaseTtlMs = 50U;
    constexpr auto kBenchLeaseSettle = std::chrono::milliseconds(200);

    auto mgrDrain = BuildBenchManager(benchRanks, keysPerRank, rankCapacity, kBenchLeaseTtlMs);
    auto mgrScan = BuildBenchManager(benchRanks, keysPerRank, rankCapacity, kBenchLeaseTtlMs);
    ASSERT_TRUE(mgrDrain != nullptr);
    ASSERT_TRUE(mgrScan != nullptr);
    ASSERT_EQ(mgrDrain->AuditRankBlobIndex().second, benchKeys);
    std::this_thread::sleep_for(kBenchLeaseSettle);

    // 索引 drain 路径：断链清理 + 停分配 + 卸载（rank0 上约 benchKeys/ranks 个 blob）
    const auto drainStart = std::chrono::steady_clock::now();
    ASSERT_EQ(mgrDrain->Unmount(MmcLocation{0, MEDIA_DRAM}), MMC_OK);
    const double drainMs = ElapsedMs(drainStart);
    // 审计的容器计数在分片并行 IterateIf 下可能丢更新，这里以索引计数（second）为准
    EXPECT_EQ(mgrDrain->AuditRankBlobIndex().second, benchKeys - keysPerRank);

    // 旧全表扫描路径：同一规模、同一目标 rank 的等价清理
    const uint64_t freedIndexBeforeScan = mgrScan->AuditRankBlobIndex().second;
    const auto scanStart = std::chrono::steady_clock::now();
    const uint64_t scanFreed = ScanFallbackForBench(mgrScan, 0, MEDIA_DRAM);
    const double scanMs = ElapsedMs(scanStart);
    EXPECT_EQ(scanFreed, keysPerRank);
    EXPECT_EQ(mgrScan->AuditRankBlobIndex().second, freedIndexBeforeScan - keysPerRank);

    // 小表下 drain 的 per-blob 成本可能高于扫描遍历，不做硬断言（计数正确性已由上方 EXPECT_EQ 约束）
    PrintBenchReport(benchKeys, benchRanks, keysPerRank, drainMs, scanMs);
    mgrDrain->Stop();
    mgrScan->Stop();
}

// 回归：断链 drain 与正常 Remove 并发时，认领协议必须保证不双重释放、索引与容器最终一致。
// 覆盖 DetachChunk 批量认领与 Unhook 单点认领混用的场景。
TEST_F(TestRankBlobIndex, ConcurrentDrainAndRemoveKeepIndexConsistent)
{
    auto metaMng =
        MmcMakeRef<MmcMetaManager>(kManagerDefaultTtlMs, kEvictThresholdHigh, kEvictThresholdLow, MmcMetaExtConfig{}, 0,
                                   100, MMC_DEFAULT_META_LRU_SHARD_COUNT, MetaLruType::SHARDED_LRU);
    ASSERT_NE(metaMng, nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    constexpr uint32_t kKeys = 4000U;
    constexpr uint32_t kRemoveThreads = 4U;
    const MmcLocation loc{0, MEDIA_DRAM};
    const MmcLocalMemlInitInfo info{kTestGvaBase, static_cast<uint64_t>(kKeys) * SIZE_32K * 2ULL};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, info, blobMap), MMC_OK);

    const AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FORCE_BY_RANK};
    MmcMemMetaDesc desc;
    std::vector<std::string> keys;
    keys.reserve(kKeys);
    for (uint32_t i = 0; i < kKeys; ++i) {
        keys.emplace_back("concurrent_drain_key_" + std::to_string(i));
        ASSERT_EQ(metaMng->Alloc(keys.back(), req, 1, 0, desc), MMC_OK);
    }
    const auto auditBefore = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(auditBefore.first, static_cast<uint64_t>(kKeys));
    EXPECT_EQ(auditBefore.second, static_cast<uint64_t>(kKeys));

    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    workers.reserve(kRemoveThreads);
    for (uint32_t t = 0; t < kRemoveThreads; ++t) {
        workers.emplace_back([&, t]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint32_t i = t; i < kKeys; i += kRemoveThreads) {
                (void)metaMng->Remove(keys[i]);
            }
        });
    }
    go.store(true, std::memory_order_release);
    // drain（批量认领）与 4 个 Remove 线程（单点认领）并发
    EXPECT_EQ(metaMng->Unmount(loc), MMC_OK);
    for (auto &worker : workers) {
        worker.join();
    }

    EXPECT_TRUE(WaitForIndexCount(metaMng, 0));
    const auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);
    metaMng->Stop();
}

// 回归：容器 key 视图必须指向 meta 自有拷贝，而不是调用方传入的源串；
// 且 SetKey 二次调用必须被拒绝，否则已入容器的视图会悬空。
TEST_F(TestRankBlobIndex, ContainerKeyViewPointsToMetaOwnedKey)
{
    MmcRankBlobIndex index;
    // 长 key（>SSO 阈值）确保走堆：源串被改写后，若视图指向源串则必然失配
    std::string source = "view_lifetime_key_0123456789_0123456789_0123456789";
    const std::string expected = source;

    auto meta = MakeWiredMeta(index, source);
    ASSERT_NE(meta, nullptr);
    auto blob = MakeBlob(kTestRank, MEDIA_DRAM, kTestGvaBase);
    ASSERT_EQ(meta->AddBlob(blob), MMC_OK);

    auto getType = [](const MmcMemObjMetaPtr &) { return MEDIA_DRAM; };
    auto container = MmcMetaContainerFactory<std::string_view, MmcMemObjMetaPtr>::Create(MetaLruType::LRU, getType, 1U);
    ASSERT_NE(container.Get(), nullptr);
    ASSERT_EQ(container->Insert(meta->Key(), meta), MMC_OK);

    // 破坏源串内容：容器仍须能按原 key 命中，证明视图指向 meta->key_ 而非源串
    source.assign("mutated_source_string_long_enough_to_rewrite_the_heap_buffer");
    MmcMemObjMetaPtr got;
    EXPECT_EQ(container->Get(expected, got), MMC_OK);
    EXPECT_EQ(got.Get(), meta.Get());
    EXPECT_EQ(meta->Key(), expected);

    // SetKey 二次调用被拒：key 不变，容器视图保持有效
    meta->SetKey("another_key_that_must_be_rejected_0123456789");
    EXPECT_EQ(meta->Key(), expected);
    EXPECT_EQ(container->Get(expected, got), MMC_OK);

    EXPECT_EQ(container->Erase(expected), MMC_OK);
}

} // namespace mmc
} // namespace ock
