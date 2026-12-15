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

// 节点亲和分配：目标 backendId 内部打乱 ranks 的随机源；thread_local 保证线程内可重入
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
            // 碎片整理式异步淘汰：水位淘汰后释放与空闲地址段相邻的 LRU 冷数据，合并出更大的连续空闲块，缓解内存碎片
            // DefragEvict 内部逐 (rank, media) 判断：仅多段空闲且最大连续空闲块不足 1000MB（存在碎片）时才释放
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
    // etcd:// 等分布式后端由 MF 侧解析，此处仅解析 tcp/http/https。
    const std::string configStoreUrl(options_.configStoreURL);
    if (configStoreUrl.find("tcp://") == 0 || configStoreUrl.find("http://") == 0 ||
        configStoreUrl.find("https://") == 0) {
        NetEngineOptions::ExtractIpPortFromUrl(options_.configStoreURL, configStoreOpt);
    }
    smem::StoreFactory::SetTlsInfo(MmcSmemBmHelper::TransSmemTlsConfig(options_.configStoreTlsConfig));
    confStore_ =
        ock::smem::StoreFactory::CreateStoreByUrl(options_.configStoreURL, ock::smem::ConfigStoreModel::CSM_SERVER);
    MMC_VALIDATE_RETURN(confStore_ != nullptr, "Failed to start config store server", MMC_ERROR);

    // 注册心跳超时回调：mf 的 AccStoreServer 检测到 rank 心跳超时后，
    // 通过 GetRankIdByLinkId 映射到 rankId，触发 ClearResource 踢出集群
    confStore_->RegisterServerBrokenHandler([this](uint32_t linkId, ock::smem::StoreBackendPtr) {
        if (confStore_ == nullptr) {
            MMC_LOG_DEBUG("HeartBeat timeout after config store stopped, linkId=" << linkId);
            return MMC_OK;
        }
        uint32_t rankId = confStore_->GetRankIdByLinkId(linkId);
        if (rankId != UINT32_MAX) {
            MMC_LOG_WARN("HeartBeat timeout for rank=" << rankId << ", linkId=" << linkId << ", clearing resource");
            (void)ClearResource(rankId);
            // 配置面已判定该 rank 失效，但数据面链路可能仍是 ESTABLISHED（假死/长 GC 等）。
            // 只清资源不够：客户端感知不到自己已被摘除，非 etcd 模式也没有 leader-change
            // 通知可依赖，因此这里主动断开该 rank 的 meta 链路，让其断链回调触发重连，
            // 并由 retryHandler_ 重放 BM 注册（Mount 幂等，不会重复计量）。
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
    // backup 通道默认启动，服务于异步刷盘和 Rewarm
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
    MMC_VALIDATE_RETURN(options.lruType == MMC_META_LRU_TYPE_LRU || options.lruType == MMC_META_LRU_TYPE_SHARDED_LRU,
                        "invalid param, lruType must be lru or sharded_lru", MMC_INVALID_PARAM);
    if (options.lruType == MMC_META_LRU_TYPE_SHARDED_LRU) {
        MMC_VALIDATE_RETURN(options.lruShardCount >= 1 && options.lruShardCount <= MMC_MAX_META_LRU_SHARD_COUNT &&
                                (options.lruShardCount & (options.lruShardCount - 1)) == 0,
                            "invalid param, lruShardCount must be a power of two in range [1, " +
                                std::to_string(MMC_MAX_META_LRU_SHARD_COUNT) + "]",
                            MMC_INVALID_PARAM);
    }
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
    // 生命周期互斥：与 Stop 全程串行，防止 Start 重建与 Stop 在闸门外的 teardown 并发操作同一批成员
    // （HA 回调的同步 leader 重发路径会进入 OnBecomeStandby，该路径不取本锁，否则与本等待互锁）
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

    // kv_event 的 runtime 由 MmcMetaManager 持有，这里只把配置传下去
    periodicEvictActive_.store(!options.haEnable, std::memory_order_relaxed);

    if (!metaNetServerPending_) {
        MMC_RETURN_ERROR(StartMetaNetServer(), "Failed to start MetaNetServer in non-HA mode");
    }

    // 生命周期复位仅限非 HA 模式：standby 是运行态标志，非 HA 永远不会再收到 leader
    // 回调，残留 true 会让 BmRegister 永久被拒。HA 模式下上面的注册回调可能已同步
    // 重发 leader 状态，此处不得覆盖回调设定的初始角色，否则 follower 窗口期会
    // 误放行 BmRegister，直到下一次 leader 变更才被纠正。
    if (!metaNetServerPending_) {
        standby_.store(false, std::memory_order_release);
    }

    started_ = true;
    // 配对复位 Stop 置位的停止标志：服务完整重启（含网络层）后才放行新注册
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
    // 降备守卫：net server 已停后，在途的 BmRegister 会在整库重置释放锁后到达，
    // 若放行将在降备节点上重建资源；rank 重新发现 leader 后到新节点注册即可恢复。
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
        // mediaType 为空却携带备份 blobList：重建只会插入无法按介质清理的孤儿元数据（网络层无交叉校验）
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
    // Stop 有界返回的无锁预检：置位后新注册即刻返回，闸门内的 ValidateBmRegisterState 仍是权威校验
    if (stopping_.load(std::memory_order_acquire)) {
        MMC_LOG_WARN("MetaService (" << name_ << ") is stopping, reject BmRegister for rank=" << rank);
        return MMC_NOT_STARTED;
    }
    std::shared_lock<std::shared_mutex> gate(registrationGate_);
    bool enableMaxValueMode = false;
    {
        // 入口校验（含降备守卫）复用 ValidateBmRegisterState：started_ 读取需持锁，且 UpdateConfig 并发改写 options_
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
    // 同 rank 条带锁：重连风暴/断链清理下同一 rank 的 Mount 与 Clear 不交错；各 rank 注册可并行
    std::lock_guard<std::mutex> stripe(rankOpMutexes_[RankOpStripeIndex(rank)]);
    // 入参校验先于一切副作用：Load 会消费/搬运 blobList，校验放在其后会先产生半套备份状态才被拒绝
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
    // 每批成功 Mount 后登记介质（幂等并集）：中途断链时漏登介质无法逐项清理，会连坐泄漏 allocator 段与 key 元数据
    RecordRankMediaTypes(rank, mediaType);

    // rank 描述统一由 MetaManager 追踪（node_label / backend_id / 介质 / storage）。
    // 注意放在 Mount 之后：Mount 失败时不应该留下 registry 条目。
    (void)metaMgrProxy_->RegisterRank(rank, nodeLabel, backendId, mediaType, storageOptions.storageEnabled, role);

    RebuildSessionAffinityTopology();
    MMC_LOG_TRACE("BmRegister rank=" << rank << ", node_label=" << nodeLabel << ", backend_id=" << backendId
                                     << ", media_num=" << mediaType.size() << ", rebuild_blobs=" << blobList.size());
    return MMC_OK;
}

Result MmcMetaService::BmUnregister(uint32_t rank, uint16_t mediaType)
{
    // Stop 有界返回预检（同 BmRegister 入口）：注销流量不参与对独占等待者的插队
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
    // 存活客户端主动注销：DrainRank 超时即放弃（与断链清理 ClearResource 的"超时继续"刻意不同）——
    // 主动下线是优雅路径，备份未排空前不卸载介质，交由客户端重试保证备份完整性。
    if (!metaBackUpMgrPtr_->DrainRank(rank)) {
        MMC_LOG_WARN("Drain rank timeout, rank=" << rank);
        return MMC_TIMEOUT;
    }
    return BmUnregisterUnderRankStripe(rank, mediaType);
}

Result MmcMetaService::BmUnregisterUnderRankStripe(uint32_t rank, uint16_t mediaType, bool deadRank)
{
    // 契约：调用方必须已持有该 rank 的条带锁（rankOpMutexes_[RankOpStripeIndex(rank)]）与共享注册闸门，
    // 本函数不重取，故可在 ClearResource 的逐介质循环内复用；内部仍自查 stateMutex_ 与 rankBookMutex_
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
    // 介质全部摘除后，rank 已不属于集群：清掉 MetaManager 里的 registry
    EraseRankRegistryIfEmpty(rank);
    RebuildSessionAffinityTopology();
    return MMC_OK;
}

void MmcMetaService::EraseRankRegistryIfEmpty(uint32_t rank)
{
    std::lock_guard<std::mutex> book(rankBookMutex_);
    auto it = rankMediaTypeMap_.find(rank);
    if (it == rankMediaTypeMap_.end()) {
        // 已不在本 map：可能是重复路径，直接保证 registry 干净
        if (metaMgrProxy_ != nullptr) {
            (void)metaMgrProxy_->UnregisterRank(rank);
        }
        return;
    }
    if (!it->second.empty()) {
        return;
    }
    // 0G 纯 client rank：没有任何 Unmount 机会，只能在这里清
    rankMediaTypeMap_.erase(it);
    if (metaMgrProxy_ != nullptr) {
        (void)metaMgrProxy_->UnregisterRank(rank);
    }
}

Result MmcMetaService::ClearResource(uint32_t rank)
{
    // Stop 有界返回预检（同 BmRegister 入口）：断链风暴下的清理流量不参与对独占等待者的插队
    if (stopping_.load(std::memory_order_acquire)) {
        MMC_LOG_WARN("MetaService (" << name_ << ") is stopping, reject ClearResource for rank=" << rank);
        return MMC_NOT_STARTED;
    }
    // 共享闸门 + 同 rank 条带锁：清理与该 rank 重连恢复的 BmRegister 串行，避免误清其 SSD 元数据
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
        // 超时不再放弃清理：死 rank 的在途备份随 ForceUnmount 一并丢弃，继续清理，
        // 避免断链资源因一次排空超时整体滞留（复活重挂时还要绕开旧元数据）。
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
    // 必须在下面的 media 反注册之前执行：Unmount 成功时会移除 rank 的存储记录，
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
    // 0G 纯 client rank 没有 Unmount 机会，这里补一次 registry 清理
    EraseRankRegistryIfEmpty(rank);
    // 断链后客户端已不在，清除其上报的指标，ssd_used 等聚合立即归零，不再保留旧值
    MmcClientMetricStore::GetInstance().Remove(rank);
    MMC_LOG_TRACE("Remove client metrics for rank=" << rank);
    return MMC_OK;
}

void MmcMetaService::CollectResetRanks(std::vector<uint32_t> &ranks)
{
    // 重置范围取 manager registry（每批 BmRegister 都登记，覆盖重建中途的 rank）
    // ∪ 服务侧 rankMediaTypeMap_（每批成功 Mount 后登记，兜底 registry 写入失败的场景），
    // 替代原先仅按 rankMediaTypeMap_ 取范围导致重建中途降备漏清的缺陷。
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
    // 容器整库作废：blob 引用随清空直接丢弃（同 dead-rank 丢弃语义），
    // 跳过逐 key 的 FinalizeBlobs 归还、备份摘除与 kv 事件（降备后 publisher 已关闭）。
    // 失败即中止重置并保留 allocator：半清空容器 + ForceUnmount 会产生悬垂 blob，
    // 留待下次降备/Stop 重试，宁可慢不能错。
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
    // allocator 逐 loc 收尾：Stop + ForceUnmount + storage 登记摘除，O(rank×介质) 树销毁。
    // 容器与反向索引已整体清空，Unmount 的 dead-rank 摘除在此退化为 O(1)。
    // 范围按 registry 的介质表展开（重建中途的 rank 也覆盖），并与服务侧介质表取并集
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

    // 服务/manager 登记与指标批量清空
    for (uint32_t rank : ranks) {
        (void)metaMgrProxy_->UnregisterRank(rank);
        MmcClientMetricStore::GetInstance().Remove(rank);
    }
}

Result MmcMetaService::ClearAllResources()
{
    // 独占闸门：切备/停机路径，等待全部在途注册/清理返回后整体清理，避免边清边注册
    std::unique_lock<std::shared_mutex> gate(registrationGate_);
    {
        std::lock_guard<std::mutex> guard(stateMutex_);
        if (!started_) {
            MMC_LOG_ERROR("MetaService (" << name_ << ") is not started.");
            return MMC_NOT_STARTED;
        }
    }

    // 前置条件：调用方（OnBecomeStandby）须已 SetPublishActive(false) 关闭 kv 事件，
    // 否则整库作废不会发布 cleared 事件。
    // 降备/整库作废快速路径：容器单遍 EraseAll（shard 间并行）+ allocator 逐 loc 收尾，
    // 替代原先逐 rank 串行的清理路径（CleanSsdBlobs + 逐介质 RemoveBlobs 的索引 drain）：
    // 全库累计仍要遍历一遍所有 blob，并逐 key 付出 FinalizeBlobs 空间归还与 kv 事件开销；
    // 本路径整库单遍作废，逐 key 收尾全跳过。旧状态无保存价值：
    // 恢复由新 leader 接管（rank 重放 BmRegister），本节点重晋升时同样走全量重建。

    // ① 收集重置范围（registry ∪ 服务侧介质表）
    std::vector<uint32_t> ranks;
    CollectResetRanks(ranks);

    // ② 备份通道仅标记：批量 draining + 清空待发送队列（O(ranks)，无等待）——
    //    重置语义下在途备份无消费者，等待其完成没有意义（在途 RPC 完成回调持 shared_ptr 无 UAF），
    //    ForceUnmount 整体丢弃兜底；标记即可挡住新备份入队（Add/Remove 对 draining rank 短路）
    if (metaBackUpMgrPtr_ == nullptr) {
        MMC_LOG_ERROR("ClearAllResources: metaBackUpMgrPtr_ is nullptr, abort reset");
        return MMC_NOT_INITIALIZED;
    }
    metaBackUpMgrPtr_->MarkRanksDraining(ranks);

    // ③ 容器整库作废（失败即中止，保留 allocator）
    MMC_RETURN_ERROR(EraseContainerForReset(), "EraseAllForReset failed, abort reset and keep allocators");

    // ④ allocator 逐 loc 收尾 + 登记与指标批量清空
    UnmountAllForReset(ranks);
    rankMediaTypeMap_.clear();
    // 重发空会话亲和拓扑：升主后到首个 rank 重新注册前，分配侧仍会读取拓扑快照，
    // 不重发会读到降备前的脏 rank 拓扑（Stop() 置空、BmUnregister 重建为同源语义）。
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
    // 生命周期互斥：与 Start 全程串行（lifecycleMutex_ 先于本函数所有锁）
    std::lock_guard<std::mutex> lifecycleGuard(lifecycleMutex_);
    // Stop 有界返回：置位早于独占闸门获取，使新请求不再插队；Start 复位
    stopping_.store(true, std::memory_order_release);
    // 持闸门阶段：独占等待全部在途注册/清理返回后仅做状态翻转并释放闸门。必须在 join 之前置
    // started_=false，使 worker 早退，避免持锁等待 join 而 worker 反等同一把锁的死锁。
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
        // 运行态标志复位：避免同对象 Stop 后再次 Start 时残留上次降备状态
        standby_.store(false, std::memory_order_release);
    }
    // 闸门已释放且 started_=false 已生效：含 join 的停止不得再持独占闸门——net worker 处理断链时要在
    // ClearResource 等共享闸门，持有独占闸门即永久挂死；反注册 broken handler 避免停机期间抢闸门与回调崩溃
    if (confStore_ != nullptr) {
        confStore_->RegisterServerBrokenHandler(nullptr);
    }
    // 先停网络层并 join 在途 worker：HandleAlloc/HandleXxx 可能仍持有 FindLocList 返回的裸指针，
    // 必须等它们退出后再让 MetaMgrProxy::Stop -> MmcMetaManager::Stop 清空索引，否则会 UAF。
    if (metaNetServer_ != nullptr) {
        metaNetServer_->Stop();
    }
    // 网络层已无在途请求，再停备份与管理器（manager Stop 内部会 blobIndex_.Clear()）。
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

// 按介质、session对请求进行分类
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
    // 注册闸门对写者只是共享锁，多写者并发「读快照 → 构建拓扑 → 原子发布」会丢失变更（lost update）。
    // 本锁串行化该临界区（最终一致）；内部只读 manager 侧状态，无锁序风险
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
        // 保持 standby 拒绝注册（网络面未就绪），排障时该 ERROR 与 BmRegister 的拒绝日志对应。
        // 无自动重试：仅下一次 leader 变更回调会再次尝试晋升；端口/资源瞬时占用等
        // 可自愈故障需运维依据本条含错误码的日志介入。
        MMC_LOG_ERROR("Failed to start MetaNetServer after becoming leader, ret=" << startRet);
        return MMC_ERROR;
    }
    SetPublishActive(true);
    SetPeriodicEvictActive(true);
    // 网络面就绪后才解除降备：启动失败时保持 standby，拒绝注册直到下次成功升主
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
