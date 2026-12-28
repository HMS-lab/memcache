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
#ifndef MEM_FABRIC_MMC_META_MANAGER_H
#define MEM_FABRIC_MMC_META_MANAGER_H

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <list>
#include <map>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mmc_locality_distribution.h"
#include "mmc_defrag_evict.h"
#include "mmc_global_allocator.h"
#include "mmc_types.h"
#include "mmc_mem_obj_meta.h"
#include "mmc_meta_container.h"
#include "mmcache.h"
#include "mmc_msg_client_meta.h"
#include "mmc_meta_backup_mgr.h"
#include "mmc_meta_net_server.h"
#include "mmc_rank_blob_index.h"
#include "mmc_prefix_tree_index.h"
#include "mmc_thread_pool.h"
#include "kv_event/mmc_kv_event_runtime.h"

namespace ock {
namespace mmc {
struct BatchStorageStatRequest;

/**
 * @briefdrainstat
 *
 *        Two levels of calibre:
 *        - Per key (totalKeys / successfulKeys / evictedKeys / skippedKeys / failedKeys / oomKeys)
 *          The statistics are for "key of the planned migration" (key of the source rank with a copy of HBM/DRAM, excluding only a copy of SSD).
 *          Outcomes partition keys. successful + evicted + skipped + failed + oom + cancelled == totalKeys.
 *          When a key has multiple copies of the source, the more serious results of either copy are counted once in the most serious category.
 *          Severity decreases from cancelled to oom, failed, skipped, evicted and successful.
 *        - Blob level: "TotalBlobs / movedBlobs / movedBytes"
 *          This is a copy of HBM/DRAM on source rank; only one blob is moved at a time (a task).
 *          totalBlobs is the sum of the HBM and DRAM replica counts on source ranks across all keys.
 *          movedBlobs is at most totalBlobs. The difference counts failed, skipped, or unprocessed blobs.
 *
 *        Fields grouped by "when readable": control parameters (cancerRequested/status) readable at any time; snapshot class
 *        (totalKeys/totalBlobs) fixed after snapshot; real-time class (movedBlobs/movedBytes) by workingr
 *        and add cumulatively, readable during migration; end class (successful/skiped/failed/oom/cancelled) in all works
 *        A one-time summary after exit is always zero during migration. All fields are atomic, crossline read secure.
 */
struct MmcDrainStats {
    /* cancel request sign (control parameters): workingrer exits early after blob border check; follow-up migration only stopped and does not roll back completed */
    std::atomic<bool> cancelRequested{false};

    /* drain job identification (uuid): SubmitDrain generation pass-through, query uses it for precise query; read-only within the same object */
    std::string id;

    /* Drain Life Cycle State (Control Parameters): submit followed by SUBMITTED, migration process end Done/FAILED/CANCELLED */
    enum DrainStatus : uint8_t {
        SUBMITTED = 0, /* Submitted, moving in progress */
        DONE = 1,      /* Normal end of migration process (possibly key with oom/failed) */
        FAILED = 2,    /* Unenforceable as a whole (parameters are illegal, no targets available, etc.) */
        CANCELLED = 3, /* Cancel's request stopped early and the migration data is not rolling back. */
    };
    std::atomic<DrainStatus> status{SUBMITTED};

    /* - determined after snapshot (no change after relocation begins) - */
    std::atomic<uint64_t> totalKeys{0}; /* number of key(src rank with HBM/DRAM copy, excluding SSD) */
    std::atomic<uint64_t> totalBlobs{0}; /* Number of blobs planned to move (sum of HBM/DRAM copies on source rank for each key) */

    /* - real time cumulative (worker with updates, read progress during migration) - */
    std::atomic<uint64_t> movedBlobs{0}; /* Number of blobs successfully relocated: one task only one blob */
    std::atomic<uint64_t> movedBytes{0}; /* Number of bytes successfully migrated */

    /* - One-time collection at the end (worker alljoin combined by main route, constant 0 during migration) */
    std::atomic<uint64_t> successfulKeys{0}; /* The source copy has been moved to the target and the target copy is readable */
    std::atomic<uint64_t> evictedKeys{0};    /* Migrated successfully then evicted in full by this task's OOM retry. */
    std::atomic<uint64_t> skippedKeys{0}; /* Planned relocation but reasonable abandonment: Key was not found on source side at migration (deleted/backstage cleared) */
    std::atomic<uint64_t> failedKeys{0};    /* Migration failure (causes other than -3016, e. g. copy of RPC failure) */
    std::atomic<uint64_t> cancelledKeys{0}; /* Number of keys cancelled */
    std::atomic<uint64_t> oomKeys{0};       /* Target space is insufficient (-3016) and failed after re-testing. */

    void Reset()
    {
        for (auto *field : {&totalKeys, &successfulKeys, &evictedKeys, &skippedKeys, &failedKeys, &oomKeys,
                            &cancelledKeys, &totalBlobs, &movedBlobs, &movedBytes}) {
            field->store(0, std::memory_order_relaxed);
        }
        status.store(SUBMITTED, std::memory_order_relaxed);
        cancelRequested.store(false, std::memory_order_relaxed);
    }
};

constexpr int METAMGR_POOL_BASE = 16;
constexpr int REWARM_POOL_BASE = 32;
constexpr int REMOVE_POOL_BASE = 16;
constexpr size_t DRAIN_POOL_BASE = 16;

// LocalService registered the rank description after MetaManager. The tracking of all "what's this runk" is here:
// node_label (drain selected source), backend_id (kv_event reported), media collection, whether SSD is enabled.
// The subsequent new field is only structured and does not move the point.
struct MmcRankInfo {
    uint32_t rank{0};
    std::string nodeLabel;                   // Empty = not configured, do not participate in label matching
    std::string backendId;                   // kv_event Report + local_first Select Target Key
    std::string role;                        // "writer" (P) / "memoory" (D), local_first
    std::unordered_set<uint16_t> mediaTypes; // Empty = 0G pure client rank
    bool storageEnabled{false};
};

struct CapacityEvictionStats {
    uint64_t attemptCount{0};
    uint64_t preconditionRejectedCount{0};
    uint64_t lockAcquiredCount{0};
    uint64_t lockTimeoutCount{0};
    uint64_t noCandidateCount{0};
    uint64_t prefixAllocationSuccessCount{0};
    uint64_t lruFallbackAttemptCount{0};
    uint64_t lruAllocationSuccessCount{0};
    uint64_t exhaustedFailureCount{0};
    uint64_t allocationRetryCount{0};
    uint64_t allocationRetrySuccessCount{0};
    uint64_t prefixCandidatePopCount{0};
    uint64_t prefixHeapInspectionCount{0};
    uint64_t prefixCandidateInvalidCount{0};
    uint64_t prefixCandidateRequeueCount{0};
    uint64_t prefixReleaseAttemptCount{0};
    uint64_t prefixReleaseSuccessCount{0};
    uint64_t lruReleaseAttemptCount{0};
    uint64_t lruReleaseSuccessCount{0};
    uint64_t missingKeyCount{0};
    uint64_t rankMediaMismatchCount{0};
    uint64_t activeWriteLeaseCount{0};
    uint64_t activeReadLeaseCount{0};
    uint64_t blobReleaseFailureCount{0};
    uint64_t successfulReleaseCount{0};
    uint64_t otherErrorCount{0};
    uint64_t totalDurationUs{0};
    uint64_t prefixDurationUs{0};
    uint64_t lruDurationUs{0};
    uint64_t heapPopDurationUs{0};
    uint64_t candidateValidationDurationUs{0};
    uint64_t candidateRequeueDurationUs{0};
    uint64_t forceReleaseDurationUs{0};
    uint64_t evictLockWaitDurationUs{0};
    uint64_t evictLockHoldDurationUs{0};
    uint64_t forceReleaseObjectLockWaitDurationNs{0};
    uint64_t forceReleaseObjectLockScopeDurationNs{0};
    uint64_t evictionCallbackCount{0};
    uint64_t evictionCallbackDurationUs{0};
    uint64_t evictionCallbackObjectLockWaitDurationNs{0};
    uint64_t evictionCallbackObjectLockHoldDurationNs{0};
    uint64_t watermarkEvictionStartedCount{0};
    uint64_t watermarkEvictionSkippedCount{0};
    uint64_t watermarkEvictionDurationUs{0};
    uint64_t fragmentationEvictionStartedCount{0};
    uint64_t fragmentationEvictionSkippedCount{0};
    uint64_t fragmentationEvictionDurationUs{0};
    uint64_t defragEvictionStartedCount{0};
    uint64_t defragEvictionSkippedCount{0};
    uint64_t defragEvictionDurationUs{0};
};

// Internal benchmark controls. These are intentionally separate from normal
// watermark/capacity eviction so an experiment can measure candidate selection
// on an otherwise idle, fully populated cache.
enum class EvictionSelectionBenchmarkMode : uint8_t {
    LRU = 0,
    PREFIX_LEAF = 1,
};

struct EvictionSelectionBenchmarkOptions {
    MediaType media{MEDIA_DRAM};
    uint64_t targetBytes{0};
    size_t targetKeyCount{0};
    EvictionSelectionBenchmarkMode mode{EvictionSelectionBenchmarkMode::LRU};
};

struct EvictionSelectionBenchmarkStats {
    uint64_t initialResidentBytes{0};
    uint64_t targetBytes{0};
    uint64_t releasedBytes{0};
    uint64_t totalWallTimeUs{0};
    // candidateSelectionDurationUs contains the prefix/LRU selection work.
    // The more specific selection timers below are nested subsets and must not
    // be added to it.
    uint64_t candidateSelectionDurationUs{0};
    uint64_t lruCandidateEnumerationDurationUs{0};
    uint64_t prefixHeapOperationDurationUs{0};
    uint64_t candidateValidationDurationUs{0};
    uint64_t candidateRequeueDurationUs{0};
    uint64_t evictionCallbackDurationUs{0};
    // Normal eviction schedules final blob release asynchronously. This is the
    // time spent waiting for the allocator to observe those releases.
    uint64_t asyncReleaseWaitDurationUs{0};
    // This controlled benchmark uses normal eviction callbacks, not the
    // synchronous capacity-recovery ForceReleaseKey path.
    uint64_t forceReleaseDurationUs{0};
    bool forceReleaseApplicable{false};
    uint64_t evictLockWaitDurationUs{0};
    uint64_t evictLockHoldDurationUs{0};
    uint64_t prefixShardLockWaitDurationNs{0};
    uint64_t prefixShardLockHoldDurationNs{0};
    uint64_t prefixHeapLockWaitDurationNs{0};
    uint64_t prefixHeapLockHoldDurationNs{0};
    uint64_t callbackObjectLockWaitDurationNs{0};
    uint64_t callbackObjectLockHoldDurationNs{0};
    uint64_t keysAttempted{0};
    uint64_t keysReleased{0};
    uint64_t blobsReleased{0};
    uint64_t failedReleases{0};
    uint64_t lruFallbacks{0};
    uint64_t heapPushes{0};
    uint64_t heapPops{0};
    uint64_t staleHeapPops{0};
    uint64_t candidateValidations{0};
    uint64_t candidateRequeues{0};
    bool targetReached{false};
};

struct EvictionSelectionBenchmarkCacheState {
    uint64_t keyCount{0};
    uint64_t residentBytes{0};
    uint64_t readableBlobCount{0};
    uint64_t allocatedBlobCount{0};
    uint64_t activeLeaseCount{0};
    uint64_t outstandingWriteLeaseCount{0};
};

struct MmcMemMetaDesc {
    uint8_t priority_{0};
    uint8_t numBlobs_{0};
    uint8_t fileSlot{0};
    bool ssdRouteUnavailable{false};
    uint64_t size_{0};
    std::vector<MmcMemBlobDesc> blobs_;

    MmcMemMetaDesc() = default;
    MmcMemMetaDesc(const uint8_t &priority, const uint8_t &numBlobs, const uint64_t &size)
        : priority_(priority), numBlobs_(numBlobs), size_(size)
    {}

    MmcMemMetaDesc(const uint8_t &priority, const uint8_t &numBlobs, const uint64_t &size,
                   const std::vector<MmcMemBlobPtr> &blobs)
        : priority_(priority), numBlobs_(numBlobs), size_(size)
    {
        for (const auto &blob : blobs) {
            AddBlob(blob);
        }
    }

    void AddBlob(const MmcMemBlobPtr &blob)
    {
        blobs_.push_back(blob->GetDesc());
    }

    void AddBlobs(const std::vector<MmcMemBlobPtr> &blobs)
    {
        for (const auto &blob : blobs) {
            AddBlob(blob);
        }
    }

    void FillFrom(const MmcMemObjMetaPtr &memObj, const MmcMemBlobPtr &blob)
    {
        priority_ = memObj->Priority();
        size_ = memObj->Size();
        blobs_.clear();
        blobs_.push_back(blob->GetDesc());
        numBlobs_ = static_cast<uint8_t>(blobs_.size());
    }

    uint8_t Priority()
    {
        return priority_;
    };

    uint8_t NumBlobs()
    {
        return numBlobs_;
    };

    uint64_t Size()
    {
        return size_;
    };

    void FillFromMeta(const MmcMemObjMetaPtr &memObj, std::vector<MmcMemBlobDesc> blobDescs)
    {
        priority_ = memObj->Priority();
        size_ = memObj->Size();
        numBlobs_ = static_cast<uint8_t>(blobDescs.size());
        blobs_ = std::move(blobDescs);
    }
};

struct MmcMetaExtConfig {
    bool prefetchEnabled = false;
    // Disabled by default: LRU modes use no prefix helper until explicitly enabled. Tree-only mode rejects this flag.
    bool prefixEvictionEnabled = false;
    // Disabled by default: ordinary candidate ordering remains access-based LRU unless FIFO is explicitly enabled.
    // Tree-only mode rejects this flag.
    bool fifoEvictionEnabled = false;
    // Benchmark-only switch for configuration D. It maintains PrefixTreeIndex
    // lifecycle metadata but leaves normal eviction on the standard LRU path.
    // It is not wired to production configuration.
    bool prefixIndexMaintenanceEnabled = false;
    uint64_t pendingWaitTimeoutMs = 300U;
    // kv_event configuration is built by MetaService from meta configuration and entered after manager no longer relies on mmc_meta_service_config_t.
    kv_event::KvEventConfig kvEventConfig{};
    bool haEnable{false};
};

struct GetByRankContext {
    const std::vector<std::string> &keys;
    std::vector<MmcMemMetaDesc> &objMetas;
    uint32_t opRankId;
    uint32_t opSeq;
    uint16_t targetMediaType = MEDIA_NONE;
    uint8_t slot{0};
    std::vector<MmcMemObjMetaPtr> objs;                 // 原始下标对应的 key 粒度元数据。
    std::map<uint32_t, std::vector<size_t>> rankGroups; // 按执行 rank 分组的回温 key 下标。
    std::vector<size_t> pendingWaitList;                // 等待其他请求完成回温的 key 下标。
    std::vector<size_t> deferredLockList; // Pending uniform application for lease reading memory and SSD direct read-out mark.

    // 以下字段仅用于 SSD 元数据分离模式下的存储查询和 SSD-only key 回温。
    std::vector<StorageObjectInfo> storageInfos;
    std::vector<uint64_t> sizes;        // Previously queried value sizes. Query SSD when empty.
    std::vector<size_t> missingIndexes; // Meta 缺失 key 的原始下标。

    /**
     * @brief 初始化批量查询上下文，并从操作标识解析 rank 和序列号
     * @param keyList          [in] 原始请求 key
     * @param id               [in] 操作标识
     * @param metas            [out] 每个 key 的 Blob 元数据
     * @param storageSizes     [in] 可选的存储 value size
     */
    GetByRankContext(const std::vector<std::string> &keyList, uint64_t id, std::vector<MmcMemMetaDesc> &metas,
                     const std::vector<uint64_t> &storageSizes)
        : keys(keyList), objMetas(metas), opRankId(GetRankIdByOperateId(id)), opSeq(GetSequenceByOperateId(id)),
          objs(keyList.size()), sizes(storageSizes)
    {}
};

struct RewarmGroupContext {
    uint32_t opRankId;
    uint32_t opSeq;
    const std::vector<std::string> &keys;
    const std::vector<MmcMemObjMetaPtr> &objs;
    std::vector<MmcMemMetaDesc> &objMetas;
};

struct BatchRpcData {
    std::vector<std::string> keys;
    std::vector<MmcMemBlobDesc> srcBlobs;
    std::vector<MmcMemBlobDesc> dstBlobs;
    std::vector<size_t> groupIndices;
};

struct RewarmCtx {
    uint32_t opRankId = 0;
    uint32_t opSeq = 0;
    MediaType srcMedia = MEDIA_NONE;
    MediaType dstMedia = MEDIA_NONE;
};

/* Key-level results for dry: the larger the value, the most serious when a key has multiple copies of the source */
enum DrainKeyOutcome : uint8_t {
    DRAIN_KEY_PLANNED = 0,
    DRAIN_KEY_SUCCESS,   /* Source copy moved to target and target copy readable */
    DRAIN_KEY_EVICTED,   /* This task's retry evicted the whole key after migration. */
    DRAIN_KEY_SKIPPED,   /* Planned migration but reasonable abandonment: Key was not found on source side at migration */
    DRAIN_KEY_FAILED,    /* Migration failure (for reasons other than -3016) */
    DRAIN_KEY_OOM,       /* Target space is insufficient (-3016), re-try to run out */
    DRAIN_KEY_CANCELLED, /* Canceled Key */
};

struct DrainBlobTask {
    std::string key;
    MmcLocation src;
    uint64_t size{0};
    uint32_t keyIdx{0}; /* Subscript attributed to key in tracked to aggregate key-level statistics */
    DrainKeyOutcome outcome{DRAIN_KEY_PLANNED};
};

using DrainTargetsByMedia = std::map<uint16_t, std::vector<uint32_t>>;

struct DrainEvictionResult {
    std::unordered_set<std::string> removedKeys; // Whole keys removed from the container this round, excluding partial replica releases.
    size_t keys{0};
    uint64_t bytes{0};
    bool pinFallback{false};
    size_t fallbackKeys{0};
    uint64_t fallbackBytes{0};

    void RecordRelease(const std::string &key, uint64_t releasedBytes, bool keyRemoved)
    {
        ++keys;
        bytes += releasedBytes;
        if (keyRemoved) {
            removedKeys.insert(key);
        }
    }
};

class MmcMetaManager : public MmcReferable {
    friend class TestMmcMetaManager;
    friend class SessionAffinityMetaTest;
    friend class TestRankBlobIndexFallback;

public:
    std::vector<MmcLocation> GetAllocationLocations(uint16_t media)
    {
        const auto type =
            media == MEDIA_NONE ? globalAllocator_->GetTopLayerMediumType() : static_cast<MediaType>(media);
        return globalAllocator_->GetMediaLocations(type);
    }

    explicit MmcMetaManager(uint64_t defaultTtl, uint16_t evictThresholdHigh, uint16_t evictThresholdLow,
                            const MmcMetaExtConfig &extConfig = {}, uint32_t evictYieldInterval = 0,
                            uint32_t evictYieldDurationUs = 100,
                            uint32_t lruShardCount = MMC_DEFAULT_META_LRU_SHARD_COUNT,
                            MetaLruType lruType = MetaLruType::LRU,
                            uint32_t rankCapacity = MMC_DEFAULT_META_RANK_CAPACITY)
        : defaultTtlMs_(defaultTtl == 0 ? MMC_DATA_TTL_MS : defaultTtl),
          evictThresholds_(PackEvictThresholds(evictThresholdHigh, evictThresholdLow)), extConfig_(extConfig),
          evictYieldInterval_(evictYieldInterval), evictYieldDurationUs_(evictYieldDurationUs),
          lruShardCount_(lruShardCount), lruType_(lruType), rankCapacity_(rankCapacity)
    {}
    // evictYieldInterval: number of evicted objects between yields (0=disabled, default=0)
    // evictYieldDurationUs: sleep duration per yield in microseconds (default=100us)

    ~MmcMetaManager() override
    {
        Stop();
    }

    // Hot-reload lease TTL and evict high/low watermark without restart. Only applied when
    // the values actually differ. Validation mirrors MmcMetaService::Start. Returns
    // MMC_INVALID_PARAM and keeps current values on failure.
    Result UpdateConfig(uint64_t leaseTtlMs, uint16_t evictThresholdHigh, uint16_t evictThresholdLow);

    // Hot-reload the defrag eviction waste percent threshold independently of the evict watermarks.
    // Returns MMC_INVALID_PARAM and keeps the current value on failure.
    Result UpdateDefragEvictThreshold(uint16_t defragEvictThreshold);

    Result Start()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (started_) {
            MMC_LOG_TRACE("MmcMetaMgrProxyDefault already started");
            return MMC_OK;
        }
        globalAllocator_ = MmcMakeRef<MmcGlobalAllocator>(rankCapacity_);
        MMC_ASSERT_LOG_AND_RETURN(globalAllocator_ != nullptr, "globalAllocator_ is nullptr", MMC_MALLOC_FAILED);
        blobIndex_.SetRankStoppedFn([this](uint32_t rank) { return globalAllocator_->IsUnavailable(rank); });
        MMC_RETURN_ERROR(InitMetaContainer(), "meta container init failed");
        threadPool_ = MmcMakeRef<MmcThreadPool>("metamgr_pool", METAMGR_POOL_BASE);
        MMC_ASSERT_LOG_AND_RETURN(threadPool_ != nullptr, "threadPool_ is nullptr", MMC_MALLOC_FAILED);
        MMC_RETURN_ERROR(threadPool_->Start(), "thread pool start failed");
        drainThreadPool_ = MmcMakeRef<MmcThreadPool>("drain_pool", DRAIN_POOL_BASE);
        MMC_ASSERT_LOG_AND_RETURN(drainThreadPool_ != nullptr, "drainThreadPool_ is nullptr", MMC_MALLOC_FAILED);
        MMC_RETURN_ERROR(drainThreadPool_->Start(), "drain thread pool start failed");
        rewarmThreadPool_ = MmcMakeRef<MmcThreadPool>("rewarm_pool", REWARM_POOL_BASE);
        MMC_ASSERT_LOG_AND_RETURN(rewarmThreadPool_ != nullptr, "rewarmThreadPool_ is nullptr", MMC_MALLOC_FAILED);
        MMC_RETURN_ERROR(rewarmThreadPool_->Start(), "rewarm thread pool start failed");
        // Dedicated pool for evicting keys that still have active read leases (useClient non-empty).
        // FreeBlobs on such keys blocks in LeaseWait until lease timeout; isolating them avoids
        // starving the metamgr_pool used by Alloc/Get/Update/RPC paths.
        removeThreadPool_ = MmcMakeRef<MmcThreadPool>("remove_pool", REMOVE_POOL_BASE);
        MMC_ASSERT_LOG_AND_RETURN(removeThreadPool_ != nullptr, "removeThreadPool_ is nullptr", MMC_MALLOC_FAILED);
        MMC_RETURN_ERROR(removeThreadPool_->Start(), "remove thread pool start failed");
        // Thread pool shared by a parallel operation (EraseIf / IterateIf): aligned to the number of shards,
        // The upper limit is kShardLruPoolMax.
        // The largest gain is when the number of threads corresponds to the number of shards.
        constexpr uint32_t kShardLruPoolMax = 32;
        shardLruThreadPool_ =
            MmcMakeRef<MmcThreadPool>("ShardLruPool", std::min<uint32_t>(lruShardCount_, kShardLruPoolMax));
        MMC_ASSERT_LOG_AND_RETURN(shardLruThreadPool_ != nullptr, "shardLruThreadPool_ is nullptr", MMC_MALLOC_FAILED);
        MMC_RETURN_ERROR(shardLruThreadPool_->Start(), "shardlru thread pool start failed");
        metaContainer_->SetShardLruPool(shardLruThreadPool_);
        // P4: 注册 FreeBlobs 的 SSD 预释放回调，在释放 SSD blob 前通过 RPC 删除远端数据
	// P4: Register an SSD pre-release callback for FreeBlobs to delete remote data
	// via RPC before the SSD blob is released.
        MmcMemBlob::ssdPreFreeHandler_ = [this](const std::string &key, const MmcMemBlobDesc &desc) {
            threadPool_->Enqueue([this, key, desc]() {
                Result ret = BlobDeleteRpc(key, desc);
                if (ret != MMC_OK) {
                    MMC_LOG_WARN("Unable to BlobDeleteRpc for key: " << key << ", rank: " << desc.rank_
                                                                     << ", ret: " << ret);
                }
            });
        };
        // kv_event is launched inside manager: backend_id is answered by the rank response of this object.
        // MetaService is no longer needed to inject back.
        kvEvents_.Start(extConfig_.kvEventConfig, extConfig_.haEnable,
                        [this](uint32_t rank) { return GetBackendId(rank); });
        {
            std::lock_guard<std::mutex> statsGuard(drainStatsMutex_);
            acceptingDrainJobs_ = true;
        }
        started_ = true;
        return MMC_OK;
    }

    void Stop()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!started_) {
            return;
        }
        {
            std::lock_guard<std::mutex> statsGuard(drainStatsMutex_);
            acceptingDrainJobs_ = false;
            for (const auto &stats : drainStats_) {
                if (stats->status.load() == MmcDrainStats::SUBMITTED) {
                    stats->cancelRequested.store(true);
                }
            }
        }
        // When the coordination mission is completed, they will still need to use the dry roll; all worker exits before the removal pool is destroyed.
        threadPool_->Destroy();
        drainThreadPool_->Destroy();
        // 先断开容器对线程池的引用，再销毁线程池：避免停止阶段的 EraseIf 走并行分支拿无效 future
        if (metaContainer_ != nullptr) {
            metaContainer_->SetShardLruPool(nullptr);
        }
        shardLruThreadPool_->Destroy();
        rewarmThreadPool_->Destroy();
        removeThreadPool_->Destroy();
        MmcMemBlob::ssdPreFreeHandler_ = nullptr;
        // The container structure after the stoppage only releases its own references to meta, and the own strong references on the index chain held by blob are returned if they are not returned.
        // Meta, with its blobs_, will form a reference never-defining structure. Here is the empty index (Unhook in its owner).
        // The subsequent packaging/meta is numericly constructed according to normal reference; only the chain is not removed blobs_ and does not involve the return of the partition space.
        blobIndex_.Clear();
        // Event Channel Last Close: First all registered rank sent cleared, then broadcast in writing locks, etc., and then destroy runtime
        PublishClearedForAllRanks();
        {
            std::unique_lock<std::shared_mutex> kvGuard(kvEventMutex_);
            kvEvents_.Shutdown();
        }
        {
            std::lock_guard<std::mutex> cacheLock(softPinCacheMutex_);
            softPinCache_.clear();
            softPinCacheOrder_.clear();
            softPinStoredResults_ = 0;
        }
        started_ = false;
        MMC_LOG_TRACE("Stop MmcMetaManager");
    }

    /**
     * @brief Get the meta object and extend the lease
     * @param key          [in] key of the meta object
     * @param objMeta      [out] the meta object obtained
     */
    Result Get(const std::string &key, uint64_t operateId, MmcBlobFilterPtr filterPtr, MmcMemMetaDesc &objMeta);

    /**
     * @brief Alloc the global memory space and create the meta object
     * @param key          [in] key of the meta object
     * @param metaInfo     [out] the meta object created
     */
    Result Alloc(const std::string &key, const AllocOptions &allocOpt, uint64_t operateId, uint64_t leaseTtlMs,
                 MmcMemMetaDesc &objMeta);

    /**
     * @brief Batch get with Meta classification and rewarm grouped by execution rank
     * @param keys         [in] keys of the meta objects
     * @param operateId    [in] operate id
     * @param objMetas     [out] meta descriptors per key
     * @param sizes        [in] optional sizes already returned by storage stat
     * @param attachReadLease [in] whether to hold a DRAM read lease for the caller
     */
    Result GetByRank(const std::vector<std::string> &keys, uint64_t operateId, std::vector<MmcMemMetaDesc> &objMetas,
                     const std::vector<uint64_t> &sizes = {}, bool attachReadLease = true,
                     uint16_t targetMediaType = MEDIA_NONE, uint8_t readerSlot = 0);

    /**
     * @brief Update the state
     * @param req          [in] update state request
     */
    Result UpdateState(const std::string &key, const MmcLocation &loc, const BlobActionResult &actRet,
                       uint64_t operateId);

    // Parent-aware allocation invokes this only after the real allocation has succeeded. In legacy prefix-helper mode
    // the relation is best-effort metadata; in tree-only mode it is stored by the authoritative metadata container.
    Result RegisterPrefixPending(const std::string &key, const std::string &parentKey);

    PrefixTreeIndexStats GetPrefixTreeIndexStats() const
    {
        return prefixTreeIndex_.GetStats();
    }

    CapacityEvictionStats GetCapacityEvictionStats() const;

    // These internal methods support the in-tree eviction-selection benchmark.
    // They do not alter production eviction policy or configuration. The
    // controlled path is single-flight and must be invoked only when the caller
    // has stopped ordinary cache traffic.
    Result GetEvictionSelectionBenchmarkCacheState(MediaType media, EvictionSelectionBenchmarkCacheState &state);
    Result RunEvictionSelectionBenchmark(const EvictionSelectionBenchmarkOptions &options,
                                         EvictionSelectionBenchmarkStats &stats);

    // Actual Remove outcome, allowing REST and other callers to count real behavior rather than infer from request
    // flags.
    enum class RemoveOutcome {
        kRemoved = 0, // Actual release (including memory-only KEEP_SSD release and SSD-only fallback to full deletion).
        kMarkedLazy = 1, // Only marked for priority eviction; data remains accessible.
        kNoop = 2        // No actual release: key already in target tier (for example, repeated KEEP_SSD on SSD-only).
    };

    /**
     * @brief remove the meta object
     * @param key          [in] key of the to-be-removed meta object
     * @param flags        [in] Combination of MMC_REMOVE_FLAG_* values
     * @param outcome      [out] Actual outcome; may be nullptr
     */
    Result Remove(const std::string &key, uint32_t flags = 0, RemoveOutcome *outcome = nullptr);

    /**
     * @brief remove all the keys
     */
    Result RemoveAll();

    /**
     * @brief Add a soft pin reference per key, processing duplicates in order.
     * @param keys      [in] Keys in call order including duplicates
     * @param results   [out] One status per input key
     * @param requestId [in] Stable RPC retry ID, zero bypasses replay caching
     * @param ttlMs     [in] Soft pin TTL in milliseconds, zero for permanent protection
     * @param retryTimeoutMs [in] Client retry budget in milliseconds
     * @return Batch status, with individual results in results
     */
    Result SoftPinAdd(const std::vector<std::string> &keys, std::vector<Result> &results, uint64_t requestId = 0,
                      uint64_t ttlMs = DEFAULT_SOFT_PIN_TTL_MS, uint32_t retryTimeoutMs = MAX_RETRY_MS);

    /**
     * @brief Release one reference per key. Last release restores ordinary eviction eligibility.
     * @param keys      [in] Keys in call order including duplicates
     * @param results   [out] One status per input key
     * @param requestId [in] Stable RPC retry ID, zero bypasses replay caching
     * @param ttlMs     [in] TTL for replay validation only. Decrement does not renew.
     * @param retryTimeoutMs [in] Client retry budget in milliseconds
     * @return Batch status, with individual results in results
     */
    Result SoftPinDec(const std::vector<std::string> &keys, std::vector<Result> &results, uint64_t requestId = 0,
                      uint64_t ttlMs = 0, uint32_t retryTimeoutMs = MAX_RETRY_MS);

    /**
     * @brief unmount new mem pool contributor
     * @param loc               [in] location of the new mem pool contributor
     * @param localMemInitInfo  [in] info of the new mem pool contributor
     * @param blobList          [in] if not empty, the allocator will be rebuild from blobList
     */
    Result Mount(const MmcLocation &loc, const MmcLocalMemlInitInfo &localMemInitInfo,
                 std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList, bool enableMaxValueMode = false,
                 const SessionRebuildHints &sessionIds = {});

    Result Mount(const std::vector<MmcLocation> &locs, const std::vector<MmcLocalMemlInitInfo> &localMemInitInfos,
                 std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList, const StorageOptions &storageOptions,
                 bool enableMaxValueMode = false, const SessionRebuildHints &sessionIds = {});

    // Mount one allocator location via Mount, empty-batch Start and BuildFromBlobs without RebuildMeta.
    // Rebuild once after all mounts because descriptors already carry rank and medium.
    Result MountAllocatorOnly(const MmcLocation &loc, const MmcLocalMemlInitInfo &localMemInitInfo,
                              std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                              bool enableMaxValueMode = false);

    /**
     * @brief unmount the mempool contributor at given location
     * @param loc          [in] location of the mem pool contributor to be unmounted
     */
    Result Unmount(const MmcLocation &loc, bool deadRank = false);

    // For full invalidation on demotion, EraseAll once and clear the rank index to release blob owner references.
    // Skip per-key frees, backup removal and event publication.
    // Requires subsequent ForceUnmount of all allocators to discard obsolete HA state.
    Result EraseAllForReset();

    /**
     * @brief Clean SSD blobs of a rank from the meta container
     * @param rank [in] rank whose SSD blobs should be removed
     * @param deadRank [in] skip lease waits when cleaning up a disconnected rank
     */
    Result CleanSsdBlobs(uint32_t rank, bool deadRank = false);

    /**
     * @brief Get all segment info: rank, medium, size, used size...
     */
    nlohmann::json GetAllSegmentInfo() const;

    /**
     * @briefRecord container-side blob total and reverse index-side blob total.
     * The instantaneous difference can come from a short window (a slightly higher count on the side of the container) "that has entered the container but has not yet completed the release of the reconnector chain";
     * Creating objects in the process without chaining and without producing index-side multiple counts)
     * The silent state shall be equal; continuous deviation indicates that the AddBlob / DetachBlobs unified exit/entry leak/slip must be directed to the police.
     * @return {total number of blobs by container, total number of blobs by index}
     */
    std::pair<uint64_t, uint64_t> AuditRankBlobIndex();

    /**
     * @brief Prefetch keys from SSD to DRAM.
     * @param keys          [in] keys of the meta objects to be prefetched
     * @param srcMedia      [in] source media type, default MEDIA_SSD (reserved)
     * @param dstMedia      [in] destination media type, default MEDIA_DRAM (reserved)
     * @param flags         [in] reserved, not used yet
     */
    Result PrefetchKeys(const std::vector<std::string> &keys, MediaType srcMedia = MediaType::MEDIA_SSD,
                        MediaType dstMedia = MediaType::MEDIA_DRAM, uint32_t flags = 0);

    /**
     * @brief Prefetch keys from SSD to DRAM.
     * @param keys             [in] keys to prefetch
     * @param sizes            [in] storage value sizes aligned with keys
     */
    Result AsyncPrefetchKeys(const std::vector<std::string> &keys, const std::vector<uint64_t> &sizes = {},
                             const std::vector<StorageObjectInfo> &storageInfos = {});

    /**
     * @brief Prefetch a single key from SSD to DRAM.
     * @param key           [in] key of the meta object to be prefetched
     */
    Result PrefetchKey(const std::string &key)
    {
        return PrefetchKeys({key});
    }

    /**
     * @brief Evict keys from src media to dst media.
     *        Currently only supports DRAM to SSD, other combos are not supported yet.
     *        When SSD is unavailable or DRAM usage is above the rewarm watermark,
     *        the DRAM blob is removed directly.
     * @param keys          [in] keys of the meta objects to be evicted
     * @param srcMedia      [in] source media type, default MEDIA_DRAM (reserved)
     * @param dstMedia      [in] destination media type, default MEDIA_SSD (reserved)
     * @param flags         [in] reserved, not used yet
     * @param evictedCount  [out] optional number of distinct keys accepted for removal or move-down, zero on error
     */
    Result EvictKeys(std::vector<std::string> keys, MediaType srcMedia = MediaType::MEDIA_DRAM,
                     MediaType dstMedia = MediaType::MEDIA_SSD, uint32_t flags = 0, size_t *evictedCount = nullptr);

    /**
     * @brief Evict a single key from DRAM to SSD.
     * @param key           [in] key of the meta object to be evicted
     */
    Result EvictKey(const std::string &key)
    {
        return EvictKeys({key});
    }

    /**
     * @brief Check if a meta object (key) is in memory
     * @param key          [in] key of the meta object
     */
    Result ExistKey(const std::string &key);
    /**
     * @brief Batch exist check; prefetch SSD-resident keys via aggregated rewarm
     * @param keys          [in] keys of the meta objects
     * @param results       [out] per-key exist results; MMC_OK if exist, MMC_UNMATCHED_KEY otherwise
     */
    Result BatchExist(const std::vector<std::string> &keys, std::vector<Result> &results);

    Result PromoteKey(const std::string &key);

    /**
     * @brief Batch promote a set of keys in a single lock pass, replacing per-key Promote
     *        (which acquires/releases the container lock O(N) times).
     * @param keys          [in] keys to promote; missing keys are silently skipped (best-effort)
     * @param results       [out] per-key result, one-to-one with keys: hit = MMC_OK,
     *                       missing = MMC_UNMATCHED_KEY (matches per-key PromoteKey semantics)
     */
    Result BatchPromote(const std::vector<std::string> &keys, std::vector<Result> &results);

    /**
     * @brief Rewarm blob from SSD to DRAM (P5: SSD→DRAM回温)
     * @param key           [in] key of the meta object
     * @param objMeta       [in] meta object (already looked up, lock held)
     */
    Result RewarmBlob(const std::string &key, const MmcMemObjMetaPtr &objMeta, std::unique_lock<std::mutex> &guard,
                      const MmcMemBlobDesc &srcDesc, MediaType dstMediaType, MmcMemBlobPtr &dstBlob);

    Result RewarmAllocBlob(const std::string &key, const MmcMemBlobDesc &srcDesc, MediaType dstMediaType,
                           const MmcMemObjMetaPtr &objMeta, MmcMemBlobPtr &outBlob, MmcMemBlobDesc &outDesc);
    void RewarmFinalize(const std::string &key, const MmcMemBlobPtr &blob, MediaType dstMediaType, uint32_t srcRank);

    /**
      * @brief Get blob query info with key
      * @param key            [in] key of the meta object
      * @param operateId      [in] operateId of the meta object
      * @param flags          [int] the flags of query operation
      * @param queryInfo      [out] the query info of the meta object
      */
    Result Query(const std::string &key, uint64_t operateId, uint32_t flags, MemObjQueryInfo &queryInfo);

    /**
      * @brief Add a read lease for a readable single-blob key and fill query info
      * @param key            [in] key of the meta object
      * @param operateId      [in] operateId of the lease
      * @param leaseTtlMs     [in] lease time to add, in milliseconds. If 0, use configured default TTL
      * @param queryInfo      [out] the query info of the meta object
      */
    Result AddLease(const std::string &key, uint64_t operateId, uint64_t leaseTtlMs, MemObjQueryInfo &queryInfo);

    /**
      * @brief Remove a read lease for a readable single-blob key
      * @param key            [in] key of the meta object
      * @param operateId      [in] operateId of the lease
      */
    Result RemoveLease(const std::string &key, uint64_t operateId);

    /**
     * @brief Get all keys
     * @param keys           [out] vector to store all keys
     */
    Result GetAllKeys(std::vector<std::string> &keys);

    /**
     * @brief Get the number of keys
     * @param count          [out] number of keys
     */
    Result GetKeyCount(size_t &count);

    /** @brief Get actual LRU shard count so tests can verify parallel rebuild coverage. */
    Result GetLruShardCount(uint32_t &count);

    /**
     * @brief check and evict meta objects
     */
    void CheckAndEvict(MediaType media, uint64_t wantAllocSize);

    /**
     * @brief 碎片整理式异步淘汰（周期任务入口，紧随 CheckAndEvict 之后执行）：
     *        1. 投递异步任务前同步检测所有 (media, loc)，收集碎片化地址空间
     *           （多段空闲且最大连续空闲块不足 1000MB，大块 put 无法直接满足）
     *        2. 容器读锁内全量构建 blob 与 gva 的关系（冷 key 拷贝池 + (gva, keyIdx) 索引）
     *        3. 索引与分配器 addressTree 记录的空闲地址段归并扫描，构造全量段图
     *        4. 窗口贪心选出段图上地址连续最长的冷 key 序列（LRU 尾部 20%）
     *        5. 对这些 key 进行异步释放，与相邻空闲段合并出更大的连续空闲块
     *        无碎片化地址空间时不投递异步任务
     */
    void DefragEvict();

    /**
     * @brief Guard ExpirePinned with softPinExpireCheck_ and reset the flag on exit.
     * @return Objects cleared this pass, zero if ExpireSoftPins is already running
     */
    size_t ExpireSoftPins();

    /**
     * @brief 同步碎片检测：逐介质枚举已挂载 location，按（总空闲, 最大连续空闲块）
     *        O(1) 判断碎片化（多段空闲且最大连续空闲块不足 1000MB），
     *        收集需整理的地址空间
     * @return (media, 碎片化 loc 列表) 按介质分组，无碎片时为空
     */
    std::vector<std::pair<MediaType, std::vector<MmcLocation>>> DetectDefragLocs();

    bool IsEvictRunning() const noexcept
    {
        return evictCheck_.load(std::memory_order_relaxed);
    }

    inline uint64_t Ttl()
    {
        return defaultTtlMs_.load(std::memory_order_relaxed);
    }

    std::vector<std::pair<uint16_t, uint16_t>> GetEvictWatermark() const
    {
        // Use one snapshot for the high/low pair and all memory media in this eviction check.
        const auto thresholds = evictThresholds_.load(std::memory_order_relaxed);
        const std::pair<uint16_t, uint16_t> watermark{static_cast<uint16_t>(thresholds >> kEvictThresholdShift),
                                                      static_cast<uint16_t>(thresholds)};
        std::vector<std::pair<uint16_t, uint16_t>> result(MEDIA_NONE);
        for (int i = 0; i < MEDIA_NONE; i++) {
            if (i == MEDIA_SSD) {
                continue;
            }
            result[i] = watermark;
        }
        return result;
    }

    /**
     * @brief copy blob to loc
     */
    Result ReplicateBlob(const std::string &key, const MmcLocation &loc);

    /**
     * @brief Copy a blob to the destination and release the source replicas.
     * @param updateLru Update LRU membership and position. Pass false for same-media relocation.
     */
    Result MoveBlob(const std::string &key, const MmcLocation &src, const MmcLocation &dst, bool updateLru = true);

    /**
     * @briefSync-drain, freeze source rank and move a copy of the snapshot.
     * @param dstRanks [in] list of target rank, automatic selection of rank for empty media
     * @param srcRans [in] Source rank list to empty
     * @param concurrence [in] requested migration parallel, 0 press 1 to process
     * @paramstats [in, out] non-empty statistical objects for this task, read unmarked and update status and count
     * @return mission closes or cancels return MMC_OK. The migration results for each key are found in stats. Parameters or resources return error codes abnormally
     */
    Result Drain(const std::vector<uint32_t> &dstRanks, const std::vector<uint32_t> &srcRanks, uint32_t concurrency,
                 const std::shared_ptr<MmcDrainStats> &stats);

    /**
     * @brief submit a step away: submit to the thread pool to manager and return immediately.
     *        Statistics are registered at the time of submission and callers are rotated through GetDrainStats() status and count.
     * @param dstRanks [in] target rank list, empty for automatic selection
     * @param srcRans[in] Source rank list (marked when moving)
     * @paramconcurrence[in] Internal migration and hairyness, 0 is considered 1
     * @param plainId [out] This task uuid (generated and returned before submission for upper-level id Query)
     * @return MMC_OK indicates that the task is in line; status is illegal or failed to submit the error code
     */
    Result SubmitDrain(const std::vector<uint32_t> &dstRanks, const std::vector<uint32_t> &srcRanks,
                       uint32_t concurrency, std::string &drainId);

    /**
     * @brief takes all statistical snapshots (including sub-committeeed/done/failed) for REST Query.
     * @return copy of the statistical object pointer; object itself is held by manager and read its atomic field is secure
     */
    std::vector<std::shared_ptr<MmcDrainStats>> GetDrainStats() const;

    /**
     * @brief by uuid
     * @param plainId [in] Task uuid
     * @return returned statistical object pointer, did not find return nullaptr
     */
    std::shared_ptr<MmcDrainStats> GetDrainStats(const std::string &drainId) const;

    /**
     * @brief requested the cancellation of an ongoing dry: only cancelRequested sign and the migration route exited at the blob border.
     *        The migration data do not roll back; the striping tag remains the same (node is still in the air, but it is not finished this time).
     * @param plainId [in] Task uuid
     * @return MMC_OK accepted; MMC_UNMATCHED_KEY not found; MMC_ERROR mandate closed
     */
    Result CancelDrain(const std::string &drainId);

    // Rrank list (in ascending order) for RET queries
    std::vector<uint32_t> GetDrainingRanks() const;

    MmcThreadPoolPtr GetRewarmThreadPool() const
    {
        return rewarmThreadPool_;
    }

    // 临时方案
    void SetMetaNetServer(MetaNetServerPtr metaNetServer)
    {
        metaNetServer_ = metaNetServer;
    }

    // ---------------------------------------------------------------------
    // rank registry: Only registered entry for LocalService (BmRegister-> here)
    // ---------------------------------------------------------------------
    // NodeLabel/backendId is directly covered, but it is not possible to find out what is happening.
    // Allows nodes to be labelled after re-registration to take effect.
    Result RegisterRank(uint32_t rank, const std::string &nodeLabel, const std::string &backendId,
                        const std::vector<uint16_t> &mediaTypes, bool storageEnabled, const std::string &role = "");
    // Clear registry entries when rank has no medium to call
    Result UnregisterRank(uint32_t rank);
    std::string GetBackendId(uint32_t rank) const;
    // Press node_label only for exact match
    Result ResolveRanksByNodeLabel(const std::string &nodeLabel, std::vector<uint32_t> &ranks) const;
    // Uniform resolution of selected source/target: 1 node_label accurate match; 2 Back to Decimal rank id; 3
    Result GetRegisteredRanks(std::vector<uint32_t> &ranks) const;

    // Get registered media for a rank to enumerate actual locations on demotion.
    // Return MMC_UNMATCHED_KEY without changing mediaTypes for an unregistered rank.
    Result GetRegisteredMediaTypes(uint32_t rank, std::vector<uint16_t> &mediaTypes) const;
    std::string GetBackendRole(const std::string &backendId) const;

    // ---------------------------------------------------------------------
    // Node Kisses and Distribution (local_first): BackendId <-> rank Two-way Table + Writer Tables are maintained by manager
    // ---------------------------------------------------------------------
    // BackId ->ranks (reverse; and rankRegistry_[rank].backId form a two-way table)
    std::vector<uint32_t> GetRanksForBackendId(const std::string &backendId) const;
    // ALLOC_LOCAL_FIRST: Select the target of the writer 's distribution table backendId, expand for all their ranks
    void ExpandLocalFirstRanks(AllocOptions &options, uint32_t callerRank);

    // ---------------------------------------------------------------------
    // kv_event:runtime is held by manager, MetaService only forwards for leader/standby switches
    // ---------------------------------------------------------------------
    void SetKvEventPublishActive(bool active);
    bool KvEventsEnabled() const;
    kv_event::KvEventStats GetKvEventStats() const;
    // Process/node stopped before all registered rank hair cleared, then shut publicsher
    void PublishClearedForAllRanks();

    // UBS IO metadata event handlers
    Result RemoveSsdBlob(const std::string &key, uint32_t rank);
    Result AddSsdBlob(const std::string &key, const MmcMemBlobDesc &desc);

    // On success, record the original object and lease ID for ReleaseBackupReadLease.
    Result AcquireBackupReadLease(const std::string &key, const MmcMemBlobDesc &source, BackupReadLease &lease);
    void ReleaseBackupReadLease(const BackupReadLease &lease);

    bool IsSsdAvailable(uint32_t rank) const
    {
        std::lock_guard<std::mutex> guard(ssdMutex_);
        return storageRanks_.count(rank) != 0;
    }

    bool IsAnySsdEnabled() const
    {
        std::lock_guard<std::mutex> guard(ssdMutex_);
        return !storageRanks_.empty();
    }

    std::vector<MmcLocation> GetSessionAllocationLocations(uint16_t media);

    void SetStorageAllocationPreparer(std::function<void(std::vector<AllocOptions> &)> preparer)
    {
        prepareStorageAllocations_ = std::move(preparer);
    }

    std::string GetObjectSessionId(const std::string &key, const MmcMemBlobDesc &source);

    Result ValidateSsdMetadataSeparation(bool separated) const
    {
        if (ssdMetadataSeparationResolved_.load(std::memory_order_acquire) && IsSsdMetadataSeparated() != separated) {
            MMC_LOG_ERROR("SSD metadata separation mismatch, current=" << IsSsdMetadataSeparated()
                                                                       << ", reported=" << separated);
            return MMC_INVALID_PARAM;
        }
        return MMC_OK;
    }

    /**
     * @brief 判断是否启用 SSD 元数据分离模式
     */
    bool IsSsdMetadataSeparated() const
    {
        return ssdMetadataSeparated_.load(std::memory_order_acquire);
    }

    /**
     * @brief 优先选择指定存储 rank，否则从启用存储的 rank 中随机选择
     * @param preferredRank    [in] 优先选择的 rank，UINT32_MAX 表示不指定
     * @param storageRank      [out] 选中的存储 rank
     */
    Result GetRandomStorageRank(uint32_t preferredRank, uint32_t &storageRank) const noexcept;

    /**
     * @brief Batch query storage existence, size and optional session IDs by RPC.
     * @param request          [in] Keys and session lookup flag
     * @param results          [out] 每个 key 的查询结果
     * @param infos            [out] Storage size and session ID per key
     * @param requestRank      [in] 请求来源 rank，用于优先选择存储节点
     * @param storeRank [out] actually executes the storage node of the query, which can be empty
     */
    Result BatchStorageStatRpc(const BatchStorageStatRequest &request, std::vector<Result> &results,
                               std::vector<StorageObjectInfo> &infos, uint32_t requestRank,
                               uint32_t *storageRank = nullptr);
    std::vector<AllocOptions> PrepareStorageAllocations(const std::vector<StorageObjectInfo> &infos);

    /**
     * @brief 同步查询存储，按预取策略异步回温命中的 key
     * @param keys             [in] 待查询的 key
     * @param results          [out] 每个 key 的查询结果，不等待回温完成
     * @param sizes            [out] 每个 key 的存储 value size
     * @param requestRank      [in] 请求来源 rank，用于优先选择存储节点
     */
    Result BatchLookupStorage(const std::vector<std::string> &keys, std::vector<Result> &results,
                              std::vector<uint64_t> &sizes, uint32_t requestRank);

    bool CanDirectRead(uint32_t readerRank, uint32_t owner, uint8_t readerSlot, uint8_t &slot) const;

    bool SelectDirectStorage(uint32_t rank, uint8_t readerSlot, uint8_t &slot) const
    {
        std::lock_guard<std::mutex> guard(ssdMutex_);
        const auto it = storageRanks_.find(rank);
        if (readerSlot == 0 || it == storageRanks_.end() || it->second == 0) {
            return false;
        }
        slot = it->second;
        return true;
    }

private:
    Result RetryFragmentedAlloc(const std::string &key, const AllocOptions &allocOpt, Result ret,
                                std::vector<MmcMemBlobPtr> &blobs);
    Result GrantAllocLeases(const MmcMemObjMetaPtr &tempMetaObj, const std::vector<MmcMemBlobPtr> &blobs,
                            uint64_t operateId, uint64_t leaseTtlMs);
    Result PublishAllocatedBlobs(const MmcMemObjMetaPtr &tempMetaObj, std::vector<MmcMemBlobPtr> &blobs);
    Result AllocateWritableBlobs(const std::string &key, const AllocOptions &allocOpt,
                                 std::vector<MmcMemBlobPtr> &blobs);
    Result RemoveFailedWrite(const std::string &key, const MmcLocation &loc);

    Result AllocWithNodeFallback(const AllocOptions &options, std::vector<MmcMemBlobPtr> &blobs);
    static constexpr size_t kSoftPinCacheMaxStoredResults = 4U * 1024U * 1024U;
    struct SoftPinCacheEntry {
        SoftPinOp op;
        uint64_t keysHash;
        uint64_t ttlMs;
        size_t keyCount;
        Result uniformResult;
        std::vector<Result> results;
        Result ret;
    };
    std::mutex softPinCacheMutex_;
    std::unordered_map<uint64_t, SoftPinCacheEntry> softPinCache_;
    std::multimap<uint64_t, uint64_t> softPinCacheOrder_; // Expiry time to request ID
    size_t softPinStoredResults_{0};

    /**
     * @brief Verify identity and update under object lock. Add requires memory LRU and a readable memory copy.
     * @param op      [in] Increment or decrement operation
     * @param keys    [in] Object keys in call order, including duplicates
     * @param results [out] One status per input key
     * @param ttlMs   [in] Soft pin TTL in milliseconds, zero for permanent protection
     * @return MMC_OK on batch completion, with per-key failures in results
     */
    Result InitMetaContainer()
    {
        auto GetTypeFunc = [](const MmcMemObjMetaPtr &objMeta) -> MediaType { return objMeta->GetBlobType(); };
        metaContainer_ = MmcMetaContainerFactory<std::string_view, MmcMemObjMetaPtr>::Create(
            lruType_, GetTypeFunc, lruShardCount_, extConfig_.fifoEvictionEnabled);
        MMC_ASSERT_LOG_AND_RETURN(metaContainer_ != nullptr, "metaContainer_ is nullptr", MMC_MALLOC_FAILED);
        auto IsPinnedFunc = [](const MmcMemObjMetaPtr &objMeta) -> bool {
            return objMeta != nullptr && objMeta->IsSoftPinned();
        };
        metaContainer_->SetIsPinnedFunc(IsPinnedFunc);
        {
            std::lock_guard<std::mutex> cacheLock(softPinCacheMutex_);
            softPinCache_.clear();
            softPinCacheOrder_.clear();
            softPinStoredResults_ = 0;
        }
        return MMC_OK;
    }

    Result ApplySoftPinToObject(const MmcMemObjMetaPtr &objMeta, bool add, const MmcBlobFilterPtr &readableMemory,
                                uint64_t ttlMs);
    Result ApplySoftPinBatch(SoftPinOp op, const std::vector<std::string> &keys, std::vector<Result> &results,
                             uint64_t ttlMs = DEFAULT_SOFT_PIN_TTL_MS);
    /**
     * @brief Serialize validation, execution and caching for nonzero IDs. Replay first results on matches.
     * @param op        [in] Increment or decrement operation
     * @param keys      [in] Keys in call order including duplicates
     * @param results   [out] One status per input key
     * @param requestId [in] Stable RPC retry ID, zero bypasses replay caching
     * @param ttlMs     [in] Soft pin TTL in milliseconds, zero for permanent protection
     * @param retryTimeoutMs [in] Client retry budget in milliseconds
     * @return Batch status, MMC_INVALID_PARAM on replay conflict or MMC_EXCEED_CAPACITY if full
     */
    Result ExecuteSoftPinRequest(SoftPinOp op, const std::vector<std::string> &keys, std::vector<Result> &results,
                                 uint64_t requestId, uint64_t ttlMs, uint32_t retryTimeoutMs);
    /**
     * @brief Caller holds softPinCacheMutex_. Remove records by expiry and restore result quota.
     * @param nowMs [in] Current monotonic milliseconds
     */
    void PruneSoftPinCacheLocked(uint64_t nowMs);
    static Result ReplaySoftPinCacheEntry(const SoftPinCacheEntry &entry, SoftPinOp op, uint64_t ttlMs, size_t keyCount,
                                          uint64_t hash, std::vector<Result> &results);
    void StoreSoftPinCacheEntryLocked(uint64_t requestId, SoftPinOp op, uint64_t hash, uint64_t ttlMs,
                                      uint32_t retryTimeoutMs, const std::vector<Result> &results, Result ret);

    bool TreeEvictionEnabled() const noexcept
    {
        return lruType_ == MetaLruType::TREE;
    }

    bool PrefixIndexMaintenanceEnabled() const noexcept
    {
        return !TreeEvictionEnabled() &&
               (extConfig_.prefixEvictionEnabled || extConfig_.prefixIndexMaintenanceEnabled);
    }

    Result PromoteOnRead(const std::string &key)
    {
        return TreeEvictionEnabled() ? MMC_OK : metaContainer_->Promote(key);
    }

    Result ExistKeyCore(const std::string &key, MmcMemObjMetaPtr &memObj, MmcMemBlobPtr &upperBlob,
                        MmcMemBlobPtr &lowerBlob);
    Result ResolveAndFillMetaDesc(const std::string &key, uint64_t operateId, MmcBlobFilterPtr filterPtr,
                                  const MmcMemObjMetaPtr &memObj, MmcMemMetaDesc &objMeta);

    Result TryRewarmForGet(const std::string &key, uint64_t operateId, const MmcMemObjMetaPtr &memObj,
                           MmcMemBlobPtr &lowerBlob, std::unique_lock<std::mutex> &guard, MmcMemBlobPtr &selectedBlob);

    Result AllocCopyDestination(const std::string &key, const MmcMemBlobDesc &srcBlob, const MmcLocation &dstLoc,
                                MmcMemBlobPtr &blob);

    Result CopyBlob(const std::string &key, const MmcMemObjMetaPtr &objMeta, const MmcMemBlobDesc &srcBlob,
                    const MmcLocation &dstLoc);

    bool ShouldRestoreSessions(const StorageOptions &storageOptions) const;
    bool MergeRebuiltBlob(const std::string &key, const MmcMemBlobPtr &blobPtr);
    Result RebuildBlob(const std::string &key, const MmcMemBlobDesc &desc, const SessionRebuildHints &sessionIds);

    Result RebuildMeta(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                       const SessionRebuildHints &sessionIds = {});

    Result RebuildMetaSerial(const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                             const SessionRebuildHints &sessionIds);

    // Rebuild one shard via RebuildBlob, shared by parallel and serial paths.
    Result RebuildMetaShard(const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                            const std::vector<size_t> &indices, const SessionRebuildHints &sessionIds);

    // Validate multi-location Mount and filter separate-mode SSD descriptors.
    Result ValidateAndFilterMountRequest(const std::vector<MmcLocation> &locs,
                                         const std::vector<MmcLocalMemlInitInfo> &localMemInitInfos,
                                         std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                         const StorageOptions &storageOptions);

    // Mount each allocator, then run RebuildMeta once and restore rank availability.
    Result MountLocsAndRebuildMeta(const std::vector<MmcLocation> &locs,
                                   const std::vector<MmcLocalMemlInitInfo> &localMemInitInfos,
                                   std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                   bool enableMaxValueMode, const SessionRebuildHints &sessionIds, bool &metaRebuilt,
                                   uint32_t &mountedCount);

    // Settle separate mode atomically under ssdMutex_. Return MMC_INVALID_PARAM on conflict.
    Result ResolveStorageModeOnMount(const std::vector<MmcLocation> &locs, const StorageOptions &storageOptions);

    // On Mount failure clear rebuilt SSD metadata and Unmount each mounted location.
    void RollbackFailedMount(const std::vector<MmcLocation> &locs,
                             const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList, uint32_t mountedCount,
                             bool metaRebuilt);

    // Schedule parallel shard rebuilds, wait for completion and aggregate the first failure.
    Result RunShardRebuildInParallel(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                     const std::vector<std::vector<size_t>> &shardBuckets,
                                     const SessionRebuildHints &sessionIds);

    // Record MMC_ERROR by shard if future get throws, e.g. broken_promise for a task never run.
    void HarvestShardFutures(std::vector<std::pair<size_t, std::future<Result>>> &futures,
                             std::vector<Result> &shardResults);

    Result RemoveBlobs(uint32_t rank, MediaType mediaType);
    Result RemoveBlobsForDeadRank(uint32_t rank, MediaType mediaType);

    /**
     * @brief meta objects create entry: Injecting (rank, media) reverse index and recording key.
     * All MmcMemObjMeta entering the container must be created by this, otherwise its blob is not indexed,
     * The break-up clean-up will degrade into a full-scanning thoroughfare path.
     */
    MmcMemObjMetaPtr NewMemObjMeta(const std::string &key, const std::string &sessionId = {});

    /**
     * @brief following (rank, media) reverse index chain drain, cost O (the rank number of blobs).
     * The competition with normal phase-out is resolved by a "claim" approach: Unhook successful people are responsible for removing and closing, the losers skip directly, and double releases are eliminated.
     * @param returnSpace true= conventional break-up clean-up (FinalizeBlobs return partition space);
     *                    false = dead node (no migration, no backup, no return of partitioner, whole section with ForceUnmount discarded)
     */
    void DrainRankBlobIndex(uint32_t rank, MediaType mediaType, const MmcBlobFilterPtr &filter, bool returnSpace,
                            std::atomic<uint64_t> &handledBlobs, std::atomic<uint64_t> &erasedKeys);

    /* Drain support: DetachBlobs + FinalizeBlobs for one homeer, empty shell key added to emptyKeys by caller batch of flush */
    void DrainOneBlobOwner(const MmcMemObjMetaPtr &owner, const MmcBlobFilterPtr &filter, bool returnSpace,
                           std::atomic<uint64_t> &handledBlobs,
                           std::vector<std::pair<std::string, MmcMemObjMetaPtr>> &emptyKeys);

    /* drain support: a container to write a lock to remove a shell mass of the shell meta (the term is emptied in the writing lock) */
    void FlushEmptyMetaKeys(std::vector<std::pair<std::string, MmcMemObjMetaPtr>> &emptyKeys,
                            std::atomic<uint64_t> &erasedKeys);

    /**
     * @brief old full-table scan path (EraseIf), only for the background: when (rank, media) dry distributor is still held
     * Use when no space is returned (there is a historical path without access to the reverse index blob). Normally, it will not be triggered.
     */
    void RemoveBlobsScanFallback(const MmcBlobFilterPtr &filter, std::atomic<uint64_t> &freedBlobs,
                                 std::atomic<uint64_t> &erasedKeys);

    bool CheckActiveLease(const std::string &key, const MmcMemObjMetaPtr &meta, const MmcBlobFilterPtr &filter);

    /* Return true when ret is final or false to proceed with immediate deletion. */
    bool TryLazyRemove(const std::string &key, Result &ret);

    /* examinedObj: object version used for the decision; when false (no SSD replica), caller must use it for
     * conditional deletion
     * to avoid deleting a concurrently recreated object by key. */
    bool TryKeepSsdRemove(const std::string &key, Result &ret, RemoveOutcome *outcome, MmcMemObjMetaPtr &examinedObj);

    Result EraseAndRemove(const std::string &key);

    /* Delete and release all blobs only if key still maps to expected in the container. */
    Result EraseAndRemoveIfMatch(const std::string &key, const MmcMemObjMetaPtr &expected);

    void RemovePrefixNodeIfMatch(const std::string &key, const MmcMemObjMetaPtr &expected);
    void TouchPrefixNode(const std::string &key);
    void PublishPrefixTreeMetrics() const;

    void PushRemoveList(const std::string &key, const MmcMemObjMetaPtr &meta, const MmcBlobFilterPtr &filter,
                        bool triggerSsdPreFree);

    // 同步执行删除列表（FreeBlobs + removed 回调）。仅在异步入队失败时兜底调用，
    // 契约：调用方必须已持有 meta->Mutex()
    Result DoRemoveBlobs(const std::string &key, const MmcMemObjMetaPtr &meta, const MmcBlobFilterPtr &filter,
                         bool triggerSsdPreFree);

    // Publication of the KV event: reading locks protect the publicsher life cycle, with no interference between broadcasts;
    // Only the Shutdown writing locks in the Stop will be destroyed after all the broadcasts are out in transit.
    // Compact: Do not call when holding objMeta->Mutex() (Enqueue blockes when publisher line is full).
    void KvEventStored(const std::string &key, uint32_t rank, uint16_t mediaType)
    {
        std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
        kvEvents_.OnMetaStored(key, rank, mediaType);
    }

    void KvEventRemoved(const std::string &key, uint32_t rank, uint16_t mediaType)
    {
        std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
        kvEvents_.OnMetaRemoved(key, rank, mediaType);
    }

    void KvEventCleared(uint32_t rank, uint16_t mediaType)
    {
        std::shared_lock<std::shared_mutex> guard(kvEventMutex_);
        kvEvents_.OnMetaCleared(rank, mediaType);
    }

    EvictResult EvictCallBackFunction(const std::string &key, const MmcMemObjMetaPtr &objMeta, MediaType srcMediaType);

    /**
     * @brief 内存碎片场景的强制淘汰（同步执行）：从 LRU 尾部直接强制释放 5% 的 key；
     *        有活跃租约等不可释放的 key 跳过后向后延伸一次补足目标（候选预留一倍余量），遍历完候选仍未达到目标即结束。
     *        仅释放 fragmentedRanks 中 rank 的 blob，避免跨 rank 释放错空间
     * @param media            [in] 介质类型
     * @param fragmentedRanks  [in] 碎片化 rank 列表，仅释放这些 rank 上的 blob
     * @param wantAllocSize    [in] 触发淘汰的申请大小，仅用于日志
     * @return 本次实际释放的 key 个数，0 表示无可释放的 key
     */
    bool ForceReleaseFragmentationPass(MediaType media, size_t fetchCount, size_t releaseTarget,
                                       const std::vector<uint32_t> &candidateRanks, bool pinnedFallback,
                                       std::unordered_set<std::string> &attemptedKeys, size_t &releasedCount,
                                       size_t &fallbackReleased, bool &pinFallback);
    void SyncContainerAfterForceRelease(const std::string &key, MediaType media, bool shouldErase,
                                        bool hasSameMediaBlob, const MmcMemObjMetaPtr &objMeta);
    size_t ForceEvictForFragmentation(MediaType media, const std::vector<uint32_t> &fragmentedRanks,
                                      uint64_t wantAllocSize);

    /**
     * @brief Release a readable replica synchronously on target ranks after rechecking pins and leases.
     * @param key         [in] Object key
     * @param media       [in] Source medium to release
     * @param targetRanks [in] Eligible replica ranks
     * @param allowPinned [in] Permit fallback to protected objects
     * @return Detailed release result used by capacity-eviction diagnostics and fallback decisions.
     */
    enum class ForceReleaseResult : uint8_t {
        SUCCESS = 0,
        MISSING_KEY,
        RANK_MEDIA_MISMATCH,
        ACTIVE_WRITE_LEASE,
        ACTIVE_READ_LEASE,
        BLOB_RELEASE_FAILURE,
        OTHER_ERROR,
    };

    ForceReleaseResult ForceReleaseKey(const std::string &key, MediaType media,
                                       const std::vector<uint32_t> &targetRanks, bool allowPinned = true);
    void RecordForceReleaseResult(ForceReleaseResult result);

    /**
     * @brief Verify Source, Target rank, Fetch Source rank, freeze backup and check pool level.
     * @param srcRans[in] Request emptied source rank
     * @param dstRans[in] Request specified target rank
     * @param effectiveSrcSet [out] Source rank for this task, all frozen empty
     * @return Verify returns the error code by returning MMC_OK with parameters that are illegal or dependent on unusable
     */
    Result PrepareDrainSourceRanks(const std::vector<uint32_t> &srcRanks, const std::vector<uint32_t> &dstRanks,
                                   std::unordered_set<uint32_t> &effectiveSrcSet);

    /**
     * A copy of HBM, DRAM on @brief collection source rank, generate a migration task for each copy.
     * @param srcRans[in] This source rank collects this time
     * @param stats [out] write the number of keys in a fast-forward and the number of Blobs to be moved
     * @return to migrate for Blob task, each job keeps a snapshot subscript for key
     */
    std::vector<DrainBlobTask> CollectDrainTasks(const std::unordered_set<uint32_t> &srcRanks, MmcDrainStats &stats);

    /**
     * @brief collects the target rank by medium to receive the migration copy, excluding source rank and frozen rank.
     * @param srcRans[in] This source rank collects this time
     * @param dstRanks [in] list of specified target ranks, selected from all mounted ranks when available
     * @returnHBM and DRAM respective rank lists, each of which can be empty
     */
    DrainTargetsByMedia PrepareDrainTargetRanks(const std::unordered_set<uint32_t> &srcRanks,
                                                const std::vector<uint32_t> &dstRanks);

    /**
     * @brief performs a received Blob migration mission, retrying to remove frozen targets in case of lack of space.
     * @param blobTask [in] Key and Source Location to Move Copy
     * @paramcandidates[in,out] Current medium rank, remove the new frozen target
     * @return This copy of the migration in the current round
     */
    DrainKeyOutcome DoDrainBlobTask(const DrainBlobTask &blobTask, std::vector<uint32_t> &candidates);

    /**
     * @brief picks up and moves Blob in a worker, cancels the request at the mission border check.
     * @param pending [in, out] Current round of task lists, migration results back to corresponding task(s)
     * @param cursor [in, out] All recipients shared in this round
     * @param workingworkerDstByMedia [in] current independently used rank copy
     * @param stats [in, out] Read the cancellation sign and update the number of copies and bytes that have been moved
     */
    void DrainWorker(const std::vector<DrainBlobTask *> &pending, std::atomic<uint64_t> &cursor,
                     DrainTargetsByMedia workerDstByMedia, MmcDrainStats &stats);

    /**
     * @brief on-line pool executes a blob migration round, waiting for all submitted workker to end.
     * @param pending [in, out] This round of jobs, the migration results of the tasks received are written back to the corresponding Blob jobs
     * @param dstByMedia [in] initial target by medium rank, each workingr independently removes the new frozen target
     * @param concurrency [in] requested co-length, 0-press 1 processing, and actual co-dispatch of task numbers and thread pool size
     * @param stats [in, out] Read unmarked, add the number of Blobs and bytes that have successfully migrated
     * @return Current round worker returns MMC_OK when all is submitted and recovered and MMC_ERROR failed to submit
     */
    Result RunDrainRoundInParallel(const std::vector<DrainBlobTask *> &pending, const DrainTargetsByMedia &dstByMedia,
                                   uint32_t concurrency, MmcDrainStats &stats);

    /**
     * @brief awaiting the phase-out single-fly sign to release space by medium for the OOM copy to be retried.
     * @param pending [in] Copy to be tried again
     * @param dstByMedia [in] Target of media rank
     * @param stats [in] Task identification and demarking
     * @param round [in] Current rotation for progress log
     * @param finalretry [in, out] tags release zero or waits for time-out media to try only again
     */
    std::unordered_set<std::string> EvictForDrainRetry(const std::vector<DrainBlobTask *> &pending,
                                                       const DrainTargetsByMedia &dstByMedia,
                                                       const MmcDrainStats &stats, size_t round,
                                                       std::array<bool, MEDIA_NONE> &finalRetry);

    /**
     * @brief on the Blob migration round, phase out the cold copy on a global LRU when OOM is encountered, and retry this round because OOM failed.
     *        Prefers the retention of thermal data on the source and target when you shrink from m+n rank to m rank.
     * @parambllobTasks [in, out]
     * @param dstByMedia [in] Initial candidates for each medium
     * @paramconcurrence[in] round of request
     * @paramstats [in, out] Read design marks and cumulative migration progress
     * @return return MMC_OK, processor file failed MMC_ERROR
     */
    Result RunDrainRounds(std::vector<DrainBlobTask> &blobTasks, const DrainTargetsByMedia &dstByMedia,
                          uint32_t concurrency, MmcDrainStats &stats);

    /**
     * @brief After each OOM retry mark successful source tasks DRAIN_KEY_EVICTED for whole keys removed.
     * @param blobTasks   [in,out] Source migration tasks and results for this drain
     * @param removedKeys [in] Whole keys removed from the container this round
     */
    static void MarkEvictedDrainKeys(std::vector<DrainBlobTask> &blobTasks,
                                     const std::unordered_set<std::string> &removedKeys);

    /**
     * @brief groupes the results of each copy of the same key by severity, and each snapshot key counts only in one category.
     * @param blueTasks [in] All Blob missions in snapshots and their final results
     * @param stats     [in,out] Snapshot count and success, eviction, skip, failure, OOM and cancellation totals
     */
    static void SummarizeDrainKeys(const std::vector<DrainBlobTask> &blobTasks, MmcDrainStats &stats);

    /**
     * @brief releases cold copies from the migration target and driving rank in the global LRU order of the given medium until the byte target or candidate is exhausted.
     * @parammedia [in] medium to release space
     * @param dstRans[in] List of migration targets rank on this medium
     * @param targetBytes [in] The number of bytes expected to be released during this round, including OOM data to be retried and the remainder
     * @param stats [in] Task identification and unmarking of this dry
     * @return Number of key and bytes actually released in the current round
     */
    DrainEvictionResult ForceEvictForDrain(MediaType media, const std::vector<uint32_t> &dstRanks, uint64_t targetBytes,
                                           const MmcDrainStats &stats);

    /**
     * @brief Recheck pins and leases on drain targets before releasing matching replicas.
     * @param key         [in] Object key
     * @param media       [in] Source medium to release
     * @param ranks [in] group of ranks that allow the release of copies
     * @param allowPinned [in] Permit fallback to protected objects
     * @return Bytes released and whether the whole key was removed
     */
    std::pair<uint64_t, bool> ReleaseKeyForDrain(const std::string &key, MediaType media,
                                                 const std::unordered_set<uint32_t> &ranks, bool allowPinned = true);

    /**
     * @brief 单个介质上的碎片整理式淘汰（异步任务内执行）：对同步检测传入的
     *        碎片化 loc 列表，由容器在锁内全量构建 blob 索引并与空闲段归并出
     *        全量段图，窗口贪心选出地址连续最长的冷 key 序列（LRU 尾部 20%）
     *        后调 EvictDefragTargets 逐个 move-down 释放（与 CheckAndEvict 同构）
     * @param media [in] 目标介质类型
     * @param locs  [in] 同步检测判碎片化的地址空间列表
     */
    void DefragEvictForMedia(MediaType media, const std::vector<MmcLocation> &locs);

    /**
     * @brief 碎片整理冷 key 候选池与释放目标计算：LRU 尾部 20%（最久未使用）为候选，
     *        释放目标为该介质 LRU 总量 5%，均按介质整体计算一次（rank 循环外复用）
     * @param media         [in]  目标介质类型
     * @param coldKeys      [out] 冷 key 候选集合
     * @param releaseTarget [out] 单次释放目标数量（最少 1）
     * @return false 表示无冷 key 候选，应跳过该介质
     */
    bool GetDefragColdKeys(MediaType media, std::unordered_set<std::string> &coldKeys, size_t &releaseTarget);

    /**
     * @brief 碎片整理 blob 地址索引构建：metaLock 读锁内遍历 metaMap，收集属于
     *        (media, rank) 地址空间的 blob 记录 (gva, 4K 对齐大小, keyIdx, 可释放)，
     *        冷 key 同时拷贝入 coldKeyCopies——锁释放后 metaMap 内 key 指针不可解引用。
     *        索引按 gva 升序返回（PickDefragWindow 契约）
     * @param media         [in]  目标介质类型
     * @param rank          [in]  目标 rank（gva 地址空间隔离单位）
     * @param coldKeys      [in]  冷 key 候选集合（标记可释放）
     * @param blobIdx       [out] 按 gva 升序的 blob 索引
     * @param coldKeyCopies [out] keyIdx 到冷 key 字符串的锁内拷贝（防悬垂）
     * @return false 表示该 (media, rank) 上无任何 blob，应跳过
     */
    bool BuildDefragBlobIndex(MediaType media, uint32_t rank, const std::unordered_set<std::string> &coldKeys,
                              std::vector<DefragBlobEntry> &blobIdx,
                              std::unordered_map<uint32_t, std::string> &coldKeyCopies);

    /**
     * @brief 单个 (rank, media) 地址空间上的碎片整理：空闲段快照预判碎片化
     *        （多段空闲且最大连续空闲块不足 1000MB，大块 put 无法直接满足）后，
     *        构建 blob 索引、窗口贪心选中连续冷 key（凑够 5% 目标），
     *        调 EvictDefragTargets 持写锁逐 key move-down 释放
     * @param media         [in] 目标介质类型
     * @param loc           [in] 目标分配器位置
     * @param coldKeys      [in] 冷 key 候选集合
     * @param releaseTarget [in] 单次释放目标数量
     */
    void DefragEvictForRank(MediaType media, MmcLocation loc, const std::unordered_set<std::string> &coldKeys,
                            size_t releaseTarget);

    /**
     * @brief 内存碎片场景下的同步分配：循环执行强制淘汰并重试分配，
     *        直到分配成功或强制淘汰已无可释放的 key，保证一次 Alloc 调用内完成清理与分配
     * @param allocOpt         [in]  分配请求
     * @param media            [in]  发生分配失败的介质类型
     * @param fragmentedRanks  [in]  碎片化 rank 列表，强制淘汰仅释放这些 rank 上的 blob
     * @param originRet        [in]  原始分配失败错误码（无进展或单飞行冲突时原样返回）
     * @param blobs            [out] 分配成功的 blob 列表
     * @return 分配结果，MMC_OK 表示清理后分配成功
     */
    Result AllocWithForceEvict(const AllocOptions &allocOpt, MediaType media,
                               const std::vector<uint32_t> &fragmentedRanks, Result originRet,
                               std::vector<MmcMemBlobPtr> &blobs);

    // Capacity exhaustion at the lowest mounted tier cannot be recovered by asynchronous move-down eviction before
    // the current allocation returns. Release eligible cache entries synchronously and retry this single allocation.
    // Fragmentation and multi-tier move-down continue to use their existing paths.
    Result AllocWithCapacityEvict(const AllocOptions &allocOpt, MediaType media,
                                  const std::vector<uint32_t> &targetRanks, Result originRet,
                                  std::vector<MmcMemBlobPtr> &blobs);

    EvictResult EvictRemoveSrc(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                               const MmcBlobFilterPtr &srcFilter, MediaType dstMedium);
    EvictResult EvictRemoveSrc(const std::string &key, const MmcMemObjMetaPtr &objMeta, MediaType srcMediaType,
                               MediaType dstMedium);

    EvictResult DispatchMoveBlob(const std::string &key, const MmcMemObjMetaPtr &objMeta,
                                 const MmcBlobFilterPtr &srcFilter, const MmcLocation &src, const MmcLocation &dst,
                                 MediaType srcMediaType, MediaType dstMedium);

    Result BlobDeleteRpc(const std::string &key, const MmcMemBlobDesc &blob);

    struct PrefixTreeRegistrationEntry {
        MmcMemObjMetaPtr meta;
        uint64_t generation{0};
    };

    /**
     * @brief 为 SSD-only key 准备目标 DRAM Blob，并加入对应 rank 的回温分组
     * @param index            [in] key 在原始请求中的下标
     * @param storageSize      [in] 存储 value size
     * @param context          [in/out] 批量查询结果和回温分组
     */
    void PrepareBatchRewarmBlob(size_t index, const StorageObjectInfo &info, const AllocOptions &options,
                                GetByRankContext &context);

    /**
     * @brief 为普通 Meta key 准备 SSD 回温任务，并加入对应 rank 的回温分组
     * @param key              [in] 原始请求 key
     * @param index            [in] key 在原始请求中的下标
     * @param memObj           [in] key 粒度元数据对象
     * @param srcBlob          [in] 最底层可读源 Blob
     * @param context          [in/out] 批量查询结果和回温分组
     */
    void PrepareRewarmTask(const std::string &key, size_t index, const MmcMemObjMetaPtr &memObj,
                           const MmcMemBlobPtr &srcBlob, GetByRankContext &context);

    // Classify promoted objects and recheck same-name mappings once for empty objects.
    void ClassifyAndGroupMetaKey(size_t index, GetByRankContext &context);

    // Classify and prepare restoration under object lock. Return false for missing blobs.
    bool ClassifyMetaBlobs(size_t index, GetByRankContext &context);

    // Promote and return the current mapping on restoration hits or same-name recreation.
    bool RefreshAndPromoteMeta(size_t index, GetByRankContext &context);

    /**
     * @brief 批量查询并分类 Meta key，记录需要继续查询存储的缺失项
     * @param context          [in/out] 请求 key、查询结果和分类分组
     */
    void ClassifyAndGroupMetaKeys(GetByRankContext &context);

    /**
     * @brief 分离模式下聚合 Meta 缺失项，获取存储大小并准备回温 Blob
     * @param context          [in/out] Meta 缺失项、存储大小和回温分组
     */
    Result ClassifyStorageMisses(GetByRankContext &context);

    std::vector<std::future<void>> SubmitRewarmGroups(GetByRankContext &context, bool attachReadLease);
    void PublishPendingRewarm(size_t index, const MmcMemObjMetaPtr &memObj, std::vector<MmcMemBlobPtr> &newBlobs,
                              GetByRankContext &context);
    void FinalizeRolledBackBlobs(const std::string &key, const MmcMemObjMetaPtr &memObj,
                                 std::vector<MmcMemBlobPtr> &blobs, std::unique_lock<std::mutex> &guard);
    struct PreparedRewarm {
        MmcMemBlobPtr src;
        MmcMemBlobPtr dst;
        MmcMemBlobDesc srcDesc;
        MmcMemBlobDesc dstDesc;
        bool copied = false;
    };
    bool PrepareRankRewarm(uint32_t rank, size_t index, const RewarmGroupContext &context, PreparedRewarm &item);
    void FinishRankRewarm(size_t index, const RewarmGroupContext &context, const PreparedRewarm &item,
                          const RewarmCtx &ctx, bool attachReadLease);
    void RunQueuedPrefetch(const std::vector<std::string> &keys, const std::vector<uint64_t> &sizes,
                           const std::vector<StorageObjectInfo> &storageInfos);
    bool ClassifyExistingRewarm(size_t index, GetByRankContext &context);

    void RewarmRankGroup(uint32_t rank, const std::vector<size_t> &indices, const RewarmGroupContext &context,
                         bool attachReadLease = true);

    void AttachReadLocks(GetByRankContext &context);

    void PendingWaitAndFill(const std::vector<std::string> &keys, const std::vector<MmcMemObjMetaPtr> &objs,
                            uint32_t opRankId, uint32_t opSeq, std::vector<MmcMemMetaDesc> &objMetas, size_t index,
                            bool attachReadLease, const std::chrono::steady_clock::time_point &deadline);

    Result SendBatchRpc(uint32_t rank, BatchRpcData &batch, std::vector<bool> &copyOk);

    void RollbackEntry(const std::string &key, const MmcMemObjMetaPtr &memObj, const MmcMemBlobPtr &srcBlob,
                       const MmcMemBlobPtr &dstBlob, uint32_t opRankId, uint32_t opSeq);

    void RollbackPendingRewarm(const std::string &key, const MmcMemObjMetaPtr &memObj, uint32_t opRankId,
                               uint32_t opSeq);

    Result ApplyRewarm(const std::string &key, const MmcMemObjMetaPtr &memObj, const MmcMemBlobPtr &srcBlob,
                       const MmcMemBlobDesc &srcDesc, const MmcMemBlobPtr &dstBlob, const RewarmCtx &ctx,
                       MmcMemMetaDesc &objMeta, bool attachReadLease = true);

    /**
     * @brief Rebuild Writer Table WriteDistributionTable_: press backId character (writer/memoory) and
     *        The lower rank number is weighted for local_first allocation to select target backend.
     * @note caller must have a rankRegistryMutex_ writing lock (unique_lock). This function read directly
     *       BackIdRoleMap_/backIdRankMap_Specific Table, no more locks inside.
     */
    void RebuildWriteDistributionTable();

    /**
     * @brief selects a target backendId for the writer rank, which is the entry for local_first evenly written.
     * @param callerRank [in] initiated writing rank
     * @return target backendId; carler returns empty strings when it is not registered, is not Writer, or there is no available target in the distribution table.
     *         The caller returns the default allocation policy accordingly.
     * @note takes the rankRegistryMutex_readlock (shared_lock) internally, and the caller does not need to have a lock.
     */
    std::string SelectTargetBackendForRank(uint32_t callerRank);

private:
    bool TryAcquireDrainEviction(const MmcDrainStats &stats);
    void RemoveBackendRankLocked(const std::string &backendId, uint32_t rank);
    void AddBackendRankLocked(const std::string &backendId, const std::string &role, uint32_t rank);
    void ReleaseDrainCandidate(const std::string &key, MediaType media, const std::unordered_set<uint32_t> &ranks,
                               bool allowPinned, bool usedFallback, std::unordered_set<std::string> &attemptedKeys,
                               DrainEvictionResult &released);
    bool ReleaseDrainCandidateBatch(const std::vector<std::string> &coldKeys, size_t firstLivePinned, MediaType media,
                                    const std::unordered_set<uint32_t> &ranks, uint64_t targetBytes,
                                    const MmcDrainStats &stats, bool usedFallback,
                                    std::unordered_set<std::string> &attemptedKeys, DrainEvictionResult &released);
    void ForceEvictDrainPass(MediaType media, const std::unordered_set<uint32_t> &ranks,
                             const std::vector<uint32_t> &targetRanks, size_t totalKeys, size_t initialWindow,
                             uint64_t targetBytes, const MmcDrainStats &stats, bool pinnedFallback,
                             std::unordered_set<std::string> &attemptedKeys, DrainEvictionResult &released);
    std::pair<uint64_t, bool> SyncContainerAfterDrainRelease(const std::string &key, const MmcMemObjMetaPtr &obj,
                                                             MediaType media,
                                                             const std::vector<MmcMemBlobPtr> &remaining,
                                                             uint64_t releasedBytes);

    static constexpr uint32_t kEvictThresholdShift = 16;

    static constexpr uint32_t PackEvictThresholds(uint16_t high, uint16_t low)
    {
        return (static_cast<uint32_t>(high) << kEvictThresholdShift) | low;
    }

    std::mutex mutex_;
    bool started_ = false;
    // 常规淘汰（CheckAndEvict）与碎片强制淘汰（ForceEvictForFragmentation）共用单飞行标志：
    // 同一时刻最多一个淘汰在执行，避免两者并发重复释放 key
    std::atomic<bool> evictCheck_{false}; /* if any evict worker (check-and-evict or force evict) is running */

    // (rank, media) Reverse index. Must precede the metaContainer_declaration: Members reverse sequence,
    // Ensure that the index objects remain alive when the container (with its meta/blob configuration) (blob unified entrance and exit remove access index)
    MmcRankBlobIndex blobIndex_;
    // Key is stored in a container with string_view pointing to MmcMemObjMeta::key_ (only one string is saved per key)
    MmcRef<MmcMetaContainer<std::string_view, MmcMemObjMetaPtr>> metaContainer_;
    MmcGlobalAllocatorPtr globalAllocator_;
    PrefixTreeIndex prefixTreeIndex_;
    mutable std::atomic<uint64_t> prefixTreeMetricUpdateCount_{0};
    std::atomic<uint64_t> capacityEvictionAttemptCount_{0};
    std::atomic<uint64_t> capacityEvictionPreconditionRejectedCount_{0};
    std::atomic<uint64_t> capacityEvictionLockAcquiredCount_{0};
    std::atomic<uint64_t> capacityEvictionLockTimeoutCount_{0};
    std::atomic<uint64_t> capacityEvictionNoCandidateCount_{0};
    std::atomic<uint64_t> capacityPrefixAllocationSuccessCount_{0};
    std::atomic<uint64_t> capacityLruFallbackAttemptCount_{0};
    std::atomic<uint64_t> capacityLruAllocationSuccessCount_{0};
    std::atomic<uint64_t> capacityEvictionExhaustedFailureCount_{0};
    std::atomic<uint64_t> capacityAllocationRetryCount_{0};
    std::atomic<uint64_t> capacityAllocationRetrySuccessCount_{0};
    std::atomic<uint64_t> capacityPrefixCandidatePopCount_{0};
    std::atomic<uint64_t> capacityPrefixHeapInspectionCount_{0};
    std::atomic<uint64_t> capacityPrefixCandidateInvalidCount_{0};
    std::atomic<uint64_t> capacityPrefixCandidateRequeueCount_{0};
    std::atomic<uint64_t> capacityPrefixReleaseAttemptCount_{0};
    std::atomic<uint64_t> capacityPrefixReleaseSuccessCount_{0};
    std::atomic<uint64_t> capacityLruReleaseAttemptCount_{0};
    std::atomic<uint64_t> capacityLruReleaseSuccessCount_{0};
    std::atomic<uint64_t> forceReleaseMissingKeyCount_{0};
    std::atomic<uint64_t> forceReleaseRankMediaMismatchCount_{0};
    std::atomic<uint64_t> forceReleaseActiveWriteLeaseCount_{0};
    std::atomic<uint64_t> forceReleaseActiveReadLeaseCount_{0};
    std::atomic<uint64_t> forceReleaseBlobFailureCount_{0};
    std::atomic<uint64_t> forceReleaseSuccessCount_{0};
    std::atomic<uint64_t> forceReleaseOtherErrorCount_{0};
    std::atomic<uint64_t> capacityEvictionTotalDurationUs_{0};
    std::atomic<uint64_t> capacityEvictionPrefixDurationUs_{0};
    std::atomic<uint64_t> capacityEvictionLruDurationUs_{0};
    std::atomic<uint64_t> capacityHeapPopDurationUs_{0};
    std::atomic<uint64_t> capacityCandidateValidationDurationUs_{0};
    std::atomic<uint64_t> capacityCandidateRequeueDurationUs_{0};
    std::atomic<uint64_t> capacityForceReleaseDurationUs_{0};
    std::atomic<uint64_t> capacityEvictLockWaitDurationUs_{0};
    std::atomic<uint64_t> capacityEvictLockHoldDurationUs_{0};
    std::atomic<uint64_t> forceReleaseObjectLockWaitDurationNs_{0};
    std::atomic<uint64_t> forceReleaseObjectLockScopeDurationNs_{0};
    std::atomic<uint64_t> evictionCallbackCount_{0};
    std::atomic<uint64_t> evictionCallbackDurationUs_{0};
    std::atomic<uint64_t> evictionCallbackObjectLockWaitDurationNs_{0};
    std::atomic<uint64_t> evictionCallbackObjectLockHoldDurationNs_{0};
    std::atomic<uint64_t> watermarkEvictionStartedCount_{0};
    std::atomic<uint64_t> watermarkEvictionSkippedCount_{0};
    std::atomic<uint64_t> watermarkEvictionDurationUs_{0};
    std::atomic<uint64_t> fragmentationEvictionStartedCount_{0};
    std::atomic<uint64_t> fragmentationEvictionSkippedCount_{0};
    std::atomic<uint64_t> fragmentationEvictionDurationUs_{0};
    std::atomic<uint64_t> defragEvictionStartedCount_{0};
    std::atomic<uint64_t> defragEvictionSkippedCount_{0};
    std::atomic<uint64_t> defragEvictionDurationUs_{0};
    // Associates the PrefixTreeIndex generation with the exact metadata object. This prevents a delayed removal for an
    // old object from deleting a recreated key's index node.
    mutable std::mutex prefixTreeRegistrationMutex_;
    std::unordered_map<std::string, PrefixTreeRegistrationEntry> prefixTreeRegistrations_;
    // std::unordered_set<std::string> evictMap_;
    // ReadWriteLock evictMapLock_;

    std::atomic<uint64_t> defaultTtlMs_;    /* default ttl in milliseconds */
    std::atomic<uint32_t> evictThresholds_; /* high in upper 16 bits, low in lower 16 bits */
    std::atomic<uint16_t> defragEvictThreshold_{static_cast<uint16_t>(DEFRAG_EVICT_WASTE_PERCENT_THRESHOLD)};
    MmcMetaExtConfig extConfig_;
    uint32_t evictYieldInterval_;   /* GC eviction yield interval (0=disabled) */
    uint32_t evictYieldDurationUs_; /* GC eviction yield sleep duration in microseconds */
    uint32_t lruShardCount_;
    MetaLruType lruType_;
    uint32_t rankCapacity_{MMC_DEFAULT_META_RANK_CAPACITY};
    // 碎片整理式异步淘汰的单飞行标志：与 evictCheck_ 独立，
    // 避免周期任务内 CheckAndEvict 异步未完成时碎片整理始终被跳过；
    // 与其他淘汰并发释放同一 key 时由 objMeta 锁内 GetBlobs 空检查兜底
    std::atomic<bool> defragCheck_{false};
    std::atomic<bool> softPinExpireCheck_{false};
    MetaNetServerPtr metaNetServer_;
    MmcThreadPoolPtr threadPool_;

    // Protect rankRegistry_and the next two birth forms (backIdRandMap_/backIdRoleMap_/
    // WriteDistributionTable _); reading less: Querying Shared, Registering/Designing Unique.
    mutable std::shared_mutex rankRegistryMutex_;
    // Rank metadata registration form: rank - {node_label, backend_id, lole, media collection, storage_enabled}.
    // The subsequent addition of rank level meta-information (e.g., capacity weight, popping/relationship and labels) to the MmcRankInfo field will be consolidated.
    // Do not create another homogeneity Map - the single real origin of the structure described by the rank on the upper level of MetaService.
    std::unordered_map<uint32_t, MmcRankInfo> rankRegistry_;
    // local_first allocation: BackendId-> ranks countercheck to help rank reverse backId of its node
    //(and rankRegistry_[rank].backendId constitute a two-way table, RegisterRank / UnregisterRank incremental maintenance)
    std::unordered_map<std::string, std::unordered_set<uint32_t>> backendIdRankMap_;
    // local_first: confirm backId node identity, "writer" load written to / "memoory" not written, contributed memory only
    //(The same role of the backId is the first to arrive, then only to warn.)
    std::unordered_map<std::string, std::string> backendIdRoleMap_;
    // local_first: Balance distribution table by node identity (author - > weighted target backId list, derivative cache for registry)
    std::vector<BackendDistribution> writeDistributionTable_;

    // kv_event runtime and life-cycle lock: broadcast away
    MmcKvEventRuntime kvEvents_;
    mutable std::shared_mutex kvEventMutex_;

    // Only Drain migration works; coordination tasks remain in threadPool_ to avoid co-location.
    MmcThreadPoolPtr drainThreadPool_;
    MmcThreadPoolPtr rewarmThreadPool_;
    MmcThreadPoolPtr removeThreadPool_;
    // Bar pool (EraseIf / IterateIf shared): Line number aligned to the number of shards (ceiling kShardLruPoolMax)
    MmcThreadPoolPtr shardLruThreadPool_;
    std::function<void(std::vector<AllocOptions> &)> prepareStorageAllocations_;
    // Set by the first successful storage registration and fixed for this manager's lifetime.
    std::atomic<bool> ssdMetadataSeparated_{false};
    std::atomic<bool> ssdMetadataSeparationResolved_{false};
    std::unordered_map<uint32_t, uint8_t> storageRanks_;
    mutable std::mutex ssdMutex_;

    // The statistical registration form for the step drain: SubmitDrain register before starting, and Drain returns to status at the end.
    // shared_ptr is used because MmcDrainStats contains atomic members and cannot be copied/moved, vector sets a pointer;
    // push_back read together with query, unified by plainStatsMutex_
    mutable std::mutex drainStatsMutex_;
    bool acceptingDrainJobs_{false};
    std::vector<std::shared_ptr<MmcDrainStats>> drainStats_;
};
using MmcMetaManagerPtr = MmcRef<MmcMetaManager>;
} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_META_MANAGER_H
