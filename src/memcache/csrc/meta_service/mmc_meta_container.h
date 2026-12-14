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
#ifndef MF_HYBRID_MMC_META_CONTAINER_H
#define MF_HYBRID_MMC_META_CONTAINER_H

#include <memory>

#include "mmc_blob_allocator.h"
#include "mmc_def.h"
#include "mmc_ref.h"
#include "mmc_thread_pool.h"

#include <string_view>

namespace ock {
namespace mmc {

enum class MetaLruType : uint32_t {
    LRU = MMC_META_LRU_TYPE_LRU,
    SHARDED_LRU = MMC_META_LRU_TYPE_SHARDED_LRU,
};

/**
 * @brief 元数据容器接口。
 * @tparam Key  key 类型。生产路径使用 std::string_view（非拥有，指向 Value 内部持有的 key，
 *              即 MmcMemObjMeta::key_），避免每个 key 在容器内再保存一份字符串；
 *              测试/独立使用可用 std::string（拥有）。非拥有模式下的生命周期契约：
 *              视图必须指向 Value 内部稳定存储（对象在容器中存活期间不得重新赋值/释放），
 *              禁止指向请求参数等临时字符串。
 * @tparam Value 值类型。
 * 注：需要把 key 带出容器的接口（GetAllKeys / IterateIf / GetEvictCandidateKeys）统一返回
 *     OwnedKey（Key=std::string_view 时为 std::string 拷贝），调用方可在容器锁外安全使用。
 */

// 容器锁外持有一个 key 所需的类型：默认沿用 Key；非拥有视图必须拷贝成拥有类型。
template<typename K>
struct MmcOwnedKey {
    using type = K;
};

template<>
struct MmcOwnedKey<std::string_view> {
    using type = std::string;
};

template<typename Key, typename Value>
class MmcMetaContainer : public MmcReferable {
public:
    using OwnedKey = typename MmcOwnedKey<Key>::type;

    virtual ~MmcMetaContainer() = default;
    virtual Result Insert(const Key &key, const Value &value) = 0;
    virtual Result Get(const Key &key, Value &value) = 0;
    virtual Result Erase(const Key &key) = 0;
    virtual Result Erase(const Key &key, Value &value) = 0;
    // 身份校验版本：仅当容器内 key 仍映射到 expected 时才删除，否则返回 MMC_UNMATCHED_KEY 且不改动状态；
    // 失败路径判定（如「无 SSD 副本则整体删除」）必须绑定到判定时的对象版本，避免删掉并发重建的新对象
    virtual Result EraseIfMatch(const Key &key, const Value &expected) = 0;
    virtual Result EraseIfEmpty(const Key &key, std::function<bool(const Value &)> isEmptyFunc) = 0;
    // 批量判空删除：一次容器写锁内处理多个 key（断链清理热路径，避免逐 key 取写锁）。
    // 语义与逐个 EraseIfEmpty 等价：谓词在写锁内二次判空，未命中/非空的 key 跳过。
    // @return 实际删除的 key 数
    virtual size_t EraseIfEmptyBatch(const std::vector<OwnedKey> &keys,
                                     const std::function<bool(const Value &)> &isEmptyFunc) = 0;
    // 注入并行池后 removeFunc 可能被多个 shard 线程并发调用，调用方需自行保证线程安全；
    // 未注入池时为串行调用。任一 shard 失败时返回首个非 MMC_OK 错误码（其余 shard 仍会执行完）。
    virtual Result EraseAll(std::function<void(const Key &, const Value &)> removeFunc) = 0;
    virtual void EraseIf(std::function<bool(const Key &, const Value &)> matchFunc) = 0;
    // shard 级并行池（ShardLruPool）：EraseAll / EraseIf / IterateIf 共用，由 meta manager 启动时注入；
    // 未注入时三者都退化为串行。
    virtual void SetShardLruPool(MmcThreadPoolPtr pool)
    {
        (void)pool;
    }
    // 注：注入线程池后各 shard 并行遍历，matchFunc 会被并发调用，
    // 传入的 lambda 若修改共享状态需自行加锁（只读快照类判断天然安全）。
    virtual void IterateIf(std::function<bool(const Key &, const Value &)> matchFunc,
                           std::map<OwnedKey, Value> &matchedValues) = 0;
    virtual void GetAllKeys(std::vector<OwnedKey> &keys) = 0;
    virtual size_t GetKeyCount() = 0;
    virtual size_t GetKeyCount(MediaType mediaType) = 0;
    virtual std::vector<OwnedKey> GetEvictCandidateKeys(MediaType mediaType, size_t count) = 0;
    virtual Result Promote(const Key &key) = 0;
    // 批量提升冷热：一次持锁处理一批 key，替代逐 key Promote 的 O(N) 次锁申请/释放。
    // exist/查询等批量场景（如 batch_is_exist）先收集命中 key，再统一调用本接口。
    // PromoteEntry 携带输出槽：value 回填命中的对象、result 回填逐 key 状态（命中 = MMC_OK、
    // 缺失 = MMC_UNMATCHED_KEY），调用方按需置 null 跳过；一次 PromoteEntries 同时完成「查 + 提升」，
    // 把逐 key Get 的 O(N) 次读锁也降为 O(1)，并省掉二次 map 查找。key 为视图类型（std::string_view）时
    // 指向 Value 内部稳定存储，仅在本调用期间使用。
    struct PromoteEntry {
        Key key;
        Value *value = nullptr;
        Result *result = nullptr;
    };

    virtual void PromoteEntries(const std::vector<PromoteEntry> &entries) = 0;

    // 便捷重载：不关心逐 key 结果时使用，等价于给每个 key 建一个无输出槽的 PromoteEntry。
    Result BatchPromote(const std::vector<Key> &keys)
    {
        std::vector<PromoteEntry> entries;
        entries.reserve(keys.size());
        for (const auto &key : keys) {
            entries.push_back({key});
        }
        PromoteEntries(entries);
        return MMC_OK;
    }
    virtual Result Demote(const Key &key) = 0;
    // 身份校验版本：调用方持有 Get 得到的 Value 时使用。仅当容器内 key 仍映射到 expected 时才更新 LRU，
    // 避免 Get 之后 key 被并发删除并同名重建时，把旧对象的懒删除/停泊状态误加到新对象上（ABA）
    virtual Result DemoteIfMatch(const Key &key, const Value &expected) = 0;
    virtual MediaType GetMediaType(const Key &key) = 0;
    virtual Result InsertLru(const Key &key, MediaType type) = 0;
    virtual Result InsertLruIfMatch(const Key &key, const Value &expected, MediaType type) = 0;
    virtual Result RemoveFromLru(const Key &key, MediaType type) = 0;

    virtual void MultiLevelElimination(const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarks,
                                       const std::vector<MediaType> &needEvictList,
                                       const std::vector<uint16_t> &nowMemoryThresholds,
                                       std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                       uint32_t yieldInterval = 0, uint32_t yieldDurationUs = 0) = 0;
    // yieldInterval: evict this many objects then sleep yieldDurationUs microseconds to release
    //                the write lock, allowing blocked requests to acquire the lock. 0 disables yield.

    /**
     * @brief 碎片整理目标释放：对 DefragEvictForMedia 选中的 key 列表逐个执行 move-down
     *        释放，与 EvictOneLeastRecentlyUsed 同构——持容器写锁调 moveFunc，锁内做
     *        Erase（REMOVE）或 LRU 摘除（MOVE_DOWN），消除 ABA 窗口。每 yieldInterval 个
     *        key 后 yield 一次，让被阻塞的 Get/Put/Exist 有窗口获取 metaLock_
     * @param keys           [in] DefragEvictForMedia 返回的目标 key 列表
     * @param moveFunc       [in] 释放回调（EvictCallBackFunction，执行 move-down 或纯释放）
     * @param mediaType      [in] 源介质类型
     * @param yieldInterval  [in] 每 N 个 key yield 一次（0=禁用）
     * @param yieldDurationUs [in] 每次 yield 睡眠微秒数
     * @return 实际释放（REMOVE + MOVE_DOWN）的 key 个数
     */
    virtual size_t EvictDefragTargets(const std::vector<Key> &keys,
                                      std::function<EvictResult(const Key &, const Value &, MediaType)> moveFunc,
                                      MediaType mediaType, uint32_t yieldInterval = 0,
                                      uint32_t yieldDurationUs = 0) = 0;

    // ===== 以下虚函数统一追加在类尾，保持既有派生类 vtable 前缀稳定 =====

    // 容器实际分片数：分片并行重建（RebuildMeta）按 shard 分桶的依据；未分片实现恒为 1
    virtual uint32_t ShardCount() const
    {
        return 1;
    }

    virtual size_t ShardIndexOf(const Key &key) const
    {
        (void)key;
        return 0;
    }

    // 容器锁内对现存条目执行原位变更：存在则持锁调用 mutator 后返回 MMC_OK，不存在返回 MMC_UNMATCHED_KEY
    //（调用方走插入路径）；mutator 按 shard→obj 锁序自持对象锁，消除「Get 返回后条目被并发摘除」的 ABA 窗口
    // 默认实现非原子，仅供无内部锁容器的退化/测试实现使用
    virtual Result MutateIfPresent(const Key &key, const std::function<void(Value &)> &mutator)
    {
        Value value;
        if (Get(key, value) != MMC_OK) {
            return MMC_UNMATCHED_KEY;
        }
        mutator(value);
        return MMC_OK;
    }
};

template<typename Key, typename Value>
class MmcMetaContainerFactory {
public:
    static MmcRef<MmcMetaContainer<Key, Value>>
    Create(MetaLruType lruType, std::function<MediaType(const Value &)> getTypeFunc, uint32_t lruShardCount);
};
} // namespace mmc
} // namespace ock

#endif // MF_HYBRID_MMC_META_CONTAINER_H
