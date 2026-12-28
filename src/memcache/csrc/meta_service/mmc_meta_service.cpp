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
#include "mmc_meta_service.h"
#include "common/mmc_functions.h"

#include <algorithm>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <utility>

#include "mmc_logger.h"
#include "mmc_version.h"
#include "mmc_ref.h"
#include "mmc_client_metric_store.h"
#include "mmc_meta_mgr_proxy.h"
#include "kv_event/mmc_kv_event_runtime.h"
#include "mmc_meta_backup_mgr_factory.h"
#include "mmc_meta_metric_manager.h"
#include "mmc_meta_net_server.h"
#include "mmc_config_const.h"
#include "mmc_rest_api_facade.h"
#include "mmc_smem_bm_helper.h"
#include "mmc_ptracer.h"
#include "mmc_session_affinity.h"
#include "spdlogger4c.h"
#include "spdlogger.h"

namespace ock {
namespace mmc {

// Thread-local randomness shuffles ranks within the target backend for node affinity.
thread_local std::mt19937 gExpandRanksRng(std::random_device{}());

namespace {

class SessionAffinityLogger : public AffinityLogger {
public:
    void LogError(const AffinityError &result) noexcept override
    {
        MMC_LOG_ERROR("Build Session affinity order failed, status:"
                      << static_cast<int>(result.status) << ", nodeCount:" << result.nodeCount
                      << ", backendIndex:" << result.backendIndex << ", sessionLength:" << result.sessionLength
                      << ", backendLength:" << result.backendLength << ".");
    }
};

std::string RanksToString(const std::vector<uint32_t> &ranks)
{
    std::string s = "[";
    for (size_t i = 0; i < ranks.size(); ++i) {
        if (i > 0) {
            s += ",";
        }
        s += std::to_string(ranks[i]);
    }
    s += "]";
    return s;
}

} // namespace

void MmcMetaService::StartPeriodicEviction()
{
    if (options_.evictCheckIntervalSeconds == 0) {
        MMC_LOG_INFO("Periodic eviction check disabled by config");
    } else {
        const uint32_t intervalSeconds = options_.evictCheckIntervalSeconds;
        const MmcMetaManagerPtr metaManagerPtr = metaMgrProxy_->GetMetaManager();
        const Result periodicEvictRet = RegisterPeriodicTask("evict_check", intervalSeconds, [this, metaManagerPtr]() {
            if (!periodicEvictActive_.load(std::memory_order_relaxed)) {
                return;
            }
            metaManagerPtr->ExpireSoftPins();
            metaManagerPtr->CheckAndEvict(MEDIA_NONE, 0);
            // After watermark eviction, asynchronously release cold LRU data adjacent to free spans for coalescing.
            // DefragEvict checks each rank and medium for multiple free spans with largest block below 1000 MB.
            metaManagerPtr->DefragEvict();
        });
        if (periodicEvictRet != MMC_OK) {
            MMC_LOG_ERROR("Failed to start periodic eviction check task, ret: " << periodicEvictRet);
        }
    }
}

Result MmcMetaService::StartConfigStore()
{
    NetEngineOptions configStoreOpt{};
    // Parse TCP and HTTP(S) here. MemFabric handles distributed backends such as etcd://.
    const std::string configStoreUrl(options_.configStoreURL);
    if (configStoreUrl.find("tcp://") == 0 || configStoreUrl.find("http://") == 0 ||
        configStoreUrl.find("https://") == 0) {
        NetEngineOptions::ExtractIpPortFromUrl(options_.configStoreURL, configStoreOpt);
    }
    smem::StoreFactory::SetTlsInfo(MmcSmemBmHelper::TransSmemTlsConfig(options_.configStoreTlsConfig));
    confStore_ =
        ock::smem::StoreFactory::CreateStoreByUrl(options_.configStoreURL, ock::smem::ConfigStoreModel::CSM_SERVER);
    MMC_VALIDATE_RETURN(confStore_ != nullptr, "Failed to start config store server", MMC_ERROR);

    // On an AccStoreServer heartbeat timeout, map the link to a rank with GetRankIdByLinkId
    // and call ClearResource to remove that rank from the cluster.
    confStore_->RegisterServerBrokenHandler([this](uint32_t linkId, ock::smem::StoreBackendPtr) {
        if (confStore_ == nullptr) {
            MMC_LOG_DEBUG("HeartBeat timeout after config store stopped, linkId=" << linkId);
            return MMC_OK;
        }
        uint32_t rankId = confStore_->GetRankIdByLinkId(linkId);
        if (rankId != UINT32_MAX) {
            MMC_LOG_WARN("HeartBeat timeout for rank=" << rankId << ", linkId=" << linkId << ", clearing resource");
            (void)ClearResource(rankId);
            // A dead control-plane rank can still have an established data link during a long pause.
            // Cleanup alone cannot notify the client, and non-etcd deployments lack leader change events.
            // Close the metadata link to trigger reconnection through the disconnect handler.
            // retryHandler_ replays BM registration. Idempotent Mount prevents double counting.
            MetaNetServerPtr netServer = metaNetServer_;
            if (netServer != nullptr) {
                Result releaseRet = netServer->ReleasePeer(rankId);
                if (releaseRet == MMC_NOT_INITIALIZED) {
                    MMC_LOG_INFO("Release meta link of rank=" << rankId << " is not supported by current libmf_smem");
                } else if (releaseRet != MMC_OK) {
                    MMC_LOG_WARN("Release meta link of rank=" << rankId << " failed, ret=" << releaseRet);
                }
            }
        } else {
            MMC_LOG_DEBUG("HeartBeat timeout for unknown linkId=" << linkId);
        }
        return MMC_OK;
    });
    MMC_LOG_TRACE("Config store server started, broken handler registered");
    return MMC_OK;
}

Result MmcMetaService::StartBackupManager()
{
    metaBackUpMgrPtr_ = MMCMetaBackUpMgrFactory::GetInstance();
    auto backupConf = MmcMakeRef<MMCMetaBackUpConfDefault>(metaNetServer_);
    MMC_ASSERT_LOG_AND_RETURN(backupConf.Get() != nullptr, "backupConf.Get() is nullptr", MMC_MALLOC_FAILED);
    MMC_ASSERT_LOG_AND_RETURN(metaBackUpMgrPtr_ != nullptr, "metaBackUpMgrPtr_ is nullptr", MMC_MALLOC_FAILED);
    backupConf->acquireReadLease = [this](const std::string &key, const MmcMemBlobDesc &source,
                                          BackupReadLease &lease) {
        return metaMgrProxy_->GetMetaManager()->AcquireBackupReadLease(key, source, lease);
    };
    backupConf->getSessionId = [this](const std::string &key, const MmcMemBlobDesc &source) {
        return metaMgrProxy_->GetMetaManager()->GetObjectSessionId(key, source);
    };
    metaMgrProxy_->GetMetaManager()->SetStorageAllocationPreparer(
        [this](std::vector<AllocOptions> &options) { PrepareBatchAllocationOptions(options, UINT32_MAX); });
    backupConf->releaseReadLease = [this](const BackupReadLease &lease) {
        metaMgrProxy_->GetMetaManager()->ReleaseBackupReadLease(lease);
    };
    // Start the backup channel by default for async flush and restoration.
    MMC_LOG_TRACE("Meta backup channel starting, ha=" << options_.haEnable
                                                      << ", async_flush_interval=" << options_.asyncFlushIntervalMs);
    backupConf->Setup(
        options_.asyncFlushIntervalMs, options_.asyncFlushBatchLimit,
        std::bind(&MmcMetaService::IsSsdAvailable, this, std::placeholders::_1),
        std::bind(&MmcMetaService::OnAsyncFlushComplete, this, std::placeholders::_1, std::placeholders::_2));
    MMCMetaBackUpConfPtr defaultPtr = Convert<MMCMetaBackUpConfDefault, MMCMetaBackUpConf>(backupConf);
    MMC_RETURN_ERROR(metaBackUpMgrPtr_->Start(defaultPtr), "metaBackUpMgr start failed");
    return MMC_OK;
}

Result MmcMetaService::StartMetaManager()
{
    constexpr int THREAD_COUNT_BASE = 4;
    metaNetServer_ = MmcMakeRef<MetaNetServer>(this, name_ + "_MetaServer").Get();
    MMC_ASSERT_LOG_AND_RETURN(metaNetServer_.Get() != nullptr, "metaNetServer_.Get() is nullptr",
                              MMC_NEW_OBJECT_FAILED);
    /* init engine options — saved for later use in HA mode */
    std::string url{options_.discoveryURL};
    NetEngineOptions::ExtractIpPortFromUrl(url, netOptions_);
    netOptions_.name = name_;
    netOptions_.threadCount = THREAD_COUNT_BASE;
    netOptions_.netPoolBase = static_cast<uint16_t>(options_.netPoolBase);
    netOptions_.rankId = 0;
    netOptions_.startListener = true;
    netOptions_.tlsOption = options_.accTlsConfig;
    netOptions_.logFunc = SPDLOG_LogMessage;
    netOptions_.logLevel = options_.logLevel;

    metaMgrProxy_ = MmcMakeRef<MmcMetaMgrProxy>(metaNetServer_).Get();
    MmcMetaExtConfig extConfig{};
    extConfig.kvEventConfig = MmcKvEventRuntime::BuildKvEventConfig(options_);
    extConfig.haEnable = options_.haEnable;
    extConfig.prefetchEnabled = options_.prefetchEnabled;
    extConfig.prefixEvictionEnabled = options_.prefixEvictionEnabled;
    extConfig.fifoEvictionEnabled = options_.fifoEvictionEnabled;
    extConfig.pendingWaitTimeoutMs = options_.pendingWaitTimeoutMs;
    MMC_RETURN_ERROR(
        metaMgrProxy_->Start(options_.leaseTtlMs, options_.evictThresholdHigh, options_.evictThresholdLow, extConfig,
                             options_.evictYieldInterval, options_.evictYieldDurationUs, options_.lruShardCount,
                             static_cast<MetaLruType>(options_.lruType),
                             options_.worldSize == 0 ? MMC_DEFAULT_META_RANK_CAPACITY : options_.worldSize),
        "Failed to start meta mgr proxy of meta service " << name_);
    MMC_RETURN_ERROR(metaMgrProxy_->UpdateDefragEvictThreshold(options_.defragEvictThreshold),
                     "Failed to apply defrag evict waste percent threshold of meta service " << name_);
    return MMC_OK;
}

static Result ValidateLruOptions(const mmc_meta_service_config_t &options)
{
    MMC_VALIDATE_RETURN(options.lruType == MMC_META_LRU_TYPE_LRU || options.lruType == MMC_META_LRU_TYPE_SHARDED_LRU ||
                            options.lruType == MMC_META_LRU_TYPE_TREE,
                        "invalid param, lruType must be lru, sharded_lru, or tree", MMC_INVALID_PARAM);
    if (options.lruType == MMC_META_LRU_TYPE_SHARDED_LRU || options.lruType == MMC_META_LRU_TYPE_TREE) {
        MMC_VALIDATE_RETURN(options.lruShardCount >= 1 && options.lruShardCount <= MMC_MAX_META_LRU_SHARD_COUNT &&
                                (options.lruShardCount & (options.lruShardCount - 1)) == 0,
                            "invalid param, lruShardCount must be a power of two in range [1, " +
                                std::to_string(MMC_MAX_META_LRU_SHARD_COUNT) + "]",
                            MMC_INVALID_PARAM);
    }
    MMC_VALIDATE_RETURN(options.lruType != MMC_META_LRU_TYPE_TREE ||
                            (!options.prefixEvictionEnabled && !options.fifoEvictionEnabled),
                        "invalid param, tree eviction cannot be combined with prefix_eviction or fifo_eviction",
                        MMC_INVALID_PARAM);
    return MMC_OK;
}

Result MmcMetaService::ApplyStartupOptions(const mmc_meta_service_config_t &options)
{
    options_ = options;
    const Result lruRet = ValidateLruOptions(options);
    if (lruRet != MMC_OK) {
        return lruRet;
    }
    MMC_VALIDATE_RETURN(options.evictThresholdHigh > options.evictThresholdLow,
                        "invalid param, evictThresholdHigh must large than evictThresholdLow", MMC_INVALID_PARAM);
    options_.netPoolBase = options.netPoolBase == 0 ? MMC_DEFAULT_META_NET_POOL_BASE : options.netPoolBase;
    MMC_VALIDATE_RETURN(options_.netPoolBase >= MIN_META_NET_POOL_BASE &&
                            options_.netPoolBase <= MAX_META_NET_POOL_BASE,
                        "invalid param, netPoolBase must be in range [" + std::to_string(MIN_META_NET_POOL_BASE) +
                            ", " + std::to_string(MAX_META_NET_POOL_BASE) + "]",
                        MMC_INVALID_PARAM);
    options_.leaseTtlMs = options.leaseTtlMs == 0 ? MMC_DATA_TTL_MS : options.leaseTtlMs;
    if (options_.defragEvictThreshold == 0) {
        options_.defragEvictThreshold = static_cast<uint16_t>(DEFRAG_EVICT_WASTE_PERCENT_THRESHOLD);
    }
    MMC_VALIDATE_RETURN(options_.defragEvictThreshold >= MIN_DEFRAG_EVICT_THRESHOLD &&
                            options_.defragEvictThreshold <= MAX_DEFRAG_EVICT_THRESHOLD,
                        "invalid param, defragEvictThreshold must be in range [" +
                            std::to_string(MIN_DEFRAG_EVICT_THRESHOLD) + ", " +
                            std::to_string(MAX_DEFRAG_EVICT_THRESHOLD) + "]",
                        MMC_INVALID_PARAM);
    MMC_VALIDATE_RETURN(options.asyncFlushIntervalMs >= MIN_FLUSH_INTERVAL_MS &&
                            options.asyncFlushIntervalMs <= MAX_FLUSH_INTERVAL_MS,
                        "invalid param, asyncFlushIntervalMs must be in range [" +
                            std::to_string(MIN_FLUSH_INTERVAL_MS) + ", " + std::to_string(MAX_FLUSH_INTERVAL_MS) + "]",
                        MMC_INVALID_PARAM);
    options_.asyncFlushIntervalMs = options.asyncFlushIntervalMs;
    MMC_VALIDATE_RETURN(options.asyncFlushBatchLimit >= MIN_FLUSH_BATCH_LIMIT &&
                            options.asyncFlushBatchLimit <= MAX_FLUSH_BATCH_LIMIT,
                        "invalid param, asyncFlushBatchLimit must be in range [" +
                            std::to_string(MIN_FLUSH_BATCH_LIMIT) + ", " + std::to_string(MAX_FLUSH_BATCH_LIMIT) + "]",
                        MMC_INVALID_PARAM);
    options_.asyncFlushBatchLimit = options.asyncFlushBatchLimit;
    MMC_VALIDATE_RETURN(options_.leaseTtlMs > 0, "invalid param, leaseTtlMs must be greater than 0", MMC_INVALID_PARAM);
    return MMC_OK;
}

Result MmcMetaService::Start(const mmc_meta_service_config_t &options)
{
    // Serialize with all of Stop so Start cannot rebuild members being torn down outside the gate.
    // Synchronous HA leader replay can enter OnBecomeStandby. Taking this lock there would deadlock.
    std::lock_guard<std::mutex> lifecycleGuard(lifecycleMutex_);
    std::unique_lock<std::mutex> lock(stateMutex_);
    if (started_) {
        MMC_LOG_TRACE("MetaService " << name_ << " already started");
        return MMC_OK;
    }

    MMC_LOG_TRACE("Starting MemCache MetaService " << name_ << ", " << LIB_VERSION);
    Result ret = ApplyStartupOptions(options);
    if (ret != MMC_OK) {
        return ret;
    }

    ret = StartMetaManager();
    if (ret != MMC_OK) {
        return ret;
    }

    ret = StartBackupManager();
    if (ret != MMC_OK) {
        return ret;
    }

    ret = StartConfigStore();
    if (ret != MMC_OK) {
        return ret;
    }

    // 注册回调可能同步重发 leader 状态并重新加锁，先解锁避免死锁。
    lock.unlock();
    RegisterHaLeaderCallback();
    lock.lock();

    // Runtime for kv_event is held by MmcMetaManager. Only configurations are passed down here
    periodicEvictActive_.store(!options.haEnable, std::memory_order_relaxed);

    if (!metaNetServerPending_) {
        MMC_RETURN_ERROR(StartMetaNetServer(), "Failed to start MetaNetServer in non-HA mode");
    }

    // Reset standby only outside HA. Non-HA receives no leader callbacks
    // so stale standby would reject BmRegister indefinitely. In HA, registration above may already
    // have replayed leader state synchronously. Overwriting that role could allow follower
    // registration until the next leader change.
    if (!metaNetServerPending_) {
        standby_.store(false, std::memory_order_release);
    }

    started_ = true;
    // Clear Stop's flag only after the full service and network restart.
    stopping_.store(false, std::memory_order_release);
    MMC_LOG_TRACE("Started MetaService (" << name_ << ") at " << options_.discoveryURL
                                          << ", metaNetServerPending=" << metaNetServerPending_);

    StartMetricsReportTask();
    StartPeriodicEviction();
    return MMC_OK;
}

Result MmcMetaService::ValidateBmRegisterState(uint32_t rank, const std::vector<uint16_t> &mediaType,
                                               const std::vector<uint64_t> &bm, const std::vector<uint64_t> &capacity,
                                               const StorageOptions &storageOptions, const std::string &nodeLabel) const
{
    if (!started_) {
        MMC_LOG_ERROR("MetaService (" << name_ << ") is not started");
        return MMC_NOT_STARTED;
    }
    // After network shutdown, in-flight BmRegister can arrive once reset releases its lock.
    // Block reconstruction on standby. Ranks can recover by rediscovering and registering with the leader.
    if (standby_.load(std::memory_order_acquire)) {
        MMC_LOG_ERROR("MetaService (" << name_ << ") is standby, reject BmRegister for rank=" << rank);
        return MMC_NOT_STARTED;
    }
    MMC_VALIDATE_RETURN(IsValidNodeLabel(nodeLabel), NODE_LABEL_REQUIREMENT, MMC_INVALID_PARAM);
    MMC_VALIDATE_RETURN(
        storageOptions.slot <= MAX_LOCAL_FILE_SLOT,
        "BmRegister invalid file slot, rank=" << rank << ", slot=" << static_cast<unsigned int>(storageOptions.slot),
        MMC_INVALID_PARAM);
    if (mediaType.size() != bm.size() || bm.size() != capacity.size()) {
        MMC_LOG_ERROR("size invalid, media size:" << mediaType.size() << ", bm size:" << bm.size()
                                                  << ", capacity size:" << capacity.size());
        return MMC_INVALID_PARAM;
    }
    return MMC_OK;
}

void MmcMetaService::BuildRegisterLocations(uint32_t rank, const std::vector<uint16_t> &mediaType,
                                            const std::vector<uint64_t> &bm, const std::vector<uint64_t> &capacity,
                                            std::vector<MmcLocation> &locs, std::vector<MmcLocalMemlInitInfo> &infos)
{
    const size_t typeNum = mediaType.size();
    for (size_t i = 0; i < typeNum; i++) {
        locs.emplace_back(rank, static_cast<MediaType>(mediaType[i]));
        MmcLocalMemlInitInfo locInfo{bm[i], capacity[i]};
        infos.emplace_back(locInfo);
    }
}

Result MmcMetaService::ValidateStorageModePrecheck(uint32_t rank, const StorageOptions &storageOptions)
{
    if (storageOptions.storageEnabled) {
        MMC_RETURN_ERROR(
            metaMgrProxy_->GetMetaManager()->ValidateSsdMetadataSeparation(storageOptions.ssdMetadataSeparated),
            "Storage metadata separation rejected, rank=" << rank
                                                          << ", separated=" << storageOptions.ssdMetadataSeparated);
    }
    return MMC_OK;
}

Result MmcMetaService::ValidateBmRegisterPayload(const std::vector<MmcLocation> &locs,
                                                 const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                                 uint32_t rank)
{
    if (locs.empty() && !blobList.empty()) {
        // Reject backup blobs without media to avoid orphan metadata. The network layer lacks this cross-check.
        MMC_LOG_ERROR("BmRegister rejected: empty mediaType with blobs, rank=" << rank
                                                                               << ", blobNum=" << blobList.size());
        return MMC_INVALID_PARAM;
    }
    return MMC_OK;
}

void MmcMetaService::RecordRankMediaTypes(uint32_t rank, const std::vector<uint16_t> &mediaType)
{
    std::lock_guard<std::mutex> book(rankBookMutex_);
    if (rankMediaTypeMap_.find(rank) == rankMediaTypeMap_.end()) {
        rankMediaTypeMap_.insert({rank, {}});
    }
    for (size_t i = 0; i < mediaType.size(); i++) {
        rankMediaTypeMap_[rank].insert(mediaType[i]);
    }
}

Result MmcMetaService::BmRegister(uint32_t rank, std::vector<uint16_t> mediaType, std::vector<uint64_t> bm,
                                  std::vector<uint64_t> capacity,
                                  std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                  const StorageOptions &storageOptions, const std::string &backendId,
                                  const std::string &nodeLabel, const std::string &role,
                                  const SessionRebuildHints &sessionIds)
{
    // Reject immediately during Stop to bound shutdown. ValidateBmRegisterState under the gate remains authoritative.
    if (stopping_.load(std::memory_order_acquire)) {
        MMC_LOG_WARN("MetaService (" << name_ << ") is stopping, reject BmRegister for rank=" << rank);
        return MMC_NOT_STARTED;
    }
    std::shared_lock<std::shared_mutex> gate(registrationGate_);
    bool enableMaxValueMode = false;
    {
        // Validate start, standby and options under lock because UpdateConfig can change options_ concurrently.
        std::lock_guard<std::mutex> guard(stateMutex_);
        MMC_RETURN_ERROR(ValidateBmRegisterState(rank, mediaType, bm, capacity, storageOptions, nodeLabel),
                         "BmRegister rejected");
        enableMaxValueMode = options_.enableMaxValueMode;
    }

    std::vector<MmcLocation> locs;
    std::vector<MmcLocalMemlInitInfo> infos;
    BuildRegisterLocations(rank, mediaType, bm, capacity, locs, infos);
    const size_t typeNum = mediaType.size();
    MMC_ASSERT_LOG_AND_RETURN(metaBackUpMgrPtr_ != nullptr, "metaBackUpMgrPtr_ is nullptr", MMC_MALLOC_FAILED);
    MMC_ASSERT_LOG_AND_RETURN(metaMgrProxy_ != nullptr, "metaMgrProxy_ is nullptr", MMC_MALLOC_FAILED);
    MMC_RETURN_ERROR(ValidateStorageModePrecheck(rank, storageOptions),
                     "BmRegister storage mode precheck, rank=" << rank);
    // Stripe by rank to serialize Mount and Clear during reconnects while allowing parallel registration across ranks.
    std::lock_guard<std::mutex> stripe(rankOpMutexes_[RankOpStripeIndex(rank)]);
    // Validate before Load consumes blobList to prevent partial backup state on rejection.
    MMC_RETURN_ERROR(ValidateBmRegisterPayload(locs, blobList, rank), "BmRegister payload rejected, rank=" << rank);
    MMC_RETURN_ERROR(metaBackUpMgrPtr_->Load(blobList), "Mount loc { " << rank << " } load backup failed");
    const auto mountResult =
        metaMgrProxy_->Mount(locs, infos, blobList, storageOptions, enableMaxValueMode, sessionIds);
    if (mountResult != MMC_OK) {
        RebuildSessionAffinityTopology();
        MMC_RETURN_ERROR(mountResult, "Mount loc { " << rank << " } failed");
    }
    metaBackUpMgrPtr_->ActivateRank(rank);
    MMC_LOG_TRACE("Mount loc {rank:" << rank << ", rebuild size:" << blobList.size() << ", mediaNum:" << typeNum
                                     << "} finish");
    // Union media after each successful mount so mid-rebuild disconnect cleanup covers allocator segments and metadata.
    RecordRankMediaTypes(rank, mediaType);

    // rank description is commonly tracked by MetaManager (node_label / backend_id / media / story).
    // Note that after Mount: should not leave a registry entry when Mount fails.
    (void)metaMgrProxy_->RegisterRank(rank, nodeLabel, backendId, mediaType, storageOptions.storageEnabled, role);

    RebuildSessionAffinityTopology();
    MMC_LOG_TRACE("BmRegister rank=" << rank << ", node_label=" << nodeLabel << ", backend_id=" << backendId
                                     << ", media_num=" << mediaType.size() << ", rebuild_blobs=" << blobList.size());
    return MMC_OK;
}

Result MmcMetaService::BmUnregister(uint32_t rank, uint16_t mediaType)
{
    // Check for Stop before deregistration to avoid bypassing an exclusive waiter.
    if (stopping_.load(std::memory_order_acquire)) {
        MMC_LOG_WARN("MetaService (" << name_ << ") is stopping, reject BmUnregister for rank=" << rank);
        return MMC_NOT_STARTED;
    }
    std::shared_lock<std::shared_mutex> gate(registrationGate_);
    {
        std::lock_guard<std::mutex> guard(stateMutex_);
        if (!started_) {
            MMC_LOG_ERROR("MetaService (" << name_ << ") is not started");
            return MMC_NOT_STARTED;
        }
    }
    std::lock_guard<std::mutex> stripe(rankOpMutexes_[RankOpStripeIndex(rank)]);
    // On voluntary deregistration, abort on DrainRank timeout. Disconnect cleanup instead continues.
    // Keep media mounted until backups drain and let the live client retry for integrity.
    if (!metaBackUpMgrPtr_->DrainRank(rank)) {
        MMC_LOG_WARN("Drain rank timeout, rank=" << rank);
        return MMC_TIMEOUT;
    }
    return BmUnregisterUnderRankStripe(rank, mediaType);
}

Result MmcMetaService::BmUnregisterUnderRankStripe(uint32_t rank, uint16_t mediaType, bool deadRank)
{
    // Caller already holds rankOpMutexes_[RankOpStripeIndex(rank)] and the shared registration gate.
    // Reuse them in ClearResource's media loop. Still take stateMutex_ and rankBookMutex_ internally.
    {
        std::lock_guard<std::mutex> guard(stateMutex_);
        if (!started_) {
            MMC_LOG_ERROR("MetaService (" << name_ << ") is not started");
            return MMC_NOT_STARTED;
        }
    }

    MmcLocation loc{rank, static_cast<MediaType>(mediaType)};
    const auto unmountResult = metaMgrProxy_->Unmount(loc, deadRank);
    if (unmountResult != MMC_OK) {
        RebuildSessionAffinityTopology();
        MMC_RETURN_ERROR(unmountResult, "Unmount loc { " << rank << ", " << mediaType << " } failed");
    }
    MMC_LOG_DEBUG("Unmount loc: " << loc << " finish");
    {
        std::lock_guard<std::mutex> book(rankBookMutex_);
        if (rankMediaTypeMap_.find(rank) != rankMediaTypeMap_.end() &&
            rankMediaTypeMap_[rank].find(mediaType) != rankMediaTypeMap_[rank].end()) {
            rankMediaTypeMap_[rank].erase(mediaType);
        }
        if (rankMediaTypeMap_.find(rank) != rankMediaTypeMap_.end() && rankMediaTypeMap_[rank].empty()) {
            rankMediaTypeMap_.erase(rank);
        }
    }
    // Rank is not a cluster after all media has been removed: clean MetaManager registry
    EraseRankRegistryIfEmpty(rank);
    RebuildSessionAffinityTopology();
    return MMC_OK;
}

void MmcMetaService::EraseRankRegistryIfEmpty(uint32_t rank)
{
    std::lock_guard<std::mutex> book(rankBookMutex_);
    auto it = rankMediaTypeMap_.find(rank);
    if (it == rankMediaTypeMap_.end()) {
        // Not in Map: Probably repeat paths, directly assure cleanness
        if (metaMgrProxy_ != nullptr) {
            (void)metaMgrProxy_->UnregisterRank(rank);
        }
        return;
    }
    if (!it->second.empty()) {
        return;
    }
    // 0G pure client rank: no Unmount opportunity, only clear here
    rankMediaTypeMap_.erase(it);
    if (metaMgrProxy_ != nullptr) {
        (void)metaMgrProxy_->UnregisterRank(rank);
    }
}

Result MmcMetaService::ClearResource(uint32_t rank)
{
    // Check for Stop before cleanup to avoid starving exclusive waiters during disconnect storms.
    if (stopping_.load(std::memory_order_acquire)) {
        MMC_LOG_WARN("MetaService (" << name_ << ") is stopping, reject ClearResource for rank=" << rank);
        return MMC_NOT_STARTED;
    }
    // Share the gate and serialize with BmRegister on this rank to avoid deleting recovered SSD metadata.
    std::shared_lock<std::shared_mutex> gate(registrationGate_);
    {
        std::lock_guard<std::mutex> guard(stateMutex_);
        if (!started_) {
            MMC_LOG_ERROR("MetaService (" << name_ << ") is not started.");
            return MMC_NOT_STARTED;
        }
    }
    std::lock_guard<std::mutex> stripe(rankOpMutexes_[RankOpStripeIndex(rank)]);
    if (!metaBackUpMgrPtr_->DrainRank(rank)) {
        // Continue cleanup after timeout. ForceUnmount discards in-flight backups on dead ranks.
        // A single timeout must not strand disconnected resources and stale metadata across remount.
        MMC_LOG_WARN("Drain rank timeout, rank=" << rank << ", continue cleanup");
    }
    std::unordered_set<uint16_t> mediaTypes;
    {
        std::lock_guard<std::mutex> book(rankBookMutex_);
        auto it = rankMediaTypeMap_.find(rank);
        if (it == rankMediaTypeMap_.end()) {
            MMC_LOG_DEBUG("Rank " << rank << " has no registered media types.");
        } else {
            mediaTypes = it->second;
        }
    }

    // SSD 数据由 UBS IO 管理，未注册为 allocator segment；断链时需单独清理容器中的 SSD blob。
    // This must be done before the Media anti-registration: Unmount removes the rank storage record when it succeeds.
    // 若放在之后，CleanSsdBlobs 里的 IsSsdAvailable 恒为 false，SSD blob 元数据将永久残留。
    if (metaMgrProxy_ != nullptr) {
        Result ret = metaMgrProxy_->CleanSsdBlobs(rank, true);
        if (ret != MMC_OK) {
            MMC_LOG_WARN("Clean SSD blobs failed for rank=" << rank << ", ret=" << ret);
        }
    }

    for (const auto &mediaType : mediaTypes) {
        MMC_LOG_TRACE("Clear resource {rank, mediaType} -> { " << rank << ", " << mediaType << " }");
        (void)BmUnregisterUnderRankStripe(rank, mediaType, true);
    }
    // 0G pure client rank no Unmount, registry cleanup here
    EraseRankRegistryIfEmpty(rank);
    // 断链后客户端已不在，清除其上报的指标，ssd_used 等聚合立即归零，不再保留旧值
    MmcClientMetricStore::GetInstance().Remove(rank);
    MMC_LOG_TRACE("Remove client metrics for rank=" << rank);
    return MMC_OK;
}

void MmcMetaService::CollectResetRanks(std::vector<uint32_t> &ranks)
{
    // Reset the union of the manager registry, updated on each BmRegister even mid-rebuild,
    // and rankMediaTypeMap_, updated on each successful Mount to cover registry write failures.
    // Using the service map alone previously missed ranks demoted during rebuild.
    if (metaMgrProxy_ != nullptr) {
        (void)metaMgrProxy_->GetRegisteredRanks(ranks);
    }
    for (const auto &entry : rankMediaTypeMap_) {
        if (std::find(ranks.begin(), ranks.end(), entry.first) == ranks.end()) {
            ranks.push_back(entry.first);
        }
    }
}

Result MmcMetaService::EraseContainerForReset()
{
    // Drop all container blob references as for dead ranks.
    // Skip per-key FinalizeBlobs, backup removal and KV events. The publisher is off on standby.
    // On failure abort reset and keep allocators. ForceUnmount with partial cleanup leaves dangling blobs.
    // Retry on the next demotion or Stop to preserve correctness.
    if (metaMgrProxy_ == nullptr) {
        MMC_LOG_ERROR("ClearAllResources: metaMgrProxy_ is nullptr, abort reset");
        return MMC_NOT_INITIALIZED;
    }
    const Result eraseRet = metaMgrProxy_->EraseAllForReset();
    if (eraseRet != MMC_OK) {
        MMC_LOG_ERROR("EraseAllForReset failed, ret=" << eraseRet << ", abort reset and keep allocators");
        return eraseRet;
    }
    return MMC_OK;
}

void MmcMetaService::UnmountAllForReset(const std::vector<uint32_t> &ranks)
{
    // Stop, ForceUnmount and deregister storage per location, destroying O(ranks × media) trees.
    // With container and reverse index empty, dead-rank removal in Unmount takes O(1).
    // Union registry media, including ranks mid-rebuild, with the service media table.
    for (uint32_t rank : ranks) {
        std::vector<uint16_t> mediaTypes;
        (void)metaMgrProxy_->GetRegisteredMediaTypes(rank, mediaTypes);
        auto it = rankMediaTypeMap_.find(rank);
        if (it != rankMediaTypeMap_.end()) {
            for (const uint16_t mediaType : it->second) {
                if (std::find(mediaTypes.begin(), mediaTypes.end(), mediaType) == mediaTypes.end()) {
                    mediaTypes.push_back(mediaType);
                }
            }
        }
        for (const uint16_t mediaType : mediaTypes) {
            MmcLocation loc{rank, static_cast<MediaType>(mediaType)};
            const Result ret = metaMgrProxy_->Unmount(loc, true);
            if (ret != MMC_OK) {
                MMC_LOG_WARN("Reset unmount allocator failed, loc=" << loc << ", ret=" << ret);
            }
        }
    }

    // Clear service and manager records and metrics in bulk.
    for (uint32_t rank : ranks) {
        (void)metaMgrProxy_->UnregisterRank(rank);
        MmcClientMetricStore::GetInstance().Remove(rank);
    }
}

Result MmcMetaService::ClearAllResources()
{
    // During demotion or shutdown, take the exclusive gate and wait for registrations and cleanup before reset.
    std::unique_lock<std::shared_mutex> gate(registrationGate_);
    {
        std::lock_guard<std::mutex> guard(stateMutex_);
        if (!started_) {
            MMC_LOG_ERROR("MetaService (" << name_ << ") is not started.");
            return MMC_NOT_STARTED;
        }
    }

    // OnBecomeStandby must first disable KV events with SetPublishActive(false)
    // because full invalidation emits no cleared event.
    // Fast full reset on demotion uses one EraseAll pass parallel across shards, then allocator cleanup by location.
    // The old serial path ran CleanSsdBlobs per rank and drained indexes via RemoveBlobs per medium,
    // visiting all blobs and paying per-key FinalizeBlobs and event costs.
    // Invalidate the whole database in one pass without individual finalization.
    // Ranks replay BmRegister on the new leader. This node also rebuilds fully if promoted again.

    // 1. Collect ranks from the registry and service media table.
    std::vector<uint32_t> ranks;
    CollectResetRanks(ranks);

    // 2. Mark backups draining and clear pending queues in O(ranks) without waiting.
    //    Reset discards in-flight results. Completion callbacks keep shared_ptr ownership for safety.
    //    ForceUnmount drops outstanding state and draining stops Add and Remove from queuing new backups.
    if (metaBackUpMgrPtr_ == nullptr) {
        MMC_LOG_ERROR("ClearAllResources: metaBackUpMgrPtr_ is nullptr, abort reset");
        return MMC_NOT_INITIALIZED;
    }
    metaBackUpMgrPtr_->MarkRanksDraining(ranks);

    // 3. Invalidate the container and retain allocators on failure.
    MMC_RETURN_ERROR(EraseContainerForReset(), "EraseAllForReset failed, abort reset and keep allocators");

    // 4. Finish allocators per location and clear registrations and metrics in bulk.
    UnmountAllForReset(ranks);
    rankMediaTypeMap_.clear();
    // Publish empty session topology for readers between promotion and the first registration.
    // Avoid stale pre-demotion ranks, consistent with Stop clearing and BmUnregister rebuilding snapshots.
    RebuildSessionAffinityTopology();

    MMC_LOG_INFO("ClearAllResources fast reset cleared " << ranks.size() << " ranks");
    return MMC_OK;
}

void MmcMetaService::SetPublishActive(bool active)
{
    std::lock_guard<std::mutex> guard(stateMutex_);
    if (metaMgrProxy_ != nullptr) {
        metaMgrProxy_->SetKvEventPublishActive(active);
    }
}

void MmcMetaService::SetPeriodicEvictActive(bool active)
{
    periodicEvictActive_.store(active, std::memory_order_relaxed);
}

Result MmcMetaService::UpdateConfig(const mmc_meta_service_config_t &options)
{
    std::lock_guard<std::mutex> guard(stateMutex_);
    if (!started_) {
        MMC_LOG_WARN("MmcMetaService not started, cannot update config");
        return MMC_NOT_STARTED;
    }
    if (options.evictThresholdHigh <= options.evictThresholdLow) {
        MMC_LOG_ERROR("invalid evict thresholds, high=" << options.evictThresholdHigh
                                                        << ", low=" << options.evictThresholdLow
                                                        << ", high must be greater than low");
        return MMC_INVALID_PARAM;
    }
    const uint64_t newLeaseTtlMs = options.leaseTtlMs == 0 ? MMC_DATA_TTL_MS : options.leaseTtlMs;
    if (newLeaseTtlMs == 0) {
        MMC_LOG_ERROR("invalid leaseTtlMs, must be greater than 0, got " << options.leaseTtlMs);
        return MMC_INVALID_PARAM;
    }

    if (metaMgrProxy_ == nullptr) {
        MMC_LOG_WARN("Meta mgr proxy not initialized, cannot update config");
        return MMC_NOT_INITIALIZED;
    }
    Result ret = metaMgrProxy_->UpdateMetaConfig(newLeaseTtlMs, options.evictThresholdHigh, options.evictThresholdLow);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Failed to update meta manager config, ret=" << ret);
        return ret;
    }
    options_ = options;
    options_.leaseTtlMs = newLeaseTtlMs;
    MMC_LOG_TRACE("Meta service config hot-reloaded, leaseTtlMs="
                  << options_.leaseTtlMs << ", evictThresholdHigh=" << options_.evictThresholdHigh
                  << ", evictThresholdLow=" << options_.evictThresholdLow);
    return MMC_OK;
}

Result MmcMetaService::UpdateDefragEvictThreshold(uint16_t defragEvictThreshold)
{
    std::lock_guard<std::mutex> guard(stateMutex_);
    if (!started_) {
        MMC_LOG_WARN("MmcMetaService not started, cannot update defrag evict waste percent threshold");
        return MMC_NOT_STARTED;
    }
    if (metaMgrProxy_ == nullptr) {
        MMC_LOG_WARN("Meta mgr proxy not initialized, cannot update defrag evict waste percent threshold");
        return MMC_NOT_INITIALIZED;
    }
    Result ret = metaMgrProxy_->UpdateDefragEvictThreshold(defragEvictThreshold);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Failed to update defrag evict waste percent threshold, ret=" << ret);
        return ret;
    }
    options_.defragEvictThreshold = defragEvictThreshold;
    MMC_LOG_TRACE("Meta service defrag evict waste percent threshold hot-reloaded to "
                  << options_.defragEvictThreshold);
    return MMC_OK;
}

void MmcMetaService::Stop()
{
    // Serialize with Start. Acquire lifecycleMutex_ before all other locks here.
    std::lock_guard<std::mutex> lifecycleGuard(lifecycleMutex_);
    // Set before requesting exclusive access so new readers cannot starve Stop. Start resets the flag.
    stopping_.store(true, std::memory_order_release);
    // Wait for in-flight registration and cleanup under the exclusive gate. Only change state before releasing it.
    // Set started_=false before joining so workers exit without deadlocking on the same lock.
    {
        std::unique_lock<std::shared_mutex> gate(registrationGate_);
        std::lock_guard<std::mutex> guard(stateMutex_);
        if (!started_) {
            MMC_LOG_WARN("MmcMetaService has not been started");
            return;
        }
        periodicEvictActive_.store(false, std::memory_order_relaxed);
        UnregisterPeriodicTask("evict_check");
        UnregisterPeriodicTask("metrics_report");
        started_ = false;
        std::atomic_store_explicit(&sessionAffinityTopology_, SessionAffinityTopologyPtr{}, std::memory_order_release);
        // Reset runtime state to prevent stale standby across Stop and Start on the same object.
        standby_.store(false, std::memory_order_release);
    }
    // With started_=false release the gate before joining. Disconnect workers need shared access in
    // ClearResource. Unregister the broken-link handler to avoid shutdown contention and callback crashes.
    if (confStore_ != nullptr) {
        confStore_->RegisterServerBrokenHandler(nullptr);
    }
    // Stop the network layer andjoin is on the way to workker: HandleAlloc / HandleXxx may still have a nudity pointer returned by FindLocList.
    // The MetaMgrProxy::Stop-> MmcMetaManager::Stop index must be emptied after they exit, otherwise UAF will be.
    if (metaNetServer_ != nullptr) {
        metaNetServer_->Stop();
    }
    // Backup and manager (manager stop internal meeting blibIndex_.Clar()) is no longer available.
    metaBackUpMgrPtr_->Stop();
    metaMgrProxy_->Stop();
    confStore_ = nullptr;
    {
        std::lock_guard<std::mutex> guard(metadataMutex_);
        metadata_.clear();
    }
    ock::smem::StoreFactory::DestroyStore(options_.configStoreURL);
    MMC_LOG_TRACE("Stop MmcMetaServiceDefault (" << name_ << ") at " << options_.discoveryURL);
}

void MmcMetaService::PrepareAllocationOptions(AllocOptions &options, uint32_t callerRank)
{
    if (!options.sessionId_.empty()) {
        options.preparationResult_ = ExpandSessionAffinityRanks(options);
        return;
    }
    const uint32_t strategy = Options().allocStrategy;
    if (strategy == ALLOC_ARRANGE || strategy == ALLOC_LOCAL_FIRST) {
        options.flags_ = (options.flags_ & ~0xFFU) | strategy;
    }
    if ((options.flags_ & 0xFFU) == ALLOC_LOCAL_FIRST) {
        metaMgrProxy_->ExpandLocalFirstRanks(options, callerRank);
    }
}

void MmcMetaService::PrepareBatchAllocationOptions(std::vector<AllocOptions> &options, uint32_t callerRank)
{
    // All Session groups in this batch use one snapshot; grouped options remain owned by the request.
    const auto topology = std::atomic_load_explicit(&sessionAffinityTopology_, std::memory_order_acquire);
    if (topology == nullptr || topology->defaultMedia >= MEDIA_SSD) {
        MMC_LOG_ERROR("Session topology is unavailable or has no memory media.");
        for (auto &option : options) {
            if (option.sessionId_.empty()) {
                PrepareAllocationOptions(option, callerRank);
            } else {
                option.preparationResult_ = MMC_INVALID_PARAM;
            }
        }
        return;
    }

    SessionAffinityBatchGroups groups;
    GroupBatchAllocationOptions(options, callerRank, topology->defaultMedia, groups);
    for (uint16_t media = MEDIA_HBM; media < MEDIA_SSD; ++media) {
        PrepareSessionAffinityGroups(groups[media], topology->media[media], media);
    }
}

// Group requests by medium and session.
void MmcMetaService::GroupBatchAllocationOptions(std::vector<AllocOptions> &options, uint32_t callerRank,
                                                 uint16_t defaultMedia, SessionAffinityBatchGroups &groups)
{
    for (auto &option : options) {
        if (option.sessionId_.empty()) {
            PrepareAllocationOptions(option, callerRank);
        } else {
            const uint16_t media = option.mediaType_ >= MEDIA_SSD ? defaultMedia : option.mediaType_;
            groups[media][option.sessionId_].push_back(&option);
        }
    }
}

void MmcMetaService::PrepareSessionAffinityGroups(const SessionAffinityMediaGroups &groups,
                                                  const SessionAffinityMediaTopology &nodes, uint16_t media)
{
    for (const auto &group : groups) {
        std::vector<NodeScore> order;
        const auto result = BuildSessionAffinityOrder(group.first, nodes, order);
        for (auto *option : group.second) {
            option->preparationResult_ = result;
            if (result == MMC_OK) {
                FillSessionAffinityOptions(*option, nodes, order, media);
            }
        }
    }
}

void MmcMetaService::GroupSessionAffinityRanks(const std::vector<MmcLocation> &locations,
                                               std::map<std::string, std::vector<uint32_t>> &nodeRanks)
{
    for (const auto &location : locations) {
        const auto backendId = metaMgrProxy_->GetMetaManager()->GetBackendId(location.rank_);
        if (!backendId.empty()) {
            nodeRanks[backendId].push_back(location.rank_);
        }
    }
}

bool MmcMetaService::BuildSessionAffinityMediaTopology(uint16_t media, SessionAffinityMediaTopology &nodes)
{
    const auto locations = metaMgrProxy_->GetMetaManager()->GetSessionAllocationLocations(media);
    std::map<std::string, std::vector<uint32_t>> nodeRanks;
    GroupSessionAffinityRanks(locations, nodeRanks);
    nodes.backendIds.reserve(nodeRanks.size());
    nodes.ranks.reserve(nodeRanks.size());
    for (auto &node : nodeRanks) {
        nodes.backendIds.push_back(node.first);
        nodes.rankCount += node.second.size();
        nodes.ranks.push_back(std::move(node.second));
    }
    return !locations.empty();
}

std::shared_ptr<MmcMetaService::SessionAffinityTopology> MmcMetaService::BuildSessionAffinityTopology()
{
    auto topology = std::make_shared<SessionAffinityTopology>();
    for (uint16_t media = MEDIA_HBM; media < MEDIA_SSD; ++media) {
        const bool hasMedia = BuildSessionAffinityMediaTopology(media, topology->media[media]);
        if (hasMedia && topology->defaultMedia == MEDIA_NONE) {
            topology->defaultMedia = media;
        }
    }
    return topology;
}

void MmcMetaService::LogSessionAffinityTopology(const SessionAffinityTopology &topology) const
{
    for (uint16_t media = MEDIA_HBM; media < MEDIA_SSD; ++media) {
        const auto &nodes = topology.media[media];
        MMC_LOG_DEBUG("Session topology published, media:" << static_cast<MediaType>(media)
                                                           << ", backendCount:" << nodes.backendIds.size()
                                                           << ", rankCount:" << nodes.rankCount << ".");
        for (size_t index = 0; index < nodes.backendIds.size(); ++index) {
            MMC_LOG_DEBUG("Session topology mapping, media:" << static_cast<MediaType>(media)
                                                             << ", backendId:" << nodes.backendIds[index]
                                                             << ", ranks:" << RanksToString(nodes.ranks[index]) << ".");
        }
    }
}

void MmcMetaService::RebuildSessionAffinityTopology()
{
    // Writers share the registration gate. Concurrent snapshot, build and publish sequences could lose updates.
    // Serialize this section for eventual consistency. It only reads manager state, preserving lock order.
    std::lock_guard<std::mutex> topologyGuard(topologyMutex_);
    SessionAffinityTopologyPtr topology;
    try {
        topology = BuildSessionAffinityTopology();
        std::atomic_store_explicit(&sessionAffinityTopology_, topology, std::memory_order_release);
    } catch (const std::bad_alloc &) {
        std::atomic_store_explicit(&sessionAffinityTopology_, SessionAffinityTopologyPtr{}, std::memory_order_release);
        MMC_LOG_ERROR("Build Session topology failed, ret:" << MMC_MALLOC_FAILED << ".");
        return;
    }
    LogSessionAffinityTopology(*topology);
}

Result MmcMetaService::ExpandSessionAffinityRanks(AllocOptions &options)
{
    const auto topology = std::atomic_load_explicit(&sessionAffinityTopology_, std::memory_order_acquire);
    if (topology == nullptr || topology->defaultMedia >= MEDIA_SSD) {
        MMC_LOG_ERROR("Session topology is unavailable or has no memory media.");
        return MMC_INVALID_PARAM;
    }
    const uint16_t media = options.mediaType_ >= MEDIA_SSD ? topology->defaultMedia : options.mediaType_;
    return BuildSessionAffinityOptions(options, topology->media[media], media);
}

Result MmcMetaService::BuildSessionAffinityOrder(const std::string &sessionId,
                                                 const SessionAffinityMediaTopology &nodes,
                                                 std::vector<NodeScore> &order)
{
    AffinityRequest request{sessionId, nodes.backendIds};
    SessionAffinityLogger logger;
    const auto status = BuildAffinityOrder(request, order, logger);
    if (status != AffinityStatus::Ok) {
        return status == AffinityStatus::ResourceExhausted ? MMC_MALLOC_FAILED : MMC_INVALID_PARAM;
    }
    return MMC_OK;
}

Result MmcMetaService::BuildSessionAffinityOptions(AllocOptions &options, const SessionAffinityMediaTopology &nodes,
                                                   uint16_t media)
{
    std::vector<NodeScore> order;
    const auto result = BuildSessionAffinityOrder(options.sessionId_, nodes, order);
    if (result != MMC_OK) {
        return result;
    }
    FillSessionAffinityOptions(options, nodes, order, media);
    return MMC_OK;
}

void MmcMetaService::FillSessionAffinityOptions(AllocOptions &options, const SessionAffinityMediaTopology &nodes,
                                                const std::vector<NodeScore> &order, uint16_t media)
{
    options.preferredRank_.clear();
    options.preferredRank_.reserve(nodes.rankCount);
    options.sessionNodeEnds_.clear();
    options.sessionNodeEnds_.reserve(order.size());
    options.mediaType_ = media;
    options.flags_ = (options.flags_ & ~0xFFU) | ALLOC_SESSION_AFFINITY;
    for (const auto &node : order) {
        const auto &ranks = nodes.ranks[node.backendIndex];
        const auto offset = static_cast<std::vector<uint32_t>::difference_type>(options.preferredRank_.size());
        options.preferredRank_.insert(options.preferredRank_.end(), ranks.begin(), ranks.end());
        if (offset == 0) {
            std::shuffle(options.preferredRank_.begin() + offset, options.preferredRank_.end(), gExpandRanksRng);
        }
        options.sessionNodeEnds_.push_back(options.preferredRank_.size());
    }
}

void MmcMetaService::StartMetricsReportTask()
{
    if (options_.metricsReportIntervalSeconds == 0) {
        MMC_LOG_INFO("Metrics report task disabled by config");
        return;
    }
    const uint32_t intervalSeconds = options_.metricsReportIntervalSeconds;
    const Result ret = RegisterPeriodicTask("metrics_report", intervalSeconds, [this]() {
        if (metaMgrProxy_ == nullptr) {
            MMC_LOG_WARN("Skip metrics report task because metaMgrProxy is null");
            return;
        }
        MmcRestApiFacade facade(this, metaMgrProxy_);
        std::string metricsSummary;
        if (facade.BuildMetricsSummary(true, metricsSummary) == MMC_OK) {
            MMC_AUDIT_LOG("Metrics summary: " + metricsSummary);
        } else {
            MMC_LOG_WARN("Unable to build periodic metrics summary");
        }
    });
    if (ret != MMC_OK) {
        MMC_LOG_ERROR("Failed to start metrics report task");
    }
}

bool MmcMetaService::IsSsdAvailable(uint32_t rank) const
{
    return metaMgrProxy_.Get() != nullptr && metaMgrProxy_->GetMetaManager().Get() != nullptr &&
           metaMgrProxy_->GetMetaManager()->IsSsdAvailable(rank);
}

void MmcMetaService::OnAsyncFlushComplete(uint32_t rank,
                                          const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobs)
{
    auto &metricMgr = MmcMetaMetricManager::GetInstance();
    if (metaMgrProxy_.Get() != nullptr && metaMgrProxy_->GetMetaManager().Get() != nullptr) {
        auto metaManager = metaMgrProxy_->GetMetaManager();
        const bool metadataSeparated = metaManager->IsSsdMetadataSeparated();
        for (const auto &[key, desc] : blobs) {
            if (!metadataSeparated) {
                metaManager->AddSsdBlob(key, desc);
            }
            metricMgr.IncrementAsyncFlushBlobAdded(rank, desc.size_);
        }
    }
}

Result MmcMetaService::GetMetadata(const std::string &key, std::string &value, int64_t timeoutMs)
{
    std::lock_guard<std::mutex> guard(metadataMutex_);
    auto it = metadata_.find(key);
    if (it == metadata_.end()) {
        return ock::smem::StoreErrorCode::NOT_EXIST;
    } else {
        value = it->second;
        return ock::smem::StoreErrorCode::SUCCESS;
    }
}

Result MmcMetaService::PutMetadata(const std::string &key, const std::string &value)
{
    std::lock_guard<std::mutex> guard(metadataMutex_);
    metadata_[key] = value;
    return ock::smem::StoreErrorCode::SUCCESS;
}

Result MmcMetaService::DeleteMetadata(const std::string &key)
{
    std::lock_guard<std::mutex> guard(metadataMutex_);
    auto it = metadata_.find(key);
    if (it == metadata_.end()) {
        return ock::smem::StoreErrorCode::NOT_EXIST;
    } else {
        metadata_.erase(it);
        return ock::smem::StoreErrorCode::SUCCESS;
    }
}

void MmcMetaService::RegisterHaLeaderCallback()
{
    // etcd:// 模式下 confStore_ 本身就是 HaConfigStore，直接做顶层转换，
    // 而非 GetCoreStore()（其返回底层 TcpConfigStore，用于 join/leave 路径）。
    auto *haStore = dynamic_cast<ock::smem::HaConfigStore *>(confStore_.Get());
    if (haStore == nullptr) {
        MMC_LOG_TRACE("ConfigStore is not HaConfigStore, HA leader callback not registered");
        return;
    }

    metaNetServerPending_ = true;
    haStore->RegisterLeaderChangeCallback([this](const ock::smem::HaConfigStore::LeaderAddresses &addrs) {
        if (addrs.isLeader) {
            metaServiceAddr_ = addrs.metaServiceAddr;
            (void)OnBecomeLeader();
        } else {
            OnBecomeStandby();
        }
    });
    MMC_LOG_TRACE("Registered HA leader change callback on HaConfigStore");
}

Result MmcMetaService::StartMetaNetServer()
{
    if (metaNetServer_ == nullptr) {
        MMC_LOG_ERROR("metaNetServer_ is nullptr, cannot start MetaNetServer");
        return MMC_NOT_INITIALIZED;
    }

    if (!metaServiceAddr_.empty()) {
        auto ret = NetEngineOptions::ExtractIpPortFromUrl("tcp://" + metaServiceAddr_, netOptions_);
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("Failed to extract ip and port from metaServiceAddr "
                          << metaServiceAddr_ << ", fallback would bind " << netOptions_.ip << ":" << netOptions_.port);
            return ret;
        }
        MMC_LOG_TRACE("Starting MetaNetServer on dynamically assigned address: " << metaServiceAddr_);
    }

    MMC_LOG_INFO("MetaNetServer binding on " << netOptions_.ip << ":" << netOptions_.port);
    return metaNetServer_->Start(netOptions_);
}

void MmcMetaService::StopMetaNetServer()
{
    if (metaNetServer_ != nullptr) {
        metaNetServer_->Stop();
    }
}

Result MmcMetaService::OnBecomeLeader()
{
    MMC_LOG_TRACE("HaConfigStore elected as leader, starting MetaNetServer and enabling KvEvents");
    const Result startRet = StartMetaNetServer();
    if (startRet != MMC_OK) {
        // Stay on standby and reject registration until networking is ready. Correlate with BmRegister rejection logs.
        // Promotion retries only on the next leader change. Even transient port or resource conflicts
        // may need operator intervention using the logged error code.
        MMC_LOG_ERROR("Failed to start MetaNetServer after becoming leader, ret=" << startRet);
        return MMC_ERROR;
    }
    SetPublishActive(true);
    SetPeriodicEvictActive(true);
    // Leave standby only after network startup succeeds. Reject registration until successful promotion.
    standby_.store(false, std::memory_order_release);
    MMC_LOG_TRACE("MetaService leader ready, MetaNetServer listening on "
                  << netOptions_.ip << ":" << netOptions_.port << ", discoveryURL: " << options_.discoveryURL);
    return MMC_OK;
}

void MmcMetaService::OnBecomeStandby()
{
    MMC_LOG_TRACE("HaConfigStore became standby/follower, stopping MetaNetServer and disabling KvEvents");
    standby_.store(true, std::memory_order_release);
    SetPeriodicEvictActive(false);
    SetPublishActive(false);
    StopMetaNetServer();
    (void)ClearAllResources();
}

} // namespace mmc
} // namespace ock
