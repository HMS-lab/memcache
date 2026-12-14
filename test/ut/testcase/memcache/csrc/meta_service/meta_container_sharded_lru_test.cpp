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
#include <map>
#include <set>
#include <string>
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

// 并行版 IterateIf：注入线程池后各 shard 独立产出结果再合并，语义与串行一致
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

// 池化版 EraseAll：注入线程池后 shard 间并行清空，removeFunc 逐 key 语义与串行一致。
// 计数必须原子：注入池后 removeFunc 会被多个 shard 线程并发调用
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
    auto getTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
    auto lru = MmcMetaContainerFactory<std::string, int>::Create(MetaLruType::LRU, getTypeFunc,
                                                                 MMC_DEFAULT_META_LRU_SHARD_COUNT);
    auto shardedLru = MmcMetaContainerFactory<std::string, int>::Create(MetaLruType::SHARDED_LRU, getTypeFunc,
                                                                        MMC_DEFAULT_META_LRU_SHARD_COUNT);

    ASSERT_NE(lru.Get(), nullptr);
    ASSERT_NE(shardedLru.Get(), nullptr);
    EXPECT_NE(dynamic_cast<LruContainer *>(lru.Get()), nullptr);
    EXPECT_NE(dynamic_cast<ShardedLruContainer *>(shardedLru.Get()), nullptr);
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

// 同名 key 重建后，旧对象的 LRU 更新不能作用到新对象上（分片层委托 + 身份校验）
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

    // 身份匹配时行为与 InsertLru / Demote 一致
    EXPECT_EQ(container->DemoteIfMatch("key1", valueSecond), MMC_OK);
    EXPECT_EQ(container->InsertLruIfMatch("key1", valueSecond, MEDIA_SSD), MMC_OK);
    EXPECT_EQ(container->GetMediaType("key1"), MEDIA_NONE);
}

// 身份校验删除在分片容器中的转发：不匹配时不删除并发重建的新对象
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

TEST_F(TestMmcMetaContainerShardedLRU, ShardCountMatchesConfiguration)
{
    EXPECT_EQ(container->ShardCount(), MMC_DEFAULT_META_LRU_SHARD_COUNT);
    auto getTypeFunc = [](const int &value) -> MediaType { return MEDIA_DRAM; };
    Container singleShard(getTypeFunc, 1U);
    EXPECT_EQ(singleShard.ShardCount(), 1U);
}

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

// 多 shard 混合命中/缺失时，PromoteEntries 的 value/result 出参必须与请求下标对齐
// （覆盖按 shard 分桶路径，回归分片重排导致结果回填错位；出参直接写回原始位置，顺序无关分片归属）
TEST_F(TestMmcMetaContainerShardedLRU, BatchPromoteAlignsResultsAcrossShards)
{
    constexpr int keyCount = 64;
    for (int i = 0; i < keyCount; ++i) {
        EXPECT_EQ(container->Insert("batchKey_" + std::to_string(i), i), MMC_OK);
    }

    std::vector<std::string> keys{"batchKey_0", "batchKey_missing", "batchKey_63", "batchKey_1",
                                  "batchKey_also_missing"};
    std::vector<Result> results(keys.size());
    std::vector<int> values(keys.size(), -1);
    std::vector<Container::PromoteEntry> entries;
    for (size_t i = 0; i < keys.size(); ++i) {
        entries.push_back({keys[i], &values[i], &results[i]});
    }
    container->PromoteEntries(entries);
    EXPECT_EQ(values, (std::vector<int>{0, 0, keyCount - 1, 1, 0}));
    ASSERT_EQ(results.size(), keys.size());
    EXPECT_EQ(results[0], MMC_OK);
    EXPECT_EQ(results[1], MMC_UNMATCHED_KEY);
    EXPECT_EQ(results[2], MMC_OK);
    EXPECT_EQ(results[3], MMC_OK);
    EXPECT_EQ(results[4], MMC_UNMATCHED_KEY);
}
