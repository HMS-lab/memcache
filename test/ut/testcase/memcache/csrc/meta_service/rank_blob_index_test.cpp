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
constexpr uint64_t kOtherRankGvaOffset = 0x10000000ULL; // The second rank 's GVA base address offset, with significant avoidance overlaps with kTestGvaBase
constexpr uint32_t kManagerDefaultTtlMs = 2000U;
constexpr uint16_t kEvictThresholdHigh = 70U;
constexpr uint16_t kEvictThresholdLow = 60U;
constexpr uint64_t kTestBmCapacity = 1000000U;
constexpr uint32_t kAsyncWaitTimeoutMs = 3000U;
constexpr uint32_t kAsyncPollIntervalMs = 10U;

// blob of Remove/evict releases the walk-in pool and turns to wait for index side count to shrink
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

// Parsing probe: A strong reference for checking whether the index Clear is returned to the chain held by the owner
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

// Base environment variable resolution: illegal (empty/tailing characters/overrange/ERANGE) silently retreating default slot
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

// Base data construction: saarded LRU packagings with production calibres + size per rank key
MmcRef<MmcMetaManager> BuildBenchManager(uint32_t benchRanks, uint32_t keysPerRank, uint64_t rankCapacity,
                                         uint64_t leaseTtlMs)
{
    // The EraseIf fraction parallel-line pool of #688 upstream is valid only for the container, and the baseline needs to cover the true comparison after the parallel scan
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

    // Simulate MmcMetaManager Unique Create Entry: Injecting Index and Key before AddBlob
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

    // ⁇  etc.: duplicate removal without error, without prejudice to count
    (void)index.Unhook(blob);
    EXPECT_EQ(index.TotalCount(), 0U);
}

// Create a delayed chain in transit: AddBlob (attachToIndex = false) only enter blobs_, post a patch, repeat the attachment etc.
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

    // Simulate a replacement after a successful release of Insert
    meta->AttachLinkedBlobs();
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);
    EXPECT_TRUE(blob->InRankBlobIndex());

    // Thrusts, etc.: double-fixing.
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
    // Not indexed: keep old behaviors and do not add chains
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
        // Go to Desc to re-route return OK but do not hang up, the second blob object cannot enter the index
        ASSERT_EQ(meta->AddBlob(blob2), MMC_OK);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);
    EXPECT_TRUE(blob1->InRankBlobIndex());
    EXPECT_FALSE(blob2->InRankBlobIndex());
    EXPECT_EQ(meta->NumBlobs(), 1);

    // Clean-up: two-way strong reference for the meta ⁇ blob before the end of the test, removed through a single entrance and exit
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

    // Last mounted blobB (push front), Peek takes strong quote snapshots without removal
    MmcMemBlobPtr peekedBlob;
    MmcMemObjMetaPtr peekedOwner;
    ASSERT_TRUE(index.PeekHead(kTestRank, MEDIA_DRAM, peekedBlob, peekedOwner));
    EXPECT_EQ(peekedBlob.Get(), blobB.Get());
    EXPECT_EQ(peekedOwner.Get(), metaB.Get());
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 2U);

    // Snapshot holding strong quote: Peeked Owner is still readable after release of external meta quote (linked blub owner quote + snapshot transfer)
    ASSERT_EQ(peekedOwner->NumBlobs(), 1);
    metaB = nullptr;

    {
        std::unique_lock<std::mutex> guard(peekedOwner->Mutex());
        ASSERT_TRUE(index.Unhook(peekedBlob));
        auto detached = peekedOwner->DetachBlobs(MmcMakeRef<MmcBlobFilter>(kTestRank, MEDIA_DRAM, NONE));
        ASSERT_EQ(detached.size(), 1U);
    }
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 1U);

    // Repeat Unhook returns false (excluded) and the caller skips accordingly and cannot be released again
    EXPECT_FALSE(index.Unhook(peekedBlob));

    // Continue to reach blobA and remove the rear chain empty
    ASSERT_TRUE(index.PeekHead(kTestRank, MEDIA_DRAM, peekedBlob, peekedOwner));
    EXPECT_EQ(peekedBlob.Get(), blobA.Get());
    EXPECT_TRUE(index.Unhook(peekedBlob));
    EXPECT_FALSE(index.PeekHead(kTestRank, MEDIA_DRAM, peekedBlob, peekedOwner));
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 0U);

    // Cleans up blobA: Removed from Unhook and removed from the integrated entry/ exit blobs_releaser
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

    // Uncontacted loc query safe return 0
    EXPECT_EQ(index.Count(kOtherRank, MEDIA_HBM), 0U);
    MmcMemBlobPtr peekedBlob;
    MmcMemObjMetaPtr peekedOwner;
    EXPECT_FALSE(index.PeekHead(kOtherRank, MEDIA_HBM, peekedBlob, peekedOwner));

    // Clean-up: two-way strong reference for the meta ⁇ blob before the end of the test, removed through a single entrance and exit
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

// Shut-down path: Stop empty index chain and the index is no longer available as an owner when the container is still in place (otherwise, meta<->blob is leaking)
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

    // Containers are still held with meta and blob, but index chains are empty, homeer references are returned
    EXPECT_EQ(metaMng->AuditRankBlobIndex().second, 0U);
    metaMng->Stop(); // Wait.
}

// Index self-cleaning: Clear pick-up (and so on) and return homer strong quote, owner can normalise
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
    meta = nullptr; // Downer strong references only held in index
    EXPECT_FALSE(metaDestroyed);

    index.Clear();

    EXPECT_EQ(index.TotalCount(), 0U);
    EXPECT_EQ(index.Count(kTestRank, MEDIA_DRAM), 0U);
    EXPECT_FALSE(blob->InRankBlobIndex());
    EXPECT_EQ(blob->RankBlobOwner(), nullptr);
    EXPECT_TRUE(metaDestroyed);

    index.Clear(); // Empty index tablets, etc.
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

    // 3 double copies key (rank0+rank1) + 1 for rank1 only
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

    // Broken rank0: drain picks only rak0 blobs; double copy key keep rank1 copy unexpunged
    ASSERT_EQ(metaMng->Unmount(locA), MMC_OK);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 4U); // 3 rank1 copy + 1 rank1 key only
    EXPECT_EQ(audit.second, 4U);
    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->Query("drain_dual_key_0", 1, 0, queryInfo), MMC_OK);
    EXPECT_TRUE(queryInfo.valid_);
    ASSERT_EQ(queryInfo.blobs_.size(), 1U);
    EXPECT_EQ(queryInfo.blobs_[0].rank_, 1U);

    // Repeat Unmount Tunnel Security (locA dispenser unloaded, dry empty chain)
    MmcLocation sameLocA{0, MEDIA_DRAM};
    ASSERT_NE(metaMng->Unmount(sameLocA), MMC_OK);

    // Broken rank1: All key emptied
    ASSERT_EQ(metaMng->Unmount(locB), MMC_OK);
    audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);
    ASSERT_EQ(metaMng->Query("drain_single_key", 1, 0, queryInfo), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// Dead rank fast path: Unmount (loc, deadRank=true) also follows (rank, media) index chain
// Do not return partition space (whose entire section is discarded with ForceUnmount), index zero residuals, another rank copy is not affected and full-scale bottom scans are not triggered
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

    // 3 double copies key (rank0+rank1)
    AllocOptions dualReq{SIZE_32K, 2, MEDIA_DRAM, {0, 1}, 0};
    MmcMemMetaDesc objMeta;
    for (uint32_t i = 0; i < 3; ++i) {
        ASSERT_EQ(metaMng->Alloc("dead_drain_key_" + std::to_string(i), dualReq, 1, 0, objMeta), MMC_OK);
    }
    auto auditPre = metaMng->AuditRankBlobIndex();
    ASSERT_EQ(auditPre.first, 6ULL);
    ASSERT_EQ(auditPre.second, 6ULL);

    // Dead rank broken chain: draw 3 blobs of rank0 straight, index unreserved (remnant i.e. trigger bottom scan path)
    ASSERT_EQ(metaMng->Unmount(locA, true), MMC_OK);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 3U);
    EXPECT_EQ(audit.second, 3U);

    // rank1 copy retained and no longer contains rank0 blob; query does not touch abandoned paragraphs following ForceUnmount
    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->Query("dead_drain_key_0", 1, 0, queryInfo), MMC_OK);
    EXPECT_TRUE(queryInfo.valid_);
    ASSERT_EQ(queryInfo.blobs_.size(), 1U);
    EXPECT_EQ(queryInfo.blobs_[0].rank_, 1U);

    metaMng->Stop();
}

TEST_F(TestRankBlobIndex, MountRebuildAttachesRestoredBlobs)
{
    // The meta created by BmRegister Rebuild Path (RebuildMeta) also has access to index: broken chain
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

// Bottom path verification requires touchmanager private member, MmcMetaManager declared friend pass TestRankBlobIndexFallback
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
    // Directly execute the old full-table scan path (EraseIf) for benchmarking against index drain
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
    // Directly call private RemoveBlobs (drain main path) for example trigger clean-up to create visible regression in transit
    static Result RemoveBlobsDirect(MmcRef<MmcMetaManager> &mgr, uint32_t rank, MediaType media)
    {
        return mgr->RemoveBlobs(rank, media);
    }
    // Directly calls private NewMemObjMeta to construct a "blob taken, unpublished" state in transit
    static MmcMemObjMetaPtr NewMeta(MmcRef<MmcMetaManager> &mgr, const std::string &key)
    {
        return mgr->NewMemObjMeta(key);
    }
    // The plain entry will mark the rank as not available: the test can drive the state directly.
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

// Move target rank AddBlob has to roll back before CopyBlob can return the target space and keep a copy of the source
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

// rank exceeding status table capacity: Mount/ RegisterRank must refuse directly, leaving no partitioner or registry entry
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

// AttachLinkedBlobs must reject the chain and roll back while the rank is stopped and avoids counting to 0 later to the chain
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

// Rank immediately unwritten: the new Alloc is rejected at the entrance and does not go to the bottom scan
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

// Restor this tag when Stop failed (target medium is not mounted) and rank should not remain unusable
TEST_F(TestRankBlobIndexFallback, UnmountFailedRestoresRankAvailable)
{
    constexpr uint32_t kRanks = 4U;
    constexpr uint32_t kPerRank = 1000U;
    auto mgr = BuildBenchManager(kRanks, kPerRank, static_cast<uint64_t>(kPerRank) * SIZE_32K * 4ULL, 50U);
    ASSERT_TRUE(mgr != nullptr);

    MarkRankUnavailable(mgr, 1);
    EXPECT_TRUE(IsRankUnavailable(mgr, 1));
    ClearRankUnavailable(mgr, 1);

    // HBM unmounted: Stop failed, this tag must be restored
    EXPECT_NE(mgr->Unmount(MmcLocation{1, MEDIA_HBM}), MMC_OK);
    EXPECT_FALSE(IsRankUnavailable(mgr, 1));

    // DRAM is still available for normal distribution
    AllocOptions req{SIZE_32K, 1, MEDIA_DRAM, {1}, ALLOC_FORCE_BY_RANK};
    MmcMemMetaDesc desc;
    EXPECT_EQ(mgr->Alloc("dram_still_ok", req, 1, 50U, desc), MMC_OK);
    mgr->Stop();
}

// Repeating Alloc: Import Refuse + Release the previous second check, no index residue on rrank after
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

    // Use real partition space but meta is not created by NewMemObjMeta (simulate historical path without access to index):
    // Blob is not indexed, dry is invisible. The new design is no longer covered by RemoveBlobs.
    // Cleared by diagnostic entrance RemoveBlobsScanFallback Visible (both production meta access index NewMemObjMeta).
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

    // Visible call to diagnostic portal: The bottom function is still available, but RemoveBlobs/Unmount does not automatically trigger it
    const uint64_t freed = ScanFallbackForBench(metaMng, 0, MEDIA_DRAM);
    EXPECT_EQ(freed, 1U);
    auto audit = metaMng->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 0U);
    EXPECT_EQ(audit.second, 0U);

    // Space returned. Normal. Unmount still works.
    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK);

    metaMng->Stop();
}

// Created structural invisibility (elemental breakdown of P1): AddBlob (attachToIndex=false)
// Before the Insert release, blob does not enter the index chain and clean-up does not touch it at all (GVA is not recovered early, the reconciliation is clean);
// The next round of normal recycling after the release of the patches is returned (unmount is successful).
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

    // Interway: blob taken, entered blobs_, not published by Insert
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
    EXPECT_EQ(auditMid.first, 1U);  // Packaging side only key_0
    EXPECT_EQ(auditMid.second, 1U); // The index side is also only key_0: objects in transit are missing and instantaneous differences disappear

    ASSERT_EQ(RemoveBlobsDirect(metaMng, 0, MEDIA_DRAM), MMC_OK);
    MemObjQueryInfo queryInfo;
    EXPECT_EQ(metaMng->Query("inflight_key_0", 1, 0, queryInfo), MMC_UNMATCHED_KEY);
    EXPECT_FALSE(inflightBlobs[0]->InRankBlobIndex());                       // Not touched.
    EXPECT_TRUE(GlobalAllocator(metaMng)->HasAllocatedBlobs(0, MEDIA_DRAM)); // Space not recovered earlier

    // Complete release (Insert + chained) convert to a normal listed object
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
    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK); // Full space return: only once in transit GVA
    metaMng->Stop();
}

// Broken cleanup performance benchmark: Index plain vs old full table scan (EraseIf).
// Default Skip, set MMC_BENCH_RANK_INDEX =1 enabled; size controlled by MMC_BENCH_RANKS / MMC_BENCH_RANK_KEYS,
// Could not close temporary folder: %s
TEST_F(TestRankBlobIndexFallback, BenchRemoveBlobsDrainVsScan)
{
    if (std::getenv("MMC_BENCH_RANK_INDEX") == nullptr) {
        GTEST_SKIP() << "set MMC_BENCH_RANK_INDEX=1 to run rank blob index benchmark";
    }
    constexpr uint32_t kBenchKeysCap = 64000000U;
    const uint32_t benchRanks = ParseBenchEnv("MMC_BENCH_RANKS", 8U, 1U, 1024U);
    const uint32_t keysPerRank = ParseBenchEnv("MMC_BENCH_RANK_KEYS", 25000U, 2U, kBenchKeysCap / benchRanks);
    const uint32_t benchKeys = benchRanks * keysPerRank;
    // Capacity amplification 4 times: water level kept is low and construction does not trigger the phase-out jamming time
    const uint64_t rankCapacity = static_cast<uint64_t>(keysPerRank) * SIZE_32K * 4ULL;
    // Short lease + build static: avoid breaking the chain clean-up 2s time for expiration of the lease waiting for contamination of two paths
    constexpr uint64_t kBenchLeaseTtlMs = 50U;
    constexpr auto kBenchLeaseSettle = std::chrono::milliseconds(200);

    auto mgrDrain = BuildBenchManager(benchRanks, keysPerRank, rankCapacity, kBenchLeaseTtlMs);
    auto mgrScan = BuildBenchManager(benchRanks, keysPerRank, rankCapacity, kBenchLeaseTtlMs);
    ASSERT_TRUE(mgrDrain != nullptr);
    ASSERT_TRUE(mgrScan != nullptr);
    ASSERT_EQ(mgrDrain->AuditRankBlobIndex().second, benchKeys);
    std::this_thread::sleep_for(kBenchLeaseSettle);

    // Index path: Broken cleanup + Distributed + Unmounted (about benchkeys/ ranks blobs)
    const auto drainStart = std::chrono::steady_clock::now();
    ASSERT_EQ(mgrDrain->Unmount(MmcLocation{0, MEDIA_DRAM}), MMC_OK);
    const double drainMs = ElapsedMs(drainStart);
    // The container count audited may be updated under the split IterateIf, based on index count (second)
    EXPECT_EQ(mgrDrain->AuditRankBlobIndex().second, benchKeys - keysPerRank);

    // Old Full Table Scan Path: Equivalent Cleanup for Same Scale, Same Target rank
    const uint64_t freedIndexBeforeScan = mgrScan->AuditRankBlobIndex().second;
    const auto scanStart = std::chrono::steady_clock::now();
    const uint64_t scanFreed = ScanFallbackForBench(mgrScan, 0, MEDIA_DRAM);
    const double scanMs = ElapsedMs(scanStart);
    EXPECT_EQ(scanFreed, keysPerRank);
    EXPECT_EQ(mgrScan->AuditRankBlobIndex().second, freedIndexBeforeScan - keysPerRank);

    // The cost of per-blob may be higher than the scanned past, without a hard assertion (the accuracy of the count is already bound by the above EXPECT_EQ)
    PrintBenchReport(benchKeys, benchRanks, keysPerRank, drainMs, scanMs);
    mgrDrain->Stop();
    mgrScan->Stop();
}

// Return: When the chain is broken along with normal Remove, the acceptance agreement must ensure that there is no double release and that the index is ultimately consistent with the container.
// Overwrites the DetachChunk batch recognition and Unhook single point recognition mixed scenes.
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
    // Drain (volume recognition) and 4 Remove threads (single-point recognition)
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

// Return: The key view of the container must point to the meta own copy, rather than the source string that the caller has entered;
// Furthermore, the second call SetKey must be refused, otherwise the view that has been entered into the container will be suspended.
TEST_F(TestRankBlobIndex, ContainerKeyViewPointsToMetaOwnedKey)
{
    MmcRankBlobIndex index;
    // Long key(>SSO threshold) ensures stacking: When the source string is rewritten, the view will not match if it points to the source string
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

    // Destroy the content of the source string: the container must still be able to match the original key hit to prove that the view points to meta->key_ instead of the source string
    source.assign("mutated_source_string_long_enough_to_rewrite_the_heap_buffer");
    MmcMemObjMetaPtr got;
    EXPECT_EQ(container->Get(expected, got), MMC_OK);
    EXPECT_EQ(got.Get(), meta.Get());
    EXPECT_EQ(meta->Key(), expected);

    // SetKey call 2 denied: key remains the same, container view remains valid
    meta->SetKey("another_key_that_must_be_rejected_0123456789");
    EXPECT_EQ(meta->Key(), expected);
    EXPECT_EQ(container->Get(expected, got), MMC_OK);

    EXPECT_EQ(container->Erase(expected), MMC_OK);
}

} // namespace mmc
} // namespace ock
