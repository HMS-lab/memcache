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
#include "mmc_meta_container_lru.cpp"
#include "mmc_mem_obj_meta.h"
#include "mmc_meta_container.h"
#include "gtest/gtest.h"
#include <thread>
#include <vector>
#include <map>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <limits>
#include <future>

using namespace ock::mmc;
using namespace testing;

class TestMmcMetaContainerLRU : public Test {
protected:
    using Container = MmcMetaContainerLRU<std::string, int>;
    std::unique_ptr<Container> container;

    void SetUp() override
    {
        auto GetTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
        container = std::make_unique<Container>(GetTypeFunc);
    }
};

// Any type of Key should be able to export/cut candidate interfaces in batch (OwnedKey default to Key)
TEST_F(TestMmcMetaContainerLRU, GenericIntKeyBatchInterfaces)
{
    auto GetTypeFunc = [](const int &) -> MediaType { return MEDIA_DRAM; };
    MmcMetaContainerLRU<int, int> intContainer(GetTypeFunc);
    ASSERT_EQ(intContainer.Insert(7, 700), MMC_OK);
    ASSERT_EQ(intContainer.Insert(8, 800), MMC_OK);

    std::vector<int> keys;
    intContainer.GetAllKeys(keys);
    EXPECT_EQ(keys.size(), 2U);

    auto candidates = intContainer.GetEvictCandidateKeys(MEDIA_DRAM, 2U);
    EXPECT_EQ(candidates.size(), 2U);

    std::map<int, int> matched;
    intContainer.IterateIf([](const int &, const int &) { return true; }, matched);
    EXPECT_EQ(matched.size(), 2U);

    std::vector<int> toErase{7};
    EXPECT_EQ(intContainer.EraseIfEmptyBatch(toErase, [](const int &) { return true; }), 1U);
    int value = 0;
    EXPECT_EQ(intContainer.Get(7, value), MMC_UNMATCHED_KEY);
}

TEST_F(TestMmcMetaContainerLRU, InsertAndGet)
{
    EXPECT_EQ(container->Insert("key1", 100), MMC_OK);
    EXPECT_EQ(container->Insert("key2", 200), MMC_OK);
    EXPECT_EQ(container->Insert("key1", 300), MMC_DUPLICATED_OBJECT);

    int value;
    EXPECT_EQ(container->Get("key1", value), MMC_OK);
    EXPECT_EQ(value, 100);
    EXPECT_EQ(container->Get("key2", value), MMC_OK);
    EXPECT_EQ(value, 200);
    EXPECT_EQ(container->Get("key3", value), MMC_UNMATCHED_KEY);
}

TEST_F(TestMmcMetaContainerLRU, PreferredCandidatesValidateMediaBeforeEviction)
{
    constexpr int firstValue = 100;
    constexpr int preferredValue = 200;
    constexpr size_t expectedEvictedCount = 1U;
    EXPECT_EQ(container->Insert("first", firstValue), MMC_OK);
    EXPECT_EQ(container->Insert("preferred", preferredValue), MMC_OK);

    std::vector<std::string> evictedKeys;
    const auto moveFunc = [&evictedKeys](const std::string &key, const int &, MediaType) -> EvictResult {
        evictedKeys.push_back(key);
        return EvictResult::REMOVE;
    };
    EXPECT_EQ(container->EvictPreferredCandidates({"missing", "preferred"}, moveFunc, MEDIA_DRAM),
              expectedEvictedCount);
    EXPECT_EQ(evictedKeys, (std::vector<std::string>{"preferred"}));

    int value = 0;
    EXPECT_EQ(container->Get("first", value), MMC_OK);
    EXPECT_EQ(container->Get("preferred", value), MMC_UNMATCHED_KEY);
}

// After key recreation, KEEP_SSD parking of the old object must not affect the new object.
TEST_F(TestMmcMetaContainerLRU, InsertLruIfMatchSkipsReplacedObject)
{
    constexpr int valueOld = 100;
    constexpr int valueNew = 200;
    EXPECT_EQ(container->Insert("key1", valueOld), MMC_OK);
    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    EXPECT_EQ(container->Insert("key1", valueNew), MMC_OK);

    // Old object is absent: identity mismatch returns a miss; new object stays in memory LRU.
    EXPECT_EQ(container->InsertLruIfMatch("key1", valueOld, MEDIA_SSD), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->GetMediaType("key1"), MEDIA_DRAM);

    // Matching identity behaves like InsertLru: park outside memory.
    EXPECT_EQ(container->InsertLruIfMatch("key1", valueNew, MEDIA_SSD), MMC_OK);
    EXPECT_EQ(container->GetMediaType("key1"), MEDIA_NONE);
}

// After key recreation, lazy marking of the old object must not affect the new object.
TEST_F(TestMmcMetaContainerLRU, DemoteIfMatchSkipsReplacedObject)
{
    constexpr int valueOld = 100;
    constexpr int valueNew = 200;
    constexpr size_t keyCount = 2;
    EXPECT_EQ(container->Insert("key1", valueOld), MMC_OK);
    EXPECT_EQ(container->Insert("key2", valueNew), MMC_OK);
    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    EXPECT_EQ(container->Insert("key1", valueNew), MMC_OK); // New object becomes MRU.

    EXPECT_EQ(container->DemoteIfMatch("key1", valueOld), MMC_UNMATCHED_KEY);

    // New object is not lazy: ordinary LRU eviction still evicts older key2 first.
    std::vector<std::string> evictedKeys;
    auto moveFunc = [&evictedKeys](const std::string &key, const int &, MediaType) -> EvictResult {
        evictedKeys.push_back(key);
        return EvictResult::REMOVE;
    };
    for (size_t i = 0; i < keyCount; ++i) {
        ASSERT_TRUE(container->EvictOneLeastRecentlyUsed(moveFunc, MEDIA_DRAM));
    }
    EXPECT_EQ(evictedKeys, (std::vector<std::string>{"key2", "key1"}));
}

// Identity-checked deletion: after key recreation, conditional deletion of the old version must not delete the new
// object.
TEST_F(TestMmcMetaContainerLRU, EraseIfMatchSkipsReplacedObject)
{
    constexpr int valueOld = 100;
    constexpr int valueNew = 200;
    EXPECT_EQ(container->Insert("key1", valueOld), MMC_OK);
    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    EXPECT_EQ(container->Insert("key1", valueNew), MMC_OK);

    // Old object is absent: conditional deletion returns a miss; new object and its LRU position are unchanged.
    EXPECT_EQ(container->EraseIfMatch("key1", valueOld), MMC_UNMATCHED_KEY);
    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_OK);
    EXPECT_EQ(value, valueNew);
    EXPECT_EQ(container->GetMediaType("key1"), MEDIA_DRAM);

    // Delete normally when identity matches.
    EXPECT_EQ(container->EraseIfMatch("key1", valueNew), MMC_OK);
    EXPECT_EQ(container->Get("key1", value), MMC_UNMATCHED_KEY);
}

TEST_F(TestMmcMetaContainerLRU, Erase)
{
    container->Insert("key1", 100);
    container->Insert("key2", 200);

    EXPECT_EQ(container->Erase("key1"), MMC_OK);

    int value;
    EXPECT_EQ(container->Get("key1", value), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->Erase("key3"), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->Get("key2", value), MMC_OK);
    EXPECT_EQ(value, 200);
}

TEST_F(TestMmcMetaContainerLRU, GetMediaKeyCountAndEvictCandidateKeys)
{
    ASSERT_EQ(container->Insert("key1", 100), MMC_OK);
    ASSERT_EQ(container->Insert("key2", 200), MMC_OK);
    ASSERT_EQ(container->Insert("key3", 300), MMC_OK);

    EXPECT_EQ(container->GetKeyCount(MEDIA_DRAM), 3U);
    EXPECT_EQ(container->GetKeyCount(MEDIA_NONE), 0U);

    const auto keys = container->GetEvictCandidateKeys(MEDIA_DRAM, 2);
    ASSERT_EQ(keys.size(), 2U);
    EXPECT_EQ(keys[0], "key1");
    EXPECT_EQ(keys[1], "key2");
}

TEST(TestMmcMetaContainerFIFO, PromoteKeepsInsertionOrder)
{
    using Container = MmcMetaContainerLRU<std::string, int>;
    auto getTypeFunc = [](const int &) -> MediaType { return MEDIA_DRAM; };
    Container container(getTypeFunc, true);

    ASSERT_EQ(container.Insert("key1", 1), MMC_OK);
    ASSERT_EQ(container.Insert("key2", 2), MMC_OK);
    ASSERT_EQ(container.Insert("key3", 3), MMC_OK);
    ASSERT_EQ(container.Promote("key1"), MMC_OK);

    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 3U),
              (std::vector<std::string>{"key1", "key2", "key3"}));
}

TEST(TestMmcMetaContainerFIFO, PromoteRevivesLazyEntryAsNewest)
{
    using Container = MmcMetaContainerLRU<std::string, int>;
    auto getTypeFunc = [](const int &) -> MediaType { return MEDIA_DRAM; };
    Container container(getTypeFunc, true);

    ASSERT_EQ(container.Insert("key1", 1), MMC_OK);
    ASSERT_EQ(container.Insert("key2", 2), MMC_OK);
    ASSERT_EQ(container.Insert("key3", 3), MMC_OK);
    ASSERT_EQ(container.Demote("key2"), MMC_OK);
    ASSERT_EQ(container.Promote("key2"), MMC_OK);

    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 3U),
              (std::vector<std::string>{"key1", "key3", "key2"}));
}

TEST_F(TestMmcMetaContainerLRU, EraseIfEmpty)
{
    constexpr int nonEmptyValue = 100;
    EXPECT_EQ(container->Insert("key1", nonEmptyValue), MMC_OK);
    EXPECT_EQ(container->Insert("key2", 0), MMC_OK);

    auto isEmpty = [](const int &value) { return value == 0; };

    // 不存在的 key 返回 MMC_UNMATCHED_KEY
    EXPECT_EQ(container->EraseIfEmpty("key3", isEmpty), MMC_UNMATCHED_KEY);

    // 判空为假（value != 0）：保留条目，返回 MMC_ERROR
    EXPECT_EQ(container->EraseIfEmpty("key1", isEmpty), MMC_ERROR);
    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_OK);
    EXPECT_EQ(value, nonEmptyValue);

    // 判空为真（value == 0）：删除条目并摘除 LRU，返回 MMC_OK
    EXPECT_EQ(container->EraseIfEmpty("key2", isEmpty), MMC_OK);
    EXPECT_EQ(container->Get("key2", value), MMC_UNMATCHED_KEY);
    EXPECT_EQ(container->GetKeyCount(MEDIA_DRAM), 1U);
    auto tailKeys = container->GetEvictCandidateKeys(MEDIA_DRAM, 10U);
    ASSERT_EQ(tailKeys.size(), 1U);
    EXPECT_EQ(tailKeys[0], "key1");
}

constexpr int DRAM_BLOB_VALUE = 1;
constexpr int HBM_BLOB_VALUE = 2;
constexpr int SSD_BLOB_VALUE = 3;

class TestLazyDemote : public TestMmcMetaContainerLRU {
protected:
    void InsertKeys(size_t count)
    {
        for (size_t i = 0; i < count; ++i) {
            container->Insert("key" + std::to_string(i), static_cast<int>(i));
        }
    }

    std::vector<std::string> EvictKeys(MediaType mediaType, size_t count)
    {
        std::vector<std::string> evictedKeys;
        auto moveFunc = [&evictedKeys](const std::string &key, const int &, MediaType) -> EvictResult {
            evictedKeys.push_back(key);
            return EvictResult::REMOVE;
        };
        for (size_t i = 0; i < count; ++i) {
            EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(moveFunc, mediaType));
        }
        return evictedKeys;
    }
};

TEST_F(TestLazyDemote, LazyDemoteFifoOrder)
{
    const size_t numKeys = 5;
    InsertKeys(numKeys);
    // LRU list after insertion (front=MRU): [key4, key3, key2, key1, key0].
    EXPECT_EQ(container->Demote("key1"), MMC_OK); // Marked lazy first.
    EXPECT_EQ(container->Demote("key3"), MMC_OK); // Marked lazy later.
    // FIFO: key1 first, then key3, then ordinary LRU order (key0/key2/key4).
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, numKeys), (std::vector<std::string>{"key1", "key3", "key0", "key2", "key4"}));
}

TEST_F(TestLazyDemote, LazyDemoteIdempotent)
{
    const size_t numKeys = 5;
    InsertKeys(numKeys);
    EXPECT_EQ(container->Demote("key1"), MMC_OK);
    // Repeated lazy deletion is idempotent and preserves the first position.
    EXPECT_EQ(container->Demote("key1"), MMC_OK);
    EXPECT_EQ(container->Demote("key3"), MMC_OK);
    // Eviction order remains based on the first lazy deletion, unaffected by repeated Demote.
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, numKeys), (std::vector<std::string>{"key1", "key3", "key0", "key2", "key4"}));
}

// If eviction callback skips (FAIL) due to an active lease, the lazy key returns to the tail with its lazy flag;
// subsequently Demoted keys stay behind it in eviction order, preserving first-marked FIFO.
TEST_F(TestLazyDemote, LazyFlagSurvivesLeaseSkippedEviction)
{
    const size_t numKeys = 5;
    InsertKeys(numKeys);
    EXPECT_EQ(container->Demote("key1"), MMC_OK); // Marked lazy first.
    EXPECT_EQ(container->Demote("key3"), MMC_OK); // Marked lazy later.
    // Simulate EvictCallBackFunction returning FAIL for an active lease: EvictCandidate changes container state before
    // callback.
    Container::EvictionCandidate candidate{"key1", kLazyDemotedAccessSequence};
    auto leaseSkipFunc = [](const std::string &, const int &, MediaType) -> EvictResult { return EvictResult::FAIL; };
    EXPECT_EQ(container->EvictCandidate(candidate, leaseSkipFunc, MEDIA_DRAM), EvictResult::FAIL);
    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_OK); // The key skipped due to a lease remains in the container.

    EXPECT_EQ(container->Demote("key2"), MMC_OK); // Mark key2 lazy after the skip.
    // FIFO still follows first lazy deletion: key1 (previously skipped for lease) -> key3 -> key2 -> ordinary LRU
    // order.
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, numKeys), (std::vector<std::string>{"key1", "key3", "key2", "key0", "key4"}));
}

// If a normal candidate returns FAIL for an active lease while another thread Demotes key2 during the callback,
// rollback must place the normal key before the lazy suffix; otherwise it goes after key2 and is evicted first next
// time.
// Also, lazy-candidate collection with cutoff=0 would break early at the tail and collect no lazy keys.
TEST_F(TestLazyDemote, NormalCandidateFailRestoresBeforeLazySuffix)
{
    const size_t numKeys = 4;
    InsertKeys(numKeys);
    std::vector<Container::EvictionCandidate> collected;
    container->CollectEvictionCandidates(MEDIA_DRAM, std::numeric_limits<uint64_t>::max(), true, collected);
    ASSERT_EQ(collected.size(), numKeys);
    // Collect from tail to head; the first candidate is the coldest normal key.
    const auto victim = collected.front();
    ASSERT_EQ(victim.key, "key0");
    ASSERT_NE(victim.accessSequence, kLazyDemotedAccessSequence);

    auto failAfterConcurrentDemote = [this](const std::string &, const int &, MediaType) -> EvictResult {
        // Simulate another thread marking key2 lazy during the callback.
        EXPECT_EQ(container->Demote("key2"), MMC_OK);
        return EvictResult::FAIL;
    };
    EXPECT_EQ(container->EvictCandidate(victim, failAfterConcurrentDemote, MEDIA_DRAM), EvictResult::FAIL);

    // Lazy key2 must remain the only lazy candidate collected from the tail; normal key0 must not block collection.
    std::vector<Container::EvictionCandidate> lazyCandidates;
    container->CollectEvictionCandidates(MEDIA_DRAM, kLazyDemotedAccessSequence, true, lazyCandidates);
    ASSERT_EQ(lazyCandidates.size(), 1U);
    EXPECT_EQ(lazyCandidates.front().key, "key2");

    // Eviction order: lazy key2 first, then ordinary LRU order.
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, numKeys), (std::vector<std::string>{"key2", "key0", "key1", "key3"}));
}

TEST_F(TestLazyDemote, LazyDemoteThenPromoteRevives)
{
    const size_t numKeys = 5;
    InsertKeys(numKeys);
    EXPECT_EQ(container->Demote("key1"), MMC_OK);
    EXPECT_EQ(container->Demote("key3"), MMC_OK);
    EXPECT_EQ(container->Promote("key1"), MMC_OK); // Access revives the key: clear lazy flag and promote to head.
    // key3 remains first in lazy FIFO; revived key1 is ordinary MRU and evicted last.
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, numKeys), (std::vector<std::string>{"key3", "key0", "key2", "key4", "key1"}));
}

// Lazy-suffix count must match the list after mixed Promote/Erase/InsertLru operations:
// newly Demoted keys must follow existing lazy keys in eviction order and precede normal keys.
TEST_F(TestLazyDemote, LazyFifoAfterMixedOperations)
{
    const size_t numKeys = 6;
    InsertKeys(numKeys);
    EXPECT_EQ(container->Demote("key1"), MMC_OK);  // Lazy queue: key1.
    EXPECT_EQ(container->Demote("key2"), MMC_OK);  // Lazy queue: key1 -> key2.
    EXPECT_EQ(container->Promote("key1"), MMC_OK); // Access revival: lazy queue contains only key2.
    EXPECT_EQ(container->Erase("key3"), MMC_OK);
    EXPECT_EQ(container->InsertLru("key2", MEDIA_NONE), MMC_OK); // Parking outside memory clears the lazy queue.
    EXPECT_EQ(container->Demote("key4"), MMC_OK);                // Lazy queue: key4.
    EXPECT_EQ(container->Demote("key5"), MMC_OK);                // Lazy queue: key4 -> key5.
    // key4 was marked first, then key5, then ordinary LRU order (key0 coldest, key1 hottest).
    const std::vector<std::string> expectedOrder{"key4", "key5", "key0", "key1"};
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, expectedOrder.size()), expectedOrder);
}

// Many consecutive Demotes use O(1) boundary positioning; eviction must still follow first-marked FIFO.
TEST_F(TestLazyDemote, BulkLazyDemoteKeepsFifo)
{
    const size_t numKeys = 200;
    InsertKeys(numKeys);
    std::vector<std::string> demoteOrder;
    for (size_t i = 0; i < numKeys; ++i) {
        std::string key = "key" + std::to_string(i);
        ASSERT_EQ(container->Demote(key), MMC_OK);
        demoteOrder.push_back(key);
    }
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, numKeys), demoteOrder);
}

TEST_F(TestLazyDemote, LazyDemoteMissingKey)
{
    EXPECT_EQ(container->Demote("nonexistent"), MMC_UNMATCHED_KEY);
}

// EraseAll must reset lazy-suffix boundaries with the list; subsequent Demotes still follow FIFO.
TEST_F(TestLazyDemote, LazySuffixBoundaryResetAfterEraseAll)
{
    InsertKeys(4);
    EXPECT_EQ(container->Demote("key1"), MMC_OK);
    EXPECT_EQ(container->Demote("key2"), MMC_OK);
    EXPECT_EQ(container->EraseAll([](const std::string &, const int &) {}), MMC_OK);

    EXPECT_EQ(container->Insert("keyA", 1), MMC_OK);
    EXPECT_EQ(container->Insert("keyB", 2), MMC_OK);
    EXPECT_EQ(container->Demote("keyA"), MMC_OK);
    EXPECT_EQ(container->Demote("keyB"), MMC_OK);
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, 2), (std::vector<std::string>{"keyA", "keyB"}));
}

// After parking outside memory and requeueing, the key is no longer lazy; boundaries must follow the list state.
TEST_F(TestLazyDemote, LazySuffixBoundaryAfterLruMoves)
{
    InsertKeys(5);
    EXPECT_EQ(container->Demote("key1"), MMC_OK);
    EXPECT_EQ(container->Demote("key3"), MMC_OK);
    EXPECT_EQ(container->RemoveFromLru("key3", MEDIA_DRAM), MMC_OK);
    EXPECT_EQ(container->InsertLru("key3", MEDIA_DRAM), MMC_OK);
    EXPECT_EQ(container->Demote("key2"), MMC_OK);

    // key1 was marked first, then key2; key3 returned to head and is evicted last in ordinary LRU order.
    const std::vector<std::string> expected{"key1", "key2", "key0", "key4", "key3"};
    EXPECT_EQ(EvictKeys(MEDIA_DRAM, expected.size()), expected);
}

// Concurrent Demote must read medium and main link under lruLock_ to avoid detached nodes
// after InsertLru parks the key at MEDIA_NONE and unlinks it.
TEST_F(TestLazyDemote, ConcurrentDemoteAndInsertLruKeepsBoundaryValid)
{
    constexpr size_t kKeyCount = 8;
    constexpr int kIterations = 2000;
    InsertKeys(kKeyCount);

    std::atomic<bool> stop{false};
    std::thread demoter([this, &stop]() {
        for (int i = 0; i < kIterations && !stop.load(std::memory_order_relaxed); ++i) {
            container->Demote("key" + std::to_string(static_cast<size_t>(i) % kKeyCount));
        }
    });
    for (int i = 0; i < kIterations; ++i) {
        const std::string key = "key" + std::to_string(static_cast<size_t>(i) % kKeyCount);
        // Alternate parking outside memory and requeueing to expose Demote's check-then-lock race window.
        container->InsertLru(key, MEDIA_NONE);
        container->InsertLru(key, MEDIA_DRAM);
    }
    stop.store(true, std::memory_order_relaxed);
    demoter.join();

    // State remains consistent after concurrency: all keys are in DRAM; successive evictions cover every key exactly
    // once.
    EXPECT_EQ(container->GetKeyCount(MEDIA_DRAM), kKeyCount);
    auto evicted = EvictKeys(MEDIA_DRAM, kKeyCount);
    ASSERT_EQ(evicted.size(), kKeyCount);
    std::sort(evicted.begin(), evicted.end());
    std::vector<std::string> expected;
    for (size_t i = 0; i < kKeyCount; ++i) {
        expected.push_back("key" + std::to_string(i));
    }
    EXPECT_EQ(evicted, expected);
}

class TestLazyDemoteSsd : public Test {
protected:
    using Container = MmcMetaContainerLRU<std::string, int>;
    std::unique_ptr<Container> container;

    void SetUp() override
    {
        auto GetTypeFunc = [](const int &) -> MediaType { return MEDIA_SSD; };
        container = std::make_unique<Container>(GetTypeFunc);
    }
};

TEST_F(TestLazyDemoteSsd, LazyDemoteSsdKeyReturnsSkipped)
{
    EXPECT_EQ(container->Insert("ssdKey", SSD_BLOB_VALUE), MMC_OK);
    // SSD-parked key is outside memory LRU with no position to demote: return MMC_SKIPPED for upper-layer fallback.
    EXPECT_EQ(container->Demote("ssdKey"), MMC_SKIPPED);
    int value = 0;
    EXPECT_EQ(container->Get("ssdKey", value), MMC_OK);
    EXPECT_EQ(value, SSD_BLOB_VALUE);
}

class TestLazyDemoteMultiMedia : public Test {
protected:
    using Container = MmcMetaContainerLRU<std::string, int>;
    std::unique_ptr<Container> container;

    void SetUp() override
    {
        auto GetTypeFunc = [](const int &value) -> MediaType {
            return value == HBM_BLOB_VALUE ? MEDIA_HBM : MEDIA_DRAM;
        };
        container = std::make_unique<Container>(GetTypeFunc);
    }
};

TEST_F(TestLazyDemoteMultiMedia, LazyFlagClearedOnMoveDown)
{
    // HBM: n1 (normal), kH (lazy); list [n1, kH].
    EXPECT_EQ(container->Insert("n1", HBM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Insert("kH", HBM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Demote("kH"), MMC_OK);
    // DRAM: k2 (lazy).
    EXPECT_EQ(container->Insert("k2", DRAM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Demote("k2"), MMC_OK);

    // Evict k2 with MOVE_DOWN: eviction completes deletion, so clear the lazy flag.
    auto moveDownFunc = [](const std::string &, const int &, MediaType) -> EvictResult {
        return EvictResult::MOVE_DOWN;
    };
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(moveDownFunc, MEDIA_DRAM));

    // After moving, InsertLru enters HBM with the flag cleared, inserting at the ordinary MRU head.
    EXPECT_EQ(container->InsertLru("k2", MEDIA_HBM), MMC_OK);

    // HBM eviction order: kH (lazy FIFO) -> n1 (ordinary LRU) -> k2 (new-tier MRU, last).
    // If the flag remained, k2 would enter at the lazy boundary, yielding kH -> k2 -> n1; this distinguishes the
    // behavior.
    std::vector<std::string> evictedKeys;
    auto removeFunc = [&evictedKeys](const std::string &key, const int &, MediaType) -> EvictResult {
        evictedKeys.push_back(key);
        return EvictResult::REMOVE;
    };
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_HBM));
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_HBM));
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_HBM));
    EXPECT_EQ(evictedKeys, (std::vector<std::string>{"kH", "n1", "k2"}));
}

TEST_F(TestLazyDemoteMultiMedia, LazyFlagClearedOnParkToSsdAndRewarm)
{
    // DRAM: n1 (normal), k1 (lazy).
    EXPECT_EQ(container->Insert("n1", DRAM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Insert("k1", DRAM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Demote("k1"), MMC_OK);

    // KEEP_SSD parking: InsertLru(key, SSD) leaves memory LRU and must clear lazy_.
    EXPECT_EQ(container->InsertLru("k1", MEDIA_SSD), MMC_OK);
    // Rewarming: InsertLru(key, DRAM) returns to memory as MRU head and must clear lazy_.
    EXPECT_EQ(container->InsertLru("k1", MEDIA_DRAM), MMC_OK);

    // Marking lazy again: a stale lazy_ would take the idempotent branch without repositioning, leaving k1 at MRU head.
    EXPECT_EQ(container->Demote("k1"), MMC_OK);

    // Eviction order: k1 (lazy FIFO first) -> n1 (ordinary LRU).
    std::vector<std::string> evictedKeys;
    auto removeFunc = [&evictedKeys](const std::string &key, const int &, MediaType) -> EvictResult {
        evictedKeys.push_back(key);
        return EvictResult::REMOVE;
    };
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_DRAM));
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_DRAM));
    EXPECT_EQ(evictedKeys, (std::vector<std::string>{"k1", "n1"}));
}

TEST_F(TestLazyDemoteMultiMedia, LazyFlagClearedOnRemoveFromLruAndRewarm)
{
    // DRAM: n1 (normal), k1 (lazy).
    EXPECT_EQ(container->Insert("n1", DRAM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Insert("k1", DRAM_BLOB_VALUE), MMC_OK);
    EXPECT_EQ(container->Demote("k1"), MMC_OK);

    // Manual eviction parking: RemoveFromLru leaves memory LRU and must clear lazy_.
    EXPECT_EQ(container->RemoveFromLru("k1", MEDIA_DRAM), MMC_OK);
    // Rewarming: InsertLru(key, DRAM) returns to memory.
    EXPECT_EQ(container->InsertLru("k1", MEDIA_DRAM), MMC_OK);

    // Marking lazy again must reposition normally into the lazy suffix.
    EXPECT_EQ(container->Demote("k1"), MMC_OK);

    // Eviction order: k1 (lazy FIFO first) -> n1 (ordinary LRU).
    std::vector<std::string> evictedKeys;
    auto removeFunc = [&evictedKeys](const std::string &key, const int &, MediaType) -> EvictResult {
        evictedKeys.push_back(key);
        return EvictResult::REMOVE;
    };
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_DRAM));
    EXPECT_TRUE(container->EvictOneLeastRecentlyUsed(removeFunc, MEDIA_DRAM));
    EXPECT_EQ(evictedKeys, (std::vector<std::string>{"k1", "n1"}));
}

class TestEvictYield : public TestMmcMetaContainerLRU {
protected:
    void SetUp() override
    {
        auto GetTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
        container = std::make_unique<Container>(GetTypeFunc);
    }

    void InsertKeys(size_t count)
    {
        for (size_t i = 0; i < count; ++i) {
            container->Insert("key" + std::to_string(i), static_cast<int>(i));
        }
    }

    auto MakeMoveFunc(std::atomic<size_t> &evictCount)
    {
        return [&evictCount](const std::string &key, const int &value, MediaType) -> EvictResult {
            evictCount.fetch_add(1);
            return EvictResult::REMOVE;
        };
    }

    std::vector<std::pair<uint16_t, uint16_t>> MakeWatermarks(uint16_t high, uint16_t low)
    {
        std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {0, 0});
        watermarks[MEDIA_DRAM] = {high, low};
        return watermarks;
    }
};

// At or below the low DRAM watermark, normal LRU retains all keys and invokes no eviction callbacks.
TEST_F(TestEvictYield, EliminationSkipsAtOrBelowLowWatermark)
{
    constexpr size_t keyCount = 100;
    constexpr uint16_t highWatermark = 90;
    constexpr uint16_t lowWatermark = 80;
    constexpr uint16_t belowLowWatermark = 60;
    InsertKeys(keyCount);
    std::atomic<size_t> evictCount{0};
    auto moveFunc = MakeMoveFunc(evictCount);

    for (const auto current : {belowLowWatermark, lowWatermark}) {
        SCOPED_TRACE(testing::Message() << "current=" << current);
        container->MultiLevelElimination(MakeWatermarks(highWatermark, lowWatermark), {MEDIA_DRAM}, {current},
                                         moveFunc);
        ASSERT_EQ(evictCount.load(), 0U);
        ASSERT_EQ(container->GetKeyCount(MEDIA_DRAM), keyCount);
    }
}

TEST_F(TestEvictYield, YieldDisabledByDefault)
{
    const size_t numKeys = 100;
    InsertKeys(numKeys);

    std::atomic<size_t> evictCount{0};
    auto moveFunc = MakeMoveFunc(evictCount);

    auto start = std::chrono::steady_clock::now();
    container->MultiLevelElimination(MakeWatermarks(90, 80), {MEDIA_DRAM}, {95}, moveFunc);
    auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

    EXPECT_EQ(evictCount.load(), static_cast<size_t>(numKeys * (95 - 80) / 90));
    EXPECT_LT(elapsed, 1000);
}

TEST_F(TestEvictYield, YieldEnabledAddsDelay)
{
    const size_t numKeys = 100;
    InsertKeys(numKeys);

    std::atomic<size_t> evictCount{0};
    auto moveFunc = MakeMoveFunc(evictCount);

    const uint32_t yieldInterval = 10;
    const uint32_t yieldDurationUs = 1000;

    auto start = std::chrono::steady_clock::now();
    container->MultiLevelElimination(MakeWatermarks(90, 80), {MEDIA_DRAM}, {95}, moveFunc, yieldInterval,
                                     yieldDurationUs);
    auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

    size_t expectedEvicts = static_cast<size_t>(numKeys * (95 - 80) / 90);
    EXPECT_EQ(evictCount.load(), expectedEvicts);

    size_t expectedYields = expectedEvicts / yieldInterval;
    int64_t expectedMinUs = static_cast<int64_t>(expectedYields * yieldDurationUs);
    EXPECT_GE(elapsed, expectedMinUs);
}

TEST_F(TestEvictYield, YieldIntervalZeroMeansDisabled)
{
    const size_t numKeys = 50;
    InsertKeys(numKeys);

    std::atomic<size_t> evictCount{0};
    auto moveFunc = MakeMoveFunc(evictCount);

    auto start = std::chrono::steady_clock::now();
    container->MultiLevelElimination(MakeWatermarks(90, 80), {MEDIA_DRAM}, {95}, moveFunc, 0, 10000);
    auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

    EXPECT_EQ(evictCount.load(), static_cast<size_t>(numKeys * (95 - 80) / 90));
    EXPECT_LT(elapsed, 1000);
}

TEST_F(TestEvictYield, YieldDurationZeroMeansDisabled)
{
    const size_t numKeys = 50;
    InsertKeys(numKeys);

    std::atomic<size_t> evictCount{0};
    auto moveFunc = MakeMoveFunc(evictCount);

    auto start = std::chrono::steady_clock::now();
    container->MultiLevelElimination(MakeWatermarks(90, 80), {MEDIA_DRAM}, {95}, moveFunc, 10, 0);
    auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

    EXPECT_EQ(evictCount.load(), static_cast<size_t>(numKeys * (95 - 80) / 90));
    EXPECT_LT(elapsed, 1000);
}

TEST_F(TestEvictYield, YieldAllowsConcurrentRead)
{
    const size_t numKeys = 200;
    InsertKeys(numKeys);

    std::atomic<size_t> evictCount{0};
    std::atomic<bool> readSuccess{false};

    auto moveFunc = [&evictCount](const std::string &key, const int &value, MediaType) -> EvictResult {
        evictCount.fetch_add(1);
        return EvictResult::REMOVE;
    };

    const uint32_t yieldInterval = 5;
    const uint32_t yieldDurationUs = 5000;

    std::thread evictThread([this, &moveFunc, yieldInterval, yieldDurationUs]() {
        container->MultiLevelElimination(MakeWatermarks(90, 80), {MEDIA_DRAM}, {95}, moveFunc, yieldInterval,
                                         yieldDurationUs);
    });

    std::this_thread::sleep_for(std::chrono::microseconds(2000));

    int value;
    Result ret = container->Get("key0", value);
    if (ret == MMC_OK) {
        readSuccess.store(true);
    }

    evictThread.join();

    EXPECT_TRUE(readSuccess.load() || evictCount.load() > 0);
}

TEST_F(TestEvictYield, YieldCountMatchesEvictCount)
{
    const size_t numKeys = 300;
    InsertKeys(numKeys);

    std::atomic<size_t> evictCount{0};
    auto moveFunc = MakeMoveFunc(evictCount);

    const uint32_t yieldInterval = 10;
    const uint32_t yieldDurationUs = 100;

    container->MultiLevelElimination(MakeWatermarks(90, 80), {MEDIA_DRAM}, {95}, moveFunc, yieldInterval,
                                     yieldDurationUs);

    size_t expectedEvicts = static_cast<size_t>(numKeys * (95 - 80) / 90);
    EXPECT_EQ(evictCount.load(), expectedEvicts);
}

TEST_F(TestMmcMetaContainerLRU, GetKeyCount)
{
    EXPECT_EQ(container->GetKeyCount(), 0);

    EXPECT_EQ(container->Insert("key1", 100U), MMC_OK);
    EXPECT_EQ(container->Insert("key2", 200U), MMC_OK);
    EXPECT_EQ(container->Insert("key1", 300U), MMC_DUPLICATED_OBJECT);
    EXPECT_EQ(container->GetKeyCount(), 2U);

    EXPECT_EQ(container->Erase("key1"), MMC_OK);
    EXPECT_EQ(container->GetKeyCount(), 1);

    EXPECT_EQ(container->EraseAll([](const std::string &, const int &) {}), MMC_OK);
    EXPECT_EQ(container->GetKeyCount(), 0);
}

// Promote on non-existent key returns MMC_UNMATCHED_KEY
TEST_F(TestMmcMetaContainerLRU, PromoteNonExistentKeyReturnsUnmatched)
{
    EXPECT_EQ(container->Promote("non_existent"), MMC_UNMATCHED_KEY);
}

// Promote on existing key returns MMC_OK
TEST_F(TestMmcMetaContainerLRU, PromoteExistingKeyReturnsOk)
{
    constexpr int testValue = 100;
    EXPECT_EQ(container->Insert("key1", testValue), MMC_OK);
    EXPECT_EQ(container->Promote("key1"), MMC_OK);
}

// Promote on key with MEDIA_NONE type returns OK without moving LRU
TEST_F(TestMmcMetaContainerLRU, PromoteNoneMediaTypeReturnsOk)
{
    constexpr int testValue = 100;
    EXPECT_EQ(container->Insert("key1", testValue), MMC_OK);
    EXPECT_EQ(container->InsertLru("key1", MEDIA_NONE), MMC_OK);
    EXPECT_EQ(container->Promote("key1"), MMC_OK);
}

TEST_F(TestMmcMetaContainerLRU, GetKeyCountAndEvictCandidateKeys)
{
    for (int i = 1; i <= 10; ++i) {
        EXPECT_EQ(container->Insert("key" + std::to_string(i), i * 100), MMC_OK);
    }
    EXPECT_EQ(container->GetKeyCount(MEDIA_DRAM), 10U);
    EXPECT_EQ(container->GetKeyCount(MEDIA_NONE), 0U);
    EXPECT_EQ(container->GetKeyCount(MEDIA_HBM), 0U);

    // LRU 尾部即最久未使用端，key1 最早插入
    auto tailKeys = container->GetEvictCandidateKeys(MEDIA_DRAM, 3U);
    ASSERT_EQ(tailKeys.size(), 3U);
    EXPECT_EQ(tailKeys[0], "key1");
    EXPECT_EQ(tailKeys[1], "key2");
    EXPECT_EQ(tailKeys[2], "key3");

    // 请求数量超过 LRU 长度时返回全部 key
    auto allKeys = container->GetEvictCandidateKeys(MEDIA_DRAM, 100U);
    ASSERT_EQ(allKeys.size(), 10U);
    EXPECT_EQ(allKeys.back(), "key10");

    // 请求数量为 0 时返回空
    EXPECT_TRUE(container->GetEvictCandidateKeys(MEDIA_DRAM, 0U).empty());

    // Promote 后尾部顺序更新
    ASSERT_EQ(container->Promote("key1"), MMC_OK);
    auto promotedTail = container->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(promotedTail.size(), 1U);
    EXPECT_EQ(promotedTail[0], "key2");
}

TEST_F(TestMmcMetaContainerLRU, GetEvictCandidateKeysForSsdReturnsEmpty)
{
    auto ssdContainer = std::make_unique<Container>([](const int &) -> MediaType { return MEDIA_SSD; });
    EXPECT_EQ(ssdContainer->Insert("ssdKey", 1), MMC_OK);
    // SSD 类型不进入 LRU 管理
    EXPECT_EQ(ssdContainer->GetKeyCount(MEDIA_SSD), 0U);
    EXPECT_TRUE(ssdContainer->GetEvictCandidateKeys(MEDIA_SSD, 5U).empty());
}

// Promoting a batch to the head should update the LRU tail.
TEST_F(TestMmcMetaContainerLRU, BatchPromoteUpdatesLruOrder)
{
    constexpr int testValue = 100;
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(container->Insert("key" + std::to_string(i), testValue), MMC_OK);
    }
    // After insertion the MRU-first order is [key4, key3, key2, key1, key0] with key0 coldest.
    auto tailBefore = container->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(tailBefore.size(), 1U);
    EXPECT_EQ(tailBefore[0], "key0");

    // Promoting key0 then key2 makes key1 coldest.
    EXPECT_EQ(container->BatchPromote({"key0", "key2"}), MMC_OK);
    auto tailAfter = container->GetEvictCandidateKeys(MEDIA_DRAM, 1U);
    ASSERT_EQ(tailAfter.size(), 1U);
    EXPECT_EQ(tailAfter[0], "key1");
}

// Batch promotion should skip missing keys without errors or changes to existing keys.
TEST_F(TestMmcMetaContainerLRU, BatchPromoteSkipsMissingKeys)
{
    constexpr int testValue = 100;
    EXPECT_EQ(container->Insert("key1", testValue), MMC_OK);
    EXPECT_EQ(container->BatchPromote({"key1", "missing"}), MMC_OK);
    int value = 0;
    EXPECT_EQ(container->Get("key1", value), MMC_OK);
    EXPECT_EQ(value, testValue);
}

// Empty batch promotion should return MMC_OK without changes.
TEST_F(TestMmcMetaContainerLRU, BatchPromoteEmpty)
{
    EXPECT_EQ(container->BatchPromote({}), MMC_OK);
}

// Batch promotion should revive lazy keys at the head and clear lazy flags like single Promote.
TEST_F(TestMmcMetaContainerLRU, BatchPromoteRevivesLazyKey)
{
    const size_t numKeys = 3;
    for (size_t i = 0; i < numKeys; ++i) {
        container->Insert("key" + std::to_string(i), static_cast<int>(i));
    }
    EXPECT_EQ(container->Demote("key0"), MMC_OK);
    EXPECT_EQ(container->BatchPromote({"key0", "key1"}), MMC_OK);
    // Revive key0 and promote key1. With no lazy suffix ordinary LRU evicts key2 first.
    std::vector<std::string> evicted;
    auto moveFunc = [&evicted](const std::string &key, const int &, MediaType) -> EvictResult {
        evicted.push_back(key);
        return EvictResult::REMOVE;
    };
    for (size_t i = 0; i < numKeys; ++i) {
        ASSERT_TRUE(container->EvictOneLeastRecentlyUsed(moveFunc, MEDIA_DRAM));
    }
    EXPECT_EQ(evicted, (std::vector<std::string>{"key2", "key0", "key1"}));
}

class TestSoftPin : public Test {
protected:
    using Value = std::shared_ptr<bool>;
    using Container = MmcMetaContainerLRU<std::string, Value>;
    Container container{[](const Value &) { return MEDIA_DRAM; }};
    void SetUp() override
    {
        container.SetIsPinnedFunc([](const Value &value) { return *value; });
    }
    Result SetPin(const std::string &key, const Value &value, bool pinned)
    {
        return container.UpdateIfMatch(
            key, value,
            [pinned](const Value &current) {
                *current = pinned;
                return MMC_OK;
            },
            pinned, pinned);
    }

    // Hold the update callback inside the LRU critical section until the competing worker starts.
    template<typename Operation>
    void RunSerializedRace(const std::string &key, Operation operation)
    {
        auto value = std::make_shared<bool>(false);
        ASSERT_EQ(container.Insert(key, value), MMC_OK);
        std::promise<void> inside, ready;
        auto competitor = std::async(std::launch::async, [&] {
            inside.get_future().wait();
            ready.set_value();
            return operation(key, value);
        });
        ASSERT_EQ(container.UpdateIfMatch(
                      key, value,
                      [&](const Value &current) {
                          inside.set_value();
                          ready.get_future().wait();
                          *current = true;
                          return MMC_OK;
                      },
                      true, true),
                  MMC_OK);
        EXPECT_EQ(competitor.get(), MMC_OBJECT_SOFT_PINNED);
        EXPECT_EQ(container.GetMediaType(key), MEDIA_DRAM);
        ASSERT_EQ(SetPin(key, value, false), MMC_OK);
        EXPECT_EQ(operation(key, value), MMC_OK);
    }
};

// Vary the watermark and pin mix. Failed leased candidates cost an attempt, not a successful release.
TEST_F(TestSoftPin, WatermarkAndPinnedFallback)
{
    struct Scenario {
        std::vector<bool> pins;
        uint16_t low;
        std::vector<std::string> expected;
        size_t survivors;
    };
    const std::vector<Scenario> cases{
        {{false, true, false}, 50, {"0", "2"}, 2},
        {{false, true, false}, 0, {"0", "2", "1"}, 1},
        {{true, true, true, true}, 50, {"0", "1", "2"}, 2},
        {{false, false}, 100, {}, 2},
    };
    constexpr uint16_t high = 100;
    for (const auto &scenario : cases) {
        SCOPED_TRACE(scenario.low);
        ASSERT_EQ(container.EraseAll([](const auto &, const auto &) {}), MMC_OK);
        for (size_t i = 0; i < scenario.pins.size(); ++i)
            ASSERT_EQ(container.Insert(std::to_string(i), std::make_shared<bool>(scenario.pins[i])), MMC_OK);
        std::vector<std::string> attempted;
        std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {high, scenario.low});
        container.MultiLevelElimination(watermarks, {MEDIA_DRAM}, {high},
                                        [&](const auto &key, const auto &, MediaType) {
                                            attempted.push_back(key);
                                            return key == "0" ? EvictResult::FAIL : EvictResult::REMOVE;
                                        });
        EXPECT_EQ(attempted, scenario.expected);
        EXPECT_EQ(container.GetKeyCount(MEDIA_DRAM), scenario.survivors);
    }
}

// Adding a pin revives the lazy boundary key; dropping it preserves the new access sequence and MRU position.
TEST_F(TestSoftPin, SoftPinAddPromotesLazyItemOutOfLazySuffix)
{
    auto revived = std::make_shared<bool>(false);
    for (const auto &key : {"a", "b", "d"})
        ASSERT_EQ(container.Insert(key, std::make_shared<bool>(false)), MMC_OK);
    ASSERT_EQ(container.Insert("c", revived), MMC_OK);
    ASSERT_EQ(container.Demote("a"), MMC_OK);
    ASSERT_EQ(container.Demote("c"), MMC_OK);
    ASSERT_EQ(SetPin("c", revived, true), MMC_OK);
    ASSERT_EQ(container.Demote("b"), MMC_OK);
    for (bool includePinned : {false, true}) {
        std::vector<Container::EvictionCandidate> lazy;
        container.CollectEvictionCandidates(MEDIA_DRAM, kLazyDemotedAccessSequence, true, lazy, includePinned);
        ASSERT_EQ(lazy.size(), 2U);
        EXPECT_EQ(lazy.front().key, "a");
        EXPECT_EQ(lazy.back().key, "b");
    }
    std::vector<uint64_t> before, after;
    container.CollectColdestEvictionSequences(MEDIA_DRAM, 4, before, true);
    ASSERT_EQ(before.size(), 4U);
    EXPECT_GT(before.back(), before[2]);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 4), (std::vector<std::string>{"a", "b", "d"}));

    ASSERT_EQ(SetPin("c", revived, false), MMC_OK);
    container.CollectColdestEvictionSequences(MEDIA_DRAM, 4, after);
    EXPECT_EQ(after, before);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 4), (std::vector<std::string>{"a", "b", "d", "c"}));
}

// Removal, lazy demotion and SSD parking all recheck the pin at the mutation point.
TEST_F(TestSoftPin, PinSerializesRemoveAndDemotion)
{
    RunSerializedRace("erase", [&](const auto &key, const auto &v) { return container.EraseIfMatch(key, v); });
    RunSerializedRace("demote", [&](const auto &key, const auto &v) { return container.DemoteIfMatch(key, v); });
    RunSerializedRace("park",
                      [&](const auto &key, const auto &v) { return container.InsertLruIfMatch(key, v, MEDIA_SSD); });
}

// A parked or replaced object rejects a stale pin without invoking its callback.
TEST_F(TestSoftPin, ParkedAndReplacedValuesRejectAdd)
{
    auto oldValue = std::make_shared<bool>(false);
    auto replacement = std::make_shared<bool>(false);
    ASSERT_EQ(container.Insert("key", oldValue), MMC_OK);
    ASSERT_EQ(container.InsertLruIfMatch("key", oldValue, MEDIA_SSD), MMC_OK);
    EXPECT_EQ(SetPin("key", oldValue, true), MMC_UNMATCHED_STATE);
    EXPECT_FALSE(*oldValue);
    ASSERT_EQ(container.EraseIfMatch("key", oldValue), MMC_OK);
    ASSERT_EQ(container.Insert("key", replacement), MMC_OK);
    EXPECT_EQ(SetPin("key", oldValue, true), MMC_UNMATCHED_KEY);
    EXPECT_FALSE(*replacement);
}

// A pin arriving after collection protects the candidate in both natural and targeted eviction.
TEST_F(TestSoftPin, DefragAndCollectedCandidateRecheckPin)
{
    auto value = std::make_shared<bool>(false);
    ASSERT_EQ(container.Insert("p", value), MMC_OK);
    std::vector<Container::EvictionCandidate> batch;
    container.CollectEvictionCandidates(MEDIA_DRAM, UINT64_MAX, true, batch);
    ASSERT_EQ(batch.size(), 1U);
    ASSERT_EQ(SetPin("p", value, true), MMC_OK);
    auto remove = [](const auto &, const auto &, MediaType) { return EvictResult::REMOVE; };
    EXPECT_EQ(container.EvictCandidate(batch.front(), remove, MEDIA_DRAM), EvictResult::FAIL);
    EXPECT_EQ(container.EvictDefragTargets({"p"}, remove, MEDIA_DRAM), 0U);
    EXPECT_EQ(container.Erase("p"), MMC_OBJECT_SOFT_PINNED);
    ASSERT_EQ(SetPin("p", value, false), MMC_OK);
    EXPECT_EQ(container.EvictDefragTargets({"p"}, remove, MEDIA_DRAM), 1U);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_DRAM, true), 0U);
}

// Skip colder replicas on other ranks and non-readable replicas before applying the count limit.
TEST_F(TestSoftPin, RankAndPinFiltersPrecedeLimit)
{
    using Object = MmcMemObjMetaPtr;
    MmcMetaContainerLRU<std::string, Object> objects([](const Object &) { return MEDIA_DRAM; });
    objects.SetIsPinnedFunc([](const Object &obj) { return obj->IsSoftPinned(); });
    auto insert = [&](const std::string &key, uint32_t rank, BlobState state, bool pinned) {
        auto obj = MmcMakeRef<MmcMemObjMeta>();
        ASSERT_EQ(obj->AddBlob(MmcMakeRef<MmcMemBlob>(rank, 0, SIZE_32K, MEDIA_DRAM, state, SIZE_32K)), MMC_OK);
        if (pinned)
            ASSERT_EQ(obj->AddSoftPinRef(SoftPinNowMs(), 0), MMC_OK);
        ASSERT_EQ(objects.Insert(key, obj), MMC_OK);
    };
    constexpr uint32_t target = 1;
    insert("off_rank", 0, READABLE, false);
    insert("writing", target, ALLOCATED, false);
    insert("ordinary", target, READABLE, false);
    insert("off_rank_pin", 0, READABLE, true);
    insert("target_pin", target, READABLE, true);
    bool allowPinned = false;
    EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, 1, &allowPinned, {target}),
              std::vector<std::string>{"ordinary"});
    EXPECT_FALSE(allowPinned);
    EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, 1, &allowPinned, {target}, true),
              std::vector<std::string>{"target_pin"});
    EXPECT_TRUE(allowPinned);
}

// Touch, park and reinsert a key across tiers. Only the matching memory LRU may expose it.
TEST_F(TestSoftPin, CandidateMembershipFollowsTierTransitions)
{
    auto object = std::make_shared<bool>(false);
    auto anchor = std::make_shared<bool>(false);
    ASSERT_EQ(container.Insert("object", object), MMC_OK);
    ASSERT_EQ(container.Insert("anchor", anchor), MMC_OK);
    ASSERT_EQ(container.DemoteIfMatch("object", object), MMC_OK);
    ASSERT_EQ(SetPin("object", object, true), MMC_OK);
    ASSERT_EQ(container.Promote("object"), MMC_OK);
    ASSERT_EQ(container.InsertLruIfMatch("object", object, MEDIA_HBM), MMC_OK);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_DRAM), 1U);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_HBM), 0U);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_HBM, true), 1U);
    ASSERT_EQ(SetPin("object", object, false), MMC_OK);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_HBM, 1), std::vector<std::string>{"object"});
    ASSERT_EQ(container.RemoveFromLru("object", MEDIA_HBM), MMC_OK);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_HBM, true), 0U);
    EXPECT_EQ(SetPin("object", object, true), MMC_UNMATCHED_STATE);
    ASSERT_EQ(container.InsertLru("object", MEDIA_DRAM), MMC_OK);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 2), (std::vector<std::string>{"anchor", "object"}));
}

// Unconditional cleanup and conditional erase must remove candidate nodes and reset both lazy boundaries.
TEST_F(TestSoftPin, CleanupMaintainsBothLazySuffixes)
{
    auto oldest = std::make_shared<bool>(false);
    auto newest = std::make_shared<bool>(false);
    ASSERT_EQ(container.Insert("old", oldest), MMC_OK);
    ASSERT_EQ(container.Insert("new", newest), MMC_OK);
    ASSERT_EQ(container.Demote("old"), MMC_OK);
    ASSERT_EQ(container.Demote("new"), MMC_OK);
    ASSERT_EQ(SetPin("new", newest, true), MMC_OK);
    ASSERT_EQ(container.EraseIfEmpty("old", [](const Value &) { return true; }), MMC_OK);
    ASSERT_EQ(SetPin("new", newest, false), MMC_OK);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 2), std::vector<std::string>{"new"});
    container.EraseIf([](const auto &key, const Value &) { return key == "new"; });
    ASSERT_EQ(container.Insert("old", oldest), MMC_OK);
    ASSERT_EQ(container.Insert("new", newest), MMC_OK);
    ASSERT_EQ(container.Demote("new"), MMC_OK);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 2), (std::vector<std::string>{"new", "old"}));
    ASSERT_EQ(container.EraseAll([](const auto &, const Value &) {}), MMC_OK);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_DRAM, true), 0U);
    ASSERT_EQ(container.Insert("old", oldest), MMC_OK);
    ASSERT_EQ(container.Demote("old"), MMC_OK);
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 1), std::vector<std::string>{"old"});
}

// A fallback candidate can be unpinned while the callback runs. A failed release restores unpinned membership.
TEST_F(TestSoftPin, DecDuringFailedEvictionRestoresOrdinaryCandidate)
{
    auto object = std::make_shared<bool>(true);
    ASSERT_EQ(container.Insert("key", object), MMC_OK);
    std::vector<Container::EvictionCandidate> batch;
    container.CollectEvictionCandidates(MEDIA_DRAM, UINT64_MAX, true, batch, true, {}, 1, true);
    ASSERT_EQ(batch.size(), 1U);
    auto leased = [&](const auto &key, const Value &value, MediaType) {
        EXPECT_EQ(SetPin(key, value, true), MMC_UNMATCHED_STATE);
        EXPECT_EQ(SetPin(key, value, false), MMC_OK);
        return EvictResult::FAIL;
    };
    EXPECT_EQ(container.EvictCandidate(batch.front(), leased, MEDIA_DRAM), EvictResult::FAIL);
    bool allowPinned = true;
    EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, 1, &allowPinned), std::vector<std::string>{"key"});
    EXPECT_FALSE(allowPinned);
    EXPECT_EQ(container.GetEvictionCandidateCount(MEDIA_DRAM), 1U);
}

// More than 64 expired keys require multiple write-lock batches; the remaining references survive the first pass.
TEST_F(TestSoftPin, ExpiryMicroBatchesRespectTotalLimit)
{
    using Object = MmcMemObjMetaPtr;
    constexpr uint64_t start = 1000, ttl = 100;
    constexpr size_t microBatch = 64, maxBatch = microBatch + 1, population = microBatch * 2 + 1;
    MmcMetaContainerLRU<std::string, Object> objects([](const Object &) { return MEDIA_DRAM; });
    objects.SetIsPinnedFunc([](const Object &obj) { return obj->IsSoftPinned(start); });
    std::vector<Object> values;
    for (size_t i = 0; i < population; ++i) {
        auto obj = MmcMakeRef<MmcMemObjMeta>();
        ASSERT_EQ(obj->AddSoftPinRef(start, ttl), MMC_OK);
        ASSERT_EQ(objects.Insert(std::to_string(i), obj), MMC_OK);
        values.push_back(obj);
    }
    constexpr size_t scanBudget = population * 8;
    EXPECT_EQ(objects.ExpirePinned(start + ttl, maxBatch, scanBudget), maxBatch);
    EXPECT_EQ(objects.GetEvictionCandidateCount(MEDIA_DRAM), maxBatch);
    EXPECT_EQ(objects.ExpirePinned(start + ttl, population, scanBudget), population - maxBatch);
    EXPECT_EQ(objects.GetEvictionCandidateCount(MEDIA_DRAM), population);
    for (const auto &obj : values) {
        EXPECT_EQ(obj->SoftPinRefCount(), 0U);
    }
}

// A long run of pinned neighbors sends expired keys to the cold normal tail and explicitly unpinned keys to the hot head.
TEST_F(TestSoftPin, SoftPinDecAndExpiryOrderWithLongPinnedRun)
{
    constexpr size_t pinnedNeighbors = 65;
    const std::string key = "returning";
    const std::vector<std::string> afterExpiry{"lazy", key, "older", "newer"};
    const std::vector<std::string> afterDec{"lazy", "older", "newer", key};
    for (bool expire : {true, false}) {
        SCOPED_TRACE(expire);
        ASSERT_EQ(container.EraseAll([](const auto &, const auto &) {}), MMC_OK);
        auto returning = std::make_shared<bool>(true);
        ASSERT_EQ(container.Insert("lazy", std::make_shared<bool>(false)), MMC_OK);
        ASSERT_EQ(container.Demote("lazy"), MMC_OK);
        ASSERT_EQ(container.Insert("older", std::make_shared<bool>(false)), MMC_OK);
        ASSERT_EQ(container.Insert(key, returning), MMC_OK);
        for (size_t i = 0; i < pinnedNeighbors; ++i) {
            ASSERT_EQ(container.Insert(std::to_string(i), std::make_shared<bool>(true)), MMC_OK);
        }
        ASSERT_EQ(container.Insert("newer", std::make_shared<bool>(false)), MMC_OK);
        if (expire) {
            ASSERT_EQ(container.ExpirePinned([&](const Value &v) { return v == returning; },
                                             [](const Value &v) {
                                                 *v = false;
                                                 return true;
                                             }),
                      1U);
        } else {
            ASSERT_EQ(SetPin(key, returning, false), MMC_OK);
        }
        EXPECT_EQ(container.GetEvictCandidateKeys(MEDIA_DRAM, afterExpiry.size()), expire ? afterExpiry : afterDec);
    }
}

class TestIntrusiveLru : public Test {
protected:
    using Object = MmcMemObjMetaPtr;
    using Container = MmcMetaContainerLRU<std::string, Object>;
    Container objects{[](const Object &) { return MEDIA_DRAM; }};
    uint64_t now = SoftPinNowMs();
    static constexpr uint64_t ttl = 60000;

    void SetUp() override
    {
        objects.SetIsPinnedFunc([this](const Object &obj) { return obj->IsSoftPinned(now); });
    }

    Result AddPin(const std::string &key, const Object &obj, uint64_t duration, bool promote = true)
    {
        return objects.UpdateIfMatch(
            key, obj,
            [&](const Object &current) {
                std::lock_guard<std::mutex> guard(current->Mutex());
                return current->AddSoftPinRef(now, duration);
            },
            true, promote);
    }

    Result DecPin(const std::string &key, const Object &obj)
    {
        return objects.UpdateIfMatch(key, obj, [&](const Object &current) {
            std::lock_guard<std::mutex> guard(current->Mutex());
            return current->DecSoftPinRef(now) ? MMC_OK : MMC_UNMATCHED_STATE;
        });
    }
};

// Map growth must preserve key references and candidate order.
TEST_F(TestIntrusiveLru, RehashPreservesKeysAndCandidateOrder)
{
    const std::string anchor = "long-lived anchor with a non-inline string";
    auto anchorValue = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_EQ(objects.Insert(anchor, anchorValue), MMC_OK);
    ASSERT_EQ(AddPin(anchor, anchorValue, 0), MMC_OK);
    auto storedKey = [&] {
        const std::string *address = nullptr;
        std::map<std::string, Object> unused;
        objects.IterateIf(
            [&](const auto &key, const Object &value) {
                if (value == anchorValue) {
                    address = &key;
                }
                return false;
            },
            unused);
        return address;
    };
    const auto *originalAddress = storedKey();
    ASSERT_NE(originalAddress, nullptr);
    constexpr uint16_t high = 100, low = 99;
    const std::vector<std::pair<uint16_t, uint16_t>> watermarks(MEDIA_NONE, {high, low});
    std::vector<std::string> order;
    size_t inserted = 0;
    for (const size_t population : {16, 64, 256, 1024, 4096}) {
        SCOPED_TRACE(population);
        const size_t begin = order.size();
        for (; inserted < population; ++inserted) {
            std::string key = "non-inline key during map growth " + std::to_string(inserted);
            ASSERT_EQ(objects.Insert(key, MmcMakeRef<MmcMemObjMeta>()), MMC_OK);
            order.push_back(std::move(key));
        }
        const auto promoted = order[begin];
        const auto demoted = order[begin + 1];
        const auto erased = order[begin + 2];
        Object obj;
        ASSERT_EQ(objects.Get(promoted, obj), MMC_OK);
        ASSERT_EQ(objects.Promote(promoted), MMC_OK);
        ASSERT_EQ(AddPin(promoted, obj, ttl), MMC_OK);
        ASSERT_EQ(DecPin(promoted, obj), MMC_OK);
        ASSERT_EQ(AddPin(promoted, obj, ttl), MMC_OK);
        now += ttl;
        ASSERT_EQ(objects.ExpirePinned(now), 1U);
        ASSERT_EQ(objects.Demote(demoted), MMC_OK);
        ASSERT_EQ(objects.Erase(erased), MMC_OK);
        order.erase(order.begin() + begin, order.begin() + begin + 3);
        order.push_back(promoted);
        order.insert(order.begin(), demoted);
        const size_t target = std::max<size_t>(1, (order.size() + 1) / high);
        const std::vector<std::string> expectedVictims(order.begin(), order.begin() + target);
        std::vector<std::string> evicted;
        objects.MultiLevelElimination(watermarks, {MEDIA_DRAM}, {high},
                                      [&](const auto &key, const Object &, MediaType) {
                                          evicted.push_back(key);
                                          return EvictResult::REMOVE;
                                      });
        EXPECT_EQ(evicted, expectedVictims);
        order.erase(order.begin(), order.begin() + target);
        ASSERT_EQ(storedKey(), originalAddress);
        EXPECT_EQ(*originalAddress, anchor);
        EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, population), order);
        EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, population, nullptr, {}, true),
                  std::vector<std::string>{anchor});
        EXPECT_EQ(objects.GetKeyCount(), order.size() + 1);
    }
}

// Re-demoting an expired pin restores lazy FIFO and advances the sweep cursor to the next pin.
TEST_F(TestIntrusiveLru, ExpiredPinCursorRepairDuringDemote)
{
    constexpr size_t scanOne = 1, durationMs = 1;
    now = 0;
    auto head = MmcMakeRef<MmcMemObjMeta>(), lazy = MmcMakeRef<MmcMemObjMeta>(), tail = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_EQ(objects.Insert("head", head), MMC_OK);
    ASSERT_EQ(AddPin("head", head, 0), MMC_OK);
    ASSERT_EQ(objects.Insert("lazy", lazy), MMC_OK);
    ASSERT_EQ(objects.Demote("lazy"), MMC_OK);
    ASSERT_EQ(AddPin("lazy", lazy, durationMs, false), MMC_OK);
    ASSERT_EQ(objects.Insert("tail", tail), MMC_OK);
    ASSERT_EQ(AddPin("tail", tail, durationMs), MMC_OK);
    ASSERT_EQ(objects.Insert("newer", MmcMakeRef<MmcMemObjMeta>()), MMC_OK);
    ASSERT_EQ(objects.Demote("newer"), MMC_OK);
    ASSERT_EQ(objects.ExpirePinned(now, scanOne, scanOne), 0U);
    now += durationMs;
    ASSERT_EQ(objects.DemoteIfMatch("lazy", lazy), MMC_OK);
    EXPECT_EQ(lazy->SoftPinRefCount(), 0U);
    const std::vector<std::string> expected{"lazy", "newer"};
    EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, expected.size()), expected);
    EXPECT_EQ(objects.ExpirePinned(now, scanOne, scanOne), scanOne);
    EXPECT_EQ(tail->SoftPinRefCount(), 0U);
}

// Neither a mismatched tier nor a parked key may reach the defrag callback.
TEST_F(TestIntrusiveLru, DefragSkipsWrongMediaAndParkedKey)
{
    auto move = [](const auto &, const auto &, MediaType) { return EvictResult::REMOVE; };
    ASSERT_EQ(objects.Insert("key", MmcMakeRef<MmcMemObjMeta>()), MMC_OK);
    EXPECT_EQ(objects.EvictDefragTargets({"key"}, move, MEDIA_HBM), 0U);
    ASSERT_EQ(objects.InsertLru("key", MEDIA_SSD), MMC_OK);
    EXPECT_EQ(objects.EvictDefragTargets({"key"}, move, MEDIA_DRAM), 0U);
    EXPECT_EQ(objects.EvictDefragTargets({"key"}, move, MEDIA_NONE), 0U);
}

// Decrement, matching removal and clearing should leave the expiry cursor valid.
TEST_F(TestIntrusiveLru, CursorRepairsOnDecEraseMatchAndClear)
{
    enum class Operation { Dec, Erase, Match, Clear };
    for (auto operation : {Operation::Dec, Operation::Erase, Operation::Match, Operation::Clear}) {
        SCOPED_TRACE(static_cast<int>(operation));
        ASSERT_EQ(objects.EraseAll([](const auto &, const auto &) {}), MMC_OK);
        std::vector<Object> values;
        for (size_t i = 0; i < 5; ++i) {
            auto obj = MmcMakeRef<MmcMemObjMeta>();
            const auto key = std::to_string(i);
            ASSERT_EQ(objects.Insert(key, obj), MMC_OK);
            ASSERT_EQ(AddPin(key, obj, ttl), MMC_OK);
            values.push_back(obj);
        }
        auto scan = [&](size_t limit) {
            std::vector<size_t> visited;
            EXPECT_EQ(objects.ExpirePinned(
                          [&](const Object &value) {
                              auto found = std::find(values.begin(), values.end(), value);
                              visited.push_back(static_cast<size_t>(found - values.begin()));
                              return false;
                          },
                          [](const Object &) { return false; }, values.size(), limit),
                      0U);
            return visited;
        };
        const auto cycle = scan(values.size() * 2);
        auto ids = cycle;
        std::sort(ids.begin(), ids.end());
        ASSERT_EQ(ids, (std::vector<size_t>{0, 1, 2, 3, 4}));
        ASSERT_EQ(scan(1), std::vector<size_t>{cycle[0]});
        const auto cursor = cycle[1];
        const auto key = std::to_string(cursor);
        if (operation == Operation::Clear) {
            ASSERT_EQ(objects.EraseAll([](const auto &, const auto &) {}), MMC_OK);
            EXPECT_TRUE(scan(1).empty());
            ASSERT_EQ(objects.Insert(key, values[cursor]), MMC_OK);
            EXPECT_EQ(scan(1), std::vector<size_t>{cursor});
            continue;
        }
        if (operation == Operation::Dec) {
            ASSERT_EQ(DecPin(key, values[cursor]), MMC_OK);
        } else {
            // The deadline passes without a sweep; the cursor node is still linked when erase starts.
            now += ttl;
            ASSERT_EQ(operation == Operation::Erase ? objects.Erase(key) : objects.EraseIfMatch(key, values[cursor]),
                      MMC_OK);
        }
        const std::vector<size_t> survivors{cycle[2], cycle[3], cycle[4], cycle[0]};
        for (size_t id : survivors) {
            EXPECT_EQ(scan(1), std::vector<size_t>{id});
        }
        EXPECT_EQ(scan(values.size() * 2), survivors);
    }
}

// Every removal path should unlink ordinary, pinned and lazy entries.
TEST_F(TestIntrusiveLru, RemovalPathsUnlinkOrdinaryPinnedAndLazyNodes)
{
    enum class Path { Erase, Match, Empty, Predicate, Defrag, Candidate, All };
    const std::vector<std::string> victims{"plain", "pin", "lazy"};
    auto remove = [](const auto &, const Object &, MediaType) { return EvictResult::REMOVE; };
    for (auto path :
         {Path::Erase, Path::Match, Path::Empty, Path::Predicate, Path::Defrag, Path::Candidate, Path::All}) {
        SCOPED_TRACE(static_cast<int>(path));
        ASSERT_EQ(objects.EraseAll([](const auto &, const auto &) {}), MMC_OK);
        ASSERT_EQ(objects.Insert("keep", MmcMakeRef<MmcMemObjMeta>()), MMC_OK);
        ASSERT_EQ(objects.Demote("keep"), MMC_OK);
        std::vector<Object> values;
        for (const auto &key : victims) {
            values.push_back(MmcMakeRef<MmcMemObjMeta>());
            ASSERT_EQ(objects.Insert(key, values.back()), MMC_OK);
        }
        ASSERT_EQ(AddPin("pin", values[1], ttl), MMC_OK);
        ASSERT_EQ(objects.Demote("lazy"), MMC_OK);
        if (path == Path::Erase || path == Path::Match || path == Path::Defrag) {
            now += ttl;
        }
        if (path == Path::Predicate) {
            objects.EraseIf([](const auto &key, const auto &) { return key != "keep"; });
        } else if (path == Path::Defrag) {
            ASSERT_EQ(objects.EvictDefragTargets(victims, remove, MEDIA_DRAM), victims.size());
        } else if (path == Path::Candidate) {
            std::vector<Container::EvictionCandidate> candidates;
            objects.CollectEvictionCandidates(MEDIA_DRAM, UINT64_MAX, true, candidates, true);
            ASSERT_EQ(candidates.size(), victims.size() + 1);
            for (const auto &candidate : candidates) {
                if (candidate.key != "keep") {
                    ASSERT_EQ(objects.EvictCandidate(candidate, remove, MEDIA_DRAM), EvictResult::REMOVE);
                }
            }
        } else if (path == Path::All) {
            std::vector<std::string> removed;
            ASSERT_EQ(objects.EraseAll([&](const auto &key, const auto &) { removed.push_back(key); }), MMC_OK);
            std::sort(removed.begin(), removed.end());
            EXPECT_EQ(removed, (std::vector<std::string>{"keep", "lazy", "pin", "plain"}));
        } else {
            for (size_t i = 0; i < victims.size(); ++i) {
                if (path == Path::Erase) {
                    ASSERT_EQ(objects.Erase(victims[i]), MMC_OK);
                } else if (path == Path::Match) {
                    ASSERT_EQ(objects.EraseIfMatch(victims[i], values[i]), MMC_OK);
                } else {
                    ASSERT_EQ(objects.EraseIfEmpty(victims[i], [](const auto &) { return true; }), MMC_OK);
                }
            }
        }
        std::vector<std::string> expected;
        if (path != Path::All) {
            expected.push_back("keep");
        }
        EXPECT_EQ(objects.GetKeyCount(), expected.size());
        EXPECT_EQ(objects.GetEvictionCandidateCount(MEDIA_DRAM, true), expected.size());
        EXPECT_EQ(objects.GetEvictionCandidateCount(MEDIA_DRAM), expected.size());
        EXPECT_FALSE(objects.HasPinnedKeys());
        EXPECT_EQ(objects.ExpirePinned(now), 0U);
        ASSERT_EQ(objects.Insert("new", MmcMakeRef<MmcMemObjMeta>()), MMC_OK);
        ASSERT_EQ(objects.Demote("new"), MMC_OK);
        expected.push_back("new");
        EXPECT_EQ(objects.GetEvictCandidateKeys(MEDIA_DRAM, expected.size()), expected);
    }
}

// EraseIfEmpty should serialize the object check with LRU updates.
TEST_F(TestIntrusiveLru, EraseIfEmptyOrdersObjectCallbackWithLruUpdates)
{
    const std::string key = "lock-order";
    auto obj = MmcMakeRef<MmcMemObjMeta>();
    ASSERT_EQ(objects.Insert(key, obj), MMC_OK);
    ASSERT_EQ(AddPin(key, obj, ttl), MMC_OK);
    std::promise<void> start;
    auto gate = start.get_future().share();
    constexpr size_t rounds = 128;
    auto rejectingErase = std::async(std::launch::async, [&] {
        gate.wait();
        for (size_t i = 0; i < rounds; ++i) {
            EXPECT_EQ(objects.EraseIfEmpty(key,
                                           [&](const Object &current) {
                                               std::lock_guard<std::mutex> guard(current->Mutex());
                                               EXPECT_EQ(current, obj);
                                               return false;
                                           }),
                      MMC_ERROR);
        }
    });
    auto mutate = std::async(std::launch::async, [&] {
        gate.wait();
        for (size_t i = 0; i < rounds; ++i) {
            EXPECT_EQ(AddPin(key, obj, ttl), MMC_OK);
            EXPECT_EQ(objects.Promote(key), MMC_OK);
        }
    });
    start.set_value();
    for (size_t i = 0; i < rounds; ++i) {
        objects.ExpirePinned(now + 2 * ttl, 1, 1);
    }
    rejectingErase.get();
    mutate.get();
    objects.ExpirePinned(now + 2 * ttl);
    EXPECT_EQ(obj->SoftPinRefCount(), 0U);
    ASSERT_EQ(objects.EraseIfEmpty(key,
                                   [](const Object &current) {
                                       std::lock_guard<std::mutex> guard(current->Mutex());
                                       return current->NumBlobs() == 0;
                                   }),
              MMC_OK);
    EXPECT_EQ(objects.GetKeyCount(MEDIA_DRAM), 0U);
    EXPECT_FALSE(objects.HasPinnedKeys());
}

// EraseIfEmptyBatch (used by dead-rank blob index drain) must unlink pinned nodes and repair expireCursor_.
TEST_F(TestIntrusiveLru, EraseIfEmptyBatchUnlinksPinnedAndRepairsCursor)
{
    MmcMetaContainerLRU<std::string_view, MmcMemObjMetaPtr> objects([](const auto &) { return MEDIA_DRAM; });
    objects.SetIsPinnedFunc([](const MmcMemObjMetaPtr &obj) { return obj != nullptr && obj->IsSoftPinned(); });

    std::vector<MmcMemObjMetaPtr> metas;
    const uint64_t now = SoftPinNowMs();
    for (const char *name : {"p0", "p1", "p2"}) {
        auto obj = MmcMakeRef<MmcMemObjMeta>();
        obj->SetKey(name);
        ASSERT_EQ(objects.Insert(obj->Key(), obj), MMC_OK);
        ASSERT_EQ(objects.UpdateIfMatch(
                      obj->Key(), obj,
                      [now](const MmcMemObjMetaPtr &cur) {
                          std::lock_guard<std::mutex> g(cur->Mutex());
                          return cur->AddSoftPinRef(now, 100);
                      },
                      true, true),
                  MMC_OK);
        metas.push_back(obj);
    }
    // Advance expireCursor_ to point at p1 before batch-erasing p0 & p1.
    EXPECT_EQ(objects.ExpirePinned(now, 1, 1), 0U);
    const std::vector<std::string> batch{"p0", "p1", "missing"};
    EXPECT_EQ(objects.EraseIfEmptyBatch(batch, [](const MmcMemObjMetaPtr &cur) { return cur->NumBlobs() == 0; }), 2U);
    EXPECT_EQ(objects.GetKeyCount(MEDIA_DRAM), 1U);
    EXPECT_TRUE(objects.HasPinnedKeys());
    // Remaining p2 expires cleanly and leaves pinnedList_ empty.
    EXPECT_EQ(objects.ExpirePinned(now + 200, 8, 8), 1U);
    EXPECT_FALSE(objects.HasPinnedKeys());
}
