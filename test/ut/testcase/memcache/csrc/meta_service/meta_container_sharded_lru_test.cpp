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
#include "mmc_meta_container_sharded_lru.cpp"
#include "mmc_mem_obj_meta.h"
#include "mmc_meta_container.h"
#include "mmc_thread_pool.h"
#include "gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace ock::mmc;
using namespace testing;

class TestMmcMetaContainerShardedLRU : public Test {
protected:
    using Container = MmcMetaContainerShardedLRU<std::string, int>;
    std::unique_ptr<Container> container;

    void SetUp() override
    {
        auto getTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
        container = std::make_unique<Container>(getTypeFunc, MMC_DEFAULT_META_LRU_SHARD_COUNT);
    }
};

TEST_F(TestMmcMetaContainerShardedLRU, InsertAndGet)
{
    constexpr int valueFirst = 100;
    constexpr int valueSecond = 200;
    EXPECT_EQ(container->Insert("key1", valueFirst), MMC_OK);
    EXPECT_EQ(container->Insert("key2", valueSecond), MMC_OK);
    EXPECT_EQ(container->Insert("key1", valueSecond), MMC_DUPLICATED_OBJECT);

    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_OK);
    EXPECT_EQ(value, valueFirst);
    EXPECT_EQ(container->Get("key2", value), MMC_OK);
    EXPECT_EQ(value, valueSecond);
    EXPECT_EQ(container->Get("key3", value), MMC_UNMATCHED_KEY);
}

TEST_F(TestMmcMetaContainerShardedLRU, Erase)
{
    constexpr int valueFirst = 100;
    constexpr int valueSecond = 200;
    container->Insert("key1", valueFirst);
    container->Insert("key2", valueSecond);

    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->Erase("key3"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->Get("key2", value), MMC_OK);
    EXPECT_EQ(value, valueSecond);
}

TEST_F(TestMmcMetaContainerShardedLRU, GetAllKeysAndIterateIf)
{
    constexpr int keyCount = 50;
    constexpr int valueStep = 10;
    constexpr int valueThreshold = 200;
    for (int i = 0; i < keyCount; ++i) {
        container->Insert(std::string("key") + std::to_string(i), i * valueStep);
    }

    std::vector<std::string> keys;
    container->GetAllKeys(keys);
    EXPECT_EQ(keys.size(), static_cast<size_t>(keyCount));

    std::map<std::string, int> matched;
    container->IterateIf([valueThreshold](const std::string &, const int &value) { return value >= valueThreshold; },
                         matched);
    EXPECT_EQ(matched.size(), static_cast<size_t>(keyCount - valueThreshold / valueStep));
}

// Parallel IterateIf: Merge independent output results for each shell after the injection thread pool, semantics consistent with string
TEST_F(TestMmcMetaContainerShardedLRU, IterateIfParallelMatchesSerial)
{
    constexpr int keyCount = 200;
    constexpr int valueThreshold = 100;
    for (int i = 0; i < keyCount; ++i) {
        container->Insert(std::string("pk") + std::to_string(i), i);
    }
    auto matchFunc = [valueThreshold](const std::string &, const int &value) { return value >= valueThreshold; };

    std::map<std::string, int> serial;
    container->IterateIf(matchFunc, serial);

    auto pool = MmcMakeRef<MmcThreadPool>("iter_pool", 8);
    ASSERT_NE(pool, nullptr);
    ASSERT_EQ(pool->Start(), MMC_OK);
    container->SetShardLruPool(pool);

    std::map<std::string, int> parallel;
    container->IterateIf(matchFunc, parallel);
    container->SetShardLruPool(nullptr);
    pool->Destroy();

    EXPECT_EQ(parallel.size(), serial.size());
    EXPECT_TRUE(parallel == serial);
}

TEST_F(TestMmcMetaContainerShardedLRU, EraseIf)
{
    constexpr int keyCount = 40;
    constexpr int eraseBelow = 20;
    for (int i = 0; i < keyCount; ++i) {
        container->Insert(std::string("k") + std::to_string(i), i);
    }
    container->EraseIf([eraseBelow](const std::string &, const int &value) { return value < eraseBelow; });

    std::vector<std::string> keys;
    container->GetAllKeys(keys);
    EXPECT_EQ(keys.size(), static_cast<size_t>(keyCount - eraseBelow));
}

TEST_F(TestMmcMetaContainerShardedLRU, EraseAll)
{
    constexpr int keyCount = 30;
    for (int i = 0; i < keyCount; ++i) {
        container->Insert(std::string("k") + std::to_string(i), i);
    }

    int removedCount = 0;
    container->EraseAll([&removedCount](const std::string &, const int &) { removedCount++; });
    EXPECT_EQ(removedCount, keyCount);

    std::vector<std::string> keys;
    container->GetAllKeys(keys);
    EXPECT_TRUE(keys.empty());
}

// Pooled EraseAll should clear shards concurrently with the same per-key removeFunc semantics as serial execution.
// Use atomic counts because shard workers invoke removeFunc concurrently.
TEST_F(TestMmcMetaContainerShardedLRU, EraseAllWithPoolClearsAllShards)
{
    constexpr int keyCount = 300;
    for (int i = 0; i < keyCount; ++i) {
        container->Insert(std::string("pk") + std::to_string(i), i);
    }

    auto pool = MmcMakeRef<MmcThreadPool>("erase_all_pool", 8);
    ASSERT_NE(pool, nullptr);
    ASSERT_EQ(pool->Start(), MMC_OK);
    container->SetShardLruPool(pool);

    std::atomic<int> removedCount{0};
    ASSERT_EQ(container->EraseAll([&removedCount](const std::string &, const int &) { removedCount++; }), MMC_OK);
    container->SetShardLruPool(nullptr);
    pool->Destroy();

    EXPECT_EQ(removedCount.load(), keyCount);
    std::vector<std::string> keys;
    container->GetAllKeys(keys);
    EXPECT_TRUE(keys.empty());
}

TEST_F(TestMmcMetaContainerShardedLRU, FactoryCreatesConfiguredContainer)
{
    using LruContainer = MmcMetaContainerLRU<std::string, int>;
    using ShardedLruContainer = MmcMetaContainerShardedLRU<std::string, int>;
    using TreeContainer = MmcMetaContainerTree<std::string, int>;
    auto getTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
    auto lru = MmcMetaContainerFactory<std::string, int>::Create(MetaLruType::LRU, getTypeFunc,
                                                                 MMC_DEFAULT_META_LRU_SHARD_COUNT);
    auto shardedLru = MmcMetaContainerFactory<std::string, int>::Create(MetaLruType::SHARDED_LRU, getTypeFunc,
                                                                        MMC_DEFAULT_META_LRU_SHARD_COUNT);
    auto tree = MmcMetaContainerFactory<std::string, int>::Create(MetaLruType::TREE, getTypeFunc,
                                                                  MMC_DEFAULT_META_LRU_SHARD_COUNT);

    ASSERT_NE(lru.Get(), nullptr);
    ASSERT_NE(shardedLru.Get(), nullptr);
    ASSERT_NE(tree.Get(), nullptr);
    EXPECT_NE(dynamic_cast<LruContainer *>(lru.Get()), nullptr);
    EXPECT_NE(dynamic_cast<ShardedLruContainer *>(shardedLru.Get()), nullptr);
    EXPECT_NE(dynamic_cast<TreeContainer *>(tree.Get()), nullptr);
}

TEST_F(TestMmcMetaContainerShardedLRU, FifoFactoryKeepsGlobalInsertionOrderAfterPromote)
{
    auto getTypeFunc = [](const int &) -> MediaType { return MEDIA_DRAM; };
    auto fifo = MmcMetaContainerFactory<std::string, int>::Create(
        MetaLruType::SHARDED_LRU, getTypeFunc, MMC_DEFAULT_META_LRU_SHARD_COUNT, true);
    ASSERT_NE(fifo.Get(), nullptr);

    ASSERT_EQ(fifo->Insert("key1", 1), MMC_OK);
    ASSERT_EQ(fifo->Insert("key2", 2), MMC_OK);
    ASSERT_EQ(fifo->Insert("key3", 3), MMC_OK);
    ASSERT_EQ(fifo->Promote("key1"), MMC_OK);

    EXPECT_EQ(fifo->GetEvictCandidateKeys(MEDIA_DRAM, 3U),
              (std::vector<std::string>{"key1", "key2", "key3"}));
}

TEST_F(TestMmcMetaContainerShardedLRU, GetGlobalEvictCandidateKeys)
{
    constexpr size_t keyCount = 24;
    constexpr size_t candidateCount = 6;
    for (size_t i = 0; i < keyCount; ++i) {
        ASSERT_EQ(container->Insert("key" + std::to_string(i), static_cast<int>(i)), MMC_OK);
    }

    EXPECT_EQ(container->GetKeyCount(MEDIA_DRAM), keyCount);
    const auto keys = container->GetEvictCandidateKeys(MEDIA_DRAM, candidateCount);
    ASSERT_EQ(keys.size(), candidateCount);
    for (size_t i = 0; i < candidateCount; ++i) {
        EXPECT_EQ(keys[i], "key" + std::to_string(i));
    }
}

TEST_F(TestMmcMetaContainerShardedLRU, DemotePrioritizesLazyKeysInEviction)
{
    constexpr int keyCount = 24;
    constexpr int lazyKeyIndex = keyCount - 1;
    for (int i = 0; i < keyCount; ++i) {
        ASSERT_EQ(container->Insert("key" + std::to_string(i), i), MMC_OK);
    }
    // Touch every key so the lazy-removed one is the most recently used.
    for (int i = 0; i < keyCount; ++i) {
        int value = 0;
        ASSERT_EQ(container->Get("key" + std::to_string(i), value), MMC_OK);
    }
    const std::string lazyKey = "key" + std::to_string(lazyKeyIndex);
    EXPECT_EQ(container->Demote(lazyKey), MMC_OK);
    // Repeated lazy removal is idempotent and keeps the first FIFO position.
    EXPECT_EQ(container->Demote(lazyKey), MMC_OK);
    EXPECT_EQ(container->Demote("missing"), MMC_UNMATCHED_KEY);

    const auto keys = container->GetEvictCandidateKeys(MEDIA_DRAM, 1);
    ASSERT_EQ(keys.size(), 1U);
    EXPECT_EQ(keys[0], lazyKey);
}

TEST_F(TestMmcMetaContainerShardedLRU, MultiLevelEliminationSelectsGlobalOldestKeys)
{
    constexpr int keyCount = 96;
    for (int i = 0; i < keyCount; ++i) {
        ASSERT_EQ(container->Insert("key" + std::to_string(i), i), MMC_OK);
    }

    std::vector<int> evictedValues;
    auto moveFunc = [&evictedValues](const std::string &, const int &value, MediaType) {
        evictedValues.push_back(value);
        return EvictResult::REMOVE;
    };

    // (95 - 80) / 90 of 96 objects is exactly 16.  Keys were inserted in
    // value order, so the global LRU order is value order even though they
    // are distributed across shards.
    std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {0, 0});
    watermarks[MEDIA_DRAM] = {90, 80};
    container->MultiLevelElimination(watermarks, {MEDIA_DRAM}, {95}, moveFunc);

    ASSERT_EQ(evictedValues.size(), 16U);
    std::sort(evictedValues.begin(), evictedValues.end());
    for (int i = 0; i < 16; ++i) {
        EXPECT_EQ(evictedValues[i], i);
    }
}

// Recreating the same key must prevent old-object LRU updates from affecting the new object (shard delegation +
// identity check).
TEST_F(TestMmcMetaContainerShardedLRU, LruUpdateIfMatchSkipsReplacedObject)
{
    constexpr int valueFirst = 100;
    constexpr int valueSecond = 200;
    EXPECT_EQ(container->Insert("key1", valueFirst), MMC_OK);
    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    EXPECT_EQ(container->Insert("key1", valueSecond), MMC_OK);

    EXPECT_EQ(container->InsertLruIfMatch("key1", valueFirst, MEDIA_SSD), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->DemoteIfMatch("key1", valueFirst), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->GetMediaType("key1"), MEDIA_DRAM);

    // Matching identity behaves like InsertLru / Demote.
    EXPECT_EQ(container->DemoteIfMatch("key1", valueSecond), MMC_OK);
    EXPECT_EQ(container->InsertLruIfMatch("key1", valueSecond, MEDIA_SSD), MMC_OK);
    EXPECT_EQ(container->GetMediaType("key1"), MEDIA_NONE);
}

// Forward identity-checked deletion through shards: mismatch must not delete a concurrently recreated object.
TEST_F(TestMmcMetaContainerShardedLRU, EraseIfMatchSkipsReplacedObject)
{
    constexpr int valueOld = 100;
    constexpr int valueNew = 200;
    EXPECT_EQ(container->Insert("key1", valueOld), MMC_OK);
    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    EXPECT_EQ(container->Insert("key1", valueNew), MMC_OK);

    EXPECT_EQ(container->EraseIfMatch("key1", valueOld), MMC_UNMATCHED_KEY);
    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_OK);
    EXPECT_EQ(value, valueNew);

    EXPECT_EQ(container->EraseIfMatch("key1", valueNew), MMC_OK);
    EXPECT_EQ(container->Get("key1", value), MMC_UNMATCHED_KEY);
}

// Sharded soft pin forwarding should exclude pinned objects from ordinary eviction candidates.
class TestMmcMetaContainer : public Test {
protected:
    using Value = std::shared_ptr<bool>;
    using Container = MmcMetaContainerShardedLRU<std::string, Value>;
    std::unique_ptr<Container> container;

    void SetUp() override
    {
        auto getTypeFunc = [](const Value &) -> MediaType { return MEDIA_DRAM; };
        auto isPinnedFunc = [](const Value &value) -> bool { return value != nullptr && *value; };
        container = std::make_unique<Container>(getTypeFunc, MMC_DEFAULT_META_LRU_SHARD_COUNT);
        container->SetIsPinnedFunc(isPinnedFunc);
    }
};

// The watermark uses all objects across shards and selects ordinary keys first.
TEST_F(TestMmcMetaContainer, EliminationTargetUsesTotalObjectCount)
{
    constexpr int keyCount = 20;
    constexpr int unpinnedEvery = 5;
    for (int i = 0; i < keyCount; ++i) {
        EXPECT_EQ(container->Insert("key" + std::to_string(i), std::make_shared<bool>(i % unpinnedEvery != 0)), MMC_OK);
    }

    constexpr uint16_t watermarkHigh = 90;
    constexpr uint16_t watermarkLow = 80;
    constexpr uint16_t nowThreshold = 95;
    std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {watermarkLow, watermarkLow});
    watermarks[MEDIA_DRAM] = {watermarkHigh, watermarkLow};
    std::vector<std::string> evicted;
    auto moveFunc = [&evicted](const std::string &key, const Value &, MediaType) -> EvictResult {
        evicted.push_back(key);
        return EvictResult::REMOVE;
    };
    container->MultiLevelElimination(watermarks, {MEDIA_DRAM}, {nowThreshold}, moveFunc);

    // Use all 20 objects. 20 * (95 - 80) / 90 = 3. Using four unpinned objects would incorrectly yield 1.
    EXPECT_EQ(evicted.size(), 3U);
    for (const auto &key : evicted) {
        const int index = std::stoi(key.substr(3));
        EXPECT_EQ(index % unpinnedEvery, 0);
    }
}

// A failed ordinary candidate is attempted once before a pinned key fills the remaining budget.
TEST_F(TestMmcMetaContainer, FallbackSkipsAlreadyAttemptedLease)
{
    auto normal = std::make_shared<bool>(false);
    auto pinned = std::make_shared<bool>(true);
    ASSERT_EQ(container->Insert("normal", normal), MMC_OK);
    ASSERT_EQ(container->Insert("pinned", pinned), MMC_OK);

    constexpr uint16_t watermarkHigh = 100;
    constexpr uint16_t watermarkLow = 0;
    constexpr uint16_t nowThreshold = 100;
    std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {watermarkLow, watermarkLow});
    watermarks[MEDIA_DRAM] = {watermarkHigh, watermarkLow};
    std::vector<std::string> attempts;
    auto moveFunc = [&attempts](const std::string &key, const Value &, MediaType) {
        attempts.push_back(key);
        if (attempts.size() == 1U) {
            return EvictResult::FAIL;
        }
        return EvictResult::REMOVE;
    };
    container->MultiLevelElimination(watermarks, {MEDIA_DRAM}, {nowThreshold}, moveFunc);

    EXPECT_EQ(attempts, (std::vector<std::string>{"normal", "pinned"}));
    Value stored;
    EXPECT_EQ(container->Get("normal", stored), MMC_OK);
    EXPECT_EQ(container->Get("pinned", stored), MMC_UNMATCHED_KEY);
}

// Shard forwarding updates the candidate list and preserves identity across erase and reinsertion.
TEST_F(TestMmcMetaContainer, UpdateAndEraseIfMatch)
{
    auto value = std::make_shared<bool>(false);
    ASSERT_EQ(container->Insert("key", value), MMC_OK);
    auto update = [&](bool pin) {
        return container->UpdateIfMatch(
            "key", value,
            [pin](const Value &v) {
                *v = pin;
                return MMC_OK;
            },
            pin, pin);
    };
    ASSERT_EQ(update(true), MMC_OK);
    EXPECT_EQ(container->EraseIfMatch("key", value), MMC_OBJECT_SOFT_PINNED);
    bool allowPinned = false;
    EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, 1, &allowPinned), std::vector<std::string>{"key"});
    EXPECT_TRUE(allowPinned);
    ASSERT_EQ(update(false), MMC_OK);
    ASSERT_EQ(container->EraseIfMatch("key", value), MMC_OK);
    ASSERT_EQ(container->Insert("key", std::make_shared<bool>(false)), MMC_OK);
    EXPECT_EQ(update(true), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, 2, &allowPinned), std::vector<std::string>{"key"});
    EXPECT_FALSE(allowPinned);
}

// A long off-rank prefix in one shard must not consume the single eligible slot, including on pin fallback.
TEST_F(TestMmcMetaContainer, RankAndPinFiltersPrecedeLimit)
{
    using Object = MmcMemObjMetaPtr;
    constexpr uint32_t oneShard = 1, prefix = 32;
    MmcMetaContainerShardedLRU<std::string, Object> objects([](const Object &) { return MEDIA_DRAM; }, oneShard);
    objects.SetIsPinnedFunc([](const Object &obj) { return obj->IsSoftPinned(); });
    auto insert = [&](const std::string &key, uint32_t rank, BlobState state, bool pinned) {
        auto obj = MmcMakeRef<MmcMemObjMeta>();
        ASSERT_EQ(obj->AddBlob(MmcMakeRef<MmcMemBlob>(rank, 0, SIZE_32K, MEDIA_DRAM, state, SIZE_32K)), MMC_OK);
        if (pinned)
            ASSERT_EQ(obj->AddSoftPinRef(SoftPinNowMs(), 0), MMC_OK);
        ASSERT_EQ(objects.Insert(key, obj), MMC_OK);
    };
    constexpr uint32_t target = 1;
    for (uint32_t i = 0; i < prefix; ++i) {
        insert("off_rank" + std::to_string(i), 0, READABLE, false);
        insert("off_rank_pin" + std::to_string(i), 0, READABLE, true);
    }
    insert("writing", target, ALLOCATED, false);
    insert("ordinary", target, READABLE, false);
    insert("target_pin", target, READABLE, true);
    bool allowPinned = false;
    EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, 1, &allowPinned, {target}),
              std::vector<std::string>{"ordinary"});
    EXPECT_FALSE(allowPinned);
    EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, 1, &allowPinned, {target}, true),
              std::vector<std::string>{"target_pin"});
    EXPECT_TRUE(allowPinned);
}

constexpr size_t kOneCandidate = 1, kSecondShard = 1;
static std::vector<std::string> WindowKeys(size_t shard, size_t count = kOneCandidate)
{
    constexpr size_t searchLimit = 4096;
    constexpr size_t shardSpan = std::numeric_limits<size_t>::max() / MMC_DEFAULT_META_LRU_SHARD_COUNT + 1;
    std::vector<std::string> keys;
    for (size_t i = 0; i < searchLimit && keys.size() < count; ++i) {
        auto key = std::to_string(i);
        if (std::hash<std::string>{}(key) / shardSpan == shard)
            keys.emplace_back(std::move(key));
    }
    return keys;
}

// Failed lazy keys return to the cold end. Refill must try the next lazy key once before hot or pinned keys.
TEST_F(TestMmcMetaContainer, RefillSkipsAttemptedLazyKeysBeforePinFallback)
{
    constexpr uint16_t high = 100, low = 99;
    const size_t lazyCount = EvictionWindowLimit(kOneCandidate) + kOneCandidate;
    const auto keys = WindowKeys(kSecondShard, lazyCount), hot = WindowKeys(0);
    ASSERT_EQ(keys.size(), lazyCount);
    ASSERT_FALSE(hot.empty());
    auto ordinary = std::make_shared<bool>(false);
    for (const auto &key : keys) {
        ASSERT_EQ(container->Insert(key, ordinary), MMC_OK);
        ASSERT_EQ(container->Demote(key), MMC_OK);
    }
    ASSERT_EQ(container->Insert(hot.front(), ordinary), MMC_OK);
    ASSERT_EQ(container->Insert("pin", std::make_shared<bool>(true)), MMC_OK);
    std::vector<std::string> attempts;
    container->MultiLevelElimination(std::vector<std::pair<uint16_t, uint16_t>>(MEDIA_NONE, {high, low}), {MEDIA_DRAM},
                                     {high}, [&](const auto &key, const Value &, MediaType) {
                                         attempts.push_back(key);
                                         return key == keys.back() ? EvictResult::REMOVE : EvictResult::FAIL;
                                     });
    EXPECT_EQ(attempts, keys);
}

// An expired pin outranks a colder live pin across shards. Empty and invalid requests reset both outputs.
TEST_F(TestMmcMetaContainer, ExpiredPinAcrossShardsPrecedesColderLivePin)
{
    for (auto media : {MEDIA_DRAM, MEDIA_NONE}) {
        bool allowPinned = true;
        size_t split = kOneCandidate;
        EXPECT_TRUE(container->GetEvictCandidateKeys(media, kOneCandidate, &allowPinned, {}, true, &split).empty());
        EXPECT_FALSE(allowPinned);
        EXPECT_EQ(split, 0U);
    }
    const auto live = WindowKeys(0), expired = WindowKeys(kSecondShard);
    ASSERT_FALSE(live.empty() || expired.empty());
    auto pin = std::make_shared<bool>(true);
    ASSERT_EQ(container->Insert(live.front(), std::make_shared<bool>(true)), MMC_OK);
    ASSERT_EQ(container->Insert(expired.front(), pin), MMC_OK);
    *pin = false;
    std::atomic<size_t> checks{0};
    container->SetIsPinnedFunc([&](const Value &value) {
        ++checks;
        return *value;
    });
    size_t split = 0;
    EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, kOneCandidate, nullptr, {}, true, &split), expired);
    EXPECT_EQ(split, kOneCandidate);
    EXPECT_EQ(checks.load(), live.size() + expired.size());
}

// A cutoff miss still consumes the window. After capped reinsertion, only the first two eligible nodes compete.
TEST_F(TestMmcMetaContainer, CappedReinsertionKeepsShardWindow)
{
    constexpr size_t pinnedRun = 65, window = 2;
    const auto keys = WindowKeys(0, pinnedRun + window + kOneCandidate), other = WindowKeys(kSecondShard);
    ASSERT_TRUE(keys.size() == pinnedRun + window + kOneCandidate && !other.empty());
    using Shard = MmcMetaContainerLRU<std::string, Value>;
    Shard shard([](const Value &) { return MEDIA_DRAM; });
    auto ordinary = std::make_shared<bool>(false), expiring = std::make_shared<bool>(true);
    for (size_t i = 0; i < keys.size(); ++i) {
        ASSERT_EQ(shard.Insert(keys[i], ordinary), MMC_OK);
        if (i == window)
            ASSERT_EQ(container->Insert(other.front(), ordinary), MMC_OK);
        ASSERT_EQ(container->Insert(keys[i], i == window ? expiring : std::make_shared<bool>(i > window)), MMC_OK);
    }
    std::vector<Shard::KeyCandidate> candidates;
    EXPECT_EQ(shard.CollectKeyWindow(MEDIA_DRAM, window, 0, false, {}, 0, candidates), window);
    EXPECT_TRUE(candidates.empty());
    *expiring = false;
    ASSERT_EQ(container->ExpirePinned([](const Value &v) { return !*v; }, [](const Value &) { return true; }),
              kOneCandidate);
    EXPECT_EQ(container->GetEvictCandidateKeys(MEDIA_DRAM, window),
              (std::vector<std::string>{keys.front(), other.front()}));
}

class TestSoftPinScale : public TestWithParam<MetaLruType> {
protected:
    using Container = MmcMetaContainer<std::string, int>;
    static constexpr size_t kShardCount = 4;
    static constexpr size_t kReserveFloor = 64;
    MmcRef<Container> objects;
    void SetUp() override
    {
        objects = MmcMetaContainerFactory<std::string, int>::Create(
            GetParam(), [](const int &) { return MEDIA_DRAM; }, kShardCount);
        ASSERT_NE(objects, nullptr);
    }

    void InsertKeys(int count)
    {
        for (int i = 0; i < count; ++i) {
            ASSERT_EQ(objects->Insert(std::to_string(i), i), MMC_OK);
        }
    }

    void EvictOnePercent(const std::function<EvictResult(const std::string &, const int &, MediaType)> &move)
    {
        constexpr uint16_t high = 100, low = 99;
        objects->MultiLevelElimination(std::vector<std::pair<uint16_t, uint16_t>>(MEDIA_NONE, {high, low}),
                                       {MEDIA_DRAM}, {high}, move);
    }
};

INSTANTIATE_TEST_SUITE_P(Containers, TestSoftPinScale, Values(MetaLruType::LRU, MetaLruType::SHARDED_LRU));

// Failed releases exhaust a bounded primary/reserve window and at most one bounded refill per shard.
TEST_P(TestSoftPinScale, FailingOrdinaryCandidatesHaveBoundedAttempts)
{
    constexpr int population = 1000;
    constexpr size_t target = 10;
    constexpr size_t window = target + kReserveFloor;
    ASSERT_NO_FATAL_FAILURE(InsertKeys(population));
    size_t attempts = 0;
    EvictOnePercent([&](const auto &, const int &, MediaType) {
        ++attempts;
        return EvictResult::FAIL;
    });
    EXPECT_GE(attempts, window);
    EXPECT_LE(attempts, GetParam() == MetaLruType::LRU ? window : window + kShardCount * kReserveFloor);
    EXPECT_EQ(objects->GetKeyCount(MEDIA_DRAM), static_cast<size_t>(population));
}

// One ordinary object supplies part of the target. Only expired pins inside the cold fallback window outrank live pins.
TEST_P(TestSoftPinScale, PartialOrdinaryTargetUsesBoundedColdPinReserve)
{
    constexpr int population = 400;
    constexpr int ordinary = 0, oldestLive = 1, coldExpired = 2, nextLive = 3, hotExpired = population - 1;
    bool deadlinesElapsed = false;
    std::atomic<size_t> pinChecks{0};
    objects->SetIsPinnedFunc([&](const int &id) {
        pinChecks.fetch_add(1, std::memory_order_relaxed);
        return id != ordinary && !(deadlinesElapsed && (id == coldExpired || id == hotExpired));
    });
    ASSERT_NO_FATAL_FAILURE(InsertKeys(population));
    deadlinesElapsed = true;
    pinChecks.store(0);
    std::vector<int> evicted;
    EvictOnePercent([&](const auto &, const int &id, MediaType) {
        evicted.push_back(id);
        return EvictResult::REMOVE;
    });
    EXPECT_EQ(evicted, (std::vector<int>{ordinary, coldExpired, oldestLive, nextLive}));
    constexpr size_t target = 4, remaining = target - 1;
    EXPECT_LE(pinChecks.load(), remaining + kReserveFloor + target);
}

// Repeated one-key scans must visit every live member of the pinned lists across all active shards.
TEST_P(TestSoftPinScale, ExpiryCursorVisitsEveryLiveKeyOnTinyBudgets)
{
    constexpr int population = 96;
    constexpr size_t maxScan = 1;
    objects->SetIsPinnedFunc([](const int &) { return true; });
    ASSERT_NO_FATAL_FAILURE(InsertKeys(population));
    std::set<int> seen;
    size_t inspected = 0;
    auto inspect = [&](const int &id) {
        ++inspected;
        seen.insert(id);
        return false;
    };
    auto clear = [](const int &) {
        ADD_FAILURE() << "Live keys must never enter expiry phase two";
        return false;
    };
    EXPECT_EQ(objects->ExpirePinned(inspect, clear, population, 0), 0U);
    EXPECT_EQ(objects->ExpirePinned(inspect, clear, 0, maxScan), 0U);
    EXPECT_EQ(inspected, 0U);
    // Allow each shard to finish its list even when the pinned population is unevenly distributed.
    constexpr size_t maxTicks = population * 32;
    for (size_t tick = 0; tick < maxTicks && seen.size() < population; ++tick) {
        inspected = 0;
        ASSERT_EQ(objects->ExpirePinned(inspect, clear, population, maxScan), 0U);
        ASSERT_LE(inspected, maxScan);
    }
    EXPECT_EQ(seen.size(), static_cast<size_t>(population));
}

class TestSoftPinConcurrency : public TestWithParam<MetaLruType> {};

INSTANTIATE_TEST_SUITE_P(Containers, TestSoftPinConcurrency, Values(MetaLruType::LRU, MetaLruType::SHARDED_LRU));

// Concurrent expiry, eviction and replacement should preserve valid object and list state.
TEST_P(TestSoftPinConcurrency, ConcurrentExpiryEvictionAndReplacement)
{
    using Object = MmcMemObjMetaPtr;
    using Clock = std::chrono::steady_clock;
    constexpr size_t keyCount = 64, shardCount = 4, rounds = 64, batchSize = 8;
    constexpr uint64_t ttlMs = 60000;
    constexpr auto afterExpiry = std::numeric_limits<uint64_t>::max();
    auto objects = MmcMetaContainerFactory<std::string, Object>::Create(
        GetParam(), [](const Object &) { return MEDIA_DRAM; }, shardCount);
    ASSERT_NE(objects, nullptr);
    objects->SetIsPinnedFunc([](const Object &obj) { return obj->IsSoftPinned(); });
    auto anchor = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_EQ(anchor->AddSoftPinRef(SoftPinNowMs(), ttlMs), MMC_OK);
    ASSERT_EQ(objects->Insert("anchor", anchor), MMC_OK);
    std::vector<std::string> keys;
    for (size_t i = 0; i < keyCount; ++i) {
        auto obj = MmcMakeRef<MmcMemObjMeta>();
        if (i % 2 == 0) {
            ASSERT_EQ(obj->AddSoftPinRef(SoftPinNowMs(), ttlMs), MMC_OK);
        }
        keys.push_back(std::to_string(i));
        ASSERT_EQ(objects->Insert(keys.back(), obj), MMC_OK);
    }

    // Pace fixed operation counts from a common start so all roles remain active throughout the run.
    std::promise<Clock::time_point> release;
    auto start = release.get_future().share();
    auto run = [&](auto operation, size_t perRound) {
        return std::thread([&, operation, perRound, start] {
            const auto epoch = start.get();
            for (size_t round = 0; round < rounds; ++round) {
                std::this_thread::sleep_until(epoch + std::chrono::milliseconds(round * 4));
                for (size_t n = 0; n < perRound; ++n) {
                    operation(round * perRound + n);
                }
            }
        });
    };
    auto replace = run(
        [&](size_t i) {
            const auto &key = keys[i % keyCount];
            Object old;
            if (i % 3 == 0) {
                objects->Erase(key);
            } else if (i % 3 == 1) {
                if (objects->Get(key, old) == MMC_OK) {
                    objects->EraseIfMatch(key, old);
                }
            } else {
                objects->EraseIfEmpty(key, [](const Object &) { return true; });
            }
            objects->Insert(key, MmcMakeRef<MmcMemObjMeta>());
        },
        batchSize);
    auto promote = run(
        [&](size_t i) {
            const auto &key = keys[i % keyCount];
            objects->Promote(key);
            objects->BatchPromote({key, keys[(i + 1) % keyCount]});
            objects->Demote(key);
        },
        batchSize);
    auto pin = run(
        [&](size_t i) {
            const auto &key = keys[i % keyCount];
            Object obj;
            if (objects->Get(key, obj) == MMC_OK) {
                // Reverse add/dec on each sweep so every key exercises both transitions.
                const bool add = (i + i / keyCount) % 2 == 0;
                objects->UpdateIfMatch(
                    key, obj,
                    [add](const Object &current) -> Result {
                        std::lock_guard<std::mutex> lock(current->Mutex());
                        if (add) {
                            return current->AddSoftPinRef(SoftPinNowMs(), ttlMs);
                        }
                        return current->DecSoftPinRef(SoftPinNowMs()) ? MMC_OK : MMC_UNMATCHED_STATE;
                    },
                    add, add);
            }
        },
        batchSize);
    auto scan = [&](size_t) { objects->ExpirePinned(afterExpiry, 2, 4); };
    auto firstScanner = run(scan, batchSize);
    auto secondScanner = run(scan, batchSize);
    const std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {100, 99});
    size_t evictionCalls = 0;
    auto evict = run(
        [&](size_t) {
            objects->MultiLevelElimination(
                watermarks, {MEDIA_DRAM}, {100}, [&](const auto &key, const Object &, MediaType) {
                    ++evictionCalls;
                    return key == "anchor" || evictionCalls % 4 == 0 ? EvictResult::FAIL : EvictResult::REMOVE;
                });
        },
        1);
    release.set_value(Clock::now());
    replace.join();
    promote.join();
    pin.join();
    firstScanner.join();
    secondScanner.join();
    evict.join();

    EXPECT_GT(evictionCalls, 0U);
    EXPECT_EQ(anchor->SoftPinRefCount(), 0U);
    objects->ExpirePinned(afterExpiry);
    std::vector<std::string> remaining;
    objects->GetAllKeys(remaining);
    auto candidates = objects->GetEvictCandidateKeys(MEDIA_DRAM, keyCount + 1);
    std::sort(remaining.begin(), remaining.end());
    std::sort(candidates.begin(), candidates.end());
    EXPECT_NE(std::find(remaining.begin(), remaining.end(), "anchor"), remaining.end());
    EXPECT_EQ(objects->GetKeyCount(MEDIA_DRAM), remaining.size());
    EXPECT_EQ(candidates, remaining);
    EXPECT_TRUE(objects->GetEvictCandidateKeys(MEDIA_DRAM, keyCount + 1, nullptr, {}, true).empty());
}

// The sharded container should expose its configured shard count.
TEST_F(TestMmcMetaContainerShardedLRU, ShardCountMatchesConfiguration)
{
    EXPECT_EQ(container->ShardCount(), MMC_DEFAULT_META_LRU_SHARD_COUNT);
    auto getTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
    Container singleShard(getTypeFunc, 1U);
    EXPECT_EQ(singleShard.ShardCount(), 1U);
}

// Key routing should be stable, in range and spread across shards.
TEST_F(TestMmcMetaContainerShardedLRU, ShardIndexOfIsStableBoundedAndDistributed)
{
    constexpr size_t keyCount = 1000U;
    std::set<size_t> distinctShards;
    for (size_t i = 0; i < keyCount; i++) {
        const std::string key = "shard_key_" + std::to_string(i);
        const size_t shardIndex = container->ShardIndexOf(key);
        EXPECT_LT(shardIndex, container->ShardCount());
        EXPECT_EQ(container->ShardIndexOf(key), shardIndex);
        distinctShards.insert(shardIndex);
    }
    EXPECT_GE(distinctShards.size(), container->ShardCount() - 1U);
}

// Small routed and large bucketed batches should return hits, miss defaults and statuses by input index.
TEST_F(TestMmcMetaContainerShardedLRU, BatchPromoteAlignsResultsAcrossShards)
{
    constexpr size_t smallBatch = 5;
    constexpr size_t largeBatch = 65;
    constexpr size_t missingStride = 3;
    for (size_t count : {smallBatch, largeBatch}) {
        std::vector<Result> results(count, MMC_ERROR);
        std::vector<int> values(count, -1);
        std::vector<Container::PromoteEntry> entries;
        for (size_t i = 0; i < count; ++i) {
            const auto key = std::to_string(count) + "_" + std::to_string(i);
            if (i % missingStride != 0) {
                ASSERT_EQ(container->Insert(key, static_cast<int>(i)), MMC_OK);
            }
            entries.push_back({key, &values[i], &results[i]});
        }
        container->PromoteEntries(entries);
        for (size_t i = 0; i < count; ++i) {
            const bool missing = i % missingStride == 0;
            EXPECT_EQ(values[i], missing ? 0 : static_cast<int>(i));
            EXPECT_EQ(results[i], missing ? MMC_UNMATCHED_KEY : MMC_OK);
        }
    }
}
