/*
* Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>
#include "gtest/gtest.h"
#include "mmc_meta_manager.h"
#include "mmc_meta_container_lru.cpp"
#include "mmc_meta_mgr_proxy.h"
#include "mmc_meta_service.h"
#include "mmc_def.h"
#include "mmc_config_const.h"
#include "mmc_ref.h"

using namespace testing;
using namespace std;

namespace ock {
namespace mmc {

class TestMmcMetaManager : public testing::Test {
public:
    TestMmcMetaManager();

    void SetUp() override;

    void TearDown() override;

protected:
    static void AttachDeferredRead(MmcMetaManagerPtr &manager, const std::string &key, uint64_t operateId,
                                   const MmcMemObjMetaPtr &object, MmcMemMetaDesc &meta, MediaType target, uint8_t slot)
    {
        const std::vector<std::string> keys{key};
        const std::vector<uint64_t> sizes;
        std::vector<MmcMemMetaDesc> metas{meta};
        GetByRankContext context(keys, operateId, metas, sizes);
        context.objs.front() = object;
        context.deferredLockList.push_back(0);
        context.targetMediaType = target;
        context.slot = slot;
        manager->AttachReadLocks(context);
        meta = std::move(metas.front());
    }

    // 桥接访问 MmcMetaManager 私有成员（TestMmcMetaManager 是 friend）
    static auto &MetaContainer(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->metaContainer_;
    }
    static auto &GlobalAllocator(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->globalAllocator_;
    }
    static constexpr uint32_t kPinRank = 0;
    static constexpr uint32_t kHealthyRank = 1;
    static constexpr size_t kRankBlocks = 4;
    static constexpr uint32_t kTestShardCount = 4;
    static constexpr size_t kCacheCapacity = 65536;
    static constexpr uint64_t kFragmentAllocation = SIZE_32K * 2;
    static void StartTestManager(MmcMetaManagerPtr &mgr, MetaLruType type = MetaLruType::LRU)
    {
        constexpr uint64_t ttlMs = 2000;
        constexpr uint16_t high = 70, low = 60;
        mgr = MmcMakeRef<MmcMetaManager>(ttlMs, high, low, MmcMetaExtConfig{}, 0, 0, kTestShardCount, type);
        ASSERT_NE(mgr, nullptr);
        ASSERT_EQ(mgr->Start(), MMC_OK);
        std::vector<std::pair<std::string, MmcMemBlobDesc>> mounted;
        constexpr size_t capacity = kRankBlocks * SIZE_32K;
        for (auto rank : {kPinRank, kHealthyRank}) {
            ASSERT_EQ(mgr->Mount({rank, MEDIA_DRAM}, {rank * capacity, capacity}, mounted, false), MMC_OK);
        }
    }

    static void WriteReadable(MmcMetaManagerPtr &mgr, const std::string &key, uint32_t rank = kPinRank)
    {
        const auto id = GenerateOperateId(rank);
        const AllocOptions opts{SIZE_32K, 1, MEDIA_DRAM, {rank}, ALLOC_FORCE_BY_RANK};
        MmcMemMetaDesc desc;
        ASSERT_EQ(mgr->Alloc(key, opts, id, 0, desc), MMC_OK);
        ASSERT_EQ(mgr->UpdateState(key, {rank, MEDIA_DRAM}, MMC_WRITE_OK, id), MMC_OK);
    }

    static void SetupFragmentedPinnedRank0(MmcMetaManagerPtr &mgr)
    {
        // Rank 0 contains [pinned, free, ordinary, free]. Release the gap synchronously.
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "healthy", kHealthyRank));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "pinned"));
        const AllocOptions opts{SIZE_32K, 1, MEDIA_DRAM, {kPinRank}, ALLOC_FORCE_BY_RANK};
        std::vector<MmcMemBlobPtr> gap;
        ASSERT_EQ(GlobalAllocator(mgr)->Alloc(opts, gap), MMC_OK);
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "ordinary"));
        GlobalAllocator(mgr)->Free(gap);
        EXPECT_EQ(GlobalAllocator(mgr)->GetFragmentedRanks(MEDIA_DRAM, kFragmentAllocation),
                  std::vector<uint32_t>{kPinRank});
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd({"pinned"}, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    }

    static void ClassifyFirstKey(MmcMetaManagerPtr &mgr, GetByRankContext &context)
    {
        mgr->ClassifyAndGroupMetaKey(0, context);
    }

    static void SetPinCount(const MmcMemObjMetaPtr &object, uint32_t count)
    {
        std::lock_guard<std::mutex> guard(object->Mutex());
        object->softPinTtlMs_.store(0, std::memory_order_relaxed);
        object->softPinRefCount_.store(count, std::memory_order_relaxed);
        object->softPinExpireAtMs_.store(count == 0 ? 0 : kInfiniteSoftPin, std::memory_order_release);
    }
    static void SetPinDeadline(const MmcMemObjMetaPtr &object, uint64_t deadline)
    {
        std::lock_guard<std::mutex> guard(object->Mutex());
        object->softPinExpireAtMs_.store(deadline, std::memory_order_release);
    }

    static void ExpirePinWithoutSweep(MmcMetaManagerPtr &mgr, const std::string &key)
    {
        MmcMemObjMetaPtr obj;
        ASSERT_EQ(MetaContainer(mgr)->Get(key, obj), MMC_OK);
        SetPinDeadline(obj, SoftPinNowMs());
        ASSERT_TRUE(obj->IsSoftPinExpired());
    }

    static std::vector<std::string> EvictByWatermark(MmcMetaManagerPtr &mgr, uint16_t low)
    {
        constexpr uint16_t high = 100;
        std::vector<std::string> evicted;
        MetaContainer(mgr)->MultiLevelElimination(std::vector<std::pair<uint16_t, uint16_t>>(MEDIA_NONE, {high, low}),
                                                  {MEDIA_DRAM}, {high}, [&](const auto &key, const auto &, MediaType) {
                                                      evicted.emplace_back(key);
                                                      return EvictResult::REMOVE;
                                                  });
        return evicted;
    }

    static void ExpireOldestRequest(MmcMetaManagerPtr &mgr)
    {
        std::lock_guard<std::mutex> lock(mgr->softPinCacheMutex_);
        auto oldest = mgr->softPinCacheOrder_.extract(mgr->softPinCacheOrder_.begin());
        oldest.key() = 0;
        mgr->softPinCacheOrder_.insert(std::move(oldest));
    }
    static void CheckSoftPinCache(MmcMetaManagerPtr &mgr, uint64_t shortId)
    {
        std::unordered_set<std::string> cold;
        size_t target = 0;
        EXPECT_FALSE(mgr->GetDefragColdKeys(MEDIA_DRAM, cold, target));
        std::lock_guard<std::mutex> lock(mgr->softPinCacheMutex_);
        ASSERT_EQ(mgr->softPinCacheOrder_.begin()->second, shortId);
        EXPECT_EQ(mgr->softPinStoredResults_, mgr->softPinCache_.at(shortId).keyCount);
        mgr->PruneSoftPinCacheLocked(mgr->softPinCacheOrder_.begin()->first);
        EXPECT_EQ(mgr->softPinStoredResults_, 0U);
        mgr->softPinStoredResults_ = MmcMetaManager::kSoftPinCacheMaxStoredResults;
    }
    static size_t RequestCount(MmcMetaManagerPtr &mgr)
    {
        std::lock_guard<std::mutex> lock(mgr->softPinCacheMutex_);
        return mgr->softPinCache_.size();
    }

    static auto &RewarmThreadPool(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->rewarmThreadPool_;
    }
    static auto &DrainThreadPool(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->drainThreadPool_;
    }
    static auto &CoordinatorThreadPool(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->threadPool_;
    }
    static auto &ShardLruThreadPool(MmcRef<MmcMetaManager> &mgr)
    {
        return mgr->shardLruThreadPool_;
    }
    static Result RebuildMeta(MmcRef<MmcMetaManager> &mgr,
                              std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList)
    {
        return mgr->RebuildMeta(blobList);
    }
    // 桥接调用私有方法 ForceEvictForFragmentation（同步执行，返回释放的 key 个数）
    static size_t ForceEvictForFragmentation(MmcRef<MmcMetaManager> &mgr, MediaType media,
                                             const std::vector<uint32_t> &fragmentedRanks, uint64_t wantAllocSize)
    {
        return mgr->ForceEvictForFragmentation(media, fragmentedRanks, wantAllocSize);
    }
    static DrainEvictionResult EvictDramForDrain(MmcMetaManagerPtr &mgr, uint64_t targetBytes)
    {
        return mgr->ForceEvictForDrain(MEDIA_DRAM, {0U}, targetBytes, MmcDrainStats{});
    }
    // 桥接读取碎片整理单飞行标志（TestMmcMetaManager 是 friend），用于测试等待异步整理完成
    static bool DefragIdle(MmcRef<MmcMetaManager> &mgr)
    {
        return !mgr->defragCheck_.load(std::memory_order_relaxed);
    }
    static EvictResult EvictObject(MmcRef<MmcMetaManager> &mgr, const std::string &key, const MmcMemObjMetaPtr &object,
                                   MediaType media)
    {
        return mgr->EvictCallBackFunction(key, object, media);
    }
    // Trigger one natural DRAM eviction: high=100/low=0 watermark, current threshold 100; evict at least 1 key.
    static void EvictLeastRecentlyUsedDramOnce(MmcRef<MmcMetaManager> &mgr)
    {
        constexpr uint16_t kWatermarkHigh = 100;
        constexpr uint16_t kWatermarkLow = 0;
        std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {kWatermarkLow, kWatermarkLow});
        watermarks[MEDIA_DRAM] = {kWatermarkHigh, kWatermarkLow};
        auto moveFunc = [&mgr](const std::string_view &key, const MmcMemObjMetaPtr &object, MediaType media) {
            return mgr->EvictCallBackFunction(std::string(key), object, media);
        };
        mgr->metaContainer_->MultiLevelElimination(watermarks, {MEDIA_DRAM}, {kWatermarkHigh}, moveFunc);
    }
    static MmcMemBlobPtr AddRewarmTestBlob(MmcMetaManagerPtr &mgr, const std::string &key,
                                           const MmcMemObjMetaPtr &object, MediaType media, BlobState state)
    {
        constexpr uint32_t blobCount = 1U;
        constexpr uint32_t rank = 0U;
        std::vector<MmcMemBlobPtr> blobs;
        const AllocOptions options{SIZE_32K, blobCount, media, {rank}, ALLOC_FORCE_BY_RANK};
        if (mgr->globalAllocator_->Alloc(options, blobs) != MMC_OK || blobs.empty()) {
            ADD_FAILURE() << "cannot allocate test blob for " << key;
            return nullptr;
        }
        const auto &blob = blobs.front();
        EXPECT_EQ(object->AddBlob(blob), MMC_OK);
        if (state == READABLE) {
            EXPECT_EQ(blob->UpdateState(MMC_WRITE_OK), MMC_OK);
        } else {
            blob->SetRewarmOrigin();
            EXPECT_EQ(blob->UpdateState(key, rank, 0, MMC_ALLOCATED_OK), MMC_OK);
            MmcMetaMetricManager::GetInstance().IncrementRewarmBytesCurrent(blob->Size(), rank);
        }
        return blob;
    }
    static Result ApplyDramRewarm(MmcMetaManagerPtr &mgr, const std::string &key, const MmcMemObjMetaPtr &object,
                                  const MmcMemBlobPtr &ssd, const MmcMemBlobPtr &dram)
    {
        MmcMemMetaDesc meta;
        std::unique_lock<std::mutex> guard(object->Mutex());
        return mgr->ApplyRewarm(key, object, ssd, ssd->GetDesc(), dram, {kPinRank, 0, MEDIA_SSD, MEDIA_DRAM}, meta,
                                false);
    }

    static void RunQueuedRewarm(MmcMetaManagerPtr &mgr, const std::string &key, const MmcMemObjMetaPtr &object)
    {
        constexpr uint32_t rank = 0U;
        const std::vector<std::string> keys{key};
        const std::vector<MmcMemObjMetaPtr> objects{object};
        std::vector<MmcMemMetaDesc> metas(keys.size());
        const RewarmGroupContext context{UINT32_MAX, 0, keys, objects, metas};
        mgr->RewarmRankGroup(rank, {0}, context, false);
    }
};
TestMmcMetaManager::TestMmcMetaManager() {}

void TestMmcMetaManager::SetUp() {}

void TestMmcMetaManager::TearDown() {}

static Result QueryKey(const MmcRef<MmcMetaManager> &metaMng, const std::string &key, uint64_t operateId,
                       MemObjQueryInfo &queryInfo)
{
    return metaMng->Query(key, operateId, 0, queryInfo);
}

TEST_F(TestMmcMetaManager, Init)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{100, 1000};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);
    ASSERT_TRUE(metaMng != nullptr);
    metaMng->Stop();
}

// Parallel metadata reconstruction should match the serial result.
TEST_F(TestMmcMetaManager, RebuildMetaParallelMatchesSerialResult)
{
    constexpr uint32_t shardCount = 16U;
    constexpr size_t keyCount = 8192U;
    constexpr uint64_t blobSize = 4096U;
    constexpr size_t sampleStep = 1024U;
    MmcRef<MmcMetaManager> metaMng =
        MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U, MmcMetaExtConfig{}, 0U, 100U, shardCount, MetaLruType::SHARDED_LRU);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.reserve(keyCount);
    for (size_t i = 0; i < keyCount; i++) {
        blobList.emplace_back("parallel_rebuild_key_" + std::to_string(i),
                              MmcMemBlobDesc{0, i * blobSize, blobSize, MEDIA_DRAM});
    }
    ASSERT_EQ(RebuildMeta(metaMng, blobList), MMC_OK);
    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(), keyCount);
    MmcMemObjMetaPtr objMeta;
    for (size_t i = 0; i < keyCount; i += sampleStep) {
        EXPECT_EQ(MetaContainer(metaMng)->Get("parallel_rebuild_key_" + std::to_string(i), objMeta), MMC_OK);
    }
    metaMng->Stop();
}

// Parallel reconstruction should merge replicas for the same key across media.
TEST_F(TestMmcMetaManager, RebuildMetaParallelDeduplicatesSameKeyAcrossMedia)
{
    constexpr uint32_t shardCount = 16U;
    constexpr size_t keyCount = 2000U;
    constexpr size_t blobsPerKey = 3U;
    constexpr uint64_t blobSize = 4096U;
    MmcRef<MmcMetaManager> metaMng =
        MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U, MmcMetaExtConfig{}, 0U, 100U, shardCount, MetaLruType::SHARDED_LRU);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.reserve(keyCount * blobsPerKey);
    for (size_t i = 0; i < keyCount; i++) {
        const std::string key = "dedup_rebuild_key_" + std::to_string(i);
        blobList.emplace_back(key, MmcMemBlobDesc{0, i * blobSize, blobSize, MEDIA_HBM});
        blobList.emplace_back(key, MmcMemBlobDesc{0, keyCount * blobSize + i * blobSize, blobSize, MEDIA_DRAM});
        blobList.emplace_back(key, MmcMemBlobDesc{0, keyCount * blobSize * 2U + i * blobSize, blobSize, MEDIA_SSD});
    }
    ASSERT_EQ(RebuildMeta(metaMng, blobList), MMC_OK);
    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(), keyCount);

    MmcMemObjMetaPtr objMeta;
    ASSERT_EQ(MetaContainer(metaMng)->Get("dedup_rebuild_key_0", objMeta), MMC_OK);
    EXPECT_EQ(objMeta->GetBlobs(nullptr).size(), blobsPerKey);
    metaMng->Stop();
}

// Small rebuild lists should bypass parallel dispatch.
TEST_F(TestMmcMetaManager, RebuildMetaSmallListUsesSerialPath)
{
    constexpr uint32_t shardCount = 16U;
    constexpr size_t keyCount = 100U;
    constexpr uint64_t blobSize = 4096U;
    MmcRef<MmcMetaManager> metaMng =
        MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U, MmcMetaExtConfig{}, 0U, 100U, shardCount, MetaLruType::SHARDED_LRU);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.reserve(keyCount);
    for (size_t i = 0; i < keyCount; i++) {
        blobList.emplace_back("serial_rebuild_key_" + std::to_string(i),
                              MmcMemBlobDesc{0, i * blobSize, blobSize, MEDIA_DRAM});
    }
    ASSERT_EQ(RebuildMeta(metaMng, blobList), MMC_OK);
    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(), keyCount);
    metaMng->Stop();
}

// A stopped pool should fall back to rebuilding on the calling thread.
TEST_F(TestMmcMetaManager, RebuildMetaFallsBackToCallerThreadWhenPoolStopped)
{
    constexpr uint32_t shardCount = 16U;
    constexpr size_t keyCount = 8192U;
    constexpr uint64_t blobSize = 4096U;
    MmcRef<MmcMetaManager> metaMng =
        MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U, MmcMetaExtConfig{}, 0U, 100U, shardCount, MetaLruType::SHARDED_LRU);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    ShardLruThreadPool(metaMng)->Destroy();

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.reserve(keyCount);
    for (size_t i = 0; i < keyCount; i++) {
        blobList.emplace_back("fallback_rebuild_key_" + std::to_string(i),
                              MmcMemBlobDesc{0, i * blobSize, blobSize, MEDIA_DRAM});
    }
    ASSERT_EQ(RebuildMeta(metaMng, blobList), MMC_OK);
    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(), keyCount);
    metaMng->Stop();
}

// A single Get on a pending DRAM rewarm must return MMC_TIMEOUT without publishing a descriptor or taking a read lease.
TEST_F(TestMmcMetaManager, SingleGetPendingRewarmTimeoutPreservesLeases)
{
    constexpr uint32_t blobRank = 0;
    constexpr uint32_t readerRank = 1;
    constexpr uint32_t writerRequest = 0;
    constexpr uint16_t highWatermark = 70;
    constexpr uint16_t lowWatermark = 60;
    constexpr uint64_t ssdGva = SIZE_32K;
    constexpr uint64_t dramGva = 2 * SIZE_32K;
    MmcMetaExtConfig config;
    config.pendingWaitTimeoutMs = 0;
    auto manager = MmcMakeRef<MmcMetaManager>(MMC_DATA_TTL_MS, highWatermark, lowWatermark, config);
    ASSERT_EQ(manager->Start(), MMC_OK);

    const std::string key = "single_get_pending_rewarm_timeout";
    auto object = MmcMakeRef<MmcMemObjMeta>();
    object->SetKey(key);
    auto ssd = MmcMakeRef<MmcMemBlob>(blobRank, ssdGva, SIZE_32K, MEDIA_SSD, READABLE, SIZE_32K);
    auto dram = MmcMakeRef<MmcMemBlob>(blobRank, dramGva, SIZE_32K, MEDIA_DRAM, ALLOCATED, SIZE_32K);
    ASSERT_EQ(dram->UpdateState(key, blobRank, writerRequest, MMC_ALLOCATED_OK), MMC_OK);
    ASSERT_EQ(object->AddBlob(ssd), MMC_OK);
    ASSERT_EQ(object->AddBlob(dram), MMC_OK);
    ASSERT_EQ(MetaContainer(manager)->Insert(object->Key(), object), MMC_OK);

    const uint64_t operateId = GenerateOperateId(readerRank);
    const uint32_t readerRequest = GetSequenceByOperateId(operateId);
    const auto ssdUseCount = ssd->UseCount();
    const auto dramUseCount = dram->UseCount();
    MmcMemMetaDesc result;
    EXPECT_EQ(manager->Get(key, operateId, nullptr, result), MMC_TIMEOUT);
    EXPECT_EQ(result.numBlobs_, 0U);
    EXPECT_TRUE(result.blobs_.empty());
    EXPECT_EQ(ssd->UseCount(), ssdUseCount);
    EXPECT_EQ(dram->UseCount(), dramUseCount);
    EXPECT_FALSE(ssd->HasLease(readerRank, readerRequest));
    EXPECT_FALSE(dram->HasLease(readerRank, readerRequest));
    EXPECT_TRUE(dram->HasLease(blobRank, writerRequest));
}

TEST_F(TestMmcMetaManager, PendingGetDoesNotDependOnRewarmWorkerAvailability)
{
    MmcMetaExtConfig extConfig;
    extConfig.pendingWaitTimeoutMs = 500U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U, extConfig);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    const std::string key = "pending_without_rewarm_worker";
    auto memObj = MmcMakeRef<MmcMemObjMeta>();
    auto pendingBlob = MmcMakeRef<MmcMemBlob>(0, 0x1000, SIZE_32K, MEDIA_DRAM, ALLOCATED, SIZE_32K);
    ASSERT_NE(memObj, nullptr);
    ASSERT_NE(pendingBlob, nullptr);
    ASSERT_EQ(memObj->AddBlob(pendingBlob), MMC_OK);
    ASSERT_EQ(MetaContainer(metaMng)->Insert(key, memObj), MMC_OK);

    std::promise<void> releaseWorkers;
    auto releaseFuture = releaseWorkers.get_future().share();
    std::atomic<size_t> startedWorkers{0};
    std::vector<std::future<void>> blockers;
    blockers.reserve(REWARM_POOL_BASE);
    for (size_t i = 0; i < REWARM_POOL_BASE; ++i) {
        blockers.push_back(RewarmThreadPool(metaMng)->Enqueue([&startedWorkers, releaseFuture]() {
            startedWorkers.fetch_add(1, std::memory_order_release);
            releaseFuture.wait();
        }));
    }

    const auto workersReadyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (startedWorkers.load(std::memory_order_acquire) != REWARM_POOL_BASE &&
           std::chrono::steady_clock::now() < workersReadyDeadline) {
        std::this_thread::yield();
    }
    if (startedWorkers.load(std::memory_order_acquire) != REWARM_POOL_BASE) {
        releaseWorkers.set_value();
        for (auto &blocker : blockers) {
            blocker.get();
        }
        metaMng->Stop();
        FAIL() << "rewarm pool did not start all workers";
    }

    std::thread completeRewarm([memObj, pendingBlob]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::lock_guard<std::mutex> guard(memObj->Mutex());
        pendingBlob->UpdateState(MMC_WRITE_OK);
        memObj->NotifyReadable();
    });

    std::vector<MmcMemMetaDesc> objMetas;
    auto getFuture = std::async(std::launch::async, [&]() { return metaMng->GetByRank({key}, 1U, objMetas); });
    const auto getStatus = getFuture.wait_for(std::chrono::milliseconds(200));

    // Always release the synthetic blockers before assertions so failures cannot hang teardown.
    releaseWorkers.set_value();
    for (auto &blocker : blockers) {
        blocker.get();
    }
    completeRewarm.join();

    EXPECT_EQ(getStatus, std::future_status::ready);
    EXPECT_EQ(getFuture.get(), MMC_OK);
    ASSERT_EQ(objMetas.size(), 1U);
    EXPECT_EQ(objMetas[0].numBlobs_, 1U);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, BatchAllocWithParentsRejectsMalformedPaths)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint8_t replicaCount = 1U;
    constexpr size_t duplicateKeyCount = 2U;

    auto proxy = MmcMakeRef<MmcMetaMgrProxy>(MetaNetServerPtr{});
    ASSERT_NE(proxy, nullptr);
    ASSERT_EQ(proxy->Start(defaultTtlMs, highWatermark, lowWatermark), MMC_OK);

    const std::vector<std::string> keys{"duplicated_k", "duplicated_k"};
    const std::vector<std::string> parents{"root_k"};
    const AllocOptions options(SIZE_32K, replicaCount, MEDIA_DRAM, {rank}, ALLOC_RANDOM);
    const std::vector<AllocOptions> allocOptions{options, options};
    BatchAllocWithParentsRequest request(keys, parents, allocOptions, 0, GenerateOperateId(rank), rank);
    BatchAllocResponse response;

    EXPECT_EQ(proxy->BatchAllocWithParents(request, response), MMC_INVALID_PARAM);
    ASSERT_EQ(response.results_.size(), duplicateKeyCount);
    EXPECT_EQ(response.results_[0], MMC_INVALID_PARAM);
    EXPECT_EQ(response.results_[1], MMC_INVALID_PARAM);
    EXPECT_EQ(response.blobs_.size(), duplicateKeyCount);
    EXPECT_TRUE(response.blobs_[0].empty());
    EXPECT_TRUE(response.blobs_[1].empty());

    size_t keyCount = 0;
    EXPECT_EQ(proxy->GetMetaManager()->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    proxy->Stop();
}

TEST_F(TestMmcMetaManager, PrefixTreeLifecycleTracksSuccessfulParentAwareAllocations)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t capacity = 1048576U;
    constexpr uint8_t replicaCount = 1U;
    constexpr size_t expectedNodeCount = 2U;
    constexpr size_t expectedRemainingNodeCount = 1U;
    const MmcLocation location{rank, MEDIA_DRAM};
    const AllocOptions options(SIZE_32K, replicaCount, MEDIA_DRAM, {rank}, ALLOC_RANDOM);
    const uint64_t parentOperateId = GenerateOperateId(rank);
    const uint64_t childOperateId = GenerateOperateId(rank);

    MmcMetaExtConfig extConfig;
    extConfig.prefixEvictionEnabled = true;
    auto manager = MmcMakeRef<MmcMetaManager>(defaultTtlMs, highWatermark, lowWatermark, extConfig);
    ASSERT_NE(manager, nullptr);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(manager->Mount(location, {baseGva, capacity}, mountedBlobs), MMC_OK);

    MmcMemMetaDesc parentMeta;
    ASSERT_EQ(manager->Alloc("A_k", options, parentOperateId, defaultTtlMs, parentMeta), MMC_OK);
    ASSERT_EQ(manager->RegisterPrefixPending("A_k", ""), MMC_OK);
    MmcMemMetaDesc childMeta;
    ASSERT_EQ(manager->Alloc("B_k", options, childOperateId, defaultTtlMs, childMeta), MMC_OK);
    ASSERT_EQ(manager->RegisterPrefixPending("B_k", "A_k"), MMC_OK);
    EXPECT_EQ(manager->GetPrefixTreeIndexStats().nodeCount, expectedNodeCount);

    ASSERT_EQ(manager->UpdateState("A_k", location, MMC_WRITE_OK, parentOperateId), MMC_OK);
    ASSERT_EQ(manager->UpdateState("B_k", location, MMC_WRITE_OK, childOperateId), MMC_OK);
    ASSERT_EQ(manager->Remove("B_k"), MMC_OK);
    EXPECT_EQ(manager->GetPrefixTreeIndexStats().nodeCount, expectedRemainingNodeCount);

    manager->Stop();
}

TEST_F(TestMmcMetaManager, DisabledPrefixEvictionSkipsIndexMaintenance)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t capacity = 1048576U;
    constexpr uint8_t replicaCount = 1U;
    const MmcLocation location{rank, MEDIA_DRAM};
    const AllocOptions options(SIZE_32K, replicaCount, MEDIA_DRAM, {rank}, ALLOC_RANDOM);
    const uint64_t operateId = GenerateOperateId(rank);

    auto manager = MmcMakeRef<MmcMetaManager>(defaultTtlMs, highWatermark, lowWatermark);
    ASSERT_NE(manager, nullptr);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(manager->Mount(location, {baseGva, capacity}, mountedBlobs), MMC_OK);

    MmcMemMetaDesc meta;
    ASSERT_EQ(manager->Alloc("A_k", options, operateId, defaultTtlMs, meta), MMC_OK);
    EXPECT_EQ(manager->RegisterPrefixPending("A_k", ""), MMC_OK);
    ASSERT_EQ(manager->UpdateState("A_k", location, MMC_WRITE_OK, operateId), MMC_OK);
    EXPECT_EQ(manager->GetPrefixTreeIndexStats().nodeCount, 0U);

    manager->Stop();
}

TEST_F(TestMmcMetaManager, CapacityExhaustionSynchronouslyReleasesPrefixLeafForAllocation)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t blobSize = 1024U * 1024U;
    constexpr size_t initialKeyCount = 4U;
    constexpr uint64_t capacity = blobSize * initialKeyCount;
    constexpr uint8_t replicaCount = 1U;
    const MmcLocation location{rank, MEDIA_HBM};
    const AllocOptions options(blobSize, replicaCount, MEDIA_HBM, {rank}, ALLOC_RANDOM);

    MmcMetaExtConfig extConfig;
    extConfig.prefixEvictionEnabled = true;
    auto manager = MmcMakeRef<MmcMetaManager>(defaultTtlMs, highWatermark, lowWatermark, extConfig);
    ASSERT_NE(manager, nullptr);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(manager->Mount(location, {baseGva, capacity}, mountedBlobs), MMC_OK);

    for (size_t index = 0; index < initialKeyCount; ++index) {
        const std::string key = "capacity_prefix_" + std::to_string(index);
        const uint64_t operateId = GenerateOperateId(rank);
        MmcMemMetaDesc meta;
        ASSERT_EQ(manager->Alloc(key, options, operateId, defaultTtlMs, meta), MMC_OK);
        ASSERT_EQ(manager->RegisterPrefixPending(key, ""), MMC_OK);
        ASSERT_EQ(manager->UpdateState(key, location, MMC_WRITE_OK, operateId), MMC_OK);
    }

    const uint64_t replacementOperateId = GenerateOperateId(rank);
    MmcMemMetaDesc replacementMeta;
    ASSERT_EQ(manager->Alloc("capacity_prefix_replacement", options, replacementOperateId, defaultTtlMs,
                             replacementMeta),
              MMC_OK);
    size_t keyCount = 0;
    ASSERT_EQ(manager->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, initialKeyCount);
    EXPECT_EQ(manager->GetPrefixTreeIndexStats().nodeCount, initialKeyCount - 1U);
    const CapacityEvictionStats capacityStats = manager->GetCapacityEvictionStats();
    EXPECT_EQ(capacityStats.attemptCount, 1U);
    EXPECT_EQ(capacityStats.prefixCandidatePopCount, 1U);
    EXPECT_EQ(capacityStats.prefixReleaseAttemptCount, 1U);
    EXPECT_EQ(capacityStats.prefixReleaseSuccessCount, 1U);

    manager->Stop();
}

TEST_F(TestMmcMetaManager, CapacityRecoveryUsesExhaustedRankInsteadOfAggregateMediaFreeSpace)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t fullRank = 0U;
    constexpr uint32_t freeRank = 1U;
    constexpr uint64_t fullRankBaseGva = 0x100000U;
    constexpr uint64_t freeRankBaseGva = 0x200000U;
    constexpr uint64_t blobSize = 1024U * 1024U;
    constexpr uint64_t freeRankCapacity = 4U * blobSize;
    constexpr uint8_t replicaCount = 1U;
    const MmcLocation fullLocation{fullRank, MEDIA_HBM};
    const MmcLocation freeLocation{freeRank, MEDIA_HBM};
    const AllocOptions options(blobSize, replicaCount, MEDIA_HBM, {fullRank}, ALLOC_FORCE_BY_RANK);

    MmcMetaExtConfig extConfig;
    extConfig.prefixEvictionEnabled = true;
    auto manager = MmcMakeRef<MmcMetaManager>(defaultTtlMs, highWatermark, lowWatermark, extConfig);
    ASSERT_NE(manager, nullptr);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(manager->Mount(fullLocation, {fullRankBaseGva, blobSize}, mountedBlobs), MMC_OK);
    ASSERT_EQ(manager->Mount(freeLocation, {freeRankBaseGva, freeRankCapacity}, mountedBlobs), MMC_OK);

    const uint64_t firstOperateId = GenerateOperateId(fullRank);
    MmcMemMetaDesc firstMeta;
    ASSERT_EQ(manager->Alloc("rank_local_old", options, firstOperateId, defaultTtlMs, firstMeta), MMC_OK);
    ASSERT_EQ(manager->RegisterPrefixPending("rank_local_old", ""), MMC_OK);
    ASSERT_EQ(manager->UpdateState("rank_local_old", fullLocation, MMC_WRITE_OK, firstOperateId), MMC_OK);
    ASSERT_GT(GlobalAllocator(manager)->GetFreeSpace(MEDIA_HBM), blobSize);
    EXPECT_EQ(GlobalAllocator(manager)->GetLocFreeSummary(fullLocation).first, 0U);

    const uint64_t replacementOperateId = GenerateOperateId(fullRank);
    MmcMemMetaDesc replacementMeta;
    ASSERT_EQ(manager->Alloc("rank_local_new", options, replacementOperateId, defaultTtlMs, replacementMeta), MMC_OK);
    ASSERT_EQ(replacementMeta.blobs_.size(), 1U);
    EXPECT_EQ(replacementMeta.blobs_.front().rank_, fullRank);
    EXPECT_EQ(GlobalAllocator(manager)->GetLocFreeSummary(freeLocation).first, freeRankCapacity);
    EXPECT_EQ(manager->GetCapacityEvictionStats().prefixReleaseSuccessCount, 1U);

    manager->Stop();
}

TEST_F(TestMmcMetaManager, WriteFailReleasesWriterLeaseAndCapacitySynchronously)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t capacity = 1024U * 1024U;
    constexpr uint8_t replicaCount = 1U;
    const std::string key = "failed_write";
    const MmcLocation location{rank, MEDIA_HBM};
    const AllocOptions options(capacity, replicaCount, MEDIA_HBM, {rank}, ALLOC_RANDOM);
    const uint64_t operateId = GenerateOperateId(rank);

    MmcMetaExtConfig extConfig;
    extConfig.prefixEvictionEnabled = true;
    auto manager = MmcMakeRef<MmcMetaManager>(defaultTtlMs, highWatermark, lowWatermark, extConfig);
    ASSERT_NE(manager, nullptr);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(manager->Mount(location, {baseGva, capacity}, mountedBlobs), MMC_OK);

    MmcMemMetaDesc meta;
    ASSERT_EQ(manager->Alloc(key, options, operateId, defaultTtlMs, meta), MMC_OK);
    ASSERT_EQ(manager->RegisterPrefixPending(key, ""), MMC_OK);
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(manager)->Get(key, object), MMC_OK);
    ASSERT_NE(object, nullptr);
    {
        std::lock_guard<std::mutex> guard(object->Mutex());
        const auto blobs = object->GetBlobs();
        ASSERT_EQ(blobs.size(), 1U);
        EXPECT_EQ(blobs.front()->State(), ALLOCATED);
        EXPECT_EQ(blobs.front()->UseCount(), 1U);
    }
    ASSERT_EQ(GlobalAllocator(manager)->GetFreeSpace(MEDIA_HBM), 0U);

    ASSERT_EQ(manager->UpdateState(key, location, MMC_WRITE_FAIL, operateId), MMC_OK);
    EXPECT_EQ(GlobalAllocator(manager)->GetFreeSpace(MEDIA_HBM), capacity);
    EXPECT_EQ(MetaContainer(manager)->Get(key, object), MMC_UNMATCHED_KEY);
    EXPECT_EQ(manager->GetPrefixTreeIndexStats().nodeCount, 0U);

    manager->Stop();
}

TEST_F(TestMmcMetaManager, PartialParentAwareBatchWriteFailImmediatelyReclaimsSuccessfulAllocation)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t capacity = 1024U * 1024U;
    constexpr uint8_t replicaCount = 1U;
    const MmcLocation location{rank, MEDIA_HBM};
    const uint64_t operateId = GenerateOperateId(rank);

    MmcMetaExtConfig extConfig;
    extConfig.prefixEvictionEnabled = true;
    auto proxy = MmcMakeRef<MmcMetaMgrProxy>(MetaNetServerPtr{});
    ASSERT_NE(proxy, nullptr);
    ASSERT_EQ(proxy->Start(defaultTtlMs, highWatermark, lowWatermark, extConfig), MMC_OK);
    auto manager = proxy->GetMetaManager();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(manager->Mount(location, {baseGva, capacity}, mountedBlobs), MMC_OK);

    const std::vector<std::string> keys{"partial_batch_first", "partial_batch_second"};
    const std::vector<std::string> parents{"", ""};
    const AllocOptions options(capacity, replicaCount, MEDIA_HBM, {rank}, ALLOC_FORCE_BY_RANK);
    BatchAllocWithParentsRequest allocRequest(keys, parents, {options, options}, 0, operateId, rank);
    BatchAllocResponse allocResponse;
    ASSERT_EQ(proxy->BatchAllocWithParents(allocRequest, allocResponse), MMC_OK);
    ASSERT_EQ(allocResponse.results_.size(), keys.size());
    ASSERT_EQ(allocResponse.results_[0], MMC_OK);
    ASSERT_NE(allocResponse.results_[1], MMC_OK);
    ASSERT_EQ(GlobalAllocator(manager)->GetFreeSpace(MEDIA_HBM), 0U);
    EXPECT_GT(manager->GetCapacityEvictionStats().activeWriteLeaseCount, 0U);

    BatchUpdateRequest updateRequest;
    updateRequest.keys_.push_back(keys[0]);
    updateRequest.ranks_.push_back(rank);
    updateRequest.mediaTypes_.push_back(MEDIA_HBM);
    updateRequest.actionResults_.push_back(MMC_WRITE_FAIL);
    updateRequest.operateIds_.push_back(operateId);
    BatchUpdateResponse updateResponse;
    ASSERT_EQ(proxy->BatchUpdateState(updateRequest, updateResponse), MMC_OK);
    ASSERT_EQ(updateResponse.results_.size(), 1U);
    EXPECT_EQ(updateResponse.results_[0], MMC_OK);
    EXPECT_EQ(GlobalAllocator(manager)->GetFreeSpace(MEDIA_HBM), capacity);
    EXPECT_EQ(manager->GetPrefixTreeIndexStats().nodeCount, 0U);

    proxy->Stop();
}

TEST_F(TestMmcMetaManager, BatchQuerySsdEvictionWakesPendingAndPreservesOtherKeys)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint64_t pendingTimeoutMs = 5000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t capacity = 1048576U;
    constexpr size_t evictedIndex = 0U;
    constexpr size_t rewarmedIndex = 1U;
    constexpr size_t readableIndex = 2U;
    constexpr uint8_t singleBlob = 1U;
    const auto pendingObservation = std::chrono::milliseconds(100);
    const auto completionLimit = std::chrono::seconds(1);
    MmcMetaExtConfig extConfig;
    extConfig.pendingWaitTimeoutMs = pendingTimeoutMs;
    auto proxy = MmcMakeRef<MmcMetaMgrProxy>(MetaNetServerPtr{});
    ASSERT_EQ(proxy->Start(defaultTtlMs, highWatermark, lowWatermark, extConfig), MMC_OK);
    auto mgr = proxy->GetMetaManager();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(mgr->Mount({{rank, MEDIA_DRAM}, {rank, MEDIA_SSD}}, {{baseGva, capacity}, {baseGva, capacity}},
                         mountedBlobs, StorageOptions{true}),
              MMC_OK);

    const std::vector<std::string> keys{"evicted_pending", "successful_pending", "readable_dram"};
    std::vector<MmcMemObjMetaPtr> objects(keys.size());
    for (auto &object : objects) {
        object = MmcMakeRef<MmcMemObjMeta>();
    }
    const auto source = AddRewarmTestBlob(mgr, keys[evictedIndex], objects[evictedIndex], MEDIA_SSD, READABLE);
    const auto evictedPending =
        AddRewarmTestBlob(mgr, keys[evictedIndex], objects[evictedIndex], MEDIA_DRAM, ALLOCATED);
    const auto successfulPending =
        AddRewarmTestBlob(mgr, keys[rewarmedIndex], objects[rewarmedIndex], MEDIA_DRAM, ALLOCATED);
    const auto readable = AddRewarmTestBlob(mgr, keys[readableIndex], objects[readableIndex], MEDIA_DRAM, READABLE);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(evictedPending, nullptr);
    ASSERT_NE(successfulPending, nullptr);
    ASSERT_NE(readable, nullptr);
    for (size_t index = 0; index < keys.size(); ++index) {
        ASSERT_EQ(MetaContainer(mgr)->Insert(keys[index], objects[index]), MMC_OK);
    }

    BatchQueryRequest request{keys, GenerateOperateId(rank), GET_KEY_INFO_FOR_LAYER_WISE};
    BatchQueryResponse response;
    std::promise<void> queryStarted;
    auto started = queryStarted.get_future();
    auto query = std::async(std::launch::async, [&]() {
        queryStarted.set_value();
        return proxy->BatchQuery(request, response);
    });
    started.wait();
    EXPECT_EQ(query.wait_for(pendingObservation), std::future_status::timeout);

    // The SSD deletion notification arrives after another request has created a pending DRAM blob.
    EXPECT_EQ(mgr->RemoveSsdBlob(keys[evictedIndex], rank), MMC_OK);
    const auto completionStart = std::chrono::steady_clock::now();
    RunQueuedRewarm(mgr, keys[evictedIndex], objects[evictedIndex]);
    {
        std::lock_guard<std::mutex> guard(objects[rewarmedIndex]->Mutex());
        EXPECT_EQ(successfulPending->UpdateState(keys[rewarmedIndex], rank, 0, MMC_WRITE_OK), MMC_OK);
        objects[rewarmedIndex]->NotifyReadable();
    }
    const auto queryStatus = query.wait_for(completionLimit);
    const auto completionElapsed = std::chrono::steady_clock::now() - completionStart;
    EXPECT_EQ(query.get(), MMC_OK);
    proxy->Stop();

    EXPECT_EQ(queryStatus, std::future_status::ready);
    EXPECT_LT(completionElapsed, completionLimit);
    EXPECT_EQ(objects[evictedIndex]->NumBlobs(), 0U);
    EXPECT_EQ(evictedPending->UseCount(), 0U);
    MmcMemObjMetaPtr removedObject;
    EXPECT_EQ(MetaContainer(mgr)->Get(keys[evictedIndex], removedObject), MMC_UNMATCHED_KEY);
    ASSERT_EQ(response.batchQueryInfos_.size(), keys.size());
    EXPECT_FALSE(response.batchQueryInfos_[evictedIndex].valid_);
    EXPECT_EQ(response.batchQueryInfos_[evictedIndex].numBlobs_, 0U);
    EXPECT_TRUE(response.batchQueryInfos_[evictedIndex].blobs_.empty());
    for (const auto index : {rewarmedIndex, readableIndex}) {
        const auto &info = response.batchQueryInfos_[index];
        EXPECT_TRUE(info.valid_);
        EXPECT_EQ(info.numBlobs_, singleBlob);
        ASSERT_EQ(info.blobs_.size(), singleBlob);
        EXPECT_EQ(info.blobs_.front().mediaType_, MEDIA_DRAM);
        EXPECT_EQ(info.blobs_.front().state_, READABLE);
        EXPECT_EQ(info.size_, SIZE_32K);
    }
    EXPECT_EQ(response.batchQueryInfos_[rewarmedIndex].blobs_.front().gva_, successfulPending->GetDesc().gva_);
    EXPECT_EQ(response.batchQueryInfos_[readableIndex].blobs_.front().gva_, readable->GetDesc().gva_);
    EXPECT_EQ(successfulPending->UseCount(), 0U);
    EXPECT_EQ(readable->UseCount(), 0U);
}

TEST_F(TestMmcMetaManager, QueuedRewarmSsdEvictionPreservesReadableDram)
{
    constexpr uint64_t defaultTtlMs = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint32_t rank = 0U;
    constexpr uint64_t baseGva = 0x100000U;
    constexpr uint64_t capacity = 1048576U;
    constexpr uint8_t singleBlob = 1U;
    auto mgr = MmcMakeRef<MmcMetaManager>(defaultTtlMs, highWatermark, lowWatermark);
    ASSERT_EQ(mgr->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mountedBlobs;
    ASSERT_EQ(mgr->Mount({{rank, MEDIA_DRAM}, {rank, MEDIA_SSD}}, {{baseGva, capacity}, {baseGva, capacity}},
                         mountedBlobs, StorageOptions{true}),
              MMC_OK);
    const std::string key = "ssd_evicted_dram_readable";
    auto object = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_NE(AddRewarmTestBlob(mgr, key, object, MEDIA_SSD, READABLE), nullptr);
    const auto readable = AddRewarmTestBlob(mgr, key, object, MEDIA_DRAM, READABLE);
    ASSERT_NE(readable, nullptr);
    ASSERT_EQ(MetaContainer(mgr)->Insert(key, object), MMC_OK);

    EXPECT_EQ(mgr->RemoveSsdBlob(key, rank), MMC_OK);
    RunQueuedRewarm(mgr, key, object);
    MemObjQueryInfo info;
    EXPECT_EQ(mgr->Query(key, GenerateOperateId(rank), GET_KEY_INFO_FOR_LAYER_WISE, info), MMC_OK);
    mgr->Stop();
    EXPECT_TRUE(info.valid_);
    EXPECT_EQ(info.numBlobs_, singleBlob);
    ASSERT_EQ(info.blobs_.size(), singleBlob);
    EXPECT_EQ(info.blobs_.front(), readable->GetDesc());
}

TEST_F(TestMmcMetaManager, PendingPrefetchDoesNotAddDramReadLease)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    const std::string key = "pending_prefetch_without_read_lease";
    auto memObj = MmcMakeRef<MmcMemObjMeta>();
    auto pendingBlob = MmcMakeRef<MmcMemBlob>(0, 0x1000, SIZE_32K, MEDIA_DRAM, ALLOCATED, SIZE_32K);
    ASSERT_EQ(memObj->AddBlob(pendingBlob), MMC_OK);
    ASSERT_EQ(MetaContainer(metaMng)->Insert(key, memObj), MMC_OK);

    std::thread completeRewarm([memObj, pendingBlob]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::lock_guard<std::mutex> guard(memObj->Mutex());
        pendingBlob->UpdateState(MMC_WRITE_OK);
        memObj->NotifyReadable();
    });

    std::vector<MmcMemMetaDesc> objMetas;
    const auto ret = metaMng->GetByRank({key}, GenerateOperateId(UINT32_MAX), objMetas, {}, false);
    completeRewarm.join();
    EXPECT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMetas.size(), 1U);
    EXPECT_EQ(objMetas[0].numBlobs_, 1U);
    EXPECT_EQ(pendingBlob->UseCount(), 0U);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, AsyncPrefetchDoesNotWaitForPendingBlob)
{
    MmcMetaExtConfig extConfig;
    extConfig.pendingWaitTimeoutMs = 2000U;
    auto metaMng = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U, extConfig);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    const std::string key = "pending_async_prefetch";
    auto memObj = MmcMakeRef<MmcMemObjMeta>();
    auto pendingBlob = MmcMakeRef<MmcMemBlob>(0, 0x1000, SIZE_32K, MEDIA_DRAM, ALLOCATED, SIZE_32K);
    ASSERT_EQ(memObj->AddBlob(pendingBlob), MMC_OK);
    ASSERT_EQ(MetaContainer(metaMng)->Insert(key, memObj), MMC_OK);

    auto submitFuture = std::async(std::launch::async, [&]() { return metaMng->AsyncPrefetchKeys({key}); });
    const auto submitStatus = submitFuture.wait_for(std::chrono::milliseconds(500));
    {
        std::lock_guard<std::mutex> guard(memObj->Mutex());
        pendingBlob->UpdateState(MMC_WRITE_OK);
        memObj->NotifyReadable();
    }
    EXPECT_EQ(submitStatus, std::future_status::ready);
    EXPECT_EQ(submitFuture.get(), MMC_OK);
    EXPECT_EQ(pendingBlob->UseCount(), 0U);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, SsdAvailabilityFollowsStorageRegistration)
{
    MmcLocation loc{3U, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{100U, SIZE_32K};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    EXPECT_FALSE(metaMng->IsSsdAvailable(loc.rank_));

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    std::vector<MmcLocation> locs{loc};
    std::vector<MmcLocalMemlInitInfo> locInfos{locInfo};
    ASSERT_EQ(metaMng->Mount(locs, locInfos, blobMap, StorageOptions{true}), MMC_OK);
    EXPECT_TRUE(metaMng->IsSsdAvailable(loc.rank_));
    EXPECT_EQ(metaMng->IsSsdMetadataSeparated(), false);

    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK);
    EXPECT_FALSE(metaMng->IsSsdAvailable(loc.rank_));
}

TEST_F(TestMmcMetaManager, StorageSeparationIsResolvedBySuccessfulStorageMount)
{
    constexpr uint64_t defaultTtl = 2000;
    constexpr uint16_t highWatermark = 70;
    constexpr uint16_t lowWatermark = 60;
    constexpr uint32_t firstRank = 3;
    constexpr uint64_t memoryGva = 4096;
    for (bool separated : {false, true}) {
        auto manager = MmcMakeRef<MmcMetaManager>(defaultTtl, highWatermark, lowWatermark);
        ASSERT_EQ(manager->Start(), MMC_OK);
        std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
        std::vector<MmcLocation> locations{{firstRank, MEDIA_DRAM}};
        std::vector<MmcLocalMemlInitInfo> infos{{memoryGva, SIZE_32K}};
        ASSERT_EQ(manager->Mount({}, {}, blobs, StorageOptions{true, separated}), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(false), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(true), MMC_OK);
        EXPECT_FALSE(manager->IsSsdMetadataSeparated());
        ASSERT_EQ(manager->Mount(locations, infos, blobs, StorageOptions{false, separated}), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(false), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(true), MMC_OK);
        EXPECT_EQ(manager->Mount(locations, {}, blobs, StorageOptions{true, separated}), MMC_INVALID_PARAM);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(false), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(true), MMC_OK);
        MmcMemBlobDesc rebuildingBlob;
        rebuildingBlob.rank_ = firstRank;
        rebuildingBlob.mediaType_ = MEDIA_DRAM;
        rebuildingBlob.gva_ = memoryGva;
        rebuildingBlob.size_ = memoryGva;
        blobs.emplace_back("failed-storage-registration", rebuildingBlob);
        // The already-started memory allocator rejects a rebuild batch.
        EXPECT_EQ(manager->Mount(locations, infos, blobs, StorageOptions{true, separated}), MMC_ERROR);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(false), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(true), MMC_OK);
        EXPECT_FALSE(manager->IsSsdAvailable(firstRank));
        blobs.clear();
        ASSERT_EQ(manager->Mount(locations, infos, blobs, StorageOptions{true, separated}), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(!separated), MMC_INVALID_PARAM);
        EXPECT_EQ(manager->IsSsdMetadataSeparated(), separated);
        ASSERT_EQ(manager->Mount(locations, infos, blobs, StorageOptions{true, separated}), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(separated), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(!separated), MMC_INVALID_PARAM);
        EXPECT_EQ(manager->IsSsdMetadataSeparated(), separated);
        ASSERT_EQ(manager->Unmount(locations.front()), MMC_OK);
        EXPECT_EQ(manager->ValidateSsdMetadataSeparation(!separated), MMC_INVALID_PARAM);
        EXPECT_EQ(manager->IsSsdMetadataSeparated(), separated);
        manager->Stop();
    }
}

// Simulate conflicting mounts passing BmRegister prechecks after the first storage rank chose separate mode.
// Expect MMC_INVALID_PARAM, full rollback including SSD metadata, zero keys and unchanged separate mode.
TEST_F(TestMmcMetaManager, ConflictingSeparationModeRollbackCleansAllBlobs)
{
    constexpr uint32_t firstRank = 3;
    constexpr uint32_t secondRank = 4;
    constexpr uint64_t firstGva = 4096;
    constexpr uint64_t secondGva = 8192;
    auto manager = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(manager->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    std::vector<MmcLocation> firstLocs{{firstRank, MEDIA_DRAM}};
    std::vector<MmcLocalMemlInitInfo> firstInfos{{firstGva, SIZE_32K}};
    ASSERT_EQ(manager->Mount(firstLocs, firstInfos, blobs, StorageOptions{true, true}), MMC_OK);
    EXPECT_TRUE(manager->IsSsdAvailable(firstRank));
    EXPECT_TRUE(manager->IsSsdMetadataSeparated());

    MmcMemBlobDesc dramDesc;
    dramDesc.rank_ = secondRank;
    dramDesc.mediaType_ = MEDIA_DRAM;
    dramDesc.gva_ = secondGva;
    dramDesc.size_ = SIZE_32K;
    dramDesc.allocSize_ = SIZE_32K;
    dramDesc.state_ = READABLE;
    blobs.emplace_back("conflicting_mode_dram_blob", dramDesc);
    MmcMemBlobDesc ssdDesc;
    ssdDesc.rank_ = secondRank;
    ssdDesc.mediaType_ = MEDIA_SSD;
    ssdDesc.gva_ = 0;
    ssdDesc.size_ = SIZE_32K;
    ssdDesc.allocSize_ = 0;
    ssdDesc.state_ = READABLE;
    blobs.emplace_back("conflicting_mode_ssd_blob", ssdDesc);
    std::vector<MmcLocation> secondLocs{{secondRank, MEDIA_DRAM}};
    std::vector<MmcLocalMemlInitInfo> secondInfos{{secondGva, SIZE_32K}};
    EXPECT_EQ(manager->Mount(secondLocs, secondInfos, blobs, StorageOptions{true, false}), MMC_INVALID_PARAM);

    MmcMemObjMetaPtr objMeta;
    EXPECT_NE(MetaContainer(manager)->Get("conflicting_mode_ssd_blob", objMeta), MMC_OK);
    EXPECT_NE(MetaContainer(manager)->Get("conflicting_mode_dram_blob", objMeta), MMC_OK);
    size_t keyCount = 1; // Start nonzero to verify rollback returns to zero.
    EXPECT_EQ(manager->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    EXPECT_FALSE(manager->IsSsdAvailable(secondRank));
    EXPECT_EQ(manager->ValidateSsdMetadataSeparation(false), MMC_INVALID_PARAM);
    EXPECT_EQ(manager->ValidateSsdMetadataSeparation(true), MMC_OK);

    ASSERT_EQ(manager->Unmount(firstLocs.front()), MMC_OK);
    manager->Stop();
}

// Mount with blobs but no locations should return MMC_INVALID_PARAM without rebuild or side effects.
TEST_F(TestMmcMetaManager, MountEmptyLocsWithBlobsIsRejected)
{
    constexpr uint32_t orphanRank = 5;
    constexpr uint64_t gva = 4096;
    auto manager = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(manager->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    MmcMemBlobDesc desc;
    desc.rank_ = orphanRank;
    desc.mediaType_ = MEDIA_DRAM;
    desc.gva_ = gva;
    desc.size_ = SIZE_32K;
    desc.allocSize_ = SIZE_32K;
    desc.state_ = READABLE;
    blobs.emplace_back("orphan_blob_without_allocator", desc);

    EXPECT_EQ(manager->Mount({}, {}, blobs, StorageOptions{}), MMC_INVALID_PARAM);
    size_t keyCount = 1; // Start nonzero to verify rejection inserted nothing.
    EXPECT_EQ(manager->GetKeyCount(keyCount), MMC_OK);
    EXPECT_EQ(keyCount, 0U);
    EXPECT_FALSE(manager->IsSsdAvailable(orphanRank));
    manager->Stop();
}

TEST_F(TestMmcMetaManager, FileRouteReturnsOwnersSlot)
{
    constexpr uint32_t ownerRank = 9;
    constexpr uint8_t readerSlot = 1;
    constexpr uint8_t ownerSlot = MAX_LOCAL_FILE_SLOT;
    auto manager = MmcMakeRef<MmcMetaManager>(2000, 70, 60);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    const MmcLocation location{ownerRank, MEDIA_DRAM};
    ASSERT_EQ(manager->Mount({location}, {{4096, SIZE_32K}}, blobs, StorageOptions{true, false, ownerSlot}), MMC_OK);
    uint8_t slot = 0;
    EXPECT_FALSE(manager->SelectDirectStorage(ownerRank, 0, slot));
    EXPECT_TRUE(manager->SelectDirectStorage(ownerRank, readerSlot, slot));
    EXPECT_EQ(slot, ownerSlot);
    EXPECT_TRUE(manager->IsSsdAvailable(ownerRank));
    ASSERT_EQ(manager->Unmount(location), MMC_OK);
    EXPECT_FALSE(manager->IsSsdAvailable(ownerRank));
    EXPECT_FALSE(manager->SelectDirectStorage(ownerRank, readerSlot, slot));
    manager->Stop();
}

TEST_F(TestMmcMetaManager, DeferredReadRevalidatesSsdAfterDramEviction)
{
    constexpr uint32_t owner = 0;
    constexpr uint8_t readerSlot = 1;
    constexpr uint8_t ownerSlot = MAX_LOCAL_FILE_SLOT;
    constexpr uint64_t gva = 4096;
    const std::string key = "deferred_read_after_dram_eviction";
    const auto operateId = GenerateOperateId(owner);
    auto manager = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(manager->Start(), MMC_OK);
    manager->SetMetaNetServer(MmcMakeRef<MetaNetServer>(nullptr));
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobs;
    ASSERT_EQ(manager->Mount({{owner, MEDIA_DRAM}}, {{gva, SIZE_32K}}, blobs, StorageOptions{true, false, ownerSlot}),
              MMC_OK);

    auto object = MmcMakeRef<MmcMemObjMeta>();
    auto dram = MmcMakeRef<MmcMemBlob>(owner, gva, SIZE_32K, MEDIA_DRAM, READABLE, SIZE_32K);
    auto ssd = MmcMakeRef<MmcMemBlob>(owner, 0, SIZE_32K, MEDIA_SSD, READABLE, 0);
    ASSERT_EQ(object->AddBlob(ssd), MMC_OK);

    MmcMemMetaDesc meta;
    meta.FillFrom(object, dram);
    AttachDeferredRead(manager, key, operateId, object, meta, MEDIA_DRAM, readerSlot);
    EXPECT_TRUE(meta.ssdRouteUnavailable);
    EXPECT_TRUE(meta.blobs_.empty());

    meta.FillFrom(object, dram);
    AttachDeferredRead(manager, key, operateId, object, meta, MEDIA_HBM, readerSlot);
    const auto seq = GetSequenceByOperateId(operateId);
    ASSERT_EQ(meta.blobs_.size(), 1U);
    EXPECT_EQ(meta.blobs_.front().mediaType_, MEDIA_SSD);
    EXPECT_EQ(meta.fileSlot, ownerSlot);
    EXPECT_TRUE(ssd->HasLease(owner, seq));
    EXPECT_EQ(ssd->UpdateState(key, owner, seq, MMC_READ_FINISH), MMC_OK);
    manager->Stop();
}

TEST_F(TestMmcMetaManager, GetRandomStorageRankUsesStorageRegistration)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictThresholdHigh = 70U;
    constexpr uint16_t evictThresholdLow = 60U;
    constexpr uint32_t requestRank = 3U;
    constexpr uint32_t anotherStorageRank = 5U;
    constexpr uint32_t allocatorOnlyRank = 7U;
    constexpr uint32_t unregisteredRank = 1U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictThresholdHigh, evictThresholdLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    MmcLocalMemlInitInfo locInfo{100U, 1000U};
    MmcLocation requestLoc{requestRank, MEDIA_DRAM};
    MmcLocation anotherStorageLoc{anotherStorageRank, MEDIA_DRAM};
    MmcLocation allocatorOnlyLoc{allocatorOnlyRank, MEDIA_DRAM};
    uint32_t storageRank = UINT32_MAX;
    EXPECT_EQ(metaMng->GetRandomStorageRank(unregisteredRank, storageRank), MMC_INVALID_PARAM);
    EXPECT_EQ(metaMng->GetRandomStorageRank(unregisteredRank, storageRank), MMC_INVALID_PARAM);

    std::vector<MmcLocation> allocatorOnlyLocs{allocatorOnlyLoc};
    std::vector<MmcLocalMemlInitInfo> allocatorOnlyInfos{locInfo};
    ASSERT_EQ(metaMng->Mount(allocatorOnlyLocs, allocatorOnlyInfos, blobMap, StorageOptions{}), MMC_OK);
    EXPECT_EQ(metaMng->GetRandomStorageRank(allocatorOnlyRank, storageRank), MMC_INVALID_PARAM);

    std::vector<MmcLocation> requestLocs{requestLoc};
    std::vector<MmcLocalMemlInitInfo> requestInfos{locInfo};
    ASSERT_EQ(metaMng->Mount(requestLocs, requestInfos, blobMap, StorageOptions{true, true}), MMC_OK);
    storageRank = UINT32_MAX;
    ASSERT_EQ(metaMng->GetRandomStorageRank(requestRank, storageRank), MMC_OK);
    EXPECT_EQ(storageRank, requestRank);

    storageRank = UINT32_MAX;
    ASSERT_EQ(metaMng->GetRandomStorageRank(allocatorOnlyRank, storageRank), MMC_OK);
    EXPECT_EQ(storageRank, requestRank);

    std::vector<MmcLocation> anotherStorageLocs{anotherStorageLoc};
    std::vector<MmcLocalMemlInitInfo> anotherStorageInfos{locInfo};
    ASSERT_EQ(metaMng->Mount(anotherStorageLocs, anotherStorageInfos, blobMap, StorageOptions{true, true}), MMC_OK);
    storageRank = UINT32_MAX;
    ASSERT_EQ(metaMng->GetRandomStorageRank(anotherStorageRank, storageRank), MMC_OK);
    EXPECT_EQ(storageRank, anotherStorageRank);

    ASSERT_EQ(metaMng->Unmount(requestLoc), MMC_OK);
    storageRank = UINT32_MAX;
    ASSERT_EQ(metaMng->GetRandomStorageRank(unregisteredRank, storageRank), MMC_OK);
    EXPECT_EQ(storageRank, anotherStorageRank);

    ASSERT_EQ(metaMng->Unmount(anotherStorageLoc), MMC_OK);
    storageRank = UINT32_MAX;
    EXPECT_EQ(metaMng->GetRandomStorageRank(unregisteredRank, storageRank), MMC_SSD_NOT_AVAILABLE);
    EXPECT_EQ(storageRank, UINT32_MAX);
    ASSERT_EQ(metaMng->Unmount(allocatorOnlyLoc), MMC_OK);
}

TEST_F(TestMmcMetaManager, AllocAndFree)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0}; // blobSize, numBlobs, mediaType, preferredRank, flags
    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("test_string", allocReq, 1, 0, objMeta);
    ASSERT_TRUE(ret == MMC_OK);
    ASSERT_TRUE(objMeta.NumBlobs() == 1);
    ASSERT_TRUE(objMeta.Size() == SIZE_32K);

    metaMng->UpdateState("test_string", loc, MMC_WRITE_OK, 1);

    ret = metaMng->Remove("test_string");
    ASSERT_TRUE(ret == MMC_OK);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, AllocUsesPerRequestLeaseTtl)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};

    const uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMetaDefault;
    ASSERT_EQ(metaMng->Alloc("lease_default", allocReq, 1, 0, objMetaDefault), MMC_OK);
    ASSERT_EQ(objMetaDefault.NumBlobs(), 1U);
    const uint64_t timeoutDefault = objMetaDefault.blobs_[0].leaseTimeoutTtlMs_;

    constexpr uint64_t perRequestLeaseTtl = 5000;
    MmcMemMetaDesc objMetaCustom;
    ASSERT_EQ(metaMng->Alloc("lease_custom", allocReq, 1, perRequestLeaseTtl, objMetaCustom), MMC_OK);
    ASSERT_EQ(objMetaCustom.NumBlobs(), 1U);
    const uint64_t timeoutCustom = objMetaCustom.blobs_[0].leaseTimeoutTtlMs_;

    // Per-request leaseTtlMs (5000) must yield a later lease timeout than the default
    // (2000). The two grants happen back-to-back, so the grant-time gap is negligible
    // and (timeoutCustom - timeoutDefault) reflects the 5000 vs 2000 difference.
    EXPECT_GT(timeoutCustom, timeoutDefault);
    EXPECT_GE(timeoutCustom - timeoutDefault, perRequestLeaseTtl - defaultTtl);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, AllocAndFreeMulti)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};

    uint64_t defaultTtl = 200;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    uint16_t numKeys = 10U;
    std::vector<std::string> keys;
    std::vector<MmcMemMetaDesc> memMetaObjs;
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    Result ret;
    for (int i = 0; i < numKeys; ++i) {
        MmcMemMetaDesc objMeta;
        string key = "testKey" + std::to_string(i);
        ret = metaMng->Alloc(key, allocReq, 1, 0, objMeta);
        memMetaObjs.push_back(objMeta);
        keys.push_back(key);
    }
    ASSERT_TRUE(ret == MMC_OK);
    ASSERT_TRUE(memMetaObjs[0].NumBlobs() == 1);
    ASSERT_TRUE(memMetaObjs[0].Size() == SIZE_32K);

    for (int i = 0; i < numKeys; ++i) {
        ret = metaMng->Remove(keys[i]);
    }
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GetAndUpdate)
{
    // MmcMemPoolInitInfo poolInitInfo;
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    // poolInitInfo[loc] = locInfo;
    uint64_t defaultTtl = 200;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    uint16_t numKeys = 20U;
    std::vector<std::string> keys;
    std::vector<MmcMemMetaDesc> memMetaObjs;
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0}; // blobSize, numBlobs, mediaType, preferredRank, flags
    Result ret;
    for (int i = 0; i < numKeys; ++i) {
        MmcMemMetaDesc objMeta;
        string key = "testKey" + std::to_string(i);
        ret = metaMng->Alloc(key, allocReq, 1, 0, objMeta);
        memMetaObjs.push_back(objMeta);
        keys.push_back(key);
    }
    ASSERT_TRUE(ret == MMC_OK);
    ASSERT_TRUE(memMetaObjs[0].NumBlobs() == 1);
    ASSERT_TRUE(memMetaObjs[0].Size() == SIZE_32K);

    ret = metaMng->UpdateState(keys[2], loc, MMC_WRITE_OK, 1);
    ASSERT_TRUE(ret == MMC_OK);

    MmcMemMetaDesc objMeta2;
    ret = metaMng->Get(keys[2U], 1, nullptr, objMeta2);
    ASSERT_TRUE(ret == MMC_OK);
    std::vector<MmcMemBlobDesc> blobs = objMeta2.blobs_;
    ASSERT_TRUE(blobs.size() == 1);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, LRU)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 163840};
    uint64_t defaultTtl = 100;

    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    uint16_t numKeys = 8U;
    std::vector<std::string> keys;
    std::vector<MmcMemMetaDesc> memMetaObjs;
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0}; // blobSize, numBlobs, mediaType, preferredRank, flags
    Result ret;
    Result writeRet;

    std::vector<MmcMemMetaDesc> objMetas;
    for (int i = 0; i < numKeys; ++i) {
        MmcMemMetaDesc objMeta;
        string key = "testKey" + std::to_string(i);
        MetaNetServerPtr server;
        metaMng->CheckAndEvict(MEDIA_DRAM, SIZE_32K);
        usleep(1000 * 500);
        ret = metaMng->Alloc(key, allocReq, 1, 0, objMeta);
        ASSERT_TRUE(ret == MMC_OK);
        memMetaObjs.push_back(objMeta);
        keys.push_back(key);
        writeRet = metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1);
        ASSERT_TRUE(writeRet == MMC_OK);
        objMetas.push_back(objMeta);
    }

    ASSERT_TRUE(metaMng->ExistKey(keys[0]) == MMC_UNMATCHED_KEY);
    ASSERT_TRUE(metaMng->ExistKey(keys[numKeys - 1]) == MMC_OK);
    ASSERT_TRUE(memMetaObjs[numKeys - 1].Size() == SIZE_32K);

    for (int i = 0; i < numKeys; ++i) {
        ret = metaMng->Remove(keys[i]);
    }
    ASSERT_TRUE(metaMng->ExistKey(keys[0]) == MMC_UNMATCHED_KEY);
    ASSERT_TRUE(metaMng->ExistKey(keys[numKeys - 1]) == MMC_UNMATCHED_KEY);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, DefragEvictReleasesConsecutiveColdKeys)
{
    // 场景：k0 用 256K 大块、其余 59 个用 32K 顺序分配，抬升分配器 maxAlignedSize 为 256K
    // （即碎片判断的可用块阈值）；再每隔 3 个释放 1 个（k1/k4/.../k58 共 20 个），
    // 产生互不相邻的 32K 空洞，低于可用块阈值而计为碎片。剩余 40 key，LRU 尾部 20% = 8 个冷 key
    // （k0/k2/k3/k5/k6/k8/k9/k11），地址连续被空洞串联成同一窗口。
    // 5% 释放下限 = 2，选中窗口内所有连续冷 key 整体释放（8 个），非冷 key 不受影响
    constexpr int kTotalKeys = 60;
    constexpr int kHoleStart = 1; // 从 k1 开始每隔 3 个挖一个空洞
    constexpr int kHoleInterval = 3;
    // 容量按总分配量精确收紧，避免尾部大块空闲稀释碎片浪费率
    constexpr uint64_t kBigBlobSize = SIZE_32K * 8;
    constexpr uint64_t kDramCapacity = kBigBlobSize + (kTotalKeys - 1) * SIZE_32K;
    constexpr auto kWaitTimeout = std::chrono::seconds(5);
    constexpr uint64_t leaseTtlMs = 2000;

    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, kDramCapacity};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(leaseTtlMs, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap, false);

    std::vector<std::string> keys;
    keys.reserve(kTotalKeys);
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    for (int i = 0; i < kTotalKeys; ++i) {
        std::string key = "defragKey" + std::to_string(i);
        allocReq.blobSize_ = (i == 0) ? kBigBlobSize : SIZE_32K;
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1), MMC_OK);
        keys.push_back(key);
    }
    for (int i = kHoleStart; i < kTotalKeys; i += kHoleInterval) {
        ASSERT_EQ(metaMng->Remove(keys[i]), MMC_OK);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(leaseTtlMs));
    metaMng->DefragEvict();

    // 先等碎片整理主任务结束（此时释放任务已全部投递到线程池）
    const auto idleDeadline = std::chrono::steady_clock::now() + kWaitTimeout;
    while (!DefragIdle(metaMng) && std::chrono::steady_clock::now() < idleDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(DefragIdle(metaMng));

    // 再等异步释放生效：窗口内 8 个连续冷 key 全部释放（k0/k2/k3/k5/k6/k8/k9/k11）
    const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
    bool released = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (metaMng->ExistKey(keys[0]) != MMC_OK && metaMng->ExistKey(keys[2]) != MMC_OK &&
            metaMng->ExistKey(keys[3]) != MMC_OK && metaMng->ExistKey(keys[5]) != MMC_OK) {
            released = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(released);
    // 窗口内所有连续冷 key 均被释放
    EXPECT_EQ(metaMng->ExistKey(keys[3]), MMC_UNMATCHED_KEY);
    EXPECT_EQ(metaMng->ExistKey(keys[5]), MMC_UNMATCHED_KEY);
    // 非冷 key 不在选中窗口内，不受影响
    EXPECT_EQ(metaMng->ExistKey(keys[12]), MMC_OK);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, DefragEvictKeepsSsdBlobOfDualMediaKey)
{
    // 场景：碎片整理选中"DRAM + SSD 共存"的 key（Get 回温后的稳态）时仅释放 DRAM blob，
    // SSD 持久副本与其容器条目保留（等价 MOVE_DOWN 完成后的降级驻留状态）；
    // 仅持有 DRAM blob 的 key 照常整 key 删除（仅持选中介质时先容器 Erase 再释放）
    constexpr int kTotalKeys = 60;
    constexpr int kHoleStart = 1; // 从 k1 开始每隔 3 个挖一个空洞
    constexpr int kHoleInterval = 3;
    constexpr int kDualMediaIdx = 0; // k0 附加 SSD 副本，模拟回温后共存稳态
    constexpr int kDramOnlyIdx = 2;  // k2 仅 DRAM，被整 key 删除
    // k0 用 256K 大块抬升分配器 maxAlignedSize（可用块阈值），使 32K 空洞计为碎片；
    // 容量按总分配量精确收紧，避免尾部大块空闲稀释碎片浪费率
    constexpr uint64_t kBigBlobSize = SIZE_32K * 8;
    constexpr uint64_t kDramCapacity = kBigBlobSize + (kTotalKeys - 1) * SIZE_32K;
    constexpr auto kWaitTimeout = std::chrono::seconds(5);
    constexpr uint64_t leaseTtlMs = 2000;

    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, kDramCapacity};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(leaseTtlMs, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap, false);

    std::vector<std::string> keys;
    keys.reserve(kTotalKeys);
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    for (int i = 0; i < kTotalKeys; ++i) {
        std::string key = "defragSsdKey" + std::to_string(i);
        allocReq.blobSize_ = (i == kDualMediaIdx) ? kBigBlobSize : SIZE_32K;
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1), MMC_OK);
        keys.push_back(key);
    }
    for (int i = kHoleStart; i < kTotalKeys; i += kHoleInterval) {
        ASSERT_EQ(metaMng->Remove(keys[i]), MMC_OK);
    }

    // k0 附加 SSD 持久副本（gva=0 为 SSD blob 惯例）
    MmcMemObjMetaPtr dualMeta;
    ASSERT_EQ(MetaContainer(metaMng)->Get(keys[kDualMediaIdx], dualMeta), MMC_OK);
    {
        std::lock_guard<std::mutex> guard(dualMeta->Mutex());
        MmcMemBlobPtr ssdBlob = MmcMakeRef<MmcMemBlob>(0, 0, kBigBlobSize, MEDIA_SSD, READABLE, kBigBlobSize);
        ASSERT_NE(ssdBlob, nullptr);
        ASSERT_EQ(dualMeta->AddBlob(ssdBlob), MMC_OK);
    }
    const size_t lruCountBefore = MetaContainer(metaMng)->GetKeyCount(MEDIA_DRAM);
    ASSERT_EQ(lruCountBefore, static_cast<size_t>(kTotalKeys - kTotalKeys / kHoleInterval));

    std::this_thread::sleep_for(std::chrono::milliseconds(leaseTtlMs));
    metaMng->DefragEvict();

    // 先等碎片整理主任务结束（此时释放任务已全部投递到线程池）
    const auto idleDeadline = std::chrono::steady_clock::now() + kWaitTimeout;
    while (!DefragIdle(metaMng) && std::chrono::steady_clock::now() < idleDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(DefragIdle(metaMng));

    // 仅 DRAM 的冷 key（k2 等）被整 key 删除，此处以 k2 为代表等待删除生效
    const auto removeDeadline = std::chrono::steady_clock::now() + kWaitTimeout;
    bool k2Removed = false;
    while (std::chrono::steady_clock::now() < removeDeadline) {
        if (metaMng->ExistKey(keys[kDramOnlyIdx]) != MMC_OK) {
            k2Removed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(k2Removed);

    // k0 仅释放 DRAM blob：容器条目保留，最终只剩 SSD 持久副本
    const auto ssdOnlyDeadline = std::chrono::steady_clock::now() + kWaitTimeout;
    bool ssdOnly = false;
    while (std::chrono::steady_clock::now() < ssdOnlyDeadline) {
        MmcMemObjMetaPtr objMeta;
        if (MetaContainer(metaMng)->Get(keys[kDualMediaIdx], objMeta) == MMC_OK) {
            std::lock_guard<std::mutex> guard(objMeta->Mutex());
            const auto blobs = objMeta->GetBlobs();
            if (blobs.size() == 1 && static_cast<MediaType>(blobs[0]->Type()) == MEDIA_SSD) {
                ssdOnly = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(ssdOnly);

    // k0 已从 DRAM LRU 摘除（降级为 SSD 驻留，不在任何 LRU），窗口内其余 7 个仅 DRAM 冷 key 随容器删除
    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(MEDIA_DRAM), lruCountBefore - 8);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, DefragEvictSkipsWhenMaxContiguousFreeSufficient)
{
    // 场景：1.5G DRAM 容量仅分配 60 个 32K blob 并挖出 32K 空洞（多段空闲），
    // 但尾部空闲段约 1.5G，最大连续空闲块 ≥ 1000MB，大块 put 可直接满足，
    // 碎片判断跳过该 rank，原本会被优先释放的窗口内冷 key 均保留
    constexpr int kTotalKeys = 60;
    constexpr int kHoleStart = 1; // 从 k1 开始每隔 3 个挖一个空洞
    constexpr int kHoleInterval = 3;
    constexpr uint64_t kDramCapacity = 1500ULL * 1024 * 1024; // 1500MB，大于 1000MB 碎片判断阈值
    constexpr auto kWaitTimeout = std::chrono::seconds(5);
    constexpr uint64_t leaseTtlMs = 2000;

    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, kDramCapacity};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(leaseTtlMs, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap, false);

    std::vector<std::string> keys;
    keys.reserve(kTotalKeys);
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    for (int i = 0; i < kTotalKeys; ++i) {
        std::string key = "defragSkipKey" + std::to_string(i);
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1), MMC_OK);
        keys.push_back(key);
    }
    for (int i = kHoleStart; i < kTotalKeys; i += kHoleInterval) {
        ASSERT_EQ(metaMng->Remove(keys[i]), MMC_OK);
    }
    const size_t lruCountBefore = MetaContainer(metaMng)->GetKeyCount(MEDIA_DRAM);

    std::this_thread::sleep_for(std::chrono::milliseconds(leaseTtlMs));
    metaMng->DefragEvict();

    // 等碎片整理主任务结束后断言：最大连续空闲块 ≥ 1000MB，无 key 被释放
    const auto idleDeadline = std::chrono::steady_clock::now() + kWaitTimeout;
    while (!DefragIdle(metaMng) && std::chrono::steady_clock::now() < idleDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(DefragIdle(metaMng));

    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(MEDIA_DRAM), lruCountBefore);
    // 有碎片（最大连续空闲块 < 1000MB）时会被优先释放（gva 最低）的 k0 与 k2 均保留
    EXPECT_EQ(metaMng->ExistKey(keys[0]), MMC_OK);
    EXPECT_EQ(metaMng->ExistKey(keys[2]), MMC_OK);
    EXPECT_EQ(metaMng->ExistKey(keys[3]), MMC_OK);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, AllocAndExistKey)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("test_string", allocReq, 1, 0, objMeta);
    metaMng->UpdateState("test_string", loc, MMC_WRITE_OK, 1);
    ASSERT_TRUE(ret == MMC_OK);
    ASSERT_TRUE(objMeta.NumBlobs() == 1);
    ASSERT_TRUE(objMeta.Size() == SIZE_32K);

    ASSERT_TRUE(metaMng->ExistKey("test_string") == MMC_OK);
    ASSERT_TRUE(metaMng->ExistKey("another_test_string") == MMC_UNMATCHED_KEY);
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, AllocAndBatchExistKey)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    uint16_t numKeys = 5U;
    std::vector<std::string> keys;
    std::vector<MmcMemMetaDesc> memMetaObjs;
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0}; // blobSize, numBlobs, mediaType, preferredRank, flags
    Result ret = MMC_ERROR;
    for (uint16_t i = 0U; i < numKeys; ++i) {
        MmcMemMetaDesc objMeta;
        string key = "testKey_" + std::to_string(i);
        ret = metaMng->Alloc(key, allocReq, 1, 0, objMeta);
        memMetaObjs.push_back(objMeta);
        keys.push_back(key);
        metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1);
    }
    ASSERT_TRUE(ret == MMC_OK);
    ASSERT_TRUE(memMetaObjs[0].NumBlobs() == 1);
    ASSERT_TRUE(memMetaObjs[0].Size() == SIZE_32K);

    std::vector<std::string> allExistKeys;
    std::vector<std::string> partExistKeys;
    std::vector<std::string> allNotExistKeys;

    auto GetKeys = [](uint16_t start, uint16_t end, std::vector<std::string> &keys) {
        for (uint16_t i = start; i < end; ++i) {
            string key = "testKey_" + std::to_string(i);
            keys.push_back(key);
        }
    };
    GetKeys(0U, 5U, allExistKeys);
    GetKeys(2U, 7U, partExistKeys);
    GetKeys(5U, 10U, allNotExistKeys);

    auto CheckReturn = [&metaMng](const std::vector<std::string> &keys, const std::vector<Result> &targetResults) {
        std::vector<Result> results;
        for (auto &key : keys) {
            results.push_back(metaMng->ExistKey(key));
        }
        ASSERT_TRUE(results.size() == targetResults.size());
        for (size_t i = 0; i < results.size(); ++i) {
            ASSERT_TRUE(targetResults[i] == results[i]);
        }
    };
    CheckReturn(allExistKeys, std::vector<Result>(5, MMC_OK));
    CheckReturn(partExistKeys, {MMC_OK, MMC_OK, MMC_OK, MMC_UNMATCHED_KEY, MMC_UNMATCHED_KEY});
    CheckReturn(allNotExistKeys, std::vector<Result>(5, MMC_UNMATCHED_KEY));
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, BatchExist)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    for (uint16_t i = 0U; i < 5U; ++i) {
        string key = "batchExistKey_" + std::to_string(i);
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
        metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1);
    }

    std::vector<std::string> allExistKeys;
    std::vector<std::string> partExistKeys;
    for (uint16_t i = 0U; i < 5U; ++i) {
        allExistKeys.push_back("batchExistKey_" + std::to_string(i));
    }
    partExistKeys.push_back("batchExistKey_2");
    partExistKeys.push_back("batchExistKey_3");
    partExistKeys.push_back("missingKey_0");

    std::vector<Result> allExistResults;
    ASSERT_EQ(metaMng->BatchExist(allExistKeys, allExistResults), MMC_OK);
    ASSERT_TRUE(allExistResults == std::vector<Result>(allExistKeys.size(), MMC_OK));

    constexpr size_t partUnmatchedIdx = 2;
    std::vector<Result> partResults;
    ASSERT_EQ(metaMng->BatchExist(partExistKeys, partResults), MMC_OK);
    ASSERT_EQ(partResults.size(), 3U);
    EXPECT_EQ(partResults[0], MMC_OK);
    EXPECT_EQ(partResults[1], MMC_OK);
    EXPECT_EQ(partResults[partUnmatchedIdx], MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// Promoting hits should change the coldest key and report misses per key.
TEST_F(TestMmcMetaManager, BatchPromote)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    for (uint16_t i = 0U; i < 5U; ++i) {
        string key = "batchPromoteKey_" + std::to_string(i);
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
        metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1);
    }

    // The oldest insertion key0 starts at the tail.
    auto tailBefore = MetaContainer(metaMng)->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(tailBefore.size(), 1U);
    EXPECT_EQ(tailBefore[0], "batchPromoteKey_0");

    // After promoting key0 and key2 expect key1 at the tail and MMC_OK for hits.
    std::vector<Result> promoteResults;
    EXPECT_EQ(metaMng->BatchPromote({"batchPromoteKey_0", "batchPromoteKey_2"}, promoteResults), MMC_OK);
    ASSERT_EQ(promoteResults.size(), 2U);
    EXPECT_EQ(promoteResults[0], MMC_OK);
    EXPECT_EQ(promoteResults[1], MMC_OK);
    auto tailAfter = MetaContainer(metaMng)->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(tailAfter.size(), 1U);
    EXPECT_EQ(tailAfter[0], "batchPromoteKey_1");

    // Skip missing keys with overall MMC_OK and individual MMC_UNMATCHED_KEY.
    EXPECT_EQ(metaMng->BatchPromote({"missingKey_0"}, promoteResults), MMC_OK);
    ASSERT_EQ(promoteResults.size(), 1U);
    EXPECT_EQ(promoteResults[0], MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, Remove)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("testKey", allocReq, 1, 0, objMeta);
    ASSERT_TRUE(ret == MMC_OK);

    // std::this_thread::sleep_for(std::chrono::milliseconds(3000));

    ret = metaMng->Remove("testKey");
    ASSERT_TRUE(ret == MMC_OK);

    ret = metaMng->Remove("nonexistentKey");
    ASSERT_TRUE(ret == MMC_UNMATCHED_KEY);

    ret = metaMng->Alloc("testKey2", allocReq, 1, 0, objMeta);
    ASSERT_TRUE(ret == MMC_OK);
    ret = metaMng->Remove("testKey2");
    ASSERT_TRUE(ret == MMC_OK);
    metaMng->Stop();
}

// GetByRank hits must still promote key0 to the head and make key1 coldest after batching.
// Detect missed promotion when ClassifyAndGroupMetaKeys switches from individual to batch promotion.
TEST_F(TestMmcMetaManager, GetByRankPromotesHitKeys)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    for (uint16_t i = 0U; i < 3U; ++i) {
        string key = "getByRankKey_" + std::to_string(i);
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
        metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1);
    }

    // The oldest insertion key0 starts at the tail.
    auto tailBefore = MetaContainer(metaMng)->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(tailBefore.size(), 1U);
    EXPECT_EQ(tailBefore[0], "getByRankKey_0");

    // Hit only key0 on both sides of the 512-key boundary with misses between. Expect key1 coldest
    // to cover segmented ClassifyAndGroupMetaKeys calls to PromoteEntries.
    constexpr size_t batchSize = 512;
    std::vector<std::string> keys(batchSize + 1, "missing");
    keys.front() = keys.back() = "getByRankKey_0";
    std::vector<MmcMemMetaDesc> objMetas;
    ASSERT_EQ(metaMng->GetByRank(keys, 1U, objMetas, {}, false), MMC_OK);
    ASSERT_EQ(objMetas.size(), keys.size());
    EXPECT_EQ(objMetas.front().numBlobs_, 1U);
    EXPECT_EQ(objMetas[batchSize - 1].numBlobs_, 0U);
    EXPECT_EQ(objMetas.back().numBlobs_, 1U);

    auto tailAfter = MetaContainer(metaMng)->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(tailAfter.size(), 1U);
    EXPECT_EQ(tailAfter[0], "getByRankKey_1");

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, Get_NotAllBlobsReady)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("test_key", allocReq, 1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);

    MmcMemMetaDesc resultMeta;
    ret = metaMng->Get("test_key", 1, nullptr, resultMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(resultMeta.NumBlobs(), 0);

    metaMng->Remove("test_key");
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, Alloc_ThresholdEviction)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 96 * 1024};
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(loc, locInfo, blobMap);

    std::vector<std::string> keys = {"key1", "key2"};
    for (const auto &key : keys) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        Result ret = metaMng->Alloc(key, allocReq, 1, 0, objMeta);
        ASSERT_EQ(ret, MMC_OK);
        metaMng->UpdateState(key, loc, MMC_WRITE_OK, 1);
    }

    MmcMemMetaDesc temp;
    metaMng->Get("key2", 1, nullptr, temp);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc newObjMeta;
    Result ret = metaMng->Alloc("key3", allocReq, 1, 0, newObjMeta);
    ASSERT_EQ(ret, MMC_OK);

    ASSERT_EQ(metaMng->ExistKey("key1"), MMC_OK);
    ASSERT_EQ(metaMng->ExistKey("key2"), MMC_OK);

    metaMng->Remove("key2");
    metaMng->Remove("key3");
    metaMng->Stop();
}

// EvictCallBackFunction uses MoveDown(srcMediaType) — when no SSD is mounted,
// GetFreeSpace(MEDIA_SSD)=0, callback returns REMOVE, key is deleted from metaMap
TEST_F(TestMmcMetaManager, EvictCallback_NoSsd_GoesToRemove)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 96 * 1024};
    uint64_t operateId = 1;

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::vector<std::string> keys = {"evict_key1", "evict_key2", "evict_key3"};
    for (size_t i = 0; i < keys.size(); ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        uint64_t operateId = 1;
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(keys[i], allocReq, operateId, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState(keys[i], dramLoc, MMC_WRITE_OK, operateId), MMC_OK);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(defaultTtl));
    // 访问 key2 使其成为 MRU，确保 key0 是 LRU 末端
    MmcMemMetaDesc temp;
    uint32_t keyId = 2;
    metaMng->Get(keys[keyId], operateId, nullptr, temp);

    // 触发 DRAM 淘汰：MoveDown(MEDIA_DRAM)=MEDIA_SSD，GetFreeSpace(SSD)=0
    // → 回调返回 REMOVE → EvictOneLeastRecentlyUsed 从 metaMap 删除 key
    metaMng->CheckAndEvict(MEDIA_DRAM, SIZE_32K);
    usleep(500000UL); // 等待异步淘汰完成

    EXPECT_EQ(metaMng->ExistKey(keys[0]), MMC_UNMATCHED_KEY);
    EXPECT_EQ(metaMng->ExistKey(keys[keyId]), MMC_OK);

    metaMng->Stop();
}

// When the only copy is in the draining rank, the water level phase-out protection active read lease can be eliminated after reading.
TEST_F(TestMmcMetaManager, WatermarkEvictsSoleReplicaOnDrainingRankAfterLeaseEnds)
{
    constexpr uint32_t rank = 0;
    constexpr uint64_t writeId = 1;
    constexpr uint64_t readId = 2;
    constexpr uint64_t leaseTtlMs = 60000;
    const MmcLocation loc{rank, MEDIA_DRAM};
    const std::string key = "cold-draining";
    for (auto lruType : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, 90U, 80U, MmcMetaExtConfig{}, 0, 0,
                                                  MMC_DEFAULT_META_LRU_SHARD_COUNT, lruType);
        ASSERT_EQ(manager->Start(), MMC_OK);
        std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
        ASSERT_EQ(manager->Mount(loc, {0, 4 * SIZE_32K}, blobMap), MMC_OK);
        MmcMemMetaDesc desc;
        ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {rank}, ALLOC_FORCE_BY_RANK}, writeId, 0, desc),
                  MMC_OK);
        ASSERT_EQ(manager->UpdateState(key, loc, MMC_WRITE_OK, writeId), MMC_OK);
        ASSERT_EQ(GlobalAllocator(manager)->TryStartDraining({rank}), std::vector<uint32_t>{rank});

        ASSERT_EQ(manager->UpdateState(key, loc, MMC_READ_START, readId), MMC_OK);
        EvictLeastRecentlyUsedDramOnce(manager);
        EXPECT_EQ(manager->ExistKey(key), MMC_OK);

        ASSERT_EQ(manager->UpdateState(key, loc, MMC_READ_FINISH, readId), MMC_OK);
        EvictLeastRecentlyUsedDramOnce(manager);
        EXPECT_EQ(manager->ExistKey(key), MMC_UNMATCHED_KEY);
        manager->Stop();
    }
}

// Neither HBM-only nor already-removing DRAM can satisfy a DRAM eviction.
TEST_F(TestMmcMetaManager, EvictCallbackSkipsAbsentAndRemovingSource)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    for (auto media : {MEDIA_HBM, MEDIA_DRAM}) {
        auto obj = MmcMakeRef<MmcMemObjMeta>();
        const auto state = media == MEDIA_DRAM ? REMOVING : READABLE;
        std::unique_lock<std::mutex> guard(obj->Mutex());
        ASSERT_EQ(obj->AddBlob(MmcMakeRef<MmcMemBlob>(kPinRank, 0, SIZE_32K, media, state, SIZE_32K)), MMC_OK);
        guard.unlock();
        EXPECT_EQ(EvictObject(mgr, "no_source", obj, MEDIA_DRAM), EvictResult::FAIL);
    }
    mgr->Stop();
}

// Abandoned writes remain reclaimable after their leases expire.
TEST_F(TestMmcMetaManager, EvictCallback_AllocatedOnlyExpiredLease_GoesToRemove)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 96 * 1024};
    uint64_t defaultTtl = 200;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);
    uint64_t operateId = 1;
    constexpr size_t survivingKeyIdx = 2;

    std::vector<std::string> keys = {"alloc_only_key1", "alloc_only_key2", "alloc_only_key3"};
    for (size_t i = 0; i < keys.size(); ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(keys[i], allocReq, operateId, 0, objMeta), MMC_OK);
        // Intentionally skip UpdateState(WRITE_OK) so blobs stay in ALLOCATED state
    }

    ASSERT_EQ(metaMng->UpdateState(keys[survivingKeyIdx], dramLoc, MMC_WRITE_OK, operateId), MMC_OK);
    std::this_thread::sleep_for(std::chrono::milliseconds(defaultTtl));
    metaMng->CheckAndEvict(MEDIA_DRAM, SIZE_32K);
    usleep(500000UL); // wait for async eviction to finish

    MmcMemObjMetaPtr remainingMeta;
    EXPECT_EQ(MetaContainer(metaMng)->Get(keys[0], remainingMeta), MMC_UNMATCHED_KEY);
    EXPECT_EQ(MetaContainer(metaMng)->Get(keys[1], remainingMeta), MMC_UNMATCHED_KEY);
    EXPECT_EQ(metaMng->ExistKey(keys[survivingKeyIdx]), MMC_OK);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, EvictCallback_ReleasesCompletedWriteLease)
{
    constexpr uint64_t leaseTtlMs = 5000;
    constexpr uint16_t highWatermark = 70;
    constexpr uint16_t lowWatermark = 50;
    const MmcLocation dramLoc{0, MEDIA_DRAM};
    const uint64_t operateId = 1;
    const std::string key = "active_write_key";
    for (auto lruType : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, highWatermark, lowWatermark, MmcMetaExtConfig{}, 0, 0,
                                                  MMC_DEFAULT_META_LRU_SHARD_COUNT, lruType);
        ASSERT_EQ(manager->Start(), MMC_OK);
        std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
        ASSERT_EQ(manager->Mount(dramLoc, {0, SIZE_32K}, blobMap), MMC_OK);
        MmcMemMetaDesc descriptor;
        ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, 0}, operateId, 0, descriptor), MMC_OK);
        auto &container = MetaContainer(manager);
        auto evict = [&manager](const std::string_view &candidate, const MmcMemObjMetaPtr &object, MediaType media) {
            return EvictObject(manager, std::string(candidate), object, media);
        };
        EXPECT_EQ(container->EvictDefragTargets({key}, evict, MEDIA_DRAM), 0U);
        MmcMemObjMetaPtr object;
        ASSERT_EQ(container->Get(key, object), MMC_OK);
        ASSERT_EQ(object->GetBlobs().size(), 1U);
        EXPECT_EQ(object->GetBlobs()[0]->State(), ALLOCATED);
        EXPECT_EQ(object->GetBlobs()[0]->UseCount(), 1U);
        EXPECT_GT(object->GetBlobs()[0]->LeaseTimeoutTtlMs(), 0U);
        ASSERT_EQ(manager->UpdateState(key, dramLoc, MMC_WRITE_OK, operateId), MMC_OK);
        EXPECT_EQ(object->GetBlobs()[0]->UseCount(), 0U);
        EXPECT_EQ(object->GetBlobs()[0]->LeaseTimeoutTtlMs(), 0U);
        EXPECT_EQ(container->EvictDefragTargets({key}, evict, MEDIA_DRAM), 1U);
        EXPECT_EQ(container->Get(key, object), MMC_UNMATCHED_KEY);
        manager->Stop();
    }
}

TEST_F(TestMmcMetaManager, EvictCallback_ReleasesCompletedReadLease)
{
    constexpr uint64_t leaseTtlMs = 5000;
    constexpr uint16_t highWatermark = 70;
    constexpr uint16_t lowWatermark = 50;
    const MmcLocation dramLoc{0, MEDIA_DRAM};
    const uint64_t operateId = 1;
    const std::string key = "active_read_key";
    for (auto lruType : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, highWatermark, lowWatermark, MmcMetaExtConfig{}, 0, 0,
                                                  MMC_DEFAULT_META_LRU_SHARD_COUNT, lruType);
        ASSERT_EQ(manager->Start(), MMC_OK);
        std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
        ASSERT_EQ(manager->Mount(dramLoc, {0, SIZE_32K}, blobMap), MMC_OK);
        MmcMemMetaDesc descriptor;
        ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, 0}, operateId, 0, descriptor), MMC_OK);
        auto &container = MetaContainer(manager);
        auto evict = [&manager](const std::string_view &candidate, const MmcMemObjMetaPtr &object, MediaType media) {
            return EvictObject(manager, std::string(candidate), object, media);
        };
        ASSERT_EQ(manager->UpdateState(key, dramLoc, MMC_WRITE_OK, operateId), MMC_OK);
        const uint64_t readOperateId = 2;
        ASSERT_EQ(manager->UpdateState(key, dramLoc, MMC_READ_START, readOperateId), MMC_OK);
        EXPECT_EQ(container->EvictDefragTargets({key}, evict, MEDIA_DRAM), 0U);
        MmcMemObjMetaPtr object;
        ASSERT_EQ(container->Get(key, object), MMC_OK);
        ASSERT_EQ(object->GetBlobs().size(), 1U);
        EXPECT_EQ(object->GetBlobs()[0]->State(), READABLE);
        EXPECT_EQ(object->GetBlobs()[0]->UseCount(), 1U);
        EXPECT_GT(object->GetBlobs()[0]->LeaseTimeoutTtlMs(), 0U);
        ASSERT_EQ(manager->UpdateState(key, dramLoc, MMC_READ_FINISH, readOperateId), MMC_OK);
        EXPECT_EQ(object->GetBlobs()[0]->UseCount(), 0U);
        EXPECT_EQ(object->GetBlobs()[0]->LeaseTimeoutTtlMs(), 0U);
        EXPECT_EQ(container->EvictDefragTargets({key}, evict, MEDIA_DRAM), 1U);
        EXPECT_EQ(container->Get(key, object), MMC_UNMATCHED_KEY);
        manager->Stop();
    }
}

TEST_F(TestMmcMetaManager, AllocRejectsInvalidWriteLeaseBeforePublishing)
{
    constexpr uint64_t leaseTtlMs = 5000;
    constexpr uint16_t highWatermark = 70;
    constexpr uint16_t lowWatermark = 50;
    auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, highWatermark, lowWatermark);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(manager->Mount({0, MEDIA_DRAM}, {0, SIZE_32K}, blobMap), MMC_OK);
    const std::string key = "invalid_write_lease";
    MmcMemMetaDesc descriptor;
    EXPECT_EQ(
        manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, 0}, 1, std::numeric_limits<uint64_t>::max(), descriptor),
        MMC_INVALID_PARAM);
    MmcMemObjMetaPtr object;
    EXPECT_EQ(MetaContainer(manager)->Get(key, object), MMC_UNMATCHED_KEY);
    EXPECT_EQ(GlobalAllocator(manager)->GetFreeSpace(MEDIA_DRAM), SIZE_32K);
    ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, 0}, 1, 0, descriptor), MMC_OK);
    ASSERT_EQ(manager->UpdateState(key, {0, MEDIA_DRAM}, MMC_WRITE_OK, 1), MMC_OK);
    manager->Stop();
}

// MoveDown is independent of blobs_ iteration order — verify with SSD Mount + Start/Stop
TEST_F(TestMmcMetaManager, EvictCallback_MoveDownIndependentOfBlobOrder)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 96 * 1024};
    MmcLocation ssdLoc{0, MEDIA_SSD};
    MmcLocalMemlInitInfo ssdInfo{0, 16 * 1024}; // SSD 空间不足一个 32K blob

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    metaMng->Start();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);
    metaMng->Mount(ssdLoc, ssdInfo, blobMap);

    std::vector<std::string> keys = {"order_key1", "order_key2", "order_key3"};
    for (size_t i = 0; i < keys.size(); ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(keys[i], allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState(keys[i], dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(defaultTtl));
    MmcMemMetaDesc temp;
    metaMng->Get(keys[2U], 1, nullptr, temp);

    // SSD 空间不足(32KB allocated = 32KB capacity) → 回调返回 REMOVE
    // 验证 srcMediaType 由调用方传入，而非依赖 blobs_ 迭代顺序
    metaMng->CheckAndEvict(MEDIA_DRAM, SIZE_32K);
    usleep(500000UL);

    EXPECT_EQ(metaMng->ExistKey(keys[0]), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// RewarmBlob stub compile verification — construct + Start/Stop works
TEST_F(TestMmcMetaManager, RewarmBlob_StubCompiles)
{
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_NE(metaMng, nullptr);
    metaMng->Start();
    // RewarmBlob is a reserved interface, current stub returns MMC_ERROR
    metaMng->Stop();
}

// DRAM→SSD eviction delegates SSD I/O to LocalService via RPC
// EvictCallBackFunction → MoveBlob → CopyBlob uses metaNetServer_ RPC instead of direct ubsIo
// Without MetaNetServer, MoveBlob/CopyBlob fails and falls back to Remove
TEST_F(TestMmcMetaManager, EvictCallback_SsdEvictionDelegatesViaRpc)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 96 * 1024};
    MmcLocation ssdLoc{0, MEDIA_SSD};
    MmcLocalMemlInitInfo ssdInfo{0, 64 * 1024}; // SSD 足以容纳一个 32K blob

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);
    metaMng->Mount(ssdLoc, ssdInfo, blobMap);

    std::vector<std::string> keys = {"rpc_key1", "rpc_key2", "rpc_key3"};
    for (size_t i = 0; i < keys.size(); ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc(keys[i], allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState(keys[i], dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(defaultTtl));
    // 访问 key2 使其成为 MRU
    MmcMemMetaDesc temp;
    metaMng->Get(keys[2U], 1, nullptr, temp);

    // 触发 DRAM 淘汰: MoveDown(MEDIA_DRAM)=MEDIA_SSD, SSD 有空闲空间
    // MoveBlob → CopyBlob attempts RPC (metaNetServer_ is null)
    // → CopyBlob fails → Free SSD + Remove key
    metaMng->CheckAndEvict(MEDIA_DRAM, SIZE_32K);
    usleep(500000UL);

    // 由于没有 MetaNetServer (RPC 不可用)，淘汰的 key 会被 Remove
    EXPECT_EQ(metaMng->ExistKey(keys[0]), MMC_UNMATCHED_KEY);
    // key2 未被淘汰（MRU）
    EXPECT_EQ(metaMng->ExistKey(keys[2]), MMC_OK);

    metaMng->Stop();
}

// MetaManager no longer holds ubsIoProxy_ — SSD I/O (Exist/Put/Get/Delete)
// is delegated to LocalService via metaNetServer_ RPC
TEST_F(TestMmcMetaManager, MountSsdAndDram_NoUbsIoProxy)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 96 * 1024};
    MmcLocation ssdLoc{0, MEDIA_SSD};
    MmcLocalMemlInitInfo ssdInfo{0, 1024 * 1024 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_NE(metaMng, nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);
    metaMng->Mount(ssdLoc, ssdInfo, blobMap);

    // MetaManager no longer holds ubsIoProxy_; SSD I/O is delegated via RPC to LocalService

    // 验证 GetAllSegmentInfo 返回包含 SSD 段
    nlohmann::json segments = metaMng->GetAllSegmentInfo();
    EXPECT_TRUE(segments.is_array());
    EXPECT_GE(segments.size(), 2u); // DRAM + SSD

    metaMng->Stop();
}

// Multi-media Remove — key with HBM + DRAM, Remove individually
// Verify: each media allocator capacity freed independently, no interference
TEST_F(TestMmcMetaManager, RemoveMixedMedia_FreesAllAllocators)
{
    MmcLocation hbmLoc{0, MEDIA_HBM};
    MmcLocalMemlInitInfo hbmInfo{0, 128U * 1024U};
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128U * 1024U};

    uint64_t defaultTtl = 2000U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(hbmLoc, hbmInfo, blobMap);
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    // HBM 上直接分配一个 key
    std::string key = "mixed_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_HBM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, hbmLoc, MMC_WRITE_OK, 1), MMC_OK);

    // 记录 Remove 前各介质使用量
    auto getUsed = [&](const std::string &medium) -> uint64_t {
        for (const auto &s : metaMng->GetAllSegmentInfo()) {
            if (s["medium"] == medium)
                return s["allocatedSize"];
        }
        return 0;
    };
    EXPECT_GT(getUsed("HBM"), 0u);

    // Remove key (DetachBlobs+FinalizeBlobs 异步执行，需等待 threadPool)
    ASSERT_EQ(metaMng->Remove(key), MMC_OK);
    usleep(100000U);

    // 验证 HBM 用量归零
    EXPECT_EQ(getUsed("HBM"), 0u) << "HBM should be freed after Remove";

    metaMng->Stop();
}

// DRAM-only key Remove — key has only DRAM blob (no SSD), execute Remove
// Verify: SsdPreFree callback no-ops for non-SSD blobs, DRAM capacity freed normally
TEST_F(TestMmcMetaManager, DramOnlyRemove_SsdPreFreeNoop)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "dram_only";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    auto segs = metaMng->GetAllSegmentInfo();
    uint64_t dramUsed = 0;
    for (const auto &s : segs) {
        if (s["medium"] == "DRAM")
            dramUsed = s["allocatedSize"];
    }
    EXPECT_GT(dramUsed, 0u);

    ASSERT_EQ(metaMng->Remove(key), MMC_OK);
    usleep(100000U);

    segs = metaMng->GetAllSegmentInfo();
    for (const auto &s : segs) {
        if (s["medium"] == "DRAM")
            EXPECT_EQ(s["allocatedSize"], 0u);
    }

    metaMng->Stop();
}

// KEEP_SSD flag Remove — key with DRAM + SSD blobs
// Verify: only memory tier freed, SSD blob meta kept in container, no SsdPreFree (no SSD data delete RPC)
TEST_F(TestMmcMetaManager, KeepSsdRemove_FreesMemoryOnlyKeepsSsdMeta)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "keep_ssd_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->AddSsdBlob(key, MmcMemBlobDesc{0, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);

    // Spy overrides SsdPreFree handler (Stop clears it, so no manual restoration is needed).
    std::atomic<uint32_t> spyCount{0};
    MmcMemBlob::ssdPreFreeHandler_ = [&spyCount](const std::string &key, const MmcMemBlobDesc &desc) {
        (void)key;
        (void)desc;
        spyCount.fetch_add(1, std::memory_order_relaxed);
    };

    auto getDramUsed = [&metaMng]() -> uint64_t {
        for (const auto &s : metaMng->GetAllSegmentInfo()) {
            if (s["medium"] == "DRAM")
                return s["allocatedSize"];
        }
        return 0;
    };
    EXPECT_GT(getDramUsed(), 0u);

    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_KEEP_SSD), MMC_OK);
    usleep(100000U);

    // Memory released without triggering SSD pre-free.
    EXPECT_EQ(getDramUsed(), 0u) << "DRAM should be freed after KEEP_SSD Remove";
    EXPECT_EQ(spyCount.load(), 0u) << "SsdPreFree must not be triggered with KEEP_SSD flag";

    // Key and SSD blob metadata remain in the container; ordinary deletion succeeds and triggers one SsdPreFree.
    ASSERT_EQ(metaMng->Remove(key), MMC_OK);
    usleep(100000U);
    EXPECT_EQ(spyCount.load(), 1u) << "follow-up full Remove should free SSD blob via SsdPreFree";

    metaMng->Stop();
}

// Control: default Remove for a key with DRAM + SSD blobs.
// Verify: full remove frees all tiers and triggers SsdPreFree once
TEST_F(TestMmcMetaManager, RemoveDefault_DramSsdKey_TriggersSsdPreFree)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "full_remove_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->AddSsdBlob(key, MmcMemBlobDesc{0, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);

    std::atomic<uint32_t> spyCount{0};
    MmcMemBlob::ssdPreFreeHandler_ = [&spyCount](const std::string &key, const MmcMemBlobDesc &desc) {
        (void)key;
        (void)desc;
        spyCount.fetch_add(1, std::memory_order_relaxed);
    };

    ASSERT_EQ(metaMng->Remove(key), MMC_OK);
    usleep(100000U);

    EXPECT_EQ(spyCount.load(), 1u) << "default Remove should free SSD blob via SsdPreFree";
    EXPECT_EQ(metaMng->Remove(key), MMC_UNMATCHED_KEY) << "key should be fully removed from container";

    metaMng->Stop();
}

// KEEP_SSD flag Remove — key has no SSD blob
// Verify: degrades to full remove, key erased, no SsdPreFree
TEST_F(TestMmcMetaManager, KeepSsdRemove_NoSsdBlob_DegradesToFullRemove)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "no_ssd_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    std::atomic<uint32_t> spyCount{0};
    MmcMemBlob::ssdPreFreeHandler_ = [&spyCount](const std::string &key, const MmcMemBlobDesc &desc) {
        (void)key;
        (void)desc;
        spyCount.fetch_add(1, std::memory_order_relaxed);
    };

    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_KEEP_SSD), MMC_OK);
    usleep(100000U);

    auto getDramUsed = [&metaMng]() -> uint64_t {
        for (const auto &s : metaMng->GetAllSegmentInfo()) {
            if (s["medium"] == "DRAM")
                return s["allocatedSize"];
        }
        return 0;
    };
    EXPECT_EQ(getDramUsed(), 0u) << "DRAM should be freed after degraded full Remove";
    EXPECT_EQ(spyCount.load(), 0u) << "no SSD blob exists, SsdPreFree never triggered";
    EXPECT_EQ(metaMng->Remove(key), MMC_UNMATCHED_KEY) << "key should be fully removed";

    metaMng->Stop();
}

// LAZY flag Remove — key with DRAM blob only
// Verify: lazy remove only marks the key, memory is not freed until a real eviction/removal happens
TEST_F(TestMmcMetaManager, LazyRemove_DramKey_MarksLazyWithoutErasing)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "lazy_remove_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    auto getDramUsed = [&metaMng]() -> uint64_t {
        for (const auto &s : metaMng->GetAllSegmentInfo()) {
            if (s["medium"] == "DRAM")
                return s["allocatedSize"];
        }
        return 0;
    };

    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_LAZY), MMC_OK);
    usleep(100000U);

    // Lazy deletion only marks: key remains in container and DRAM usage is unchanged.
    EXPECT_GT(getDramUsed(), 0u) << "lazy remove must not free memory immediately";
    EXPECT_EQ(metaMng->Remove(key), MMC_OK) << "lazy key must still be present for follow-up full remove";
    usleep(100000U);

    EXPECT_EQ(getDramUsed(), 0u) << "DRAM should be freed after follow-up full remove";
    EXPECT_EQ(metaMng->Remove(key), MMC_UNMATCHED_KEY) << "key should be fully removed";

    metaMng->Stop();
}

// LAZY flag Remove — key already parked as SSD-only (via KEEP_SSD)
// Verify: degrades to full remove so the SSD-only key cannot leak forever; SSD blob freed via SsdPreFree
TEST_F(TestMmcMetaManager, LazyRemove_SsdOnlyKey_DegradesToFullRemove)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "lazy_remove_ssd_only_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->AddSsdBlob(key, MmcMemBlobDesc{0, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);

    // First park as SSD-only with KEEP_SSD: outside memory LRU, unreachable by natural eviction.
    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_KEEP_SSD), MMC_OK);
    usleep(100000U);

    std::atomic<uint32_t> spyCount{0};
    MmcMemBlob::ssdPreFreeHandler_ = [&spyCount](const std::string &key, const MmcMemBlobDesc &desc) {
        (void)key;
        (void)desc;
        spyCount.fetch_add(1, std::memory_order_relaxed);
    };

    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_LAZY), MMC_OK);
    usleep(100000U);

    EXPECT_EQ(spyCount.load(), 1u) << "degraded lazy remove should free SSD blob via SsdPreFree";
    EXPECT_EQ(metaMng->Remove(key), MMC_UNMATCHED_KEY) << "key should be fully removed";

    metaMng->Stop();
}

// Combined LAZY and KEEP_SSD should use ordinary lazy deletion and eviction for memory entries.
// Mark first and keep memory accessible. Later release this tier while retaining an existing SSD replica.
TEST_F(TestMmcMetaManager, RemoveBothFlags_DramSsdKey_MarksLazyAndKeepsSsd)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "both_flags_dram_ssd_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->AddSsdBlob(key, MmcMemBlobDesc{0, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);

    std::atomic<uint32_t> spyCount{0};
    MmcMemBlob::ssdPreFreeHandler_ = [&spyCount](const std::string &key, const MmcMemBlobDesc &desc) {
        (void)key;
        (void)desc;
        spyCount.fetch_add(1, std::memory_order_relaxed);
    };

    auto getDramUsed = [&metaMng]() -> uint64_t {
        for (const auto &s : metaMng->GetAllSegmentInfo()) {
            if (s["medium"] == "DRAM")
                return s["allocatedSize"];
        }
        return 0;
    };
    EXPECT_GT(getDramUsed(), 0u);

    MmcMetaManager::RemoveOutcome outcome = MmcMetaManager::RemoveOutcome::kMarkedLazy;
    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD, &outcome), MMC_OK);
    usleep(100000U);

    // Lazy deletion marks priority eviction only; memory is not freed immediately, and the SSD replica is not deleted.
    EXPECT_EQ(outcome, MmcMetaManager::RemoveOutcome::kMarkedLazy);
    EXPECT_GT(getDramUsed(), 0u) << "lazy remove must not free DRAM immediately";
    EXPECT_EQ(spyCount.load(), 0u) << "SsdPreFree must not be triggered by the remove request";
    MmcMemObjMetaPtr markedMeta;
    ASSERT_EQ(TestMmcMetaManager::MetaContainer(metaMng)->Get(key, markedMeta), MMC_OK);

    // Trigger ordinary eviction manually and verify memory release and existing SSD retention.
    TestMmcMetaManager::EvictLeastRecentlyUsedDramOnce(metaMng);
    usleep(100000U);

    EXPECT_EQ(getDramUsed(), 0u) << "DRAM should be freed by eviction";
    EXPECT_EQ(spyCount.load(), 0u) << "normal memory eviction must not free existing SSD blob";
    MmcMemObjMetaPtr evictedMeta;
    ASSERT_EQ(TestMmcMetaManager::MetaContainer(metaMng)->Get(key, evictedMeta), MMC_OK);
    // Key remains SSD-only; subsequent ordinary deletion succeeds and triggers one SSD release.
    ASSERT_EQ(metaMng->Remove(key), MMC_OK);
    usleep(100000U);
    EXPECT_EQ(spyCount.load(), 1u) << "follow-up full Remove should free SSD blob";

    metaMng->Stop();
}

// LAZY|KEEP_SSD with memory-only replicas: no SSD to retain; ordinary lazy deletion removes the entire key on eviction.
TEST_F(TestMmcMetaManager, RemoveBothFlags_DramOnlyKey_MarksLazyOnly)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "both_flags_dram_only_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    auto getDramUsed = [&metaMng]() -> uint64_t {
        for (const auto &s : metaMng->GetAllSegmentInfo()) {
            if (s["medium"] == "DRAM")
                return s["allocatedSize"];
        }
        return 0;
    };

    MmcMetaManager::RemoveOutcome outcome = MmcMetaManager::RemoveOutcome::kRemoved;
    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD, &outcome), MMC_OK);
    usleep(100000U);
    EXPECT_EQ(outcome, MmcMetaManager::RemoveOutcome::kMarkedLazy);
    EXPECT_GT(getDramUsed(), 0u) << "lazy remove must not free DRAM immediately";

    TestMmcMetaManager::EvictLeastRecentlyUsedDramOnce(metaMng);
    usleep(100000U);

    // No SSD replica to retain: eviction fully deletes the key.
    EXPECT_EQ(metaMng->Remove(key), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// LAZY|KEEP_SSD on an SSD-only key: no memory to free; return success without actual deletion.
TEST_F(TestMmcMetaManager, RemoveBothFlags_SsdOnlyKey_IsNoopButReturnsOk)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    std::string key = "both_flags_ssd_only_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->AddSsdBlob(key, MmcMemBlobDesc{0, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);
    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_KEEP_SSD), MMC_OK);
    usleep(100000U);

    std::atomic<uint32_t> spyCount{0};
    MmcMemBlob::ssdPreFreeHandler_ = [&spyCount](const std::string &key, const MmcMemBlobDesc &desc) {
        (void)key;
        (void)desc;
        spyCount.fetch_add(1, std::memory_order_relaxed);
    };

    MmcMetaManager::RemoveOutcome outcome = MmcMetaManager::RemoveOutcome::kMarkedLazy;
    ASSERT_EQ(metaMng->Remove(key, MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD, &outcome), MMC_OK);
    usleep(100000U);

    // No memory to release; retain SSD. Neither mark lazy nor release anything.
    EXPECT_EQ(outcome, MmcMetaManager::RemoveOutcome::kNoop);
    EXPECT_EQ(spyCount.load(), 0u) << "SSD blob must never be freed when KEEP_SSD is set";
    // Data remains: ordinary deletion still succeeds.
    ASSERT_EQ(metaMng->Remove(key), MMC_OK);
    usleep(100000U);
    EXPECT_EQ(spyCount.load(), 1u);

    metaMng->Stop();
}

// Actual lazy-deletion outcomes: memory key -> mark only; SSD-only key -> immediate full deletion.
TEST_F(TestMmcMetaManager, RemoveOutcome_LazyReportsActualResult)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap, false);

    // 1) Memory key: lazy deletion marks only.
    std::string dramKey = "outcome_dram_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(dramKey, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(dramKey, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    MmcMetaManager::RemoveOutcome outcome = MmcMetaManager::RemoveOutcome::kRemoved;
    ASSERT_EQ(metaMng->Remove(dramKey, MMC_REMOVE_FLAG_LAZY, &outcome), MMC_OK);
    EXPECT_EQ(outcome, MmcMetaManager::RemoveOutcome::kMarkedLazy);

    // 2) SSD-only key: lazy deletion becomes full deletion; count as kRemoved.
    std::string ssdOnlyKey = "outcome_ssd_only_key";
    ASSERT_EQ(metaMng->Alloc(ssdOnlyKey, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(ssdOnlyKey, dramLoc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->AddSsdBlob(ssdOnlyKey, MmcMemBlobDesc{0, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);
    ASSERT_EQ(metaMng->Remove(ssdOnlyKey, MMC_REMOVE_FLAG_KEEP_SSD), MMC_OK);
    usleep(100000U);

    outcome = MmcMetaManager::RemoveOutcome::kMarkedLazy;
    ASSERT_EQ(metaMng->Remove(ssdOnlyKey, MMC_REMOVE_FLAG_LAZY, &outcome), MMC_OK);
    EXPECT_EQ(outcome, MmcMetaManager::RemoveOutcome::kRemoved);
    EXPECT_EQ(metaMng->Remove(ssdOnlyKey), MMC_UNMATCHED_KEY) << "SSD-only lazy remove must delete the key";

    metaMng->Stop();
}

// Get hits DRAM blob — key already has DRAM(READABLE), Get returns directly
// Verify: no unnecessary SSD rewarm triggered, returns DRAM blob directly
TEST_F(TestMmcMetaManager, Get_DramHit_NoSsdRewarm)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);
    // 不 Mount SSD — 也没有 SSD 回温的可能

    std::string key = "get_dram_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    MmcMemMetaDesc resultMeta;
    Result ret = metaMng->Get(key, 1, nullptr, resultMeta);
    EXPECT_EQ(ret, MMC_OK);
    EXPECT_EQ(resultMeta.NumBlobs(), 1u);

    // 返回的 blob 是 DRAM 类型
    EXPECT_TRUE(resultMeta.blobs_.size() > 0);
    if (!resultMeta.blobs_.empty()) {
        EXPECT_EQ(resultMeta.blobs_[0].mediaType_, MEDIA_DRAM);
    }

    metaMng->Stop();
}

// RewarmBlob no SSD blob — key has only DRAM blob (no SSD mounted), Get returns DRAM blob
// Verify: when key has no SSD blob, Get returns DRAM blob normally, no rewarm branch
TEST_F(TestMmcMetaManager, RewarmBlob_NoSsdBlob_ReturnsError)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 50U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);
    // 不 Mount SSD

    // 在 DRAM 上分配 key（非 SSD）
    std::string key = "rewarm_nossd_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    // key 没有 SSD blob → Get 正常返回 DRAM blob，不触发回温
    MmcMemMetaDesc getMeta;
    MmcBlobFilterPtr filter = MmcMakeRef<MmcBlobFilter>(UINT32_MAX, MEDIA_NONE, READABLE);
    ASSERT_EQ(metaMng->Get(key, 1, filter, getMeta), MMC_OK);
    EXPECT_GT(getMeta.numBlobs_, 0);

    metaMng->Stop();
}
// RewarmBlob skips when DRAM already exists — objMeta already has READABLE DRAM blob
TEST_F(TestMmcMetaManager, GvaAlloc_PendingWriteCannotRead)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    uint64_t opId1 = 1;
    uint64_t opId2 = 2;
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_TRUE(metaMng != nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FLAGS_GVA_MALLOC_MASK};

    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("gva_key_1", allocReq, 1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMeta.NumBlobs(), 1);

    MemObjQueryInfo queryInfo;
    ret = QueryKey(metaMng, "gva_key_1", opId2, queryInfo);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_TRUE(queryInfo.valid_);
    ASSERT_EQ(queryInfo.numBlobs_, 1);
    ASSERT_EQ(queryInfo.blobs_[0].state_, ALLOCATED);

    metaMng->Remove("gva_key_1");
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GvaAlloc_DuplicateSsdDoesNotGrantWriteLease)
{
    constexpr uint64_t TEST_LEASE_TTL_MS = 2000;
    constexpr uint64_t TEST_DRAM_BLOB_COUNT = 8;
    constexpr uint64_t TEST_DRAM_CAPACITY = SIZE_32K * TEST_DRAM_BLOB_COUNT;
    constexpr uint64_t TEST_DRAM_GVA = SIZE_32K;
    constexpr uint64_t TEST_OPERATE_ID = 1;
    constexpr uint32_t TEST_REPLICA_COUNT = 1;
    constexpr uint16_t EVICT_HIGH_PERCENT = 70;
    constexpr uint16_t EVICT_LOW_PERCENT = 60;
    const std::string key = "duplicate_ssd_key";
    auto metaMng = MmcMakeRef<MmcMetaManager>(TEST_LEASE_TTL_MS, EVICT_HIGH_PERCENT, EVICT_LOW_PERCENT);
    ASSERT_NE(metaMng, nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    const MmcLocation dramLoc{0, MEDIA_DRAM};
    const MmcLocalMemlInitInfo dramInfo{TEST_DRAM_GVA, TEST_DRAM_CAPACITY};
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(dramLoc, dramInfo, blobMap), MMC_OK);

    auto object = MmcMakeRef<MmcMemObjMeta>();
    auto ssdBlob = MmcMakeRef<MmcMemBlob>(0, 0, SIZE_32K, MEDIA_SSD, READABLE, SIZE_32K);
    ASSERT_NE(object, nullptr);
    ASSERT_NE(ssdBlob, nullptr);
    ASSERT_EQ(object->AddBlob(ssdBlob), MMC_OK);
    ASSERT_EQ(MetaContainer(metaMng)->Insert(key, object), MMC_OK);
    const AllocOptions options{SIZE_32K, TEST_REPLICA_COUNT, MEDIA_DRAM, {0}, ALLOC_FLAGS_GVA_MALLOC_MASK};
    MmcMemMetaDesc result;
    ASSERT_EQ(metaMng->Alloc(key, options, TEST_OPERATE_ID, TEST_LEASE_TTL_MS, result), MMC_OK);
    ASSERT_EQ(result.blobs_.size(), static_cast<size_t>(TEST_REPLICA_COUNT));
    EXPECT_EQ(result.blobs_.front().mediaType_, static_cast<uint16_t>(MEDIA_SSD));
    EXPECT_EQ(result.blobs_.front().gva_, uint64_t{0});
    EXPECT_EQ(result.blobs_.front().state_, READABLE);
    EXPECT_EQ(ssdBlob->UseCount(), uint32_t{0});
    EXPECT_EQ(ssdBlob->LeaseTimeoutTtlMs(), uint64_t{0});
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GvaWriteOk_BecomesReadable)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 3210;
    uint64_t opId1 = 1;
    uint64_t opId2 = 2;
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_TRUE(metaMng != nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FLAGS_GVA_MALLOC_MASK};

    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("gva_key_2", allocReq, opId1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMeta.NumBlobs(), 1);

    const auto &blob = objMeta.blobs_[0];
    MmcLocation blobLoc{blob.rank_, static_cast<MediaType>(blob.mediaType_)};
    ret = metaMng->UpdateState("gva_key_2", blobLoc, MMC_WRITE_OK, opId1);
    ASSERT_EQ(ret, MMC_OK);

    bool matched = false;
    int loopTimes = 50;
    int64_t sleepMs = 20;
    for (int i = 0; i < loopTimes; ++i) {
        MemObjQueryInfo queryInfo;
        ret = metaMng->AddLease("gva_key_2", opId2, 0, queryInfo);
        if (ret == MMC_OK && queryInfo.valid_ && queryInfo.numBlobs_ == 1 &&
            queryInfo.blobs_[0].leaseTimeoutTtlMs_ > 0) {
            ASSERT_EQ(queryInfo.blobs_[0].state_, READABLE);
            ASSERT_LE(queryInfo.blobs_[0].leaseTimeoutTtlMs_, defaultTtl);
            ASSERT_EQ(metaMng->RemoveLease("gva_key_2", opId2), MMC_OK);
            matched = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }
    ASSERT_TRUE(matched);

    metaMng->Remove("gva_key_2");
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, AddRemoveLease_WorksForRegularReadableSingleBlob)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 3210;
    uint64_t opId1 = 1;
    uint64_t opId2 = 2;
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_TRUE(metaMng != nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};

    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("regular_key_1", allocReq, opId1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMeta.NumBlobs(), 1);
    ASSERT_EQ(metaMng->UpdateState("regular_key_1", loc, MMC_WRITE_OK, opId1), MMC_OK);

    MemObjQueryInfo queryInfo;
    ret = metaMng->AddLease("regular_key_1", opId2, 0, queryInfo);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_TRUE(queryInfo.valid_);
    ASSERT_EQ(queryInfo.numBlobs_, 1);
    ASSERT_EQ(queryInfo.blobs_[0].state_, READABLE);
    ASSERT_GT(queryInfo.blobs_[0].leaseTimeoutTtlMs_, 0);
    ASSERT_LE(queryInfo.blobs_[0].leaseTimeoutTtlMs_, defaultTtl);
    ASSERT_EQ(metaMng->RemoveLease("regular_key_1", opId2), MMC_OK);

    metaMng->Remove("regular_key_1");
    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GvaRemoveAfterReadable_CleansIndex)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    uint64_t opId1 = 1;
    uint64_t opId2 = 2;
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_TRUE(metaMng != nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FLAGS_GVA_MALLOC_MASK};

    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("gva_key_4", allocReq, opId1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMeta.NumBlobs(), 1);

    const auto &blob = objMeta.blobs_[0];
    MmcLocation blobLoc4{blob.rank_, static_cast<MediaType>(blob.mediaType_)};
    ASSERT_EQ(metaMng->UpdateState("gva_key_4", blobLoc4, MMC_WRITE_OK, opId1), MMC_OK);
    ASSERT_EQ(metaMng->Remove("gva_key_4"), MMC_OK);
    ASSERT_EQ(metaMng->ExistKey("gva_key_4"), MMC_UNMATCHED_KEY);

    bool matched = false;
    int loopTimes = 50;
    int64_t sleepMs = 20;
    for (int i = 0; i < loopTimes; ++i) {
        MemObjQueryInfo queryInfo;
        ret = QueryKey(metaMng, "gva_key_4", opId2, queryInfo);
        if (ret == MMC_UNMATCHED_KEY) {
            matched = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }
    ASSERT_TRUE(matched);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GvaWriteFail_RemovesKey)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    uint64_t opId1 = 1;
    uint64_t opId2 = 2;
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_TRUE(metaMng != nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FLAGS_GVA_MALLOC_MASK};

    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("gva_key_5", allocReq, opId1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMeta.NumBlobs(), 1);

    const auto &blob = objMeta.blobs_[0];
    MmcLocation blobLoc5{blob.rank_, static_cast<MediaType>(blob.mediaType_)};
    ret = metaMng->UpdateState("gva_key_5", blobLoc5, MMC_WRITE_FAIL, opId1);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(metaMng->ExistKey("gva_key_5"), MMC_UNMATCHED_KEY);

    bool matched = false;
    int loopTimes = 50;
    int64_t sleepMs = 20;
    for (int i = 0; i < loopTimes; ++i) {
        MemObjQueryInfo queryInfo;
        ret = QueryKey(metaMng, "gva_key_5", opId2, queryInfo);
        if (ret == MMC_UNMATCHED_KEY) {
            matched = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }
    ASSERT_TRUE(matched);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GvaUnmount_CleansSegmentIndex)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, 1000000};
    uint64_t defaultTtl = 2000;
    uint64_t opId1 = 1;
    uint64_t opId2 = 2;
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_TRUE(metaMng != nullptr);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap), MMC_OK);

    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FLAGS_GVA_MALLOC_MASK};

    MmcMemMetaDesc objMeta;
    Result ret = metaMng->Alloc("gva_key_6", allocReq, opId1, 0, objMeta);
    ASSERT_EQ(ret, MMC_OK);
    ASSERT_EQ(objMeta.NumBlobs(), 1);

    const auto &blob = objMeta.blobs_[0];
    MmcLocation blobLoc6{blob.rank_, static_cast<MediaType>(blob.mediaType_)};
    ASSERT_EQ(metaMng->UpdateState("gva_key_6", blobLoc6, MMC_WRITE_OK, opId1), MMC_OK);

    ASSERT_EQ(metaMng->Unmount(loc), MMC_OK);

    MemObjQueryInfo queryInfo;
    ret = QueryKey(metaMng, "gva_key_6", opId2, queryInfo);
    ASSERT_EQ(ret, MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, UpdateConfigAppliesNewValues)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint64_t newTtl = 5000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint16_t newHighWatermark = 85U;
    constexpr uint16_t newLowWatermark = 75U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, highWatermark, lowWatermark);

    ASSERT_EQ(metaMng->UpdateConfig(newTtl, newHighWatermark, newLowWatermark), MMC_OK);
    EXPECT_EQ(metaMng->Ttl(), newTtl);
    auto watermarks = metaMng->GetEvictWatermark();
    ASSERT_GT(watermarks.size(), static_cast<size_t>(MEDIA_DRAM));
    EXPECT_EQ(watermarks[MEDIA_DRAM].first, newHighWatermark);
    EXPECT_EQ(watermarks[MEDIA_DRAM].second, newLowWatermark);

    metaMng->Stop();
}

// While a writer alternates watermark pairs, each read must use one complete pair for all non-SSD media; SSD uses {0, 0}.
TEST_F(TestMmcMetaManager, UpdateConfigKeepsWatermarkSnapshotsConsistent)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr size_t readCount = 100000;
    const std::pair<uint16_t, uint16_t> originalWatermark{90U, 80U};
    const std::pair<uint16_t, uint16_t> updatedWatermark{50U, 40U};
    const std::pair<uint16_t, uint16_t> ssdWatermark{0, 0};
    auto metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, originalWatermark.first, originalWatermark.second);
    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    bool updatesSucceeded = true;
    std::thread updater([&] {
        ready.store(true);
        while (!stop.load()) {
            if (metaMng->UpdateConfig(defaultTtl, updatedWatermark.first, updatedWatermark.second) != MMC_OK ||
                metaMng->UpdateConfig(defaultTtl, originalWatermark.first, originalWatermark.second) != MMC_OK) {
                updatesSucceeded = false;
                break;
            }
        }
    });
    while (!ready.load()) {
        std::this_thread::yield();
    }

    bool consistent = true;
    for (size_t i = 0; i < readCount && consistent; ++i) {
        const auto watermarks = metaMng->GetEvictWatermark();
        const auto dramWatermark = watermarks[MEDIA_DRAM];
        consistent = dramWatermark == originalWatermark || dramWatermark == updatedWatermark;
        for (int media = 0; media < MEDIA_NONE; ++media) {
            consistent = consistent && watermarks[media] == (media == MEDIA_SSD ? ssdWatermark : dramWatermark);
        }
    }
    stop.store(true);
    updater.join();
    EXPECT_TRUE(updatesSucceeded);
    EXPECT_TRUE(consistent) << "watermarks must come from one complete update across all memory media";
}

// PrefetchKeys with empty keys silently passes and returns MMC_OK
TEST_F(TestMmcMetaManager, PrefetchKeys_EmptyKeys_ReturnsOk)
{
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::string> emptyKeys;
    EXPECT_EQ(metaMng->PrefetchKeys(emptyKeys), MMC_OK);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, GetByRankPrefetchDoesNotAddDramReadLease)
{
    auto metaMng = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    const std::string key = "prefetch_without_read_lease";
    auto memObj = MmcMakeRef<MmcMemObjMeta>();
    auto blob = MmcMakeRef<MmcMemBlob>(0, 0x1000, SIZE_32K, MEDIA_DRAM, READABLE, SIZE_32K);
    ASSERT_EQ(memObj->AddBlob(blob), MMC_OK);
    ASSERT_EQ(MetaContainer(metaMng)->Insert(key, memObj), MMC_OK);

    std::vector<MmcMemMetaDesc> objMetas;
    ASSERT_EQ(metaMng->GetByRank({key}, GenerateOperateId(UINT32_MAX), objMetas, {}, false), MMC_OK);
    ASSERT_EQ(objMetas.size(), 1U);
    EXPECT_EQ(objMetas[0].numBlobs_, 1U);
    EXPECT_EQ(blob->UseCount(), 0U);

    const uint64_t getOperateId = GenerateOperateId(0);
    ASSERT_EQ(metaMng->GetByRank({key}, getOperateId, objMetas), MMC_OK);
    EXPECT_EQ(blob->UseCount(), 1U);
    EXPECT_EQ(metaMng->UpdateState(key, {0, MEDIA_DRAM}, MMC_READ_FINISH, getOperateId), MMC_OK);
    EXPECT_EQ(blob->UseCount(), 0U);

    metaMng->Stop();
}

// EvictKeys with empty keys returns MMC_INVALID_PARAM
TEST_F(TestMmcMetaManager, EvictKeys_EmptyKeys_ReturnsError)
{
    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::string> emptyKeys;
    EXPECT_EQ(metaMng->EvictKeys(emptyKeys), MMC_INVALID_PARAM);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, UpdateConfigRejectsInvalidWatermark)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    constexpr uint16_t invalidHighWatermark = 50U;
    constexpr uint16_t invalidLowWatermark = 60U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, highWatermark, lowWatermark);

    // high <= low is rejected and keeps current values
    ASSERT_EQ(metaMng->UpdateConfig(defaultTtl, invalidHighWatermark, invalidLowWatermark), MMC_INVALID_PARAM);
    EXPECT_EQ(metaMng->Ttl(), defaultTtl);
    auto watermarks = metaMng->GetEvictWatermark();
    ASSERT_GT(watermarks.size(), static_cast<size_t>(MEDIA_DRAM));
    EXPECT_EQ(watermarks[MEDIA_DRAM].first, highWatermark);
    EXPECT_EQ(watermarks[MEDIA_DRAM].second, lowWatermark);

    // zero TTL falls back to MMC_DATA_TTL_MS, not an error
    ASSERT_EQ(metaMng->UpdateConfig(0, highWatermark, lowWatermark), MMC_OK);
    EXPECT_EQ(metaMng->Ttl(), MMC_DATA_TTL_MS);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, UpdateConfigUnchangedKeepsValues)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t highWatermark = 70U;
    constexpr uint16_t lowWatermark = 60U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, highWatermark, lowWatermark);

    ASSERT_EQ(metaMng->UpdateConfig(defaultTtl, highWatermark, lowWatermark), MMC_OK);
    EXPECT_EQ(metaMng->Ttl(), defaultTtl);
    auto watermarks = metaMng->GetEvictWatermark();
    ASSERT_GT(watermarks.size(), static_cast<size_t>(MEDIA_DRAM));
    EXPECT_EQ(watermarks[MEDIA_DRAM].first, highWatermark);
    EXPECT_EQ(watermarks[MEDIA_DRAM].second, lowWatermark);

    metaMng->Stop();
}

// PrefetchKeys with valid keys returns MMC_OK after synchronous prefetch
TEST_F(TestMmcMetaManager, PrefetchKeys_ValidKeys_ReturnsOk)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    // Allocate a key in DRAM
    std::string key = "prefetch_test_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    // PrefetchKeys should return MMC_OK after synchronous prefetch
    std::vector<std::string> keys = {key};
    EXPECT_EQ(metaMng->PrefetchKeys(keys), MMC_OK);

    metaMng->Stop();
}

// Targeted eviction of a DRAM-only key removes its metadata when the last blob is evicted.
TEST_F(TestMmcMetaManager, EvictKeys_DramOnlyKey_RemovesMetadata)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    // Allocate a key in DRAM
    std::string key = "evict_test_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->Query(key, 0, 0, queryInfo), MMC_OK);
    ASSERT_TRUE(queryInfo.valid_);

    std::vector<std::string> keys = {key};
    ASSERT_EQ(metaMng->EvictKeys(keys), MMC_OK);
    EXPECT_EQ(metaMng->Query(key, 0, 0, queryInfo), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// PrefetchKey single-key variant works
TEST_F(TestMmcMetaManager, PrefetchKey_SingleKey_ReturnsOk)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "prefetch_single_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    EXPECT_EQ(metaMng->PrefetchKey(key), MMC_OK);
    usleep(100000U);

    metaMng->Stop();
}

// EvictKey single-key variant works
TEST_F(TestMmcMetaManager, EvictKey_SingleKey_ReturnsOk)
{
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, 128 * 1024};

    uint64_t defaultTtl = 2000;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "evict_single_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, 1), MMC_OK);

    EXPECT_EQ(metaMng->EvictKey(key), MMC_OK);
    usleep(100000U);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, BackupReadLeaseReleasesOriginalObjectAfterKeyRemovalOrRecreation)
{
    constexpr uint64_t leaseTtlMs = 10000;
    constexpr uint16_t evictHigh = 70;
    constexpr uint16_t evictLow = 60;
    constexpr uint64_t gva = 4096;
    constexpr uint64_t size = 4096;
    constexpr uint32_t clientRank = 1;
    constexpr uint32_t clientRequest = 1;
    constexpr uint32_t oneReader = 1;
    constexpr uint32_t twoReaders = 2;
    const std::string key = "backup_source";
    auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, evictHigh, evictLow);
    ASSERT_EQ(manager->Start(), MMC_OK);
    auto object = MmcMakeRef<MmcMemObjMeta>();
    auto blob = MmcMakeRef<MmcMemBlob>(0, gva, size, MEDIA_DRAM, READABLE, size);
    ASSERT_EQ(object->AddBlob(blob), MMC_OK);
    ASSERT_EQ(MetaContainer(manager)->Insert(key, object), MMC_OK);
    auto desc = blob->GetDesc();
    auto stale = desc;
    stale.gva_ += size;
    BackupReadLease invalidLease;
    EXPECT_NE(manager->AcquireBackupReadLease(key, stale, invalidLease), MMC_OK);
    EXPECT_NE(manager->AcquireBackupReadLease("missing", desc, invalidLease), MMC_OK);
    BackupReadLease firstLease;
    BackupReadLease secondLease;
    ASSERT_EQ(manager->AcquireBackupReadLease(key, desc, firstLease), MMC_OK);
    ASSERT_EQ(manager->AcquireBackupReadLease(key, desc, secondLease), MMC_OK);
    EXPECT_EQ(blob->UseCount(), twoReaders);

    ASSERT_EQ(MetaContainer(manager)->Erase(key), MMC_OK);
    manager->ReleaseBackupReadLease(firstLease);
    EXPECT_EQ(blob->UseCount(), oneReader);
    auto replacementObject = MmcMakeRef<MmcMemObjMeta>();
    auto replacement = MmcMakeRef<MmcMemBlob>(0, gva, size, MEDIA_DRAM, READABLE, size);
    ASSERT_EQ(replacementObject->AddBlob(replacement), MMC_OK);
    ASSERT_EQ(MetaContainer(manager)->Insert(key, replacementObject), MMC_OK);
    ASSERT_EQ(replacement->UpdateState(key, clientRank, clientRequest, MMC_READ_START), MMC_OK);
    manager->ReleaseBackupReadLease(secondLease);
    EXPECT_EQ(blob->UseCount(), 0U);
    EXPECT_EQ(replacement->UseCount(), oneReader);
    EXPECT_EQ(replacement->UpdateState(key, clientRank, clientRequest, MMC_READ_FINISH), MMC_OK);
    manager->Stop();
}

TEST_F(TestMmcMetaManager, BackupReadLeaseReleaseFindsMatchingLeaseAmongBlobs)
{
    constexpr uint64_t leaseTtlMs = 10000;
    constexpr uint16_t evictHigh = 70;
    constexpr uint16_t evictLow = 60;
    constexpr uint64_t gva = 4096;
    constexpr uint64_t size = 4096;
    constexpr uint32_t otherRank = 1;
    constexpr uint32_t oneReader = 1;
    const std::string key = "backup_multiple_blobs";
    auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, evictHigh, evictLow);
    ASSERT_EQ(manager->Start(), MMC_OK);
    auto object = MmcMakeRef<MmcMemObjMeta>();
    auto firstBlob = MmcMakeRef<MmcMemBlob>(0, gva, size, MEDIA_DRAM, READABLE, size);
    auto secondBlob = MmcMakeRef<MmcMemBlob>(otherRank, gva, size, MEDIA_DRAM, READABLE, size);
    ASSERT_EQ(object->AddBlob(firstBlob), MMC_OK);
    ASSERT_EQ(object->AddBlob(secondBlob), MMC_OK);
    ASSERT_EQ(MetaContainer(manager)->Insert(key, object), MMC_OK);
    BackupReadLease firstLease;
    BackupReadLease secondLease;
    ASSERT_EQ(manager->AcquireBackupReadLease(key, firstBlob->GetDesc(), firstLease), MMC_OK);
    ASSERT_EQ(manager->AcquireBackupReadLease(key, secondBlob->GetDesc(), secondLease), MMC_OK);

    manager->ReleaseBackupReadLease(secondLease);
    EXPECT_EQ(firstBlob->UseCount(), oneReader);
    EXPECT_EQ(secondBlob->UseCount(), 0U);
    manager->ReleaseBackupReadLease(secondLease);
    EXPECT_EQ(firstBlob->UseCount(), oneReader);
    manager->ReleaseBackupReadLease(firstLease);
    EXPECT_EQ(firstBlob->UseCount(), 0U);
    manager->Stop();
}

TEST_F(TestMmcMetaManager, BackupReadLeaseReleaseSkipsReusedBlobInOriginalObject)
{
    constexpr uint64_t leaseTtlMs = 50;
    constexpr uint16_t evictHigh = 70;
    constexpr uint16_t evictLow = 60;
    constexpr uint64_t gva = 4096;
    constexpr uint64_t size = 4096;
    constexpr uint32_t oneBlob = 1;
    const std::string key = "backup_reused_blob";
    auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, evictHigh, evictLow);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mounted;
    ASSERT_EQ(manager->Mount({0, MEDIA_DRAM}, {gva, size}, mounted), MMC_OK);
    AllocOptions options{size, oneBlob, MEDIA_DRAM, {0}, 0};
    std::vector<MmcMemBlobPtr> allocated;
    ASSERT_EQ(GlobalAllocator(manager)->Alloc(options, allocated), MMC_OK);
    auto original = allocated.front();
    original->SetDefaultLeaseTtlMs(leaseTtlMs);
    ASSERT_EQ(original->UpdateState(MMC_WRITE_OK), MMC_OK);
    auto object = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_EQ(object->AddBlob(original), MMC_OK);
    ASSERT_EQ(MetaContainer(manager)->Insert(key, object), MMC_OK);
    BackupReadLease oldLease;
    ASSERT_EQ(manager->AcquireBackupReadLease(key, original->GetDesc(), oldLease), MMC_OK);
    {
        std::unique_lock<std::mutex> guard(object->Mutex());
        auto blobs = object->DetachBlobs(nullptr);
        guard.unlock();
        object->FinalizeBlobs(key, GlobalAllocator(manager), blobs, false);
        EXPECT_EQ(blobs.size(), oneBlob);
    }

    allocated.clear();
    ASSERT_EQ(GlobalAllocator(manager)->Alloc(options, allocated), MMC_OK);
    auto replacement = allocated.front();
    ASSERT_EQ(replacement->Gva(), original->Gva());
    ASSERT_EQ(replacement->UpdateState(MMC_WRITE_OK), MMC_OK);
    {
        std::lock_guard<std::mutex> guard(object->Mutex());
        ASSERT_EQ(object->AddBlob(replacement), MMC_OK);
    }
    BackupReadLease newLease;
    ASSERT_EQ(manager->AcquireBackupReadLease(key, replacement->GetDesc(), newLease), MMC_OK);
    ASSERT_NE(newLease.sequence, oldLease.sequence);

    manager->ReleaseBackupReadLease(oldLease);
    EXPECT_EQ(replacement->UseCount(), oneBlob);
    manager->ReleaseBackupReadLease(newLease);
    EXPECT_EQ(replacement->UseCount(), 0U);
    manager->Stop();
}

TEST_F(TestMmcMetaManager, BackupReadLeaseReleaseHandlesConcurrentRemoval)
{
    constexpr uint64_t leaseTtlMs = 50;
    constexpr uint16_t evictHigh = 70;
    constexpr uint16_t evictLow = 60;
    constexpr uint64_t gva = 4096;
    constexpr uint64_t size = 4096;
    constexpr uint32_t oneBlob = 1;
    const std::string key = "backup_removing";
    auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, evictHigh, evictLow);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mounted;
    ASSERT_EQ(manager->Mount({0, MEDIA_DRAM}, {gva, size}, mounted), MMC_OK);
    std::vector<MmcMemBlobPtr> allocated;
    ASSERT_EQ(GlobalAllocator(manager)->Alloc({size, oneBlob, MEDIA_DRAM, {0}, 0}, allocated), MMC_OK);
    auto blob = allocated.front();
    blob->SetDefaultLeaseTtlMs(leaseTtlMs);
    ASSERT_EQ(blob->UpdateState(MMC_WRITE_OK), MMC_OK);
    auto object = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_EQ(object->AddBlob(blob), MMC_OK);
    ASSERT_EQ(MetaContainer(manager)->Insert(key, object), MMC_OK);
    BackupReadLease lease;
    ASSERT_EQ(manager->AcquireBackupReadLease(key, blob->GetDesc(), lease), MMC_OK);
    std::promise<void> removalLocked;
    auto removal = std::async(std::launch::async, [object, &removalLocked, &key, &manager] {
        std::unique_lock<std::mutex> guard(object->Mutex());
        auto blobs = object->DetachBlobs(nullptr);
        removalLocked.set_value();
        guard.unlock();
        object->FinalizeBlobs(key, GlobalAllocator(manager), blobs, false);
        return blobs.size();
    });
    removalLocked.get_future().wait();
    manager->ReleaseBackupReadLease(lease);
    EXPECT_EQ(removal.get(), oneBlob);
    EXPECT_EQ(blob->State(), REMOVING);
    EXPECT_EQ(GlobalAllocator(manager)->GetFreeSpace(MEDIA_DRAM), size);
    BackupReadLease removedLease;
    EXPECT_NE(manager->AcquireBackupReadLease(key, blob->GetDesc(), removedLease), MMC_OK);
    manager->Stop();
}

class FinalizeBlobsTest : public testing::Test {
protected:
    void SetUp() override
    {
        constexpr uint64_t kBaseAddress = SIZE_32K;
        const MmcLocation location{kRank, MEDIA_DRAM};
        allocator_ = MmcMakeRef<MmcGlobalAllocator>();
        ASSERT_EQ(allocator_->Mount(location, {kBaseAddress, SIZE_32K}), MMC_OK);
        ASSERT_EQ(allocator_->Start(location), MMC_OK);
    }

    static constexpr uint32_t kRank = 0;
    static constexpr uint32_t kBlobCount = 1;
    const AllocOptions options_{SIZE_32K, kBlobCount, MEDIA_DRAM, {kRank}, ALLOC_FORCE_BY_RANK};
    MmcGlobalAllocatorPtr allocator_;
};

// A failed rewarm releases its write lease, then finalization frees the REMOVING blob without errors.
TEST_F(FinalizeBlobsTest, FreesRewarmBlobAfterWriteFailureWithoutErrors)
{
    const std::string key = "finalize_failed_rewarm";
    std::vector<MmcMemBlobPtr> allocated;
    ASSERT_EQ(allocator_->Alloc(options_, allocated), MMC_OK);
    ASSERT_EQ(allocated.size(), kBlobCount);
    const auto &blob = allocated.front();
    ASSERT_EQ(blob->State(), ALLOCATED);
    EXPECT_EQ(allocator_->GetFreeSpace(MEDIA_DRAM), 0U);

    MmcMemObjMeta object;
    std::unique_lock<std::mutex> guard(object.Mutex());
    ASSERT_EQ(object.AddBlob(blob), MMC_OK);
    ASSERT_EQ(blob->UpdateState(key, kRank, 0, MMC_ALLOCATED_OK), MMC_OK);
    ASSERT_TRUE(blob->HasLease(kRank, 0));
    ASSERT_EQ(blob->UpdateState(key, kRank, 0, MMC_WRITE_FAIL), MMC_OK);
    ASSERT_EQ(blob->State(), REMOVING);
    EXPECT_EQ(blob->UseCount(), 0U);
    auto detached = object.DetachBlobs();
    guard.unlock();
    ASSERT_EQ(detached.size(), kBlobCount);

    auto &metrics = MmcMetaMetricManager::GetInstance();
    const auto rewarmBytesBefore = metrics.GetSnapshot().rewarmBytesCurrent;
    blob->SetRewarmOrigin();
    metrics.IncrementRewarmBytesCurrent(blob->Size(), kRank);
    EXPECT_EQ(metrics.GetSnapshot().rewarmBytesCurrent, rewarmBytesBefore + blob->Size());

    testing::internal::CaptureStdout();
    object.FinalizeBlobs(key, allocator_, detached, false);
    const auto output = testing::internal::GetCapturedStdout();

    EXPECT_EQ(output.find("is not in the stateTransTable!"), std::string::npos) << output;
    EXPECT_EQ(output.find("remove op, meta update failed:"), std::string::npos) << output;
    EXPECT_EQ(blob->State(), REMOVING);
    EXPECT_EQ(metrics.GetSnapshot().rewarmBytesCurrent, rewarmBytesBefore);
    EXPECT_EQ(allocator_->GetFreeSpace(MEDIA_DRAM), SIZE_32K);
}

// Finalization transitions both READABLE and ALLOCATED blobs to REMOVING and returns their space.
TEST_F(FinalizeBlobsTest, TransitionsAndFreesReadableAndAllocatedBlobs)
{
    const std::string key = "finalize_active_blob";
    MmcMemObjMeta object;
    for (const auto state : {READABLE, ALLOCATED}) {
        SCOPED_TRACE(state);
        std::vector<MmcMemBlobPtr> blobs;
        ASSERT_EQ(allocator_->Alloc(options_, blobs), MMC_OK);
        ASSERT_EQ(blobs.size(), kBlobCount);
        const auto &blob = blobs.front();
        if (state == READABLE) {
            ASSERT_EQ(blob->UpdateState(MMC_WRITE_OK), MMC_OK);
        }
        ASSERT_EQ(blob->State(), state);
        EXPECT_EQ(allocator_->GetFreeSpace(MEDIA_DRAM), 0U);

        object.FinalizeBlobs(key, allocator_, blobs, false);

        EXPECT_EQ(blob->State(), REMOVING);
        EXPECT_EQ(allocator_->GetFreeSpace(MEDIA_DRAM), SIZE_32K);
    }
}

// PromoteKey on non-existent key returns MMC_UNMATCHED_KEY
TEST_F(TestMmcMetaManager, PromoteKey_NonExistentKey_ReturnsUnmatchedKey)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictHigh = 70U;
    constexpr uint16_t evictLow = 60U;
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictHigh, evictLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    EXPECT_EQ(metaMng->PromoteKey("non_existent_key"), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// PromoteKey on existing key returns MMC_OK
TEST_F(TestMmcMetaManager, PromoteKey_ExistingKey_ReturnsOk)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictHigh = 70U;
    constexpr uint16_t evictLow = 60U;
    constexpr uint64_t dramCapacity = 128 * 1024;
    constexpr uint64_t testOperateId = 1;
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, dramCapacity};

    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictHigh, evictLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "promote_test_key";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, testOperateId, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, testOperateId), MMC_OK);

    EXPECT_EQ(metaMng->PromoteKey(key), MMC_OK);

    metaMng->Stop();
}

// Query with layer-wise flag skips non-READABLE blobs (ALLOCATED state)
TEST_F(TestMmcMetaManager, Query_WithLayerWiseFlag_SkipsNonReadableBlobs)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictHigh = 70U;
    constexpr uint16_t evictLow = 60U;
    constexpr uint64_t dramCapacity = 128 * 1024;
    constexpr uint64_t testOperateId = 1;
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, dramCapacity};

    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictHigh, evictLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "layer_wise_non_readable";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, testOperateId, 0, objMeta), MMC_OK);

    MemObjQueryInfo queryInfo;
    EXPECT_EQ(metaMng->Query(key, testOperateId, GET_KEY_INFO_FOR_LAYER_WISE, queryInfo), MMC_OK);
    EXPECT_TRUE(queryInfo.blobs_.empty());
    EXPECT_FALSE(queryInfo.valid_);
    EXPECT_EQ(queryInfo.size_, 0U);

    metaMng->Stop();
}

TEST_F(TestMmcMetaManager, DrainReclaimsExpiredReadLeaseWithoutReadFinish)
{
    constexpr uint64_t leaseTtlMs = 500;
    const MmcLocation loc{0, MEDIA_DRAM};
    const std::string key = "abandoned-reader";
    auto manager = MmcMakeRef<MmcMetaManager>(leaseTtlMs, 100U, 60U);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(manager->Mount(loc, {0, 2 * SIZE_32K}, blobMap), MMC_OK);
    MmcMemMetaDesc desc;
    ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FORCE_BY_RANK}, 1, leaseTtlMs, desc), MMC_OK);
    ASSERT_EQ(manager->UpdateState(key, loc, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(manager->UpdateState(key, loc, MMC_READ_START, 2), MMC_OK);
    ASSERT_EQ(EvictDramForDrain(manager, SIZE_32K).keys, 0U);

    // Simulator reader exits: Do not send READ_FINISH and the reader is registered in a copy after expiry.
    std::this_thread::sleep_for(std::chrono::milliseconds(leaseTtlMs));
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(manager)->Get(key, object), MMC_OK);
    {
        std::lock_guard<std::mutex> guard(object->Mutex());
        const auto blobs = object->GetBlobs();
        ASSERT_EQ(blobs.size(), 1U);
        ASSERT_EQ(blobs.front()->UseCount(), 1U);
        ASSERT_EQ(blobs.front()->LeaseTimeoutTtlMs(), 0U);
    }
    const auto released = EvictDramForDrain(manager, SIZE_32K);
    EXPECT_EQ(released.keys, 1U);
    EXPECT_EQ(released.bytes, SIZE_32K);
    EXPECT_EQ(released.removedKeys, std::unordered_set<std::string>{key});
    EXPECT_EQ(manager->ExistKey(key), MMC_UNMATCHED_KEY);
    EXPECT_EQ(GlobalAllocator(manager)->GetLocFreeSummary(loc).first, 2 * SIZE_32K);
    manager->Stop();
}

// Freeing a DRAM copy leaves the key available through its SSD copy.
TEST_F(TestMmcMetaManager, DrainEvictionWithRemainingReplicaDoesNotReportRemovedKey)
{
    const MmcLocation loc{0, MEDIA_DRAM};
    const std::string key = "drain-multiple-copies";
    auto manager = MmcMakeRef<MmcMetaManager>(0, 100U, 60U);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(manager->Mount(loc, {0, SIZE_32K}, blobMap), MMC_OK);
    MmcMemMetaDesc desc;
    ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, ALLOC_FORCE_BY_RANK}, 1, 0, desc), MMC_OK);
    ASSERT_EQ(manager->UpdateState(key, loc, MMC_WRITE_OK, 1), MMC_OK);
    MmcMemObjMetaPtr obj;
    ASSERT_EQ(MetaContainer(manager)->Get(key, obj), MMC_OK);
    {
        std::lock_guard<std::mutex> lock(obj->Mutex());
        ASSERT_EQ(obj->AddBlob(MmcMakeRef<MmcMemBlob>(0, 0, SIZE_32K, MEDIA_SSD, READABLE, SIZE_32K)), MMC_OK);
    }
    const auto released = EvictDramForDrain(manager, SIZE_32K);
    EXPECT_EQ(released.bytes, SIZE_32K);
    EXPECT_TRUE(released.removedKeys.empty());
    EXPECT_EQ(manager->ExistKey(key), MMC_OK);
    manager->Stop();
}

TEST_F(TestMmcMetaManager, DrainEvictionStopsAtByteTargetAcrossCandidateWindows)
{
    const MmcLocation loc{0, MEDIA_DRAM};
    auto manager = MmcMakeRef<MmcMetaManager>(2000, 100U, 60U);
    ASSERT_EQ(manager->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(manager->Mount(loc, {0, 64 * SIZE_32K}, blobMap, false), MMC_OK);
    for (int i = 0; i < 40; ++i) {
        const auto key = "drain-bytes-" + std::to_string(i);
        MmcMemMetaDesc meta;
        ASSERT_EQ(manager->Alloc(key, {SIZE_32K, 1, MEDIA_DRAM, {0}, 0}, 1, 0, meta), MMC_OK);
        ASSERT_EQ(manager->UpdateState(key, loc, MMC_WRITE_OK, 1), MMC_OK);
    }

    // Missing a byte only releases the coldest copy. A larger gap is filled in the same round across the window.
    const auto small = EvictDramForDrain(manager, 1);
    EXPECT_EQ(small.keys, 1U);
    EXPECT_EQ(small.bytes, SIZE_32K);
    EXPECT_EQ(manager->ExistKey("drain-bytes-0"), MMC_UNMATCHED_KEY);
    const auto large = EvictDramForDrain(manager, 7 * SIZE_32K + 1);
    EXPECT_EQ(large.keys, 8U);
    EXPECT_EQ(large.bytes, 8 * SIZE_32K);
    EXPECT_EQ(manager->ExistKey("drain-bytes-8"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(manager->ExistKey("drain-bytes-9"), MMC_OK);
    manager->Stop();
}

// 内存碎片强制淘汰：直接从 LRU 尾部强制释放 5% 的 key，无需相邻空闲条件
// 布局：key_i 位于偏移 i*32K，Remove key_1 后在 [32K,64K) 留下空洞，
// LRU 尾部 key_0 被直接释放，释放后与空洞合并为 64K 连续块
TEST_F(TestMmcMetaManager, ForceEvict_ReleasesLruTailKey)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, SIZE_32K * 11};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap, false), MMC_OK);

    const int numKeys = 10;
    for (int i = 0; i < numKeys; ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc("frag_key_" + std::to_string(i), allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState("frag_key_" + std::to_string(i), loc, MMC_WRITE_OK, 1), MMC_OK);
    }
    // 挖洞：key_1 位于 [32K,64K)，删除后在 key_0 上方留下空闲块
    ASSERT_EQ(metaMng->Remove("frag_key_1"), MMC_OK);
    usleep(200000U); // 等待异步释放完成，空洞就位

    // LRU 尾部即 frag_key_0，直接强制释放即完成 1 个 key 的目标（5% 向下取整为 1）；
    // 同步淘汰：返回后内存已归还分配器，无需等待
    EXPECT_EQ(TestMmcMetaManager::ForceEvictForFragmentation(metaMng, MEDIA_DRAM, {0U}, SIZE_32K * 2), 1U);

    EXPECT_EQ(metaMng->ExistKey("frag_key_0"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(metaMng->ExistKey("frag_key_2"), MMC_OK);

    // key_0 的 blob 释放后与 [32K,64K) 空洞合并为 64K 连续空闲块，64K 分配应成功
    AllocOptions bigReq{SIZE_32K * 2, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc bigMeta;
    EXPECT_EQ(metaMng->Alloc("frag_big_key", bigReq, 1, 0, bigMeta), MMC_OK);

    metaMng->Stop();
}

// Query with layer-wise flag returns READABLE DRAM blobs
TEST_F(TestMmcMetaManager, Query_WithLayerWiseFlag_ReturnsReadableDramBlobs)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictHigh = 70U;
    constexpr uint16_t evictLow = 60U;
    constexpr uint64_t dramCapacity = 128 * 1024;
    constexpr uint64_t testOperateId = 1;
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, dramCapacity};

    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictHigh, evictLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "layer_wise_readable";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, testOperateId, 0, objMeta), MMC_OK);

    MemObjQueryInfo queryInfoBefore;
    EXPECT_EQ(metaMng->Query(key, testOperateId, GET_KEY_INFO_FOR_LAYER_WISE, queryInfoBefore), MMC_OK);
    EXPECT_TRUE(queryInfoBefore.blobs_.empty());
    EXPECT_FALSE(queryInfoBefore.valid_);

    ASSERT_EQ(metaMng->UpdateState(key, dramLoc, MMC_WRITE_OK, testOperateId), MMC_OK);

    MemObjQueryInfo queryInfoAfter;
    EXPECT_EQ(metaMng->Query(key, testOperateId, GET_KEY_INFO_FOR_LAYER_WISE, queryInfoAfter), MMC_OK);
    EXPECT_EQ(queryInfoAfter.blobs_.size(), 1U);
    EXPECT_TRUE(queryInfoAfter.valid_);
    EXPECT_EQ(queryInfoAfter.size_, SIZE_32K);

    metaMng->Stop();
}

// 内存碎片强制淘汰：尾部 key 上下均被占用（无相邻空闲块）时同样直接释放
TEST_F(TestMmcMetaManager, ForceEvict_ReleasesTailWithoutAdjacentFree)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, SIZE_32K * 11};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap, false), MMC_OK);

    const int numKeys = 10;
    for (int i = 0; i < numKeys; ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc("fill_key_" + std::to_string(i), allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState("fill_key_" + std::to_string(i), loc, MMC_WRITE_OK, 1), MMC_OK);
    }
    // 不挖洞：10 个 key 连续填充 [0,320K)，尾部 key_0 的上下邻居均被占用
    // 释放目标 = max(10 * 5%, 1) = 1，直接强制释放 LRU 尾部的 key_0
    EXPECT_EQ(TestMmcMetaManager::ForceEvictForFragmentation(metaMng, MEDIA_DRAM, {0U}, SIZE_32K * 2), 1U);

    EXPECT_EQ(metaMng->ExistKey("fill_key_0"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(metaMng->ExistKey("fill_key_1"), MMC_OK);

    metaMng->Stop();
}

// Query without layer-wise flag returns all blobs regardless of state
TEST_F(TestMmcMetaManager, Query_WithoutLayerWiseFlag_ReturnsAllBlobs)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictHigh = 70U;
    constexpr uint16_t evictLow = 60U;
    constexpr uint64_t dramCapacity = 128 * 1024;
    constexpr uint64_t testOperateId = 1;
    MmcLocation dramLoc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo dramInfo{0, dramCapacity};

    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictHigh, evictLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(dramLoc, dramInfo, blobMap);

    std::string key = "no_flag_alloc_only";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, testOperateId, 0, objMeta), MMC_OK);

    MemObjQueryInfo queryInfo;
    EXPECT_EQ(metaMng->Query(key, testOperateId, 0, queryInfo), MMC_OK);
    EXPECT_EQ(queryInfo.blobs_.size(), 1U);
    EXPECT_TRUE(queryInfo.valid_);
    EXPECT_EQ(queryInfo.size_, SIZE_32K);

    metaMng->Stop();
}

// 有活跃租约的 key 不强制释放：跳过后向后延伸，释放下一个可释放的 key 补足 5% 目标
TEST_F(TestMmcMetaManager, ForceEvict_SkipsKeyWithActiveLease)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, SIZE_32K * 11};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap, false), MMC_OK);

    const int numKeys = 10;
    for (int i = 0; i < numKeys; ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc("lease_key_" + std::to_string(i), allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState("lease_key_" + std::to_string(i), loc, MMC_WRITE_OK, 1), MMC_OK);
    }

    // LRU 尾部 key_0 持有读租约：被跳过不释放，向后延伸释放 key_1 补足 1 个 key 的目标
    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->AddLease("lease_key_0", 2, 0, queryInfo), MMC_OK);
    EXPECT_EQ(TestMmcMetaManager::ForceEvictForFragmentation(metaMng, MEDIA_DRAM, {0U}, SIZE_32K * 2), 1U);
    // 有租约的 key_0 保留，延伸释放的是 key_1
    EXPECT_EQ(metaMng->ExistKey("lease_key_0"), MMC_OK);
    EXPECT_EQ(metaMng->ExistKey("lease_key_1"), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// 延伸仅一次：候选 = 目标×2（目标 1 个时取尾部 2 个），候选内 key 均不可释放时
// 遍历完即结束，不继续向后延伸释放更深的 key。
// AddLease 会 Promote key 至 LRU 头部，须在加租约后将无租约 key 逐一 Promote 回头部，
// 使有租约的 ext_key_0/ext_key_1 滑回 LRU 尾部成为候选
TEST_F(TestMmcMetaManager, ForceEvict_ExtendsOnlyOnceWhenTailKeysHaveLease)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, SIZE_32K * 11};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap, false), MMC_OK);

    const int numKeys = 10;
    for (int i = 0; i < numKeys; ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc("ext_key_" + std::to_string(i), allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState("ext_key_" + std::to_string(i), loc, MMC_WRITE_OK, 1), MMC_OK);
    }

    // AddLease 会 Promote key 至 LRU 头部：加完租约后把无租约的 key_2~key_9 逐一 ExistKey 提升回头部，
    // 使有活跃租约的 ext_key_0/ext_key_1 滑回 LRU 尾部成为候选
    MemObjQueryInfo queryInfo;
    ASSERT_EQ(metaMng->AddLease("ext_key_0", 2, 0, queryInfo), MMC_OK);
    ASSERT_EQ(metaMng->AddLease("ext_key_1", 3, 0, queryInfo), MMC_OK);
    for (int i = 2; i < numKeys; ++i) {
        ASSERT_EQ(metaMng->ExistKey("ext_key_" + std::to_string(i)), MMC_OK);
    }
    // 尾部 key_0/key_1 均持有读租约：候选（目标 1×2 = 2 个）全部不可释放，
    // 遍历完即结束，本次释放数为 0
    EXPECT_EQ(TestMmcMetaManager::ForceEvictForFragmentation(metaMng, MEDIA_DRAM, {0U}, SIZE_32K * 2), 0U);
    // 不继续延伸：候选之外的 key 保持不动
    EXPECT_EQ(metaMng->ExistKey("ext_key_0"), MMC_OK);
    EXPECT_EQ(metaMng->ExistKey("ext_key_1"), MMC_OK);
    EXPECT_EQ(metaMng->ExistKey("ext_key_2"), MMC_OK);

    metaMng->Stop();
}

// Query with layer-wise flag skips SSD blobs even when READABLE
TEST_F(TestMmcMetaManager, Query_WithLayerWiseFlag_SkipsSsdBlobs)
{
    constexpr uint64_t defaultTtl = 2000U;
    constexpr uint16_t evictHigh = 70U;
    constexpr uint16_t evictLow = 60U;
    constexpr uint64_t ssdCapacity = 128 * 1024;
    constexpr uint64_t testOperateId = 1;
    MmcLocation ssdLoc{0, MEDIA_SSD};
    MmcLocalMemlInitInfo ssdInfo{0, ssdCapacity};

    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(defaultTtl, evictHigh, evictLow);
    ASSERT_EQ(metaMng->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    metaMng->Mount(ssdLoc, ssdInfo, blobMap);

    std::string key = "layer_wise_ssd";
    AllocOptions allocReq{SIZE_32K, 1, MEDIA_SSD, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, testOperateId, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, ssdLoc, MMC_WRITE_OK, testOperateId), MMC_OK);

    MemObjQueryInfo queryFiltered;
    EXPECT_EQ(metaMng->Query(key, testOperateId, GET_KEY_INFO_FOR_LAYER_WISE, queryFiltered), MMC_OK);
    EXPECT_TRUE(queryFiltered.blobs_.empty());
    EXPECT_FALSE(queryFiltered.valid_);

    MemObjQueryInfo queryAll;
    EXPECT_EQ(metaMng->Query(key, testOperateId, 0, queryAll), MMC_OK);
    EXPECT_EQ(queryAll.blobs_.size(), 1U);
    EXPECT_TRUE(queryAll.valid_);

    metaMng->Stop();
}

// Alloc 因碎片失败（申请大小 > 最大连续空闲块）自动触发同步强制淘汰：
// 首次淘汰释放尾部 key_0（与空洞合并为 64K 仍不足）→ 循环再次淘汰释放 key_2
// （与 [0,64K) 合并为 96K）→ 本次 Alloc 调用内重试分配成功
TEST_F(TestMmcMetaManager, AllocFragmentationFailure_TriggerForceEvict)
{
    MmcLocation loc{0, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo{0, SIZE_32K * 12};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc, locInfo, blobMap, false), MMC_OK);

    const int numKeys = 10;
    for (int i = 0; i < numKeys; ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc("trig_key_" + std::to_string(i), allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState("trig_key_" + std::to_string(i), loc, MMC_WRITE_OK, 1), MMC_OK);
    }
    // 挖洞 [32K,64K)：10 个 key 用 320K，尾部空闲 64K，最大连续空闲块 = 64K < 96K
    ASSERT_EQ(metaMng->Remove("trig_key_1"), MMC_OK);
    usleep(200000U); // 等待 Remove 异步释放完成，空洞就位

    AllocOptions bigReq{SIZE_32K * 3, 1, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc bigMeta;
    // 首次分配失败触发同步强制淘汰，清理后在本次调用内重试成功
    EXPECT_EQ(metaMng->Alloc("trig_big_key", bigReq, 1, 0, bigMeta), MMC_OK);
    // 淘汰只从 LRU 尾部进行：非尾部 key 应保留
    EXPECT_EQ(metaMng->ExistKey("trig_key_9"), MMC_OK);
    // 尾部被淘汰的 key 已删除
    EXPECT_EQ(metaMng->ExistKey("trig_key_0"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(metaMng->ExistKey("trig_key_2"), MMC_UNMATCHED_KEY);

    metaMng->Stop();
}

// 多 rank 场景：强制淘汰仅释放碎片化 rank 的 blob，不误删健康 rank 的数据。
// 布局：rank0 分配 10 个 32K key（rank0_0..rank0_9），rank1 分配 1 个 32K key（rank1_0，最先分配位于 LRU 尾部）。
// 挖洞：删除 rank0_1 在 rank0 上留下 [32K,64K) 空洞；rank0 最大连续空闲 = 32K < 64K。
// 调用 ForceEvictForFragmentation 限定 fragmentedRanks={0}：候选首位 rank1_0 无 rank0 blob → 跳过，
// 候选第二位 rank0_0 有 rank0 blob → 释放成功。rank1_0 保留不丢数据。
TEST_F(TestMmcMetaManager, ForceEvict_MultiRankOnlyReleasesFragmentedRank)
{
    MmcLocation loc0{0, MEDIA_DRAM};
    MmcLocation loc1{1, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo0{0, SIZE_32K * 11};
    MmcLocalMemlInitInfo locInfo1{SIZE_32K * 11, SIZE_32K * 11};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc0, locInfo0, blobMap, false), MMC_OK);
    ASSERT_EQ(metaMng->Mount(loc1, locInfo1, blobMap, false), MMC_OK);

    // rank1_0 最先分配 → 位于 LRU 尾部（最久未使用）
    AllocOptions rank1Req{SIZE_32K, 1, MEDIA_DRAM, {1}, 0};
    MmcMemMetaDesc rank1Meta;
    ASSERT_EQ(metaMng->Alloc("rank1_0", rank1Req, 1, 0, rank1Meta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState("rank1_0", loc1, MMC_WRITE_OK, 1), MMC_OK);

    // rank0_0..rank0_9 随后分配 → 位于 rank1_0 之前（靠近 LRU 头部）
    const int numRank0Keys = 10;
    for (int i = 0; i < numRank0Keys; ++i) {
        AllocOptions allocReq{SIZE_32K, 1, MEDIA_DRAM, {0}, 0};
        MmcMemMetaDesc objMeta;
        ASSERT_EQ(metaMng->Alloc("rank0_" + std::to_string(i), allocReq, 1, 0, objMeta), MMC_OK);
        ASSERT_EQ(metaMng->UpdateState("rank0_" + std::to_string(i), loc0, MMC_WRITE_OK, 1), MMC_OK);
    }
    // 挖洞：删除 rank0_1 在 rank0 上留下 [32K,64K) 空洞
    ASSERT_EQ(metaMng->Remove("rank0_1"), MMC_OK);
    usleep(200000U); // 等待异步释放完成，空洞就位

    // 限定 fragmentedRanks={0}：LRU 尾部候选 = [rank1_0, rank0_0]
    // rank1_0 无 rank0 blob → ForceReleaseKey 返回 false 跳过
    // rank0_0 有 rank0 blob → 释放成功，releasedCount=1 达到目标
    EXPECT_EQ(TestMmcMetaManager::ForceEvictForFragmentation(metaMng, MEDIA_DRAM, {0U}, SIZE_32K * 2), 1U);

    // rank1 的 key 未被淘汰：健康 rank 数据无丢失
    EXPECT_EQ(metaMng->ExistKey("rank1_0"), MMC_OK);
    // rank0 尾部 key 已释放
    EXPECT_EQ(metaMng->ExistKey("rank0_0"), MMC_UNMATCHED_KEY);
    // rank0 非尾部 key 保留
    EXPECT_EQ(metaMng->ExistKey("rank0_2"), MMC_OK);

    metaMng->Stop();
}

// 多副本多 rank 场景：key 在 rank0（碎片化）与 rank1（健康）各持有一个 DRAM blob，
// 强制淘汰仅释放 rank0 的 blob：key 条目保留（rank1 副本未丢）且回插 DRAM LRU 保持可淘汰。
TEST_F(TestMmcMetaManager, ForceEvict_MultiReplicaReleasesOnlyTargetRankBlob)
{
    MmcLocation loc0{0, MEDIA_DRAM};
    MmcLocation loc1{1, MEDIA_DRAM};
    MmcLocalMemlInitInfo locInfo0{0, SIZE_32K * 11};
    MmcLocalMemlInitInfo locInfo1{SIZE_32K * 11, SIZE_32K * 11};
    MmcRef<MmcMetaManager> metaMng = MmcMakeRef<MmcMetaManager>(2000, 70U, 60U);
    ASSERT_EQ(metaMng->Start(), MMC_OK);
    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobMap;
    ASSERT_EQ(metaMng->Mount(loc0, locInfo0, blobMap, false), MMC_OK);
    ASSERT_EQ(metaMng->Mount(loc1, locInfo1, blobMap, false), MMC_OK);

    // 双副本：preferredRank={0} 在 rank0 分配 1 个，剩余 1 个副本经 RandomAssign 排除 rank0 后落到 rank1
    const std::string key = "replica_key";
    AllocOptions allocReq{SIZE_32K, 2, MEDIA_DRAM, {0}, 0};
    MmcMemMetaDesc objMeta;
    ASSERT_EQ(metaMng->Alloc(key, allocReq, 1, 0, objMeta), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, loc0, MMC_WRITE_OK, 1), MMC_OK);
    ASSERT_EQ(metaMng->UpdateState(key, loc1, MMC_WRITE_OK, 1), MMC_OK);

    // 限定 fragmentedRanks={0}：仅释放 rank0 的 blob，key 计入释放数
    EXPECT_EQ(TestMmcMetaManager::ForceEvictForFragmentation(metaMng, MEDIA_DRAM, {0U}, SIZE_32K * 2), 1U);

    // key 条目保留（rank1 副本未丢）且回插 DRAM LRU 保持可淘汰
    EXPECT_EQ(metaMng->ExistKey(key), MMC_OK);
    EXPECT_EQ(MetaContainer(metaMng)->GetKeyCount(MEDIA_DRAM), 1U);

    // rank0 blob 已释放，rank1 blob 保留
    MmcMemObjMetaPtr metaObj;
    ASSERT_EQ(MetaContainer(metaMng)->Get(key, metaObj), MMC_OK);
    MmcBlobFilterPtr rank0Filter = MmcMakeRef<MmcBlobFilter>(0, MEDIA_DRAM, NONE);
    MmcBlobFilterPtr rank1Filter = MmcMakeRef<MmcBlobFilter>(1, MEDIA_DRAM, NONE);
    ASSERT_NE(rank0Filter, nullptr);
    ASSERT_NE(rank1Filter, nullptr);
    {
        std::lock_guard<std::mutex> guard(metaObj->Mutex());
        EXPECT_EQ(metaObj->GetBlobs(rank0Filter).size(), 0U);
        EXPECT_EQ(metaObj->GetBlobs(rank1Filter).size(), 1U);
    }

    metaMng->Stop();
}

// The independent migration pool is still operational while all the coordination routes are awaiting relocation tasks; stop must wait for coordination and relocation tasks to be withdrawn.
TEST_F(TestMmcMetaManager, StopWaitsForCoordinatorsAndIndependentDrainWorkers)
{
    constexpr uint64_t defaultTtl = 2000;
    constexpr uint16_t highWatermark = 70;
    constexpr uint16_t lowWatermark = 60;
    constexpr auto readyTimeout = std::chrono::seconds(2);
    auto mgr = MmcMakeRef<MmcMetaManager>(defaultTtl, highWatermark, lowWatermark);
    ASSERT_EQ(mgr->Start(), MMC_OK);
    std::promise<void> release;
    const auto gate = release.get_future().share();
    std::atomic<size_t> entered{0};
    std::vector<std::future<bool>> coordinators;
    for (int i = 0; i < METAMGR_POOL_BASE; ++i) {
        coordinators.emplace_back(CoordinatorThreadPool(mgr)->Enqueue([&mgr, &entered, gate]() {
            entered.fetch_add(1);
            gate.wait();
            auto migration = DrainThreadPool(mgr)->Enqueue([]() { return true; });
            return migration.valid() && migration.get();
        }));
    }
    const auto deadline = std::chrono::steady_clock::now() + readyTimeout;
    while (entered.load() != METAMGR_POOL_BASE && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    auto stopped = std::async(std::launch::async, [&mgr]() { mgr->Stop(); });
    release.set_value();
    for (auto &coordinator : coordinators) {
        EXPECT_TRUE(coordinator.get());
    }
    stopped.get();
    EXPECT_EQ(entered.load(), METAMGR_POOL_BASE);
    EXPECT_FALSE(DrainThreadPool(mgr)->Enqueue([]() {}).valid());
}

// A failed write has only ALLOCATED replicas. Its normal removal path still succeeds.
TEST_F(TestMmcMetaManager, SoftPinRejectsAllocatedOnlyAndAllowsWriteFailureCleanup)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    const AllocOptions opts{SIZE_32K, 1, MEDIA_DRAM, {kPinRank}, ALLOC_FORCE_BY_RANK};
    const auto id = GenerateOperateId(kPinRank);
    MmcMemMetaDesc desc;
    ASSERT_EQ(mgr->Alloc("writing", opts, id, 0, desc), MMC_OK);
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"missing", "writing"}, results), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OBJECT_NOT_EXISTS, MMC_UNMATCHED_STATE}));
    EXPECT_EQ(mgr->UpdateState("writing", {kPinRank, MEDIA_DRAM}, MMC_WRITE_FAIL, id), MMC_OK);
    MmcMemObjMetaPtr missing;
    EXPECT_EQ(MetaContainer(mgr)->Get("writing", missing), MMC_UNMATCHED_KEY);
    mgr->Stop();
}

// Exercise exact deadline and half-TTL boundaries with a synthetic monotonic clock.
TEST_F(TestMmcMetaManager, SoftPinDeadlineAndMixedTtl)
{
    MmcMemObjMeta object;
    constexpr uint64_t start = 1000, ttl = 100, shortTtl = ttl / 2;
    std::lock_guard<std::mutex> guard(object.Mutex());
    ASSERT_EQ(object.AddSoftPinRef(start, ttl), MMC_OK);
    object.TouchSoftPin(start + shortTtl);
    EXPECT_FALSE(object.IsSoftPinned(start + ttl));
    object.TouchSoftPin(start + shortTtl + 1);
    const auto renewed = start + shortTtl + 1 + ttl;
    ASSERT_TRUE(object.IsSoftPinned(renewed - 1));
    ASSERT_EQ(object.AddSoftPinRef(start + ttl, shortTtl), MMC_OK);
    EXPECT_EQ(object.SoftPinRefCount(), 2U);
    object.TouchSoftPin(renewed - 1);
    const auto deadline = renewed - 1 + ttl;
    EXPECT_TRUE(object.IsSoftPinned(deadline - 1));
    object.TouchSoftPin(deadline);
    ASSERT_TRUE(object.IsSoftPinExpired(deadline));
    ASSERT_EQ(object.AddSoftPinRef(deadline, shortTtl), MMC_OK);
    EXPECT_EQ(object.SoftPinRefCount(), 1U);
    EXPECT_FALSE(object.DecSoftPinRef(deadline + shortTtl));
    EXPECT_EQ(object.SoftPinRefCount(), 0U);

    for (const auto firstTtl : {uint64_t{0}, ttl}) {
        ASSERT_EQ(object.AddSoftPinRef(start, firstTtl), MMC_OK);
        ASSERT_EQ(object.AddSoftPinRef(start, firstTtl == 0 ? ttl : 0), MMC_OK);
        EXPECT_TRUE(object.IsSoftPinned(UINT64_MAX));
        EXPECT_FALSE(object.ClearExpiredSoftPin(UINT64_MAX));
        EXPECT_TRUE(object.DecSoftPinRef(UINT64_MAX));
        EXPECT_TRUE(object.IsSoftPinned(UINT64_MAX));
        EXPECT_TRUE(object.DecSoftPinRef(UINT64_MAX));
    }
    constexpr uint64_t oddTtl = 3;
    ASSERT_EQ(object.AddSoftPinRef(start, oddTtl), MMC_OK);
    object.TouchSoftPin(start + oddTtl - 1);
    EXPECT_TRUE(object.IsSoftPinned(start + oddTtl));
    ASSERT_EQ(object.AddSoftPinRef(UINT64_MAX - ttl, ttl), MMC_OK);
    EXPECT_TRUE(object.IsSoftPinExpired(UINT64_MAX - 1));
}

// Finite deadlines should saturate below the permanent pin sentinel.
TEST_F(TestMmcMetaManager, SoftPinPublicationSentinelsAndFiniteSaturation)
{
    constexpr auto infinite = std::numeric_limits<uint64_t>::max();
    constexpr auto lastFinite = infinite - 1;
    MmcMemObjMeta obj;
    EXPECT_EQ(obj.SoftPinExpireAtMs(), 0U);
    EXPECT_FALSE(obj.IsSoftPinned(0));
    EXPECT_FALSE(obj.IsSoftPinExpired(infinite));

    ASSERT_EQ(obj.AddSoftPinRef(0, 1), MMC_OK);
    EXPECT_EQ(obj.SoftPinExpireAtMs(), 1U);
    EXPECT_TRUE(obj.IsSoftPinned(0));
    EXPECT_TRUE(obj.IsSoftPinExpired(1));
    ASSERT_TRUE(obj.ClearExpiredSoftPin(1));

    ASSERT_EQ(obj.AddSoftPinRef(0, 0), MMC_OK);
    EXPECT_EQ(obj.SoftPinExpireAtMs(), infinite);
    EXPECT_TRUE(obj.IsSoftPinned(infinite));
    EXPECT_FALSE(obj.IsSoftPinExpired(infinite));
    ASSERT_TRUE(obj.DecSoftPinRef(infinite));

    ASSERT_EQ(obj.AddSoftPinRef(lastFinite - 20, 16), MMC_OK);
    obj.TouchSoftPin(lastFinite - 6);
    EXPECT_EQ(obj.SoftPinExpireAtMs(), lastFinite);
    ASSERT_EQ(obj.AddSoftPinRef(lastFinite - 5, infinite), MMC_OK);
    EXPECT_TRUE(obj.IsSoftPinned(lastFinite - 1));
    EXPECT_TRUE(obj.IsSoftPinExpired(lastFinite));
    EXPECT_FALSE(obj.IsSoftPinned(infinite));
    ASSERT_TRUE(obj.ClearExpiredSoftPin(lastFinite));
    obj.TouchSoftPin(lastFinite - 1);
    EXPECT_EQ(obj.SoftPinExpireAtMs(), 0U);
}

// Either order of a short add and a touch must retain the longer deadline.
// A concurrent decrease to zero must win over a touch using the old reference.
TEST_F(TestMmcMetaManager, SoftPinTouchRacesWithAddAndClear)
{
    MmcMemObjMeta obj;
    auto raceTouch = [&](uint64_t now, auto update) {
        std::promise<void> ready;
        std::atomic<bool> start{false};
        std::thread reader([&] {
            ready.set_value();
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            obj.TouchSoftPin(now);
        });
        ready.get_future().wait();
        start.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> guard(obj.Mutex());
            update();
        }
        reader.join();
    };

    for (size_t i = 0; i < 32; ++i) {
        ASSERT_EQ(obj.AddSoftPinRef(100, 100), MMC_OK);
        raceTouch(175, [&] { EXPECT_EQ(obj.AddSoftPinRef(120, 10), MMC_OK); });
        EXPECT_EQ(obj.SoftPinExpireAtMs(), 275U);
        EXPECT_EQ(obj.SoftPinRefCount(), 2U);
        ASSERT_TRUE(obj.DecSoftPinRef(180));
        raceTouch(250, [&] { EXPECT_TRUE(obj.DecSoftPinRef(250)); });
        ASSERT_EQ(obj.SoftPinExpireAtMs(), 0U);
        ASSERT_EQ(obj.SoftPinRefCount(), 0U);
    }
}

// Concurrent readers should never mistake a finite pin for permanent protection.
TEST_F(TestMmcMetaManager, SoftPinFinitePublicationNeverLooksPermanent)
{
    MmcMemObjMeta obj;
    constexpr auto infinite = std::numeric_limits<uint64_t>::max();
    std::atomic<bool> started{false}, done{false};
    auto observe = std::async(std::launch::async, [&] {
        bool sawPermanent = false;
        do {
            sawPermanent |= obj.IsSoftPinned(infinite);
            started.store(true, std::memory_order_release);
        } while (!done.load(std::memory_order_acquire));
        return sawPermanent;
    });
    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    for (size_t i = 0; i < 4096; ++i) {
        std::lock_guard<std::mutex> guard(obj.Mutex());
        EXPECT_EQ(obj.AddSoftPinRef(10, 20), MMC_OK);
        EXPECT_TRUE(obj.DecSoftPinRef(10));
    }
    done.store(true, std::memory_order_release);
    EXPECT_FALSE(observe.get());
}

// On both LRUs, unswept pins must not hide a lazy key or survive KEEP_SSD and DRAM rewarm.
TEST_F(TestMmcMetaManager, ExpiredPinLazyRemoveAndKeepSsd)
{
    const std::string key = "tiered";
    const std::vector<std::string> cold{key, "ordinary"}, warm{"ordinary", key};
    for (const auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "ordinary"));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
        const auto &container = MetaContainer(mgr);
        MmcMemObjMetaPtr obj;
        ASSERT_EQ(container->Get(key, obj), MMC_OK);
        ASSERT_EQ(mgr->AddSsdBlob(key, {kPinRank, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);
        for (auto flag : {MMC_REMOVE_FLAG_LAZY, MMC_REMOVE_FLAG_KEEP_SSD}) {
            std::vector<Result> results;
            ASSERT_EQ(mgr->SoftPinAdd({key}, results), MMC_OK);
            ASSERT_EQ(results, std::vector<Result>{MMC_OK});
            ASSERT_NO_FATAL_FAILURE(ExpirePinWithoutSweep(mgr, key));
            ASSERT_EQ(mgr->Remove(key, flag), MMC_OK);
            EXPECT_EQ(obj->SoftPinRefCount(), 0U);
            if (flag == MMC_REMOVE_FLAG_LAZY)
                EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, cold.size()), cold);
        }
        ASSERT_EQ(container->GetMediaType(key), MEDIA_NONE);
        CoordinatorThreadPool(mgr)->Destroy(); // Drain the queued DRAM removal before rewarming.
        std::unique_lock<std::mutex> guard(obj->Mutex());
        ASSERT_EQ(obj->GetBlobType(), MEDIA_SSD);
        const auto ssd = std::as_const(*obj.Get()).GetBlobs().front();
        ASSERT_EQ(ssd->UpdateState(key, kPinRank, 0, MMC_READ_START), MMC_OK);
        auto dram = AddRewarmTestBlob(mgr, key, obj, MEDIA_DRAM, ALLOCATED);
        guard.unlock();
        ASSERT_NE(dram, nullptr);
        ASSERT_EQ(ApplyDramRewarm(mgr, key, obj, ssd, dram), MMC_OK);
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, warm.size()), warm);
        mgr->Stop();
    }
}

// A sweep restores only the expired key to ordinary watermark eviction, in either LRU.
TEST_F(TestMmcMetaManager, SoftPinPeriodicExpiryAndWatermark)
{
    constexpr uint64_t ttlMs = 100;
    constexpr uint16_t high = 100, low = 50;
    for (const auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        const auto &container = MetaContainer(mgr);
        std::vector<Result> results;
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "anchor"));
        ASSERT_EQ(mgr->SoftPinAdd({"anchor"}, results, 0, 0), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "cold"));
        ASSERT_EQ(mgr->SoftPinAdd({"cold"}, results, 0, ttlMs), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
        MmcMemObjMetaPtr cold;
        ASSERT_EQ(container->Get("cold", cold), MMC_OK);
        SetPinDeadline(cold, SoftPinNowMs());
        ASSERT_FALSE(cold->IsSoftPinned());
        ASSERT_EQ(mgr->ExpireSoftPins(), 1U);
        ASSERT_EQ(mgr->ExpireSoftPins(), 0U);
        EXPECT_EQ(cold->SoftPinRefCount(), 0U);
        bool fallback = true;
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, 2, &fallback), std::vector<std::string>{"cold"});
        EXPECT_FALSE(fallback);
        std::vector<std::string> evicted;
        container->MultiLevelElimination(std::vector<std::pair<uint16_t, uint16_t>>(MEDIA_NONE, {high, low}),
                                         {MEDIA_DRAM}, {high}, [&](const auto &key, const auto &, MediaType) {
                                             evicted.emplace_back(key);
                                             return EvictResult::REMOVE;
                                         });
        EXPECT_EQ(evicted, std::vector<std::string>{"cold"});
        EXPECT_EQ(container->GetKeyCount(), 1U);
        mgr->Stop();
    }
}

// Fallback examines one candidate per shard at count one. A larger window ranks expired pins before live pins.
TEST_F(TestMmcMetaManager, SoftPinUnsweptExpiryPrecedesLiveFallback)
{
    const std::string cold = "cold";
    // Sharded LRU uses the high bits of the hash. Choose anchors on both sides of the per-shard merge.
    const auto shard = [](const std::string &key) {
        constexpr uint64_t shardSpan = UINT64_MAX / kTestShardCount + 1;
        return std::hash<std::string>{}(key) / shardSpan;
    };
    std::string sameShardAnchor, otherShardAnchor;
    constexpr size_t keySearchLimit = 256;
    for (size_t i = 0; i < keySearchLimit && (sameShardAnchor.empty() || otherShardAnchor.empty()); ++i) {
        const auto key = "anchor_" + std::to_string(i);
        if (shard(key) == shard(cold)) {
            sameShardAnchor = key;
        } else {
            otherShardAnchor = key;
        }
    }
    ASSERT_FALSE(sameShardAnchor.empty());
    ASSERT_FALSE(otherShardAnchor.empty());
    const std::vector<std::string> pins{sameShardAnchor, otherShardAnchor, cold};
    for (const auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        SCOPED_TRACE(static_cast<int>(type));
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        const auto &container = MetaContainer(mgr);
        for (const auto &key : pins) {
            ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
        }
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd(pins, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>(pins.size(), MMC_OK));
        ASSERT_NO_FATAL_FAILURE(ExpirePinWithoutSweep(mgr, cold));

        std::atomic<size_t> pinChecks{0};
        container->SetIsPinnedFunc([&pinChecks](const MmcMemObjMetaPtr &obj) {
            pinChecks.fetch_add(1, std::memory_order_relaxed);
            return obj->IsSoftPinned();
        });
        size_t firstLive = 0;
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, 1, nullptr, {kPinRank}, true, &firstLive),
                  std::vector<std::string>{sameShardAnchor});
        EXPECT_EQ(firstLive, 0U);
        const size_t nonemptyShards = type == MetaLruType::LRU ? 1 : 2;
        EXPECT_LE(pinChecks.load(), nonemptyShards);
        container->SetIsPinnedFunc([](const MmcMemObjMetaPtr &obj) { return obj->IsSoftPinned(); });
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, pins.size(), nullptr, {kPinRank}, true, &firstLive),
                  (std::vector<std::string>{cold, sameShardAnchor, otherShardAnchor}));
        EXPECT_EQ(firstLive, 1U);
        constexpr uint16_t low = 50; // Reclaim one of three objects.
        EXPECT_EQ(EvictByWatermark(mgr, low), std::vector<std::string>{cold});
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, pins.size()),
                  (std::vector<std::string>{sameShardAnchor, otherShardAnchor}));
        mgr->Stop();
    }
}

// When every pin has expired before the sweep, both lookup and watermark eviction can reach the full LRU.
TEST_F(TestMmcMetaManager, SoftPinAllUnsweptExpiryRemainsEvictable)
{
    const std::vector<std::string> pins{"cold_first", "cold_second"};
    for (const auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        SCOPED_TRACE(static_cast<int>(type));
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        for (const auto &key : pins) {
            ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
        }
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd(pins, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>(pins.size(), MMC_OK));
        for (const auto &key : pins) {
            ASSERT_NO_FATAL_FAILURE(ExpirePinWithoutSweep(mgr, key));
        }

        EXPECT_EQ(MetaContainer(mgr)->GetEvictCandidateKeys(MEDIA_DRAM, pins.size()), pins);
        EXPECT_EQ(EvictByWatermark(mgr, 0), pins);
        EXPECT_EQ(MetaContainer(mgr)->GetKeyCount(), 0U);
        mgr->Stop();
    }
}

// SoftPinAdd restarts an expired pin at one. SoftPinDec restores ordinary membership even on UNMATCHED_STATE.
// Hard remove succeeds immediately at the deadline without waiting for a sweep.
TEST_F(TestMmcMetaManager, SoftPinExpiryDuringMutation)
{
    for (const auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "key"));
        MmcMemObjMetaPtr obj;
        ASSERT_EQ(MetaContainer(mgr)->Get("key", obj), MMC_OK);
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd({"key", "key"}, results), MMC_OK);
        ASSERT_EQ(obj->SoftPinRefCount(), 2U);
        SetPinDeadline(obj, SoftPinNowMs());
        ASSERT_EQ(mgr->SoftPinAdd({"key"}, results), MMC_OK);
        ASSERT_EQ(obj->SoftPinRefCount(), 1U);
        SetPinDeadline(obj, SoftPinNowMs());
        ASSERT_EQ(mgr->SoftPinDec({"key"}, results), MMC_OK);
        EXPECT_EQ(results, std::vector<Result>{MMC_UNMATCHED_STATE});
        EXPECT_EQ(obj->SoftPinRefCount(), 0U);
        bool fallback = true;
        EXPECT_EQ(MetaContainer(mgr)->GetEvictCandidateKeys(MEDIA_DRAM, 1, &fallback), std::vector<std::string>{"key"});
        EXPECT_FALSE(fallback);
        ASSERT_EQ(mgr->SoftPinAdd({"key"}, results), MMC_OK);
        SetPinDeadline(obj, SoftPinNowMs());
        EXPECT_EQ(mgr->Remove("key"), MMC_OK);
        EXPECT_EQ(mgr->ExpireSoftPins(), 0U);
        mgr->Stop();
    }
}

// Both LRUs should revive lazy keys, renew active pins and restore expired candidates on mixed promotion.
TEST_F(TestMmcMetaManager, SoftPinBatchPromoteRestoresCandidates)
{
    for (auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        for (const auto &key : {"lazy", "live", "expired", "cold"}) {
            ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
        }
        auto &container = MetaContainer(mgr);
        ASSERT_EQ(container->Demote("lazy"), MMC_OK);
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd({"live", "expired"}, results), MMC_OK);
        ASSERT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK}));
        MmcMemObjMetaPtr live, expired;
        ASSERT_EQ(container->Get("live", live), MMC_OK);
        ASSERT_EQ(container->Get("expired", expired), MMC_OK);
        constexpr auto remainingMs = DEFAULT_SOFT_PIN_TTL_MS / 4;
        const auto deadline = SoftPinNowMs() + remainingMs;
        SetPinDeadline(live, deadline);
        SetPinDeadline(expired, SoftPinNowMs());

        ASSERT_EQ(mgr->BatchPromote({"expired", "live", "missing", "lazy", "live"}, results), MMC_OK);
        EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK, MMC_UNMATCHED_KEY, MMC_OK, MMC_OK}));
        EXPECT_GT(live->SoftPinExpireAtMs(), deadline);
        EXPECT_EQ(live->SoftPinRefCount(), 1U);
        EXPECT_EQ(expired->SoftPinRefCount(), 0U);
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, kRankBlocks),
                  (std::vector<std::string>{"cold", "expired", "lazy"}));
        mgr->Stop();
    }
}

// Rechecking a recreated key after batch lookup should return its new readable replica and renew protection.
TEST_F(TestMmcMetaManager, SoftPinBatchReadRenewsReplacement)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    const std::vector<std::string> keys{"replaced"};
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, keys.front()));
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd(keys, results), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    MmcMemObjMetaPtr fresh;
    ASSERT_EQ(MetaContainer(mgr)->Get(keys.front(), fresh), MMC_OK);
    constexpr auto remainingMs = DEFAULT_SOFT_PIN_TTL_MS / 4;
    const auto deadline = SoftPinNowMs() + remainingMs;
    SetPinDeadline(fresh, deadline);
    std::vector<MmcMemMetaDesc> metas(keys.size());
    GetByRankContext context(keys, GenerateOperateId(kPinRank), metas, {});
    context.objs.front() = MmcMakeRef<MmcMemObjMeta>();
    ClassifyFirstKey(mgr, context);
    EXPECT_EQ(context.objs.front(), fresh);
    EXPECT_EQ(metas.front().numBlobs_, 1U);
    EXPECT_GT(fresh->SoftPinExpireAtMs(), deadline);
    mgr->Stop();
}

// Single and batch access renew a live pin past its old deadline and clear an expired pin on access.
TEST_F(TestMmcMetaManager, SoftPinHotGetExistAndBatchExist)
{
    for (const auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        std::vector<Result> results;
        for (const std::string key : {"get", "exist", "batch"}) {
            SCOPED_TRACE(key);
            ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
            MmcMemObjMetaPtr obj;
            ASSERT_EQ(MetaContainer(mgr)->Get(key, obj), MMC_OK);
            ASSERT_EQ(mgr->SoftPinAdd({key}, results), MMC_OK);
            ASSERT_EQ(results, std::vector<Result>{MMC_OK});
            auto access = [&] {
                if (key == "get") {
                    MmcMemMetaDesc desc;
                    return mgr->Get(key, GenerateOperateId(kPinRank), nullptr, desc);
                }
                if (key == "exist") {
                    return mgr->ExistKey(key);
                }
                return mgr->BatchExist({key}, results);
            };
            const auto originalDeadline = SoftPinNowMs() + DEFAULT_SOFT_PIN_TTL_MS / 4;
            SetPinDeadline(obj, originalDeadline);
            ASSERT_EQ(access(), MMC_OK);
            EXPECT_TRUE(obj->IsSoftPinned(originalDeadline));
            SetPinDeadline(obj, SoftPinNowMs());
            ASSERT_EQ(access(), MMC_OK);
            EXPECT_FALSE(obj->IsSoftPinned());
            EXPECT_EQ(obj->SoftPinRefCount(), 0U);
            bool fallback = true;
            const auto keys = MetaContainer(mgr)->GetEvictCandidateKeys(MEDIA_DRAM, kRankBlocks, &fallback);
            EXPECT_FALSE(fallback);
            EXPECT_NE(std::find(keys.begin(), keys.end(), key), keys.end());
        }
        mgr->Stop();
    }
}

// All remove flags preserve pinned replicas and eviction order. BatchRemove still processes ordinary keys.
TEST_F(TestMmcMetaManager, SoftPinRefCountAndRemoveFlags)
{
    auto proxy = MmcMakeRef<MmcMetaMgrProxy>(MetaNetServerPtr{});
    constexpr uint64_t ttlMs = 2000;
    ASSERT_EQ(proxy->Start(ttlMs, 70, 60), MMC_OK);
    auto mgr = proxy->GetMetaManager();
    std::vector<std::pair<std::string, MmcMemBlobDesc>> mounted;
    ASSERT_EQ(mgr->Mount({kPinRank, MEDIA_DRAM}, {0, 16 * SIZE_32K}, mounted, false), MMC_OK);
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "key"));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "anchor"));
    ASSERT_EQ(mgr->AddSsdBlob("key", {kPinRank, 0, SIZE_32K, MEDIA_SSD, READABLE, 0}), MMC_OK);
    MmcMemObjMetaPtr obj;
    ASSERT_EQ(MetaContainer(mgr)->Get("key", obj), MMC_OK);
    const auto replicas = obj->GetBlobs();
    ASSERT_EQ(replicas.size(), 2U);
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"key", "missing", "key"}, results), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OBJECT_NOT_EXISTS, MMC_OK}));
    EXPECT_EQ(obj->SoftPinRefCount(), 2U);
    ASSERT_EQ(mgr->SoftPinAdd({"anchor"}, results), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    auto pinnedOrder = [&] { return MetaContainer(mgr)->GetEvictCandidateKeys(MEDIA_DRAM, 2, nullptr, {}, true); };
    const std::vector<std::string> expectedOrder{"key", "anchor"};
    ASSERT_EQ(pinnedOrder(), expectedOrder);
    EXPECT_EQ(mgr->Remove("key", ~uint32_t{0}), MMC_INVALID_PARAM);
    const std::vector<uint32_t> flags{0, MMC_REMOVE_FLAG_LAZY, MMC_REMOVE_FLAG_KEEP_SSD,
                                      MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD};
    for (const auto flag : flags) {
        SCOPED_TRACE(flag);
        EXPECT_EQ(mgr->Remove("key", flag), MMC_OBJECT_SOFT_PINNED);
        const auto ordinary = "ordinary_" + std::to_string(flag);
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, ordinary));
        BatchRemoveResponse response;
        ASSERT_EQ(proxy->BatchRemove(BatchRemoveRequest({"key", ordinary}, flag), response), MMC_OK);
        EXPECT_EQ(response.results_, (std::vector<Result>{MMC_OBJECT_SOFT_PINNED, MMC_OK}));
        MmcMemObjMetaPtr victim;
        if (flag & MMC_REMOVE_FLAG_LAZY) {
            ASSERT_EQ(MetaContainer(mgr)->Get(ordinary, victim), MMC_OK);
            ASSERT_EQ(mgr->Remove(ordinary), MMC_OK);
        } else {
            EXPECT_EQ(MetaContainer(mgr)->Get(ordinary, victim), MMC_UNMATCHED_KEY);
        }
        EXPECT_EQ(pinnedOrder(), expectedOrder);
        EXPECT_EQ(obj->GetBlobs(), replicas);
        EXPECT_EQ(MetaContainer(mgr)->GetMediaType("key"), MEDIA_DRAM);
        EXPECT_EQ(obj->SoftPinRefCount(), 2U);
    }
    ASSERT_EQ(mgr->SoftPinDec({"key"}, results), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_OK});
    EXPECT_EQ(mgr->Remove("key"), MMC_OBJECT_SOFT_PINNED);
    ASSERT_EQ(mgr->SoftPinDec({"key", "key", "missing"}, results), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_UNMATCHED_STATE, MMC_OBJECT_NOT_EXISTS}));
    EXPECT_FALSE(obj->IsSoftPinned());
    EXPECT_EQ(mgr->Remove("key"), MMC_OK);
    mgr->Stop();
}

// A subsequent pin cancels lazy-remove priority (including LAZY|KEEP_SSD) and revives the key.
TEST_F(TestMmcMetaManager, SoftPinAddRevivesLazyKeepSsd)
{
    for (auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        SCOPED_TRACE(static_cast<int>(type));
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "cold"));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "revived"));
        MmcMemObjMetaPtr object;
        auto &container = MetaContainer(mgr);
        ASSERT_EQ(container->Get("revived", object), MMC_OK);
        ASSERT_EQ(mgr->Remove("revived", MMC_REMOVE_FLAG_LAZY), MMC_OK);
        ASSERT_EQ(mgr->Remove("revived", MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD), MMC_OK);
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, 2), (std::vector<std::string>{"revived", "cold"}));

        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd({"revived"}, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
        ASSERT_EQ(mgr->SoftPinDec({"revived"}, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
        EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, 2), (std::vector<std::string>{"cold", "revived"}));
        EvictLeastRecentlyUsedDramOnce(mgr);
        EXPECT_EQ(mgr->ExistKey("revived"), MMC_UNMATCHED_KEY);
        mgr->Stop();
    }
}

// Deliver a pin after TryLazyRemove's preliminary check and before the real LRU demotion acquires its locks.
TEST_F(TestMmcMetaManager, SoftPinWinsDuringLazyKeepSsdRemove)
{
    using Lru = MmcMetaContainerLRU<std::string_view, MmcMemObjMetaPtr>;
    struct PinBeforeDemote : Lru {
        using Lru::Lru;
        std::function<void()> pin;
        Result DemoteIfMatch(const std::string_view &key, const MmcMemObjMetaPtr &expected) override
        {
            pin();
            EXPECT_TRUE(expected->IsSoftPinned());
            return Lru::DemoteIfMatch(key, expected);
        }
    };
    auto mgr = MmcMakeRef<MmcMetaManager>(0, 70, 60);
    auto container = MmcMakeRef<PinBeforeDemote>([](const auto &) { return MEDIA_DRAM; });
    MetaContainer(mgr) = container.Get();
    container->SetIsPinnedFunc([](const auto &obj) { return obj->IsSoftPinned(); });
    auto object = MmcMakeRef<MmcMemObjMeta>();
    object->SetKey("race");
    ASSERT_EQ(object->AddBlob(MmcMakeRef<MmcMemBlob>(kPinRank, 0, SIZE_32K, MEDIA_DRAM, READABLE, SIZE_32K)), MMC_OK);
    ASSERT_EQ(container->Insert(object->Key(), object), MMC_OK);
    container->pin = [&] {
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd({"race"}, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    };
    EXPECT_EQ(mgr->Remove("race", MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD), MMC_OBJECT_SOFT_PINNED);
    EXPECT_EQ(object->SoftPinRefCount(), 1U);
    EXPECT_EQ(container->GetMediaType("race"), MEDIA_DRAM);
}

// Saturation leaves the count intact. RemoveAll clears the container even at maximum count.
TEST_F(TestMmcMetaManager, SoftPinOverflowAndRemoveAll)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "full"));
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(mgr)->Get("full", object), MMC_OK);
    ASSERT_EQ(MetaContainer(mgr)->UpdateIfMatch("full", object,
                                                [](const auto &value) {
                                                    SetPinCount(value, UINT32_MAX - 1);
                                                    return MMC_OK;
                                                }),
              MMC_OK);
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"full", "full"}, results), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_ERROR}));
    EXPECT_EQ(object->SoftPinRefCount(), UINT32_MAX);
    ASSERT_EQ(mgr->RemoveAll(), MMC_OK);
    EXPECT_EQ(MetaContainer(mgr)->GetKeyCount(), 0U);
    mgr->Stop();
}

// Check the live replica set as well as the LRU tier. An outstanding reference survives SSD parking.
TEST_F(TestMmcMetaManager, SoftPinReadabilityAndDecOnSsd)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "tiered"));
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(mgr)->Get("tiered", object), MMC_OK);
    auto ssd = MmcMakeRef<MmcMemBlob>(kPinRank, 0, SIZE_32K, MEDIA_SSD, READABLE, 0);
    ASSERT_EQ(object->AddBlob(ssd), MMC_OK);
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"tiered"}, results), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    EXPECT_EQ(mgr->Remove("tiered", MMC_REMOVE_FLAG_KEEP_SSD), MMC_OBJECT_SOFT_PINNED);
    const auto filter = MmcMakeRef<MmcBlobFilter>(kPinRank, MEDIA_DRAM, READABLE);
    std::vector<MmcMemBlobPtr> removed;
    {
        std::lock_guard<std::mutex> lock(object->Mutex());
        removed = object->DetachBlobs(filter);
    }
    ASSERT_EQ(removed.size(), 1U);
    object->FinalizeBlobs("tiered", GlobalAllocator(mgr), removed, false);
    ASSERT_EQ(mgr->SoftPinAdd({"tiered"}, results), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_UNMATCHED_STATE});
    ASSERT_EQ(MetaContainer(mgr)->RemoveFromLru("tiered", MEDIA_DRAM), MMC_OK);
    ASSERT_EQ(mgr->SoftPinAdd({"tiered"}, results), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_UNMATCHED_STATE});
    ASSERT_EQ(mgr->SoftPinDec({"tiered"}, results), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_OK});
    EXPECT_EQ(object->SoftPinRefCount(), 0U);
    mgr->Stop();
}

// Rewarm must release the object mutex before InsertLru checks pin state under the container locks.
TEST_F(TestMmcMetaManager, SoftPinRewarmUnlocksObjectAtLruInsertion)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    const std::string key = "rewarm_lock_order";
    auto object = MmcMakeRef<MmcMemObjMeta>();
    object->SetKey(key);
    auto ssd = MmcMakeRef<MmcMemBlob>(kPinRank, 0, SIZE_32K, MEDIA_SSD, READABLE, 0);
    ASSERT_EQ(object->AddBlob(ssd), MMC_OK);
    ASSERT_EQ(MetaContainer(mgr)->Insert(object->Key(), object), MMC_OK);
    ASSERT_EQ(ssd->UpdateState(key, kPinRank, 0, MMC_READ_START), MMC_OK);
    auto dram = AddRewarmTestBlob(mgr, key, object, MEDIA_DRAM, ALLOCATED);
    ASSERT_NE(dram, nullptr);

    bool checked = false;
    MetaContainer(mgr)->SetIsPinnedFunc([&checked](const MmcMemObjMetaPtr &current) {
        checked = true;
        // Probe from a different thread so a regression fails without relocking a mutex owned by this thread.
        EXPECT_TRUE(std::async(std::launch::async, [current] {
                        std::unique_lock<std::mutex> lock(current->Mutex(), std::try_to_lock);
                        return lock.owns_lock();
                    }).get());
        return current->IsSoftPinned();
    });
    EXPECT_EQ(ApplyDramRewarm(mgr, key, object, ssd, dram), MMC_OK);
    EXPECT_TRUE(checked);
    EXPECT_EQ(MetaContainer(mgr)->GetMediaType(key), MEDIA_DRAM);
    mgr->Stop();
}

// Removing the last SSD replica of a pinned object must free the key for a new allocation.
TEST_F(TestMmcMetaManager, SoftPinLastSsdRemovalAllowsKeyReuse)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    const std::string key = "pinned_ssd";
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(mgr)->Get(key, object), MMC_OK);
    auto ssd = MmcMakeRef<MmcMemBlob>(kPinRank, 0, SIZE_32K, MEDIA_SSD, READABLE, 0);
    ASSERT_EQ(object->AddBlob(ssd), MMC_OK);
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({key}, results), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    ASSERT_EQ(ForceEvictForFragmentation(mgr, MEDIA_DRAM, {kPinRank}, kFragmentAllocation), 1U);
    ASSERT_EQ(object->NumBlobs(), 1U);
    ASSERT_EQ(object->SoftPinRefCount(), 1U);

    EXPECT_EQ(mgr->RemoveSsdBlob(key, kPinRank), MMC_OK);
    EXPECT_EQ(object->NumBlobs(), 0U);
    MmcMemObjMetaPtr found;
    EXPECT_EQ(MetaContainer(mgr)->Get(key, found), MMC_UNMATCHED_KEY);
    EXPECT_EQ(mgr->ExistKey(key), MMC_UNMATCHED_KEY);
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
    mgr->Stop();
}

// Drain uses ordinary replicas on draining and destination ranks before pinned fallback, even with colder off-rank keys.
TEST_F(TestMmcMetaManager, SoftPinDrainPrefersUnpinnedTargetsBeforeFallback)
{
    constexpr uint32_t drainingRank = 2;
    constexpr uint64_t capacity = kRankBlocks * SIZE_32K;
    for (auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        SCOPED_TRACE(static_cast<int>(type));
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        std::vector<std::pair<std::string, MmcMemBlobDesc>> mounted;
        ASSERT_EQ(mgr->Mount({drainingRank, MEDIA_DRAM}, {drainingRank * capacity, capacity}, mounted, false), MMC_OK);
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "unrelated", kHealthyRank));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "pinned", kPinRank));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "source", drainingRank));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "destination", kPinRank));
        std::vector<Result> results;
        ASSERT_EQ(mgr->SoftPinAdd({"pinned"}, results), MMC_OK);
        ASSERT_EQ(results, std::vector<Result>{MMC_OK});
        GlobalAllocator(mgr)->StartDraining({drainingRank});

        const auto first = EvictDramForDrain(mgr, SIZE_32K);
        EXPECT_EQ(first.bytes, SIZE_32K);
        EXPECT_EQ(mgr->ExistKey("source"), MMC_UNMATCHED_KEY);
        EXPECT_EQ(mgr->ExistKey("pinned"), MMC_OK);

        const auto rest = EvictDramForDrain(mgr, 2 * SIZE_32K);
        EXPECT_EQ(rest.bytes, 2 * SIZE_32K);
        EXPECT_EQ(rest.keys, 2U);
        EXPECT_EQ(mgr->ExistKey("destination"), MMC_UNMATCHED_KEY);
        EXPECT_EQ(mgr->ExistKey("pinned"), MMC_UNMATCHED_KEY);
        EXPECT_EQ(mgr->ExistKey("unrelated"), MMC_OK);
        mgr->Stop();
    }
}

// Release a hotter unpinned target first, then require the pinned target's read lease to end.
TEST_F(TestMmcMetaManager, SoftPinFragmentedRankPrefersUnpinnedAndHonorsLease)
{
    for (auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        SCOPED_TRACE(static_cast<int>(type));
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        ASSERT_NO_FATAL_FAILURE(SetupFragmentedPinnedRank0(mgr));
        auto release = [&] { return ForceEvictForFragmentation(mgr, MEDIA_DRAM, {kPinRank}, kFragmentAllocation); };
        GlobalAllocator(mgr)->StartDraining({kPinRank});
        EXPECT_EQ(release(), 0U);
        GlobalAllocator(mgr)->StopDraining({kPinRank});
        EXPECT_EQ(release(), 1U);
        EXPECT_EQ(mgr->ExistKey("ordinary"), MMC_UNMATCHED_KEY);
        EXPECT_EQ(mgr->ExistKey("pinned"), MMC_OK);
        const auto id = GenerateOperateId(kPinRank);
        MemObjQueryInfo info;
        ASSERT_EQ(mgr->AddLease("pinned", id, 0, info), MMC_OK);
        EXPECT_EQ(release(), 0U);
        ASSERT_EQ(mgr->RemoveLease("pinned", id), MMC_OK);
        EXPECT_EQ(release(), 1U);
        EXPECT_EQ(mgr->ExistKey("pinned"), MMC_UNMATCHED_KEY);
        EXPECT_EQ(mgr->ExistKey("healthy"), MMC_OK);
        mgr->Stop();
    }
}

// Invalid batches bypass caching. Compress uniform results, skip all-pinned defrag and preserve replay at capacity.
TEST_F(TestMmcMetaManager, SoftPinCacheWindowsAndDefrag)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    const std::string key(BatchSoftPinRequest::MAX_KEY_LEN, 'k');
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, key));
    constexpr uint64_t longId = 1, shortId = 2, nextId = 3;
    constexpr uint32_t retryMs = 2000;
    std::vector<Result> results;
    EXPECT_EQ(mgr->SoftPinAdd({key, key + "x"}, results, longId), MMC_INVALID_PARAM);
    EXPECT_EQ(RequestCount(mgr), 0U);
    ASSERT_EQ(mgr->SoftPinAdd({key, key}, results, longId), MMC_OK);
    ASSERT_EQ(mgr->SoftPinAdd({key, "missing"}, results, shortId, 0, retryMs), MMC_OK);
    ASSERT_NO_FATAL_FAILURE(CheckSoftPinCache(mgr, shortId));
    EXPECT_EQ(mgr->SoftPinDec({key, "missing"}, results, nextId), MMC_EXCEED_CAPACITY);
    ASSERT_EQ(mgr->SoftPinAdd({key, key}, results, longId), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK}));
    mgr->Stop();
}

// A full cache preserves live replays and rejects new mutations until an entry expires.
TEST_F(TestMmcMetaManager, SoftPinIdempotencyCacheContract)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "a"));
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(mgr)->Get("a", object), MMC_OK);
    constexpr uint64_t id = 1;
    const std::vector<std::string> keys{"a", "later"};
    const std::vector<Result> original{MMC_OK, MMC_OBJECT_NOT_EXISTS};
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd(keys, results, id), MMC_OK);
    EXPECT_EQ(results, original);
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "later"));
    ASSERT_EQ(mgr->SoftPinAdd(keys, results, id), MMC_OK);
    EXPECT_EQ(results, original);
    EXPECT_EQ(mgr->SoftPinAdd(keys, results, id, 0), MMC_INVALID_PARAM);
    EXPECT_EQ(mgr->SoftPinDec(keys, results, id), MMC_INVALID_PARAM);
    EXPECT_EQ(mgr->SoftPinAdd({"a"}, results, id), MMC_INVALID_PARAM);
    EXPECT_EQ(mgr->SoftPinAdd({"later", "a"}, results, id), MMC_INVALID_PARAM);
    EXPECT_EQ(object->SoftPinRefCount(), 1U);
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(mgr->SoftPinAdd({"a"}, results, 0), MMC_OK);
        EXPECT_EQ(results, std::vector<Result>{MMC_OK});
    }
    EXPECT_EQ(RequestCount(mgr), 1U);
    EXPECT_EQ(object->SoftPinRefCount(), 3U);
    ExpireOldestRequest(mgr);
    ASSERT_EQ(mgr->SoftPinAdd(keys, results, id), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK}));
    EXPECT_EQ(object->SoftPinRefCount(), 4U);

    constexpr uint64_t second = id + 1;
    ASSERT_EQ(mgr->SoftPinDec({"a"}, results, second), MMC_OK);
    ASSERT_EQ(mgr->SoftPinDec({"a"}, results, second), MMC_OK);
    EXPECT_EQ(object->SoftPinRefCount(), 3U);
    // Empty payloads exercise real admission cheaply; the first ID is still resident at exact capacity.
    for (uint64_t request = second + 1; request <= kCacheCapacity; ++request) {
        ASSERT_EQ(mgr->SoftPinAdd({}, results, request), MMC_OK);
    }
    ASSERT_EQ(RequestCount(mgr), kCacheCapacity);
    constexpr uint64_t next = kCacheCapacity + 1;
    ASSERT_EQ(mgr->SoftPinAdd(keys, results, next), MMC_EXCEED_CAPACITY);
    EXPECT_EQ(results, (std::vector<Result>{MMC_EXCEED_CAPACITY, MMC_EXCEED_CAPACITY}));
    EXPECT_EQ(object->SoftPinRefCount(), 3U);

    ASSERT_EQ(mgr->SoftPinAdd(keys, results, id), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK}));
    EXPECT_EQ(object->SoftPinRefCount(), 3U);

    ExpireOldestRequest(mgr);
    ASSERT_EQ(mgr->SoftPinAdd(keys, results, next), MMC_OK);
    EXPECT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK}));
    EXPECT_EQ(object->SoftPinRefCount(), 4U);
    ASSERT_EQ(mgr->SoftPinDec({"a"}, results, second), MMC_OK);
    EXPECT_EQ(object->SoftPinRefCount(), 4U);
    EXPECT_EQ(RequestCount(mgr), kCacheCapacity);
    mgr->Stop();
}

// Simultaneous deliveries of one request produce one reference and the same per-key results for every caller.
TEST_F(TestMmcMetaManager, SoftPinConcurrentReplay)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "key"));
    constexpr size_t workers = 8;
    constexpr uint64_t id = 42;
    std::promise<void> start;
    auto ready = start.get_future().share();
    std::vector<std::future<std::vector<Result>>> calls;
    for (size_t i = 0; i < workers; ++i) {
        calls.emplace_back(std::async(std::launch::async, [&, ready] {
            ready.wait();
            std::vector<Result> results;
            EXPECT_EQ(mgr->SoftPinAdd({"key"}, results, id), MMC_OK);
            return results;
        }));
    }
    start.set_value();
    for (auto &call : calls)
        EXPECT_EQ(call.get(), std::vector<Result>{MMC_OK});
    MmcMemObjMetaPtr object;
    ASSERT_EQ(MetaContainer(mgr)->Get("key", object), MMC_OK);
    EXPECT_EQ(object->SoftPinRefCount(), 1U);
    mgr->Stop();
}

// A concurrent hard remove and add have just two outcomes: a missing key, or a retained, pinned key.
TEST_F(TestMmcMetaManager, SoftPinRacesHardRemove)
{
    for (auto type : {MetaLruType::LRU, MetaLruType::SHARDED_LRU}) {
        MmcMetaManagerPtr mgr;
        ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, type));
        ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "race"));
        std::promise<void> begin;
        auto ready = begin.get_future().share();
        auto remove = std::async(std::launch::async, [&] {
            ready.wait();
            return mgr->Remove("race");
        });
        auto pin = std::async(std::launch::async, [&] {
            ready.wait();
            std::vector<Result> results;
            EXPECT_EQ(mgr->SoftPinAdd({"race"}, results), MMC_OK);
            return results;
        });
        begin.set_value();
        const Result removeResult = remove.get();
        const auto results = pin.get();
        ASSERT_EQ(results.size(), 1U);
        MmcMemObjMetaPtr value;
        if (removeResult == MMC_OK) {
            EXPECT_TRUE(results.front() == MMC_OBJECT_NOT_EXISTS || results.front() == MMC_UNMATCHED_KEY);
            EXPECT_EQ(MetaContainer(mgr)->Get("race", value), MMC_UNMATCHED_KEY);
        } else {
            EXPECT_EQ(removeResult, MMC_OBJECT_SOFT_PINNED);
            EXPECT_EQ(results.front(), MMC_OK);
            ASSERT_EQ(MetaContainer(mgr)->Get("race", value), MMC_OK);
            EXPECT_EQ(value->SoftPinRefCount(), 1U);
        }
        mgr->Stop();
    }
}

// Replaying an old add after key recreation returns the original result without pinning the replacement.
TEST_F(TestMmcMetaManager, SoftPinReplayDoesNotModifyReplacement)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "reused"));
    constexpr uint64_t addId = 101, decId = 102;
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"reused"}, results, addId), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    ASSERT_EQ(mgr->SoftPinDec({"reused"}, results, decId), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});
    ASSERT_EQ(mgr->Remove("reused"), MMC_OK);
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "reused", kHealthyRank));
    MmcMemObjMetaPtr replacement;
    ASSERT_EQ(MetaContainer(mgr)->Get("reused", replacement), MMC_OK);
    ASSERT_EQ(mgr->SoftPinAdd({"reused"}, results, addId), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_OK});
    EXPECT_EQ(replacement->SoftPinRefCount(), 0U);
    ASSERT_EQ(mgr->SoftPinDec({"reused"}, results, decId), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_OK});
    EXPECT_EQ(mgr->Remove("reused"), MMC_OK);
    mgr->Stop();
}

// Dead-rank drain via MmcRankBlobIndex + EraseIfEmptyBatch must clean soft-pinned empty metas and keep index balanced.
TEST_F(TestMmcMetaManager, DeadRankDrainCleansSoftPinnedKeyAndRejectsUnavailablePin)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, MetaLruType::SHARDED_LRU));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "dead_pinned", kPinRank));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "healthy_pinned", kHealthyRank));

    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"dead_pinned", "healthy_pinned"}, results), MMC_OK);
    ASSERT_EQ(results, (std::vector<Result>{MMC_OK, MMC_OK}));

    // Unmount dead rank: drain must remove dead_pinned despite SoftPin and keep healthy_pinned intact.
    ASSERT_EQ(mgr->Unmount(MmcLocation{kPinRank, MEDIA_DRAM}, true), MMC_OK);
    EXPECT_EQ(mgr->ExistKey("dead_pinned"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(mgr->ExistKey("healthy_pinned"), MMC_OK);
    const auto audit = mgr->AuditRankBlobIndex();
    EXPECT_EQ(audit.first, 1U);
    EXPECT_EQ(audit.second, 1U);

    // Pinning a key whose only memory replica is on an unavailable rank is rejected.
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "unavailable_key", kHealthyRank));
    GlobalAllocator(mgr)->MarkUnavailable(kHealthyRank);
    ASSERT_EQ(mgr->SoftPinAdd({"unavailable_key"}, results), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_UNMATCHED_STATE});
    GlobalAllocator(mgr)->ClearUnavailable(kHealthyRank);
    mgr->Stop();
}

// Standby fast reset (EraseAllForReset) must clear softPinCache_ so a re-elected leader does not replay stale results.
TEST_F(TestMmcMetaManager, SoftPinEraseAllForResetClearsRequestIdCache)
{
    MmcMetaManagerPtr mgr;
    ASSERT_NO_FATAL_FAILURE(StartTestManager(mgr, MetaLruType::SHARDED_LRU));
    ASSERT_NO_FATAL_FAILURE(WriteReadable(mgr, "reset_key", kHealthyRank));

    constexpr uint64_t reqId = 77901;
    std::vector<Result> results;
    ASSERT_EQ(mgr->SoftPinAdd({"reset_key"}, results, reqId), MMC_OK);
    ASSERT_EQ(results, std::vector<Result>{MMC_OK});

    ASSERT_EQ(mgr->EraseAllForReset(), MMC_OK);
    EXPECT_EQ(mgr->ExistKey("reset_key"), MMC_UNMATCHED_KEY);

    // Same requestId after reset must execute fresh (object gone -> MMC_OBJECT_NOT_EXISTS), not replay cached MMC_OK.
    ASSERT_EQ(mgr->SoftPinAdd({"reset_key"}, results, reqId), MMC_OK);
    EXPECT_EQ(results, std::vector<Result>{MMC_OBJECT_NOT_EXISTS});
    mgr->Stop();
}

// Multi-location HBM, DRAM and SSD Mount should rebuild once with exactly one blob per key and descriptor.
TEST_F(TestMmcMetaManager, MountLocsRebuildsEachDescExactlyOnce)
{
    constexpr uint32_t rank = 3U;
    constexpr uint64_t blobSize = 4096U;
    MmcRef<MmcMetaManager> mgr = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(mgr->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("mount_all_key_0", MmcMemBlobDesc{rank, 0U, blobSize, MEDIA_HBM});
    blobList.emplace_back("mount_all_key_0", MmcMemBlobDesc{rank, 32U * blobSize, blobSize, MEDIA_DRAM});
    blobList.emplace_back("mount_all_key_0", MmcMemBlobDesc{rank, 64U * blobSize, blobSize, MEDIA_SSD});
    blobList.emplace_back("mount_all_key_1", MmcMemBlobDesc{rank, blobSize, blobSize, MEDIA_HBM});
    blobList.emplace_back("mount_all_key_1", MmcMemBlobDesc{rank, 33U * blobSize, blobSize, MEDIA_DRAM});
    ASSERT_EQ(mgr->Mount({{rank, MEDIA_HBM}, {rank, MEDIA_DRAM}},
                         {{0U, 32U * blobSize}, {32U * blobSize, 32U * blobSize}}, blobList, StorageOptions{}, false),
              MMC_OK);

    ASSERT_EQ(MetaContainer(mgr)->GetKeyCount(), 2U);
    MmcMemObjMetaPtr objMeta;
    ASSERT_EQ(MetaContainer(mgr)->Get("mount_all_key_0", objMeta), MMC_OK);
    EXPECT_EQ(objMeta->NumBlobs(), 3U);
    ASSERT_EQ(MetaContainer(mgr)->Get("mount_all_key_1", objMeta), MMC_OK);
    EXPECT_EQ(objMeta->NumBlobs(), 2U);
    mgr->Stop();
}

// BuildFromBlobs should remove out-of-range DRAM GVAs before rebuild to prevent stale metadata.
TEST_F(TestMmcMetaManager, MountLocsSkipsInvalidDescBeforeRebuild)
{
    constexpr uint32_t rank = 5U;
    constexpr uint64_t blobSize = 4096U;
    constexpr uint64_t dramCapacity = 32U * blobSize;
    MmcRef<MmcMetaManager> mgr = MmcMakeRef<MmcMetaManager>(2000U, 70U, 60U);
    ASSERT_EQ(mgr->Start(), MMC_OK);

    std::vector<std::pair<std::string, MmcMemBlobDesc>> blobList;
    blobList.emplace_back("mount_invalid_key_0", MmcMemBlobDesc{rank, 0U, blobSize, MEDIA_HBM});
    // Drop invalid DRAM descriptors exceeding allocator capacity from blobList after validation fails.
    blobList.emplace_back("mount_invalid_key_0", MmcMemBlobDesc{rank, 64U * dramCapacity, blobSize, MEDIA_DRAM});
    ASSERT_EQ(mgr->Mount({{rank, MEDIA_HBM}, {rank, MEDIA_DRAM}}, {{0U, dramCapacity}, {32U * blobSize, dramCapacity}},
                         blobList, StorageOptions{}, false),
              MMC_OK);

    MmcMemObjMetaPtr objMeta;
    ASSERT_EQ(MetaContainer(mgr)->Get("mount_invalid_key_0", objMeta), MMC_OK);
    // Only valid HBM remains because the invalid DRAM descriptor never reaches metadata.
    EXPECT_EQ(objMeta->NumBlobs(), 1U);
    mgr->Stop();
}

} // namespace mmc
} // namespace ock
