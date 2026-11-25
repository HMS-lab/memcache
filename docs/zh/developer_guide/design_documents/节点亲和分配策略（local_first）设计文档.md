# 节点亲和分配策略（local\_first）设计文档

**作者 (Authors):** @huawei\_zixiqu
**创建日期 (Created):** 2026-10-08
**更新日期 (Updated):** 2026-11-09
**状态 (Status):** 已合入 upstream master，并在 8 × A3 实机完成自验证

***

## 1. 概述

### 1.1 简介

MemCache 现有 `ALLOC_RANDOM` 策略会把一次 put 请求的 keys 按 key 粒度打散到集群所有 rank 上。对上层 vLLM 的 KV Block 而言，同一轮对话的 blocks 形成**严格依赖链**（每个 block 依赖前一个），一旦链路中任意一个 block 因所在 rank 故障而丢失，后续整条链全部作废。随机打散 + 大 scale（如 48 ranks）导致**单节点故障扩散率极高**：任何一台机器故障即意味着集群内同时所有请求命中率归零。

本方案新增 **节点亲和分配策略** **`ALLOC_LOCAL_FIRST`**，把"按 key 随机打散"升级为"按 backendId（节点）维度分配"：

- **本地优先**：写者实例（P，`role=writer`）分配时，按分布表权重选择目标 backendId，自己（本地）份额高、其他节点份额低，整体仍然均匀——既保留打散效果，又显著缩小故障影响面；
- **写者优先分流到 memory 节点**：纯内存贡献实例（D，`role=memory`）几乎无写入，通过分布表把写者的远端份额按权重分配给 memory 节点，让纯内存贡献节点也能承接稳定写流量；
- **同 backendId 内随机**：目标 backendId 内的全部 rank 每次分配随机打乱，避免固定顺序导致的扎堆热点。

### 1.2 动机

现状问题：`ALLOC_RANDOM` 按 key 粒度打散到所有 rank，负载均衡但忽略了 KV Block 的依赖链特性——故障扩散率高。早期的 `ALLOC_LOCAL_FIRST` 实现（peer 节点顺序环形顺延）有三个缺陷：

1. **不随机**：节点内 rank 顺序固定（`unordered_set` 迭代序），命中全部压在第一个 rank 上，形成热点；
2. **failover 无引导**：跨节点顺延按 backendId 顺序，无法在部署形态为 3P1D（P 写、D 几乎不写）时主动把写压力引导到空闲的 D 侧。
3. **身份耦合**：Meta 端靠 `preferredRank_[0]` 反推 caller，若调用方显式设置 preferred rank 会破坏本地方向判定。

### 1.3 目标

**目标：**

- 节点亲和：写者数据按权重分配到目标 backendId，本地权重居首（可并列），远端份额优先分给 memory，故障影响面从"整集群"缩小到"目标节点集合"。
- 优先分流到 memory：写者通过分布表将远端份额优先分给 `role=memory` 的节点，喂满 D 侧，同时让每个写者实例的写压力均衡。
- 组内随机打散：目标 backendId 内 ranks 每次分配时随机打乱（`thread_local mt19937`），避免热点扎堆。
- 身份显式化：RPC 显式携带 caller rank，分配逻辑不再依赖 `preferredRank_` 内容。
- fallback 兜底：目标 backendId 无法凑齐副本时回退全局随机，并记录 fallback 次数。
- 向后兼容：不配置新字段时行为与原 `ALLOC_RANDOM` 一致；`role` 缺省回退 writer，存量部署无感。

**非目标：**

- 不做多副本（replicaNum > 1 语义不在本设计范围内扩展）。
- 不做数据搬移/恢复（故障后数据恢复属 HA 能力）。
- 不改变 `put/get/remove` 等公共 API 语义（内部调度能力增强，无 API 破坏性变更）。

## 2. 用例分析（需求分析）

| 用例              | 优先级 | 功能与性能目标                                                    | 备注                                                            |
| --------------- | --- | ---------------------------------------------------------- | ------------------------------------------------------------- |
| 本地优先分配          | P0  | 写者数据按分布表权重落到目标 backendId，本地权重最高，组内 ranks 随机打散              | `ALLOC_LOCAL_FIRST`，`ExpandLocalFirstRanks` 组内 `std::shuffle` |
| 写者优先分流到 memory 节点 | P0  | 3P1D 下 P 侧部分数据按权重写入 D 侧，D 侧被喂满，各写者实例写均衡                    | `BuildBackendDistribution` 贪心账本 + 本地亲和交换                      |
| 分布表自动重建         | P0  | LocalService 注册/注销后按当前 backendId 集合自动重算，无需人工配置             | `RebuildWriteDistributionTable`，持写锁，ptracer 打点                |
| fallback 兜底     | P0  | 目标 backendId 的分配凑不齐副本时回退全局随机                      | `MmcGlobalAllocator::Alloc` 内 `ALLOC_RANDOM` 重试，`local_first_fallback` 计数    |
| caller 身份显式化    | P1  | RPC 消息自带 caller rank，不依赖 `preferredRank_` 反推               | `AllocRequest/BatchAllocRequest` 新增 `rankId_` 字段              |
| 可维测             | P2  | fallback 次数入 metric（`/metrics/summary`），分布表构建耗时 ptracer 打点 | `local_first_fallback=N`、`TP_MMC_META_BUILD_DIST_TABLE`       |

## 3. 方案设计

### 3.1 总体方案

分配策略在 MetaService 侧执行，Client 侧无感（沿用既有 `alloc_strategy` flag 上传通道）。整体分三层：

```text
┌─ LocalService 注册时上报 ──────────────────────────────┐
│  BmRegister(rank, mediaType, bm, ..., backendId, role) │
│    backendId = 节点连接 IP/域名（同机多实例共享）          │
│    role      = "writer"(P) / "memory"(D)              │
└──────────────────────────┬─────────────────────────────┘
                           ▼
┌─ MetaManager 拓扑与分布表 ─────────────────────────────┐
│  backendIdRoleMap_      (backendId -> role)           │
│  writeDistributionTable_ (写者 backendId → 目标权重表)   │
│  注册/注销 → RebuildWriteDistributionTable() 重算       │
│  读多写少 → shared_mutex 读共享写独占                    │
└──────────────────────────┬─────────────────────────────┘
                           ▼
┌─ 分配执行路径 ─────────────────────────────────────────┐
│  Put/BatchPut → HandleAlloc/HandleBatchAlloc           │
│  → ExpandLocalFirstRanks:                              │
│      SelectTargetBackendForRank(callerRank)  # 权重选   │
│      → GetRanksForBackendId(目标) → shuffle(组内随机)   │
│  → BatchAlloc → InnerAlloc(ALLOC_LOCAL_FIRST)         │
│     → LocalFirstAssign(preferredRank_ 逐个尝试)        │
│     → 全部失败 → ALLOC_RANDOM 兜底 + fallback 计数     │
└────────────────────────────────────────────────────────┘
```

### 3.2 技术选型

**目标选择：**

| 方案                              | 优势                             | 劣势              | 决策     |
| ------------------------------- | ------------------------------ | --------------- | ------ |
| 固定本地 + backendId 顺序环形顺延         | 实现简单，复用早期实现                   | 不随机、故障无法引导到 D 侧 | 放弃     |
| 权重表（`BuildBackendDistribution`） | 可表达"本地高权重 + 优先分流 memory"，结构自均衡 | 需在注册/注销时重算      | **选用** |

**分布表构建：** 两阶段贪心——先按本地、memory、其余节点的顺序分配等量配额，再按需交换份额。正常拓扑下，本地与 memory 两步就能取满所有配额。

**组内随机源：** `thread_local std::mt19937`（各线程由 `std::random_device` 播种），组内随机打乱顺序时无需共享随机数生成器。

**身份传递：** `AllocRequest`/`BatchAllocRequest` 新增 `uint32_t rankId_` 字段（client 用本进程 `RankId()` 填充），Meta 端直接用，不再读 `preferredRank_[0]`。

### 3.3 功能与性能设计

#### 3.3.1 分布表算法（`BuildBackendDistribution`）

`BuildBackendDistribution` 根据 `allBackendIds`（所有节点）、`writeBackendIds`（写者）和 `memoryBackendIds`（纯内存贡献节点），为每个写者生成一组 `{backendId, weight}`。MetaManager 对两组角色分别按 backendId 排序，再按写者在前、memory 在后的顺序拼出 `allBackendIds`。

**阶段一：按角色取份额。** 有 `n` 个写者、`m` 个 memory 节点时，每个 backendId 初始有 `n` 份，每个写者需要取满 `n + m` 份。份额按 backendId 计，节点容量和 rank 数不参与计算。

1. 每个写者先从自己的 backendId 取份额。
2. 剩余需求按 `memoryBackendIds` 的顺序，从各 memory 节点的剩余额度中取，取满即停止。下一个写者继续使用同一份账本。
3. 若仍有缺口，才从自身位置出发，按 `allBackendIds` 环形扫描前两步未访问的节点。正常拓扑下，每个写者取走本地的 `n` 份，所有写者的远端需求合计为 `n × m` 份，恰好与 memory 节点的总份额相等，因此不会消耗其他写者节点的份额。

**阶段二：必要时交换份额。** 若某个写者的最大权重落在远端，代码会查找持有该写者本地份额最多的其他写者，并按两边可交换份额的较小值做等量交换。正常拓扑下，本地份额已经全部归该写者，每个远端目标的权重至多与本地持平。最大权重并列时保留先出现的本地目标，因此以下两个例子都不会发生交换。

**3 个 backendId（2 writer + 1 memory）。** `P1`、`P2` 各取本地 2 份，再各取 `D1` 的 1 份。两行分别为 `P1 → {P1:2, D1:1}` 和 `P2 → {P2:2, D1:1}`，各有约 66.7% 的概率选中本地，33.3% 选中 `D1`。

**8 个 backendId（4 writer + 4 memory）。** 每个 backendId 有 4 份，每个写者取 8 份，其中本地 4 份、远端 4 份。写者按 `P1 → P2 → P3 → P4` 的顺序分配，依次取完 `D1 → D2 → D3 → D4` 的额度。

| 写者 | 本地目标及权重 | memory 目标及权重 |
| --- | --- | --- |
| P1 | P1（4） | D1（4） |
| P2 | P2（4） | D2（4） |
| P3 | P3（4） | D3（4） |
| P4 | P4（4） | D4（4） |

每个写者的远端份额恰好由一个 memory 节点提供。分配每个 key 时，选中本地和对应 memory 节点的概率各为 `4/8 = 50%`。四个 memory 节点的总权重相同，实际写入字节量还取决于各写者的流量和 key 大小。

#### 3.3.2 分配执行路径

`ExpandLocalFirstRanks` 由 MetaNetServer 经 MetaMgrProxy 调用。它根据 caller rank 查找对应的分布表，从中按权重随机选出一个目标 backendId，将该节点的 rank 打乱后填入 `options.preferredRank_`。`LocalFirstAssign` 跳过排除列表中的 rank（包括正在 Drain 的 rank），按顺序尝试对应介质的分配器。

```text
Put/BatchPut（client，本地填充 rankId_）
  │
  ▼
HandleAlloc / HandleBatchAlloc（MetaNetServer）
  └─（options.flags_ & 0xFF == ALLOC_LOCAL_FIRST）
       ▼
ExpandLocalFirstRanks(options, callerRank)（MmcMetaManager）
  ├─ SelectTargetBackendForRank(callerRank)      // 加锁查分布表 + 权重随机
  ├─ targetBackendId 为空 → flags_ 改 ALLOC_ARRANGE 兜底
  ├─ GetRanksForBackendId(targetBackendId)        // 目标节点全部 ranks
  └─ std::shuffle(ranks, thread_local mt19937)    // 组内随机打乱
       └─ options.preferredRank_ = shuffledRanks
       ▼
InnerAlloc（MmcGlobalAllocator，ALLOC_LOCAL_FIRST）
  └─ LocalFirstAssign：跳过不可用 rank，逐个尝试直至凑齐副本
       ├─ 副本数不足 → 释放已分配的部分 blob → ALLOC_RANDOM 重试
       │     ├─ 计数 local_first_fallback++（metric）
       │     └─ WARN 日志（callerRank + targetBackendId）；随机重试也可能失败
       └─ 成功 → 返回 blob
```

#### 3.3.3 并发与性能设计

- **分布表读取**：`SelectTargetBackendForRank` 遍历 `writeDistributionTable_`，与 `RebuildWriteDistributionTable`（注册/注销）共用 `rankRegistryMutex_`（`std::shared_mutex`），读共享、写独占；分布表在写锁内整体重建（vector 赋值），选目标时持共享锁，返回 backendId 字符串。随后通过 `GetRanksForBackendId` 再次加共享锁获取 rank 列表。
- **组内 shuffle**：`thread_local mt19937` 免锁；每次 alloc O(组内 rank 数)，量级为卡数（个位数），可忽略。
- **分布表重算成本**：账本为每个写者构造扫描顺序，环形段用 `std::find` 在已加入的顺序中去重。设写者数为 `n`、backendId 总数为 `N`，该步骤最坏为 `O(n × N²)`，发生在 rank 注册或注销时。
- **批量分配**：`HandleBatchAlloc` 对每个 key 的 options 独立做一次 `ExpandLocalFirstRanks`——每个 key 独立权重随机 + 组内随机，天然打散。如需批量复用分布表可后续优化（每个 key 的分布表一致，仅随机决定不同）。

#### 3.3.4 安全隐私设计

**隐私：** 本特性不采集/上报任何用户数据，`backendId`/`role` 为集群拓扑配置，无隐私风险。

### 3.4 配置说明

**MetaService 侧**新增一个开关（全局策略由 meta 统一管理，per-writer 不再各自携带）：

| 配置项                      | 类型     | 必填 | 默认值    | 含义                                                                      |
| ------------------------ | ------ | -- | ------ | ----------------------------------------------------------------------- |
| `ock.mmc.alloc_strategy` | string | 可选 | random | `random`（随机）/`arrange`（顺序）/`local_first`（本地优先 + 跨节点回退）；仅 MetaService 生效 |

**LocalService 侧**新增两个配置：

| 配置项                                | 类型     | 必填 | 默认值    | 含义                                                                        |
| ---------------------------------- | ------ | -- | ------ | ------------------------------------------------------------------------- |
| `ock.mmc.local_service.backend_id` | string | 建议 | 空      | 节点连接 IP/域名，同机多个 LocalService 共享；为空时回退环境变量 `MMC_LOCAL_SERVICE_BACKEND_ID`  |
| `ock.mmc.local_service.role`       | string | 可选 | writer | `writer`（P，写者）/ `memory`（D，纯内存贡献）；配置未显式设置时回退环境变量 `MMC_LOCAL_SERVICE_ROLE` |

- 优先级：**显式 Python API > 配置文件 > 环境变量 > 内置默认**；
- Python API：`LocalConfig.backend_id`、`LocalConfig.role`（默认空串）、`MetaConfig.alloc_strategy`（默认 `"random"`）；
- 启用方式：`MetaConfig.alloc_strategy = "local_first"` 或配置文件 `ock.mmc.alloc_strategy = local_first`；
- 8 台共用一份 LocalService 配置时，不要写死 `backend_id`（它是每机 IP），用环境变量注入。

### 3.5 DFX 设计

**兼容性：**

- `role` 的取值顺序统一为 **显式 Python API > 配置文件（显式配置）> 环境变量 `MMC_LOCAL_SERVICE_ROLE` > 内置默认 `writer`**；三者都没有时按 `writer` 处理，老版本 LocalService 不配置 role 仍可正常参与分配。
- Python `LocalConfig.role` 默认**空串**（表示不覆盖配置层），避免默认值把配置文件/环境变量里的 `memory` 静默盖掉。
- 新配置 `ock.mmc.alloc_strategy` 与 `backend_id` / `role` 不配置时，为默认（原有行为）——`alloc_strategy` 缺省 random，目标 backendId 为空时按原逻辑回退 `ALLOC_ARRANGE` / `ALLOC_RANDOM`。
- 拓扑变更（注册 / 注销 / 换 backendId）后分布表整体重建，写者与目标节点的映射始终与当前拓扑一致。

**可靠性：**

- caller 身份显式化后，用户显式 preferred rank 与节点亲和判定彻底解耦，不再互相污染。
- fallback 路径清空 `preferredRank_` 后再走 `ALLOC_RANDOM`，避免旧列表干扰。

**可维测：**

- **metric**：`local_first_fallback`（fallback 到全局随机的次数），出现在 `/metrics/summary`，支持 `prometheus` counter `memcache_local_first_fallback_total`。
- **ptracer**：`TP_MMC_META_BUILD_DIST_TABLE` 打点分布表重建耗时。
- **debug 日志**：`ExpandLocalFirstRanks` 打印 caller rank、目标 backendId 和该节点的 rank 数；`LocalFirstAssign` 打印每次 blob 落点 rank；fallback 打印 callerRank + targetBackendId。

## 4. 实现状态与验证结果

**实现状态：** 已合入 upstream master；本文档对应的代码、UT、配置项与用户文档同步完成。

**实机验证环境：** 8 × Atlas A3（2 × 2P + 1 × 4D，P0/P1 共 4 台写者、D0 共 4 台 memory），GLM5.3-w4a8c8，vLLM-Ascend v0.30.0rc2-a3；8 × 600 GB LocalService，池 4.7 TiB；写入口径 prefix\_repetition 128K（99% 前缀 + 1% 后缀），concurrency 8。

| 验证项      | 结果                                                                                                                                          |
| -------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| 写分布表     | 4 写者 / 4 memory，每个写者 `{本地:4, 单个 memory:4}`（50% / 50%），单实例写目标 backendId 由 8 个降到 2 个                                                          |
| 集群写带宽    | 单实例 0.97 GB/s、4 实例 2.38 GB/s、8 实例 **4.83 \~ 4.90 GB/s**（每 rank ≈0.61 GB/s，8 个 LS 偏差 <4%）；与随机基线（16 机 4.38 GB/s）同量级，不降级                       |
| BM 拷贝占比  | `TP_SMEM_BM_COPY_BATCH` 仅占墙钟 2 \~ 2.8%，瓶颈仍是 prefill 计算                                                                                      |
| fallback | 正常写入全程 `local_first_fallback = 0`；目标 backendId 空间不足时才回退随机，写入不失败                                                                             |
| 故障影响面    | 杀与写者无关的 LS：TTFT +0.7% \~ +1.8%，池容量不变；杀写者的 memory 伙伴：该写者数据 −50%（keys 40,960 → 20,438）；杀只有单个写者依赖的 LS：仅该写者受影响（replay mean TTFT 227 s），其余实例不受影响 |
| 改造前对照    | 随机分布下杀 1 台 LS，所有实例 replay TTFT 3.4 s → 19.5 s（+473%），2\~3 分钟才降回                                                                             |
| 配置优先级    | 显式 Python API > 配置文件 > 环境变量 > 内置默认，四档均已验证                                                                                                   |
| 横向扩容     | 4 对 1P1D 陆续加入同一池：池 1.2 → 4.7 TiB，每次加入窗口内旧业务 bench 16/16、TTFT 6.3 \~ 6.4 s，meta 不重启                                                          |

> 带宽口径：一律用池增长（`dram_used` 差值）计算——1.3 起 `TP_MMC_LOCAL_BATCH_PUT_SIZE` 为异步提交，字节数偏小一个量级。

## 5. 缺点和风险

| 风险                                                                             | 影响                                       | 应对措施                                                                           |
| ------------------------------------------------------------------------------ | ---------------------------------------- | ------------------------------------------------------------------------------ |
| 写者本地份额仍依赖分布表按 backendId 几何平均分配，极端数量（n 大而 writer 少）时分摊到 memory 的份额与新写者数不完全线性    | 分流比例与容量不严格成正比                            | 分布表按 `quota = backendId 总数` 几何平均，size 较小（backendId 数）时误差可忽略；后续可改按容量加权          |
| `SelectTargetBackendForRank` 读取分布表需持共享锁                                        | 高频 alloc 路径多一次读写锁开销                      | `shared_mutex` 读锁无竞争时开销 \~ns 级；后续可做无锁快照/副本指针（重建时替换指针）                          |
| `role` 配置缺失（空串）                                                                | 旧配置被当 writer（保守回退），memory 节点可能未被识别       | 默认 writer 保证不丢写能力；ERROR 日志提示运维补齐配置                                             |
| 组内 `mt19937` thread\_local 种子依赖 `std::random_device`，极冷启动时随机源初始化慢              | 首线程首次 alloc 微秒级额外开销                      | 一次性成本，仅首个线程首次访问触发，后续复用                                                         |
| 贪心账本会先耗尽排序靠前的 memory 节点份额，`n` 写者 + `m` memory 时单个写者的远端份额可能集中在**一个** memory 节点上 | 该 memory 故障仍会带走写者约 `1/2 ~ 1/(m+1)` 的远端数据 | 已知取舍：本地份额上限本就是 `n/(n+m)`；如需更均匀可增大 memory 数或后续改按容量/打散加权                         |

## 6. 未解决问题

1. 批量请求（`HandleBatchAlloc`）当前逐 key 独立做权重随机 + 组内随机；是否需要批量共享分布表后只做一次随机起点以减少重复遍历，**须观察现网实际使用场景（批量大小、alloc 频次）是否适用这些改动**。
2. `quota` 目前按 backendId 等权；是否需要升级为"按容量 / 按 weight 加权"以覆盖 backendId 容量异构的场景，**须观察现网实际使用场景（各节点 DRAM 容量是否一致）是否适用这些改动**。
3. `SelectTargetBackendForRank` 的分布表读取目前持共享锁；是否需要改为无锁快照指针，**须观察现网实际使用场景（alloc 并发压力）是否适用这些改动**，当前 ns 级开销可接受。
4. 同机 A/B（同一批机器上 random 与 local\_first 的严格对照）尚未补，当前为不同机型/实例数的量级对照；**须观察现网实际使用场景是否适用这些改动**。

***

## 附录

### 附录 A 新增/修改接口一览

| 位置                                  | 接口                                             | 说明                                                                      |
| ----------------------------------- | ---------------------------------------------- | ----------------------------------------------------------------------- |
| `common/mmc_locality_distribution`  | `BuildBackendDistribution(all, write, memory)` | 纯函数，两阶段贪心构建写者 → 目标权重表                                                   |
| `common/mmc_locality_distribution`  | `PickTargetByWeight(dist, rng)`                | 幂等权重随机选目标 backendId                                                     |
| `meta_service/mmc_meta_manager`     | `RebuildWriteDistributionTable()`              | 注册/注销后重建分布表（ptracer 打点）                                                 |
| `meta_service/mmc_meta_manager`     | `SelectTargetBackendForRank(callerRank)`       | 加锁查表 + 权重选目标；无配置/非写者返回空串                                                |
| `meta_service/mmc_meta_manager`     | `ExpandLocalFirstRanks(options, callerRank)`   | 节点亲和扩展：目标 backendId 全部 ranks shuffle 后写入优先列表                            |
| `proto/mmc_msg_client_meta`         | `AllocRequest/BatchAllocRequest::rankId_`      | 显式 caller rank 字段（client 填充，随 RPC 上送）                                   |
| `meta_service/mmc_meta_net_server`  | `HandleAlloc/HandleBatchAlloc`                 | 调用 `ExpandLocalFirstRanks` 替换原 `ExpandRanks`                            |
| `meta_service/mmc_global_allocator` | `InnerAlloc` ALLOC\_LOCAL\_FIRST 分支            | LocalFirstAssign 失败 → ALLOC\_RANDOM 重试 + `local_first_fallback` 计数 |

### 附录 B 文件改动清单

**核心实现：**

- `src/memcache/csrc/common/mmc_locality_distribution.h/.cpp`（新增）：分布表构建 + 权重选择纯函数
- `src/memcache/csrc/meta_service/mmc_meta_manager.h/.cpp`：`backendIdRoleMap_`、`writeDistributionTable_`、`RebuildWriteDistributionTable`、`SelectTargetBackendForRank`、`ExpandLocalFirstRanks`，锁升级 `shared_mutex`
- `src/memcache/csrc/meta_service/mmc_meta_net_server.cpp`：`HandleAlloc/HandleBatchAlloc` 改用新接口，注释更新
- `src/memcache/csrc/meta_service/mmc_global_allocator.h`：LOCAL\_FIRST fail → RANDOM 兜底 + `local_first_fallback` 计数
- `src/memcache/csrc/meta_service/mmc_locality_strategy.h`：`LocalFirstAssign` 保留（preferredRank\_ 顺序即扩展示图）
- `src/memcache/csrc/proto/mmc_msg_client_meta.h`：alloc 请求加 `rankId_`
- `src/memcache/csrc/client/mmc_client_default.cpp`：构造 alloc 请求填 `rankId_`

**配置/API：**

- `src/memcache/include/mmc.h`、`mmc_def.h`：`backend_id`、`role` 字段
- `src/memcache/csrc/config/mmc_config_const.h`、`mmc_configuration.h`：解析两个新配置
- `src/memcache/csrc/local_service/mmc_local_service_default.cpp`：注册时上报 `backendId`、`role`
- `src/memcache/csrc/mmc.cpp`：默认值、Python API override
- `src/memcache/csrc/python_wrapper/pymmc.cpp`：暴露 `backend_id`、`role`

**DFX：**

- `src/memcache/csrc/meta_service/mmc_meta_metric_manager.*`：`local_first_fallback` 计数
- `src/memcache/csrc/meta_service/mmc_rest_api_facade.cpp`：summary 输出
- `src/memcache/csrc/common/mmc_ptracer.h`：`TP_MMC_META_BUILD_DIST_TABLE`

**UT / 文档：**

- `test/ut/testcase/memcache/csrc/meta_service/test_local_first_strategy.cpp`：分布表构建、键亲和、回退路径用例
- `docs/zh/.nav.yaml`、`docs/zh/memcache_config.md`、`docs/zh/memcache_python_api.md`、`docs/zh/memcache_c_api.md`、`docs/zh/environment_variables.md`：配置项、API 与优先级说明

- **参考资料：**
  - 源码：`src/memcache/csrc/common/mmc_locality_distribution.*`、`meta_service/mmc_meta_manager.*`、`meta_service/mmc_meta_net_server.cpp`、`meta_service/mmc_global_allocator.h`、`proto/mmc_msg_client_meta.h`
  - 验证脚本：`/home/qzx/develop_repo/verify_local_first.py`
- **术语表：**
  - backendId：节点连接 IP/域名，同机多个 LocalService 共享（节点亲和分组维度）
  - role：`writer`（写者，P）/ `memory`（纯内存贡献，D）
  - 分布表（BackendDistribution）：写者 backendId → 目标 backendId 权重表，注册/注销时重建
  - preferredRank\_：AllocOptions 中的优先 rank 列表；local\_first 下被扩展为目标 backendId 全部 ranks（shuffle 后）
  - local\_first\_fallback：目标 backendId 分配失败后回退到 ALLOC\_RANDOM 的计数
- **文档同步：** 已完成——`docs/zh/memcache_config.md`（`alloc_strategy`、`backend_id`、`role`）、`docs/zh/memcache_python_api.md`（`LocalConfig.backend_id` / `role`、`MetaConfig.alloc_strategy`）、`docs/zh/memcache_c_api.md`（`local_config` 字段）、`docs/zh/environment_variables.md`（`MMC_LOCAL_SERVICE_BACKEND_ID` / `MMC_LOCAL_SERVICE_ROLE`）。
- **自验证报告：**《MemCache Local-First 自验证报告》（8 × A3 实机，含配置、验证项与复现步骤）。
