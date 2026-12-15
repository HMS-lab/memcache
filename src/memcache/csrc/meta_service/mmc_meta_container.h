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
    /**
     * @brief 在指定内存介质上获取有限的普通或回退候选，回退窗口内优先选择已过期引用。
     * @param mediaType       [in] 目标介质类型
     * @param count           [in] 请求的最大候选数
     * @param allowPinned     [out] 可选输出，报告本次是否进入 pin fallback
     * @param targetRanks     [in] 候选副本的目标 rank 集合
     * @param pinnedOnly      [in] 是否仅从 pin fallback 集合选取候选
     * @param firstLivePinned [out] 可选输出，首个允许淘汰有效 pin 的下标，无此类候选时等于结果长度
     * @return 按本轮选择顺序排列的 key，数量最多为 count
     */
    virtual std::vector<OwnedKey> GetEvictCandidateKeys(MediaType mediaType, size_t count, bool *allowPinned = nullptr,
                                                        const std::vector<uint32_t> &targetRanks = {},
                                                        bool pinnedOnly = false, size_t *firstLivePinned = nullptr) = 0;
    virtual Result Promote(const Key &key) = 0;
    // 批量提升冷热：一次持锁处理一批 key，替代逐 key Promote 的 O(N) 次锁申请/释放。
    // exist/查询等批量场景（如 batch_is_exist）先收集命中 key，再统一调用本接口。
    // PromoteEntry 携带输出槽：value 回填命中的对象、result 回填逐 key 状态（命中 = MMC_OK、
    // 缺失 = MMC_UNMATCHED_KEY），调用方按需置 null 跳过；一次 PromoteEntries 同时完成「查 + 提升」，
    // 把逐 key Get 的 O(N) 次读锁也降为 O(1)，并省掉二次 map 查找。key 为视图类型（std::string_view）时
    // 由调用方保证底层字符串在本次同步调用期间有效。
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
    /**
     * @brief 复核 key 仍指向预期对象后执行懒删除降级，拒绝降级仍受保护的对象。
     * @param key      [in] 要操作的对象键
     * @param expected [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @return 成功返回 MMC_OK，身份或保护状态冲突时返回对应错误码
     */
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

    /**
     * @brief 提供保护状态判定回调的安装入口，默认实现忽略该回调。
     * @param isPinnedFunc [in] 判断对象当前是否受保护的回调
     */
    virtual void SetIsPinnedFunc(std::function<bool(const Value &)> isPinnedFunc)
    {
        (void)isPinnedFunc;
    }
    /**
     * @brief 持有 metaLock_ 读锁和 lruLock_ 写锁时校验 expected，再执行 updateFunc 并更新 pinnedList_ 和 nonPinnedLruLists_。成功时可将对象移至 MRU 端。
     * @param key                [in] 要操作的对象键
     * @param expected           [in] 调用方此前取得的对象，用于复核 key 仍映射到同一实例
     * @param updateFunc         [in] 在身份复核通过后更新对象并返回状态码的回调
     * @param requireInMemoryLru [in] 是否要求对象仍挂在内存 LRU 上
     * @param promoteLru         [in] 更新成功时是否将对象提升到热端
     * @return 身份或介质不匹配时返回错误码，否则返回更新回调的结果
     */
    virtual Result UpdateIfMatch(const Key &key, const Value &expected,
                                 const std::function<Result(const Value &)> &updateFunc,
                                 bool requireInMemoryLru = false, bool promoteLru = false) = 0;

    /**
     * @brief 提供基于回调的过期巡检扩展点，默认实现跳过巡检。
     * @param isExpiredFunc    [in] 判断对象是否已到期的回调
     * @param clearExpiredFunc [in] 复核并清理过期引用的回调，清理成功返回 true
     * @param maxBatch         [in] 本轮最多收集或清理的过期键数
     * @param maxScan          [in] 本轮最多检查的 pinnedList_ 节点数
     * @return 实际清理数，默认返回 0
     */
    virtual size_t ExpirePinned(const std::function<bool(const Value &)> &isExpiredFunc,
                                const std::function<bool(const Value &)> &clearExpiredFunc, size_t maxBatch = 4096,
                                size_t maxScan = 4096)
    {
        (void)isExpiredFunc;
        (void)clearExpiredFunc;
        (void)maxBatch;
        (void)maxScan;
        return 0;
    }

    /**
     * @brief 在扫描和清理预算内复核过期引用，清除保护并恢复仍在内存 LRU 中的普通候选资格。
     * @param nowMs    [in] 单调时钟的当前毫秒数
     * @param maxBatch [in] 本轮最多收集或清理的过期键数
     * @param maxScan  [in] 本轮最多检查的 pinnedList_ 节点数
     * @return 本轮实际清理的过期对象数
     */
    virtual size_t ExpirePinned(uint64_t nowMs, size_t maxBatch = 4096, size_t maxScan = 4096) = 0;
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
