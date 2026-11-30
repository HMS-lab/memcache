# Nodal family and distribution strategy\_First) design document

**Author (Authors):** @huawei\_zixiqu
**Created:** 2026-10-08
**Updated date (Updated):** 2026-11-09
**Status (Status):** Upstream master and self-certification in 8 x A3 active

***

## 1. Overview

### 1.1 Profile

The current MemCache `ALLOC_RANDOM` policy will disperse the requested keys by the size of the key to all runks of the group. For the upper vLLM KV Block, the same round of blocks is formed**Strict dependence chain**(Each block depends on the previous one) Once any one of the links has been lost due to a runk failure, the entire subsequent chain is scrapped. The random breakup + large scale (e. g. 48 ranks) results in**The single-point failure rate is extremely high.**: Any machine failure means that all requests within the cluster have a zero hit rate.

Add new to this programme **Nodal kinship and distribution strategy** **`ALLOC_LOCAL_FIRST`**, upgrade the "key random break" to "backendId dimension":

- **Local Priority**: When the writer's example (P, `role=writer`) is allocated, the target is selected according to the distribution table weight, with a high (local) share of the target, a low share of the other nodes, and the overall balance remains even - both preserving the dispersive effect and significantly reducing the impact of the failure;
- **Write first to memory node**: The example of pure memory contribution (D, `role=memory`) is almost unwritten, and the distribution of the author ' s remote share to memory node by weighting it through the distribution table so that the pure memory contribution node can also carry the steady flow of writing;
- **Same backendId in random**: The target backendId is all ranks randomly disassembled every time they are allocated, avoiding a pile of hot spots caused by a fixed sequence.

### 1.2 Motive

Status issue: `ALLOC_RANDOM` spreads to all rank by the size of the key, load balanced but ignores KV Block 's dependence chain characteristic - high rate of failure spread. The early `ALLOC_LOCAL_FIRST` realization (peer node sequence extension) has three defects:

1. **No Random**(a) Rhank is fixed in the node (`unordered_set` order) and all hits are pressed on the first runk to form the hot spot;
2. **Failover No Guide**: cross-node in the backendId order, unable to proactively direct writing pressure to the idle D side when deployed in 3P1D (P writing, D hardly writing).
3. **Identity matching.**: Metaend with `preferredRank_[0]` inverted caller, prefered rank if called by the efficacy setting.

### 1.3 target

**Objectives:**

- Node relatives and: The author ' s data are distributed by weight to the target backend Id, the local weight is in the first place (which can be added), the remote share is given priority to memory, and the impact of the failure is reduced from the "whole cluster" to the "target node cluster".
- Prioritize to memory: The writer gives priority to the remote share to the `role=memory` node, feeding it to the D side, while balancing the writing pressure of each writer's example.
- Random break-up within the group: the target backendId ranks randomly disrupt (`thread_local mt19937`) each allocation to avoid composing hot spots.
- Identity visible: RPC visible carrying caller rank, distribution logic no longer relies on `preferredRank_` content.
- Fallback Round: The target backendId is unable to return to global randomity when a copy cannot be assembled, and the number of fallbackbacks is recorded.
- Backcompatibility: The behaviour is consistent with the original `ALLOC_RANDOM` when the new field is not configured; `role` default retreats writer and stock deployments are not felt.

**Non-target:**

- Do not make multiple copies (replica Num > 1 semantics are not extended within this design).
- No data migration/recovery (post-facilities recovery is HA capability).
- Do not change public API syntax such as `put/get/remove` (Increased internal movement capability, no destructive API changes).

## 2. Case analysis (needs analysis)

| Example              | Priority | Functional and performance objectives                                                    | Remarks                                                            |
| --------------- | --- | ---------------------------------------------------------- | ------------------------------------------------------------- |
| Local priority distribution          | P0  | Writer's data weight by distribution table to target backendId, highest local weight, random breakup of ranks within group              | `ALLOC_LOCAL_FIRST`，`ExpandLocalFirstRanks` Group `std::shuffle` |
| Write first to memory node | P0  | Under 3P1D, the P side data are written with weights on the D side, the D side is fed up, and the author's examples are balanced                    | `BuildBackendDistribution` Greedy Book + Local Relatives and Exchange                      |
| Table Autorebuild         | P0  | Automatically recalculate the current backendId collection after LocalService registration/ write-off without manual configuration             | `RebuildWriteDistributionTable`, writing lock, ptracer.                |
| Fallback Bottom     | P0  | Target backendId to retreat to global random when the distribution is incomplete                      | `MmcGlobalAllocator::Alloc` Retry `ALLOC_RANDOM`, `local_first_fallback` Count    |
| Caller Visibility    | P1  | RPC message caller rank without `preferredRank_` inversion               | `AllocRequest/BatchAllocRequest` Add `rankId_` Fields              |
| Deservable             | P2  | Fallback count to metric (`/metrics/summary`), time-consuming ptracer for distribution table construction | `local_first_fallback=N`、`TP_MMC_META_BUILD_DIST_TABLE`       |

## 3. Programme design

### 3.1 master scheme

The distribution policy is executed on the side of MetaService, with no feeling on the side of Clinent (using the existing `alloc_strategy` flag upload channel). The whole is divided into three layers:

```text
┌─ LocalService Report at registration ──────────────────────────────┐
│  BmRegister(rank, mediaType, bm, ..., backendId, role) │
│    BackId = node connection IP/domain (shared with multiple examples)          │
│    role      = "writer"(P) / "memory"(D)              │
└──────────────────────────┬─────────────────────────────┘
                           ▼
┌─ MetaManager Popup and Distribution Table ─────────────────────────────┐
│  backendIdRoleMap_      (backendId -> role)           │
│  writeDistributionTable_ (writer backendId → target weights) │
│  Registration/Cancellation RebuildWriteDistributionTable() Recosting       │
│  Read and write less, shared_mutex Read and write only                    │
└──────────────────────────┬─────────────────────────────┘
                           ▼
┌─ Allocation of execution paths ─────────────────────────────────────────┐
│  Put/BatchPut → HandleAlloc/HandleBatchAlloc           │
│  → ExpandLocalFirstRanks:                              │
│      SelectTargetBackendForRank (carderRank)#weight   │
│      → GetRanksForBackendId(target) → shuffle within target │
│  → BatchAlloc → InnerAlloc(ALLOC_LOCAL_FIRST)         │
│     → LocalFirstAssign (preferredRank_ try each)        │
│     → All failed ALLOC_RANDOM End + fallback count     │
└────────────────────────────────────────────────────────┘
```

### 3.2 Technical Selection

**Target selection:**

| Programme                              | Advantages                             | Disadvantages              | Decision-making     |
| ------------------------------- | ------------------------------ | --------------- | ------ |
| Fixed Local + ReendId Sequenced Rounds         | Make it simple, reuse it early.                   | No randoms, no malfunctions, can't lead to the D side. | Abandon     |
| Weight Table (`BuildBackendDistribution`) | You can express "local high weight + priority diversion memory" with a self-balanced structure. | Recosted at registration/cancellation      | ** Selected** |

**Table construction:** Two stages of greed -- allocating equal quotas in the order of local, memory, and the rest of the nodes, and then exchanging shares on demand. Normally expanding, local and memory can fill all quotas in two steps.

**Group random source:** `thread_local std::mt19937` (the threads are seeded by `std::random_device`) does not need to share random number generators when the group randomly breaks the order.

**Identity transfer:** `AllocRequest` / `BatchAllocRequest` adds `uint32_t rankId_` fields (client fills with this process `RankId()`), Meta ends directly and does not read `preferredRank_[0]` anymore.

### 3.3 function and performance design

#### 3.3.1 distribution table algorithm (`BuildBackendDistribution`)

`BuildBackendDistribution` Generates a set of `{backendId, weight}`s for each writer based on the `allBackendIds` (all nodes), `writeBackendIds` (authors) and `memoryBackendIds` (pure memory contribution nodes). MetaManager sorts each of the two sets of characters by backendId, and then spells out the `allBackendIds` in the front and memory order.

**Phase I: Role-based shares.** When there are `n` writers, `m` memory nodes, each backendId initially has `n` copies, each writer needs to take full `n + m` copies. The shares are based on backendId, nodal capacity and rank numbers are not counted.

1. Each writer first takes a share from his own backendId.
2. The remaining requirement is in the order of `memoryBackendIds`, which is taken from the remaining amount of each memory node. The next writer continues to use the same account book.
3. If there's still a gap, start from where you are, press. `allBackendIds` The nodes that have not been visited in the first two steps of the loop scan. Normally expand, each writer removes the local ones. `n` Copies, all authors' remote demand aggregated to `n × m` This is exactly the same as the total share of the memory node and therefore does not consume the share of the other author node.

**Phase II: Exchange of shares, if necessary.** If the author's maximum weight falls to a remote end, the code will search for the other author holding the largest local share of the writer, and will be exchanged equally in smaller amounts in terms of the exchangeable shares of both sides. The local share will normally be fully assigned to the author, and the weight of each remote target will be at most equal to that of the local area. The following two examples will not be exchanged when the maximum weight is combined.

**3 backend Id (2 Writer + 1 memory).** `P1` and `P2` each take two local copies and one `D1` each. Each of the two rows is `P1 → {P1:2, D1:1}` and `P2 → {P2:2, D1:1}`, each with a probability selection of 66.7 % local and 33.3 % `D1`.

**8 backendId (4 write + 4 memory).** There are 4 copies of each backendId and 8 copies of each writer, 4 copies of which are local and 4 copies at the remote end. The writer is assigned in the order of `P1 → P2 → P3 → P4` and has finished the amount of `D1 → D2 → D3 → D4` in order.

| Author | Local target and weight | Objectives and weights |
| --- | --- | --- |
| P1 | P1（4） | D1（4） |
| P2 | P2（4） | D2（4） |
| P3 | P3（4） | D3（4） |
| P4 | P4（4） | D4（4） |

The remote share of each writer happens to be provided by a memory node. When each key is assigned, the probability of selecting local and corresponding memory node is `4/8 = 50%`. The total weight of the four memory nodes is the same, and the actual writing of the bytes depends on the flow and size of each writer.

#### 3.3.2 allocated execution path

`ExpandLocalFirstRanks` By MetaNetServer I'm sorry. MetaMgrProxy Call. It selects a target randomly by weight from the caller rank search for the corresponding distribution table, and then breaks the runk of this node and fills it in `options.preferredRank_`。`LocalFirstAssign` Skips the rank in the list of exclusions (including those in Drain), and tries in order the partitioner for the medium.

```text
Put/ BatchPut (client, local fill rankId_)
  │
  ▼
HandleAlloc / HandleBatchAlloc（MetaNetServer）
  └─（options.flags_ & 0xFF == ALLOC_LOCAL_FIRST）
       ▼
ExpandLocalFirstRanks(options, callerRank)（MmcMetaManager）
  ├─ SelectTargetBackendForRank (carderRank) // Lock-up distribution table + weight random
  ├─ TargetBackendId empty flags_replace ALLOC_ARRANGE
  ├─ GetRanksForBackendId (targetBackendId) / / All ranks
  └─ std::shuffle (ranks, thread_local mt19937),/ / Random disruption in group
       └─ options.preferredRank_ = shuffledRanks
       ▼
InnerAlloc（MmcGlobalAllocator，ALLOC_LOCAL_FIRST）
  └─ LocalFirstAssign: Skip unusable rank, try one by one until a copy is assembled
    ├─ Too few replicas → Free the allocated blobs → Retry with ALLOC_RANDOM
       │     ├─ Count local_first_fallback + (metric)
       │     └─ WarN Log (carderRank + targetBackendId); random retrying may also fail
       └─ Successfully return blob
```

#### 3.3.3 Combining and Performance Design

- **Spreadsheet Read**：`SelectTargetBackendForRank` Walking Through `writeDistributionTable_`, with `RebuildWriteDistributionTable`Common (registration/cancellation) `rankRegistryMutex_`（`std::shared_mutex`) read share, write exclusive; distribution table recreates (vector assigned value) in the writing lock, select the target with a shared lock and return backendId string. `GetRanksForBackendId` Add the shared lock again to get the rank list.
- **group**: `thread_local mt19937` free of locks; alloc O (rank in group) with a mass of cards (digits), which is negligible.
- **Recosting of distribution tables**: The account book constructs a scanning sequence for each writer, and the ring segment is reset with `std::find` in the order in which it has been added. The number of framers is `n`, the total number of BackendIds is `N`, the worst of which occurs when `O(n × N²)` is registered or cancelled in rank.
- **Batch distribution**`HandleBatchAlloc` independently do `ExpandLocalFirstRanks` for each key's options - each key's independent weight is random and randomly dispersed within the group. Batch-repeated distribution tables can be optimized if required (the distribution table for each key is consistent, only randomly determined).

#### 3.3.4 secure privacy design

**Privacy:** This feature does not capture/report any user data, `backendId` / `role` is configured for cluster scaling and has no privacy risk.

### 3.4 configuration description

**MetaService side**Add a new switch (global policy is centrally managed by meta and per-writer is no longer carried):

| Configure Item                      | Type     | Required | Default value    | Meaning                                                                      |
| ------------------------ | ------ | -- | ------ | ----------------------------------------------------------------------- |
| `ock.mmc.alloc_strategy` | string | Optional | random | `random` (random)/ `arrange` (order)/ `local_first` (local priority + cross-node retreat); only MetaService effective |

**LocalService side**Add two configurations:

| Configure Item                                | Type     | Required | Default value    | Meaning                                                                        |
| ---------------------------------- | ------ | -- | ------ | ------------------------------------------------------------------------- |
| `ock.mmc.local_service.backend_id` | string | Recommendations | Empty      | Node Connect IP/domain name, multiple LocalService sharing; back-to-back environment variable `MMC_LOCAL_SERVICE_BACKEND_ID`  |
| `ock.mmc.local_service.role`       | string | Optional | writer | `writer` (P, writer)/`memory` (D, pure memory contribution); reverse environment variable when configuration unvisible settings `MMC_LOCAL_SERVICE_ROLE` |

- Priority:**Visible Python API > Profile > Environment Variable > Internal Default**；
- Python API: `LocalConfig.backend_id`, `LocalConfig.role` (default empty string), `MetaConfig.alloc_strategy` (default `"random"`);
- Enable: `MetaConfig.alloc_strategy = "local_first"` or configuration file `ock.mmc.alloc_strategy = local_first`;
- 8 When sharing an LocalService configuration, do not write dead `backend_id` (it is an IP for each machine) and inject it with an environmental variable.

### 3.5 DFX design

**Compatibility:**

- `role` is given in the order of taking values as **Visible Python API > Profile (Face Configuration) > Environment Variable `MMC_LOCAL_SERVICE_ROLE` > Internal Default `writer`**; none of the three are processed by `writer` at all times, and the old version LocalService is not configured role can still participate in the distribution normally.
- Python `LocalConfig.role` Default**Empty string**(means that you do not overwhelm the configuration layer) avoid the defaults covering `memory` silently in the configuration file/ environment variable.
- New configuration `ock.mmc.alloc_strategy` and `backend_id`/ `role` are default (original behaviour) when not configured - `alloc_strategy` default ranom, target returnId is empty back `ALLOC_ARRANGE`/ `ALLOC_RANDOM`.
- The map of the author and the target node is always the same as the current scale.

**Reliability:**

- When the identity of the caller becomes visible, the user ' s visible preferred rank is completely decorated with nodes and determinations and is no longer contaminated with each other.
- Fallback path emptys `preferredRank_` before moving `ALLOC_RANDOM`, avoiding interference with the old list.

**Validation:**

- **metric**`local_first_fallback` (the number of times to flyback to global random) appears in `/metrics/summary` and supports `prometheus` counter `memcache_local_first_fallback_total`.
- **ptracer**: `TP_MMC_META_BUILD_DIST_TABLE` point table reconstruction time-consuming.
- **debug log**: `ExpandLocalFirstRanks` print caller rank, target backendId and the number of ranks for this node; `LocalFirstAssign` print blub drop point rank; fallback print callerRank + targetbackendId.

## 4. Achievement status and validation results

**Realization status:** Joined upstream master; codes, UTs, configurations for this document are synchronized with user documents.

**On-site validation environment:** 8 x Atlas A3 (2 x 2P + 1 x 4D, P0/P1 4 writers, D0 4 memory),GLM5.3-w4a8c8，vLLM-Ascend v0.30.0rc2-a3；8 × 600 GB LocalServiceHey, Ji. 4.7 TiB;writing caliber prefix\_Reference 128K (99% prefix + 1% suffix), concurrence 8.

| Authentication Entry      | Result                                                                                                                                          |
| -------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| Write Distribution Tables     | 4 Author / 4 memory, each writer `{local:4, one memory node:4}` (50%/ 50%), single example writing goal backendId down from 8 to 2                                                          |
| Cluster write bandwidth | 0.97 GB/s for one instance, 2.38 GB/s for four, and 4.83–4.90 GB/s for eight. Per rank: about 0.61 GB/s, with less than 4% variation across eight LocalServices. Comparable to the random baseline of 4.38 GB/s across 16 machines. |
| BM Copy %  | `TP_SMEM_BM_COPY_BATCH` Only wall clock 2 ~ 2.8%, bottlenecks remain prefill calculations                                                                                      |
| fallback | Write normal `local_first_fallback = 0` to the whole process; target backendId backsets randomly when space is insufficient, writing does not fail                                                                             |
| Failure impact | Stopping an unrelated LocalService raised TTFT by 0.7–1.8% without changing pool capacity. Stopping a writer’s memory partner removed about 50% of that writer’s data (40,960 to 20,438 keys). Stopping a LocalService used by a single writer affected only that writer (mean replay TTFT: 227 s). |
| Random baseline | Stopping one LocalService increased replay TTFT for all instances from 3.4 s to 19.5 s (+473%). Recovery took 2–3 minutes. |
| Configure Priority    | Visible Python API > Profile > Environmental Variable > Internal Defaults, four tranches verified                                                                                                   |
| Horizontal scaling | Four 1P1D pairs joined the same pool in sequence, expanding it from 1.2 to 4.7 TiB. Existing workloads completed 16/16 benchmark requests with a TTFT of 6.3–6.4 s during each join. MetaService stayed up. |

> Bandwidth caliber: Pool growth (`dram_used` margin) is always calculated - 1.3 from `TP_MMC_LOCAL_BATCH_PUT_SIZE` is submitted by step and the byte is less than one scale.

## 5. Disadvantages and risks

| Risk                                                                             | Impact                                       | Response measures                                                                           |
| ------------------------------------------------------------------------------ | ---------------------------------------- | ------------------------------------------------------------------------------ |
| The author's local share is still based on the distribution table distributed in geometric terms by backendId, and the share of extremes (n large and less) is not fully linear with the number of new authors.    | The ratio of diversion to less stringent capacity is positive                            | The distribution table is based on a geometric average of `quota = total backendId count`, with negligible errors when size is smaller (backendId numbers); then it can be weighted by volume          |
| `SelectTargetBackendForRank` reading distribution table needs a shared lock                                        | HF alloc path multiple reading and writing lock costs                      | `shared_mutex` reading lock without competition \\ns level; followed by unlocked snapshot/copy pointer (replaced pointer when reconstructed)                          |
| `role` configuration missing (empty string)                                                                | Old configuration used as Writer (conservative retreat), memory node may not be recognized       | Default Writer guarantees not to lose writing;ERRO log hint to complement configuration                                             |
| Group `mt19937` thread\_Local Feed Dependence `std::random_device`. Random source slow to initialize at extreme cold startup              | First alloc microsecond extra expenses                      | One-time cost, first-time access only triggered and reused                                                         |
| This is the first time that a greedy account will run out of a ranking memory node.`n` Author + `m` The remote share of individual authors may be concentrated on ** memory | The memory malfunction will still take the author's remote data about `1/2 ~ 1/(m+1)` | Known trade-offs: the local share ceiling would be `n/(n+m)`; more evenly increase the number of memorys if needed, or later shift to volume/scatter weight                         |

## 6. Unsolved

1. The batch request (`HandleBatchAlloc`) is currently done independently by key at random + random within the group; is there a need for only a random starting point after the batch-sharing table to reduce the repetition of the cycle?**It is important to observe whether the actual use of the current network (volume size, aloc frequency) applies these changes**。
2. `quota` currently press backendId, etc.; is there a need to upgrade to "volume / weight" to cover backendId capacity isomeric scenes?**It is important to observe whether these changes are applied to the actual use of the site on the current network (inconsistent DRAM capacity by node)**。
3. The distribution table for `SelectTargetBackendForRank` reads the current shared lock; need to change to an unlocked snapshot pointer**It is important to observe whether the actual use of the current web site (alloc with pressure) applies these changes.**, the current ns level expenses are acceptable.
4. A/B (on the same machines)\_A strict comparison of first) is not completed and is currently a quantitative comparison of different types/examples;**It is important to observe whether these changes are applied to the actual use of the current web site**。

***

## Appendix

### Appendix A New/Modified Interface Overview

| Location                                  | Interface                                             | Description                                                                      |
| ----------------------------------- | ---------------------------------------------- | ----------------------------------------------------------------------- |
| `common/mmc_locality_distribution` | `BuildBackendDistribution(all, write, memory)` | Pure function that uses a two-stage greedy algorithm to assign target weights to each writer |
| `common/mmc_locality_distribution`  | `PickTargetByWeight(dist, rng)`                | Weights are randomly selected.                                                     |
| `meta_service/mmc_meta_manager`     | `RebuildWriteDistributionTable()`              | Registered/reconstituted distribution table (ptracer point)                                                 |
| `meta_service/mmc_meta_manager`     | `SelectTargetBackendForRank(callerRank)`       | Lock Checklist + weighting target;no configuration/non-author returns empty string                                                |
| `meta_service/mmc_meta_manager`     | `ExpandLocalFirstRanks(options, callerRank)`   | Node nodes and extensions: target backendId all ranks shuffle before writing priority list                            |
| `proto/mmc_msg_client_meta`         | `AllocRequest/BatchAllocRequest::rankId_`      | Visible caller rank field (client fill, upload with RPC)                                   |
| `meta_service/mmc_meta_net_server`  | `HandleAlloc/HandleBatchAlloc`                 | Call `ExpandLocalFirstRanks` instead of the original `ExpandRanks`                            |
| `meta_service/mmc_global_allocator` | `InnerAlloc` ALLOC\_LOCAL\_FIRST Branch            | LocalFirstAssign Failed\_RANDOM Retry + `local_first_fallback` Count |

### Appendix B List of document changes

**Core realization:**

- `src/memcache/csrc/common/mmc_locality_distribution.h/.cpp` (New): Spreadsheet Build + Weight Selection Pure Function
- `src/memcache/csrc/meta_service/mmc_meta_manager.h/.cpp`: `backendIdRoleMap_`, `writeDistributionTable_`, `RebuildWriteDistributionTable`, `SelectTargetBackendForRank`, `ExpandLocalFirstRanks`, lock upgrade `shared_mutex`
- `src/memcache/csrc/meta_service/mmc_meta_net_server.cpp`: `HandleAlloc/HandleBatchAlloc` to a new interface, comment update
- `src/memcache/csrc/meta_service/mmc_global_allocator.h` retries with `ALLOC_RANDOM` if local-first allocation fails and increments `local_first_fallback`.
- `src/memcache/csrc/meta_service/mmc_locality_strategy.h`: `LocalFirstAssign` Reservations (preferedRank \_ order, extension diagram)
- `src/memcache/csrc/proto/mmc_msg_client_meta.h`:alloc Request Add `rankId_`
- `src/memcache/csrc/client/mmc_client_default.cpp`: Construct alloc requests to fill `rankId_`

**Configure/API:**

- `src/memcache/include/mmc.h`, `mmc_def.h`: `backend_id`, `role` field
- `src/memcache/csrc/config/mmc_config_const.h`, `mmc_configuration.h`: parsing two new configurations
- `src/memcache/csrc/local_service/mmc_local_service_default.cpp`: Report `backendId`, `role` at registration
- `src/memcache/csrc/mmc.cpp`: Default, Python API override
- `src/memcache/csrc/python_wrapper/pymmc.cpp`: Exposure `backend_id`, `role`

**DFX：**

- `src/memcache/csrc/meta_service/mmc_meta_metric_manager.*`: `local_first_fallback` Count
- `src/memcache/csrc/meta_service/mmc_rest_api_facade.cpp`:summary output
- `src/memcache/csrc/common/mmc_ptracer.h`：`TP_MMC_META_BUILD_DIST_TABLE`

**UT/ Document:**

- `test/ut/testcase/memcache/csrc/meta_service/test_local_first_strategy.cpp`: Examples of distribution table construction, bonding, regression paths
- `docs/zh/.nav.yaml`, `docs/zh/memcache_config.md`, `docs/zh/memcache_python_api.md`, `docs/zh/memcache_c_api.md`, `docs/zh/environment_variables.md`: Configuration item, API and priority description

- **References:**
  - Source: `src/memcache/csrc/common/mmc_locality_distribution.*`, `meta_service/mmc_meta_manager.*`, `meta_service/mmc_meta_net_server.cpp`, `meta_service/mmc_global_allocator.h`, `proto/mmc_msg_client_meta.h`
  - Authentication script: `/home/qzx/develop_repo/verify_local_first.py`
- **Terminology:**
  - BackId: node connection IP/domain, shared with multiple LocalService (node proxies and group dimensions)
  - ROLE: `writer` (author, P)/`memory` (pure memory contribution, D)
- `BackendDistribution` maps each writer backendId to weighted target backendIds. Registration and unregistration rebuild the table.
  - PreferredRank \_: list of priority rank in AllocOptions; local \_ first expanded target backendId all ranks (after shuffle)
  - local\_first\_Fallback: target backendId distribution failed and back to AllOC\_RANDOM Count
- **Document Synchronization:** Completed - `docs/zh/memcache_config.md` (`alloc_strategy`, `backend_id`, `role`), `docs/zh/memcache_python_api.md` (`LocalConfig.backend_id`/ `role`, `MetaConfig.alloc_strategy`), `docs/zh/memcache_c_api.md` (`local_config` field), `docs/zh/environment_variables.md` (`MMC_LOCAL_SERVICE_BACKEND_ID`/ `MMC_LOCAL_SERVICE_ROLE`).
- **Self-validation report:**《MemCache Local-First Self-validation report (8 x A3 live machines, including configuration, validation items and recurrence steps).
