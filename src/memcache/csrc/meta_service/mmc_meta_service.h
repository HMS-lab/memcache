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

    // 注册一个内存贡献节点（LocalService/BM）：将其提供的各介质内存池（bm）纳入集群可分配空间，
    // 并登记 rank -> backendId 关联，供节点亲和分配（local_first）识别写者/内存节点拓扑。
    // 参数说明：
    //   rank          该 LocalService 进程的全局 rank id（内存提供者身份）
    //   mediaType     各内存池介质类型（HBM/DDR/SSD...），与 bm/capacity 一一对应
    //   bm            各介质内存池起始地址（base mem），长度与 mediaType 一致
    //   capacity      各介质内存池容量，长度与 mediaType 一致
    //   blobList      已存在的内存块列表（注册时随附，供元数据恢复）
    //   storageOptions 是否启用 SSD 存储池及其元数据分离模式
    //   backendId     节点的 backendId，通常取节点连接 IP/域名；理想情况下同机器的多个
    //                 LocalService share 同一 backendId。用途：1) 节点亲和分配按 backendId 维度
    //                 选择目标；2) kvevent key存入删除事件/广播。
    //   role          节点角色："writer"（写者，如 P，会有数据写入）/ "memory"（纯内存提供者，如 D，
    //                 只贡献内存不参与写入）。节点亲和分配时，写者的分布表按角色构建，
    //                 让写者均匀地把数据分流到内存节点上。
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

    const MmcMetaMgrProxyPtr &GetMetaMgrProxy() const;

    bool IsConfigStoreReady() const;

    Result GetMetadata(const std::string &key, std::string &value, int64_t timeoutMs = 0);

    Result PutMetadata(const std::string &key, const std::string &value);

    Result DeleteMetadata(const std::string &key);

    // kv_event 开关：HA 切主/切备时由本对象转发给 MetaManager（standby 期间不广播）
    void SetPublishActive(bool active);
    void SetPeriodicEvictActive(bool active);

    // HA 升降主回调（etcd HaConfigStore leader 变更触发）。
    // OnBecomeLeader 返回 MMC_ERROR 表示 net server 启动失败：保持 standby 拒绝注册；
    // 无自动重试，仅在下一次 leader 变更回调时才会再次尝试晋升。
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
    // BmRegister 前置校验：启动/降备守卫与参数合法性（不含锁，由调用方持锁后调用）
    Result ValidateBmRegisterState(uint32_t rank, const std::vector<uint16_t> &mediaType,
                                   const std::vector<uint64_t> &bm, const std::vector<uint64_t> &capacity,
                                   const StorageOptions &storageOptions, const std::string &nodeLabel) const;
    // 逐介质卸载复用（BmUnregister 收尾与 ClearResource 的断链清理循环）；deadRank=true 时走 ForceUnmount 丢弃语义
    // 契约：调用方必须已持有该 rank 的条带锁与共享注册闸门，本函数不重取
    Result BmUnregisterUnderRankStripe(uint32_t rank, uint16_t mediaType, bool deadRank = false);
    // rank 已无任何介质时清掉 MetaManager 里的 rank registry（含 0G 纯 client rank）
    void EraseRankRegistryIfEmpty(uint32_t rank);
    void BuildRegisterLocations(uint32_t rank, const std::vector<uint16_t> &mediaType, const std::vector<uint64_t> &bm,
                                const std::vector<uint64_t> &capacity, std::vector<MmcLocation> &locs,
                                std::vector<MmcLocalMemlInitInfo> &infos);
    Result ValidateStorageModePrecheck(uint32_t rank, const StorageOptions &storageOptions);
    Result ValidateBmRegisterPayload(const std::vector<MmcLocation> &locs,
                                     const std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList,
                                     uint32_t rank);
    void RecordRankMediaTypes(uint32_t rank, const std::vector<uint16_t> &mediaType);

    // 同一 rank 的注册/清理互斥的条带索引：定长条带规避 rank 复用带来的锁生命周期问题
    static size_t RankOpStripeIndex(uint32_t rank)
    {
        return static_cast<size_t>(rank) % kRankOpMutexCount;
    }

    // 整库重置：收集 registry ∪ 服务侧介质表的 rank 范围（覆盖重建中途的 rank）
    void CollectResetRanks(std::vector<uint32_t> &ranks);
    // 整库重置：容器 EraseAllForReset（失败即中止重置并保留 allocator）
    Result EraseContainerForReset();
    // 整库重置：逐 rank 介质 Unmount 收尾 + registry/指标清空（rankMediaTypeMap_ 由调用方清理）
    void UnmountAllForReset(const std::vector<uint32_t> &ranks);

private:
    // ===== 锁层级（自上而下获取，禁止反向）=====
    //  lifecycleMutex_      仅 Start/Stop 顶层入口持有，全程不释放
    //   └─ registrationGate_（写=Stop/ClearAllResources；读=BmRegister/BmUnregister/ClearResource）
    //        └─ rankOpMutexes_ 条带（同 rank 注册/清理串行）
    //             ├─ stateMutex_（叶子：started_/options_ 生命周期状态）
    //             ├─ rankBookMutex_（叶子：rankMediaTypeMap_ 登记簿；可回调 manager，无反向回调）
    //             └─ topologyMutex_（叶子：会话拓扑发布串行化）
    //  metadataMutex_       独立子系统（metadata_ 键值表），不与注册链路嵌套
    // manager 侧另有 rankRegistryMutex_ 等，由 MmcMetaManager 自管理、不回调 service
    MetaNetServerPtr metaNetServer_;
    MmcMetaMgrProxyPtr metaMgrProxy_;
    MMCMetaBackUpMgrPtr metaBackUpMgrPtr_;

    // 注册生命周期闸门：注册/注销/清理持共享锁（跨 rank 并行），Stop/整库清理持独占锁（teardown 屏障）
    std::shared_mutex registrationGate_;
    // 条带数对齐 world_size 上限 1024（ock.mmc.local_service.world_size，默认 256）：1024 卡内各 rank 独占条带
    // 零串行，超出按取模退化仅偶发串行（2 的幂，取模编译为掩码；数组约 40KB）
    static constexpr size_t kRankOpMutexCount = 1024;
    std::array<std::mutex, kRankOpMutexCount> rankOpMutexes_{};
    std::mutex stateMutex_;
    std::mutex metadataMutex_;
    std::mutex rankBookMutex_;
    // 生命周期互斥：仅 Start/Stop 顶层入口全程持有；HA 回调路径（OnBecomeStandby）不得获取
    std::mutex lifecycleMutex_;
    // 会话亲和拓扑「快照→构建→发布」互斥：注册闸门对写者只是共享锁，多写者并发发布会丢失变更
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
    // etcd HA 降备标志：OnBecomeStandby 置位、OnBecomeLeader 成功后清零，
    // 用于拒绝降备期间在途的 BmRegister 在本节点重建资源
    std::atomic<bool> standby_{false};
    // 停机标志：Stop 取独占闸门前置位、Start 完整重启后复位，入口无锁预检据此即刻返回
    // MMC_NOT_STARTED；避免注册流量在 shared_mutex 读者优先调度下饿死独占等待（与 standby_ 互补）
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
