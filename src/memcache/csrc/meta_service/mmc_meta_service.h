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
#ifndef MEM_FABRIC_MMC_META_SERVICE_DEFAULT_H
#define MEM_FABRIC_MMC_META_SERVICE_DEFAULT_H

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mmc_def.h"
#include "mmc_global_allocator.h"
#include "mmc_session_affinity.h"
#include "mmc_meta_net_server.h"
#include "mmc_meta_mgr_proxy.h"
#include "mmc_periodic_task.h"
#include "smem_config_store_api.h"

namespace ock {
namespace mmc {
class MmcMetaService : public MmcReferable {
    friend class SessionAffinityMetaTest;

public:
    explicit MmcMetaService(const std::string &name) : name_(name), options_{} {}

    Result Start(const mmc_meta_service_config_t &options);

    // Hot-reload meta service tunables (lease TTL, evict thresholds, rewarm watermark, prefetch)
    // without restart. Validates and pushes to MmcMetaMgrProxy; options_ is updated only on success.
    Result UpdateConfig(const mmc_meta_service_config_t &options);

    // Hot-reload the defrag eviction waste percent threshold independently of the evict watermarks.
    Result UpdateDefragEvictThreshold(uint16_t defragEvictThreshold);

    void Stop();

    // Register a memory-contributing node (LocalService/BM): add its per-medium pools (bm) to cluster allocatable
    // space,
    // and record rank -> backendId for local_first node-affinity allocation to identify writer/memory topology.
    // Parameters:
    // rank          Global rank ID of this LocalService process (memory-provider identity).
    // mediaType     Pool media types (HBM/DDR/SSD...), corresponding one-to-one with bm/capacity.
    // bm            Base addresses of the memory pools; same length as mediaType.
    // capacity      Pool capacities; same length as mediaType.
    // blobList      Existing blocks supplied at registration for metadata recovery.
    // storageOptions Whether to enable the SSD storage pool and separate its metadata.
    // backendId     Node backendId, usually connection IP/domain. Ideally, LocalServices on the same machine
    // share one backendId. Used for 1) target selection at backendId granularity in node-affinity allocation;
    //               2) kvevent key storage/deletion events and broadcasts.
    // role          Node role: "writer" (for example, P, writes data) / "memory" (for example, D,
    //               contributes memory without writing). Node-affinity distribution tables are built by role
    //               to distribute writers' data evenly to memory nodes.
    Result BmRegister(uint32_t rank, std::vector<uint16_t> mediaType, std::vector<uint64_t> bm,
                      std::vector<uint64_t> capacity, std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                      const StorageOptions &storageOptions = {}, const std::string &backendId = "",
                      const std::string &nodeLabel = "", const std::string &role = "",
                      const SessionRebuildHints &sessionIds = {});

    Result BmUnregister(uint32_t rank, uint16_t mediaType);

    Result ClearResource(uint32_t rank);

    Result ClearAllResources();

    const std::string &Name() const;

    const mmc_meta_service_config_t &Options() const;
    uint16_t GetTcpWorkerCount() const
    {
        return netOptions_.threadCount;
    }

    const MmcMetaMgrProxyPtr &GetMetaMgrProxy() const;

    bool IsConfigStoreReady() const;

    Result GetMetadata(const std::string &key, std::string &value, int64_t timeoutMs = 0);

    Result PutMetadata(const std::string &key, const std::string &value);

    Result DeleteMetadata(const std::string &key);

    // kv_event switch: forward this object to MetaManager when HA cuts/ presets (not broadcast during standby)
    void SetPublishActive(bool active);
    void SetPeriodicEvictActive(bool active);

    // HA promotion and demotion callbacks triggered by etcd HaConfigStore leader changes.
    // MMC_ERROR from OnBecomeLeader means network startup failed. Remain on standby and reject registration.
    // Only the next leader change callback retries promotion.
    Result OnBecomeLeader();
    void OnBecomeStandby();

    void PrepareAllocationOptions(AllocOptions &options, uint32_t callerRank);
    void PrepareBatchAllocationOptions(std::vector<AllocOptions> &options, uint32_t callerRank);

private:
    Result ApplyStartupOptions(const mmc_meta_service_config_t &options);
    Result StartMetaManager();
    Result StartBackupManager();
    Result StartConfigStore();
    void StartPeriodicEviction();

    struct SessionAffinityMediaTopology {
        std::vector<std::string> backendIds;
        std::vector<std::vector<uint32_t>> ranks;
        size_t rankCount{0};
    };

    struct SessionAffinityTopology {
        std::array<SessionAffinityMediaTopology, MEDIA_SSD> media;
        uint16_t defaultMedia{MEDIA_NONE};
    };

    using SessionAffinityTopologyPtr = std::shared_ptr<const SessionAffinityTopology>;
    using SessionAffinityMediaGroups = std::unordered_map<std::string, std::vector<AllocOptions *>>; // key: session ID
    using SessionAffinityBatchGroups = std::array<SessionAffinityMediaGroups, MEDIA_SSD>;

    Result ExpandSessionAffinityRanks(AllocOptions &options);
    void GroupBatchAllocationOptions(std::vector<AllocOptions> &options, uint32_t callerRank, uint16_t defaultMedia,
                                     SessionAffinityBatchGroups &groups);
    void PrepareSessionAffinityGroups(const SessionAffinityMediaGroups &groups,
                                      const SessionAffinityMediaTopology &nodes, uint16_t media);
    Result BuildSessionAffinityOrder(const std::string &sessionId, const SessionAffinityMediaTopology &nodes,
                                     std::vector<NodeScore> &order);
    Result BuildSessionAffinityOptions(AllocOptions &options, const SessionAffinityMediaTopology &nodes,
                                       uint16_t media);
    void FillSessionAffinityOptions(AllocOptions &options, const SessionAffinityMediaTopology &nodes,
                                    const std::vector<NodeScore> &order, uint16_t media);
    void GroupSessionAffinityRanks(const std::vector<MmcLocation> &locations,
                                   std::map<std::string, std::vector<uint32_t>> &nodeRanks);
    bool BuildSessionAffinityMediaTopology(uint16_t media, SessionAffinityMediaTopology &nodes);
    std::shared_ptr<SessionAffinityTopology> BuildSessionAffinityTopology();
    void LogSessionAffinityTopology(const SessionAffinityTopology &topology) const;
    void RebuildSessionAffinityTopology();
    void RegisterHaLeaderCallback();
    Result StartMetaNetServer();
    void StopMetaNetServer();
    // Validate started, standby and parameters for BmRegister under caller-held locks.
    Result ValidateBmRegisterState(uint32_t rank, const std::vector<uint16_t> &mediaType,
                                   const std::vector<uint64_t> &bm, const std::vector<uint64_t> &capacity,
                                   const StorageOptions &storageOptions, const std::string &nodeLabel) const;
    // Per-medium cleanup for BmUnregister and ClearResource. Dead ranks discard state via ForceUnmount.
    // Caller holds the rank stripe and shared registration gate. Do not reacquire them.
    Result BmUnregisterUnderRankStripe(uint32_t rank, uint16_t mediaType, bool deadRank = false);
    // Rank clears out when no medium is available MetaManager runk registry (including 0G pureclint rank)
    void EraseRankRegistryIfEmpty(uint32_t rank);
    void BuildRegisterLocations(uint32_t rank, const std::vector<uint16_t> &mediaType, const std::vector<uint64_t> &bm,
                                const std::vector<uint64_t> &capacity, std::vector<MmcLocation> &locs,
                                std::vector<MmcLocalMemlInitInfo> &infos);
    Result ValidateStorageModePrecheck(uint32_t rank, const StorageOptions &storageOptions);
    Result ValidateBmRegisterPayload(const std::vector<MmcLocation> &locs,
                                     const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                     uint32_t rank);
    void RecordRankMediaTypes(uint32_t rank, const std::vector<uint16_t> &mediaType);

    // Fixed stripe indexes serialize registration and cleanup per rank across rank reuse.
    static size_t RankOpStripeIndex(uint32_t rank)
    {
        return static_cast<size_t>(rank) % kRankOpMutexCount;
    }

    // Collect reset ranks from registry and service media, including ranks mid-rebuild.
    void CollectResetRanks(std::vector<uint32_t> &ranks);
    // Abort reset on EraseAllForReset failure and retain allocators.
    Result EraseContainerForReset();
    // Unmount per rank and medium, clear registry and metrics. Caller clears rankMediaTypeMap_.
    void UnmountAllForReset(const std::vector<uint32_t> &ranks);

private:
    // Lock order is top to bottom only.
    //  lifecycleMutex_      Held throughout top-level Start and Stop only
    //   └─ registrationGate_ (write for Stop/ClearAllResources, read for BmRegister/BmUnregister/ClearResource)
    //        └─ rankOpMutexes_ stripe serializing registration and cleanup for one rank
    //             ├─ stateMutex_ (leaf protecting started_ and options_)
    //             ├─ rankBookMutex_ (leaf for rankMediaTypeMap_, can call manager without callbacks)
    //             └─ topologyMutex_ (leaf serializing session topology publication)
    //  metadataMutex_       Independent metadata_ map, never nested with registration locks
    // MmcMetaManager manages rankRegistryMutex_ and other locks without service callbacks.
    MetaNetServerPtr metaNetServer_;
    MmcMetaMgrProxyPtr metaMgrProxy_;
    MMCMetaBackUpMgrPtr metaBackUpMgrPtr_;

    // Share the gate across ranks for registration, deregistration and cleanup. Stop and full reset take it exclusively.
    std::shared_mutex registrationGate_;
    // Use 1024 stripes matching maximum ock.mmc.local_service.world_size (default 256). Each rank has its own stripe
    // within that range. Higher ranks occasionally collide by modulo, a power-of-two mask. Array size is about 40 KB.
    static constexpr size_t kRankOpMutexCount = 1024;
    std::array<std::mutex, kRankOpMutexCount> rankOpMutexes_{};
    std::mutex stateMutex_;
    std::mutex metadataMutex_;
    std::mutex rankBookMutex_;
    // Hold only throughout top-level Start and Stop. HA callbacks such as OnBecomeStandby must avoid it.
    std::mutex lifecycleMutex_;
    // Serialize session topology snapshot, build and publication because concurrent writers share the gate.
    std::mutex topologyMutex_;

    bool started_ = false;
    bool metaNetServerPending_{false};
    std::string metaServiceAddr_;
    std::string name_;
    mmc_meta_service_config_t options_;
    NetEngineOptions netOptions_;
    std::unordered_map<uint32_t, std::unordered_set<uint16_t>> rankMediaTypeMap_;
    SessionAffinityTopologyPtr sessionAffinityTopology_; // backendId → ranks
    std::unordered_map<std::string, std::string> metadata_;
    ock::smem::StorePtr confStore_ = nullptr;
    std::atomic<bool> periodicEvictActive_{false};
    // OnBecomeStandby sets this etcd HA flag and successful OnBecomeLeader clears it.
    // Reject in-flight BmRegister attempts to reconstruct resources during demotion.
    std::atomic<bool> standby_{false};
    // Set before Stop takes exclusive access and reset after full Start. A lock-free precheck returns
    // MMC_NOT_STARTED promptly to prevent reader preference starving shutdown. Complements standby_.
    std::atomic<bool> stopping_{false};
    void StartMetricsReportTask();
    bool IsSsdAvailable(uint32_t rank) const;
    void OnAsyncFlushComplete(uint32_t rank, const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobs);
};
inline const std::string &MmcMetaService::Name() const
{
    return name_;
}

inline const mmc_meta_service_config_t &MmcMetaService::Options() const
{
    return options_;
}

inline const MmcMetaMgrProxyPtr &MmcMetaService::GetMetaMgrProxy() const
{
    return metaMgrProxy_;
}

inline bool MmcMetaService::IsConfigStoreReady() const
{
    return confStore_ != nullptr;
}

using MmcMetaServiceDefaultPtr = MmcRef<MmcMetaService>;
} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_META_SERVICE_DEFAULT_H
