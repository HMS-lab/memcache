# Session affinity design

**Author** @yyang728<br>
**Created** 2026-12-05<br>
**Updated** 2026-12-05<br>
**Status** Implemented on `master_session`. This document covers commit `6f34e8d6`.<br>
**Related issue and PR** [RFC #430](https://gitcode.com/Ascend/memcache/issues/430) · [MemCache PR #740](https://gitcode.com/Ascend/memcache/pull/740)

***

## 1. Overview

### 1.1 Introduction

Session affinity places KV blocks from one session on the same backend when possible and spreads them across its ranks. The backend ID identifies the node. A rank identifies the LocalService providing memory. Applications use a stable session ID across turns and a request ID for each request. Different writers can handle successive turns if they pass the same session ID.

### 1.2 Motivation

MemCache allocates space by key. vLLM-Ascend reuses a contiguous prefix of KV blocks. With random placement, one node can hold early blocks from many sessions. Losing that node shortens all their reusable prefixes even if later blocks remain readable. Grouping blocks by session preserves complete prefixes for sessions on other nodes.

### 1.3 Goals

- With one replica, stable topology and sufficient capacity, keep new blocks on the same backend across changes of writer or request ID. Spread sessions across nodes and writes across ranks within each node.
- Use other available pool capacity when the preferred rank or node fills up.
- Restore shared SSD-only objects by key and recover their session placement. Preserve existing policies for callers that omit session IDs.

## 2. Use cases and requirements

| Use case | Conditions | Expected behavior |
| --- | --- | --- |
| Writes across turns | Two requests in one session write new keys and the preferred node has space | Both keys use the same backend, possibly on different ranks |
| Mixed batch | Multiple sessions and empty IDs | Apply the appropriate policy per key, keeping the previous policy for empty IDs |
| Fallback within and across nodes | The preferred rank or backend cannot fit the block | Try other ranks on that backend before subsequent nodes in order |
| Restore from shared SSD | The last memory replica was evicted and the caller has only the key | Retrieve size and session ID, allocate DRAM using current topology and read back the value |

## 3. Design

### 3.1 Overview

LocalService registers available memory and its backend ID. The vLLM-Ascend connector sends each block’s session with the write request to the MemCache client. MetaService selects the node and allocates on a rank. The client receives the rank and global virtual address (GVA), writes through MemFabric and reports the result to MetaService. Lookup and deletion still use the key.

#### 3.1.1 PUT sequence

This example writes one replica of a new key. The session prefers A, then B. A has ranks 0 and 1, B has 2 and 3. The diagram shows one possible shuffle.

```mermaid
sequenceDiagram
    participant V as vLLM-Ascend connector
    participant C as MemCache client
    participant M as MetaService
    participant A as Global allocator in MetaService
    participant D as MemFabric data plane

    V->>C: PUT(key, value, Session ID)
    C->>M: Alloc(key, size, session ID)
    M->>M: Read backend topology for this medium
    M->>M: Score backends by HRW with the session ID<br/>Node order A, B
    M->>M: Shuffle ranks on A<br/>Rank order 1, 0
    M->>A: Try ranks 1 and 0 in order
    alt A has an eligible rank
        A-->>M: Return first successful rank and GVA
    else Neither rank on A has room
        A-->>M: Current candidates cannot satisfy allocation
        M->>M: Fall back to B and shuffle its ranks
        M->>A: Append B's ranks and retry
        A-->>M: Return target rank and GVA or allocation failure
    end
    alt Allocation succeeded
        M-->>C: Return target blob descriptor (rank, GVA)
        C->>D: Write value to target GVA
        D-->>C: Return copy result
        C->>M: Report WRITE_OK or WRITE_FAIL
        M-->>C: Confirm state update
        C-->>V: Return PUT result
    else Allocation ultimately failed
        M-->>C: Return allocation error
        C-->>V: Report PUT failure
    end
```

With stable topology the next key in this session tries A first again, with a fresh shuffle. Consecutive PUTs can therefore use ranks 1 and 0 on A.

### 3.2 Policy comparison

| Policy | Node selection inputs | Placement across turns |
| --- | --- | --- |
| Random (`random`) | Fresh random choice per allocation | Blocks in one session can span nodes |
| Node affinity (`local_first`) | Writer node and distribution table | The writer selects a backend from the table. Later requests may select other nodes |
| Session affinity | Session ID and candidate backend IDs for this medium | Any writer can reproduce the node order, including during restoration |

### 3.3 Functionality and performance

#### 3.3.1 Topology and allocation

Each LocalService registers a global rank and backend ID. Use one ID per node, shared by its ranks and distinct across nodes. LocalService tries `ock.mmc.local_service.backend_id`, then `MMC_LOCAL_SERVICE_BACKEND_ID`, then the local IP. On registration and deregistration MetaService updates a read-only `backend ID → ranks` snapshot per medium. In separate metadata mode, once storage ranks register, only storage ranks with the requested medium qualify.

MetaService orders backends by highest random weight (HRW), also called rendezvous hashing. Scores depend only on the session ID and backend ID, independent of the writer rank.

```text
input = decimal byte length of session ID + ":" + session ID + backend ID
score = XXH3_64bits(input)
```

1. **Order nodes.** Sort by descending 64-bit score. Break ties by ascending unsigned byte order of backend ID. Independent scores preserve the remaining order when a node leaves.
2. **Allocate on the preferred node.** Shuffle eligible ranks independently for each key. Try them in sequence until the block fits. This lets one session use several ranks on a node.
3. **Fall back by node.** Extend the candidates one node at a time in HRW order, shuffling each node’s ranks only when needed. Skip draining ranks. Report allocation failure after exhausting candidates.

Batch allocation shares one topology snapshot and groups keys by medium and session ID. For B eligible backends, compute B hashes and sort once per group. Keys reuse this order and select ranks independently. MetaService needs no persistent session-to-node map across requests.

#### 3.3.2 SSD metadata and reconstruction

With LocalService storage enabled, the UnderFS type reported during UBS-IO initialization determines SSD metadata mode. Both modes support session placement on first write. They differ in how they locate evicted objects and choose where to restore them.

| Object lifecycle | Combined metadata (`local`) | Separate metadata (`shared`) |
| --- | --- | --- |
| Write to memory | Use the request session ID for placement. Session strings in MetaService objects and LocalService backups stay empty but occupy fixed member space. | MetaService saves nonempty IDs and backs them up to LocalService with memory replica metadata. |
| Flush and evict last memory replica | MemCache retains the SSD descriptor and rank. LocalService saves the descriptor. Local UBS-IO files need no session ID. | MemCache removes in-memory metadata. UBS-IO publishes session and value in one shared file accessible to multiple storage ranks. |
| Restore SSD to DRAM | Allocate DRAM on the rank in the SSD descriptor and read back data without a session lookup. | Query UBS-IO by key for size and session. For nonempty IDs recompute node order using current DRAM topology and read the shared file. |
| Reconstruction | LocalService reports backup descriptors to MetaService with an empty session list. | On reconnection LocalService sends backed-up keys, memory descriptors and session IDs. After a cold start SSD-only objects in the shared directory can be queried and prefetched by key. |

#### 3.3.3 Shared file format

The session ID travels with the data in the UBS-IO write cache (WCache). Cache hits return it from the entry. When BDM disks persist WCache metadata they also store and restore the ID. After eviction to shared storage the file trailer carries it.

Shared v1 uses a fixed 142-byte trailer. The key locates the file. The trailer stores the session ID needed to restore affinity without filesystem extended attributes.

| Field in file order | Length | Contents |
| --- | ---: | --- |
| value | Actual object size | KV data |
| Session slot | 128 bytes | Raw session ID bytes with zero padding |
| magic | 5 bytes | ASCII string `UBSF1` |
| Value length | 8 bytes | Little-endian unsigned integer |
| Session length | 1 byte | 0–128, where 0 means no session |

UBS-IO submits value and trailer as two buffers in one `pwritev` to a temporary file, then publishes it at the final path. Constructing the trailer copies only the session. Size-only queries subtract 142 from file length. Restoration reads the trailer at a fixed offset and validates magic, lengths and session contents before allocation, without reading the whole value.

#### 3.3.4 Lookup and restoration sequence

- **Ordinary lookup.** With `flag=0`, `get_key_info` and `batch_get_key_info` request only size for shared SSD-only objects. A hit returns a readable SSD descriptor with GVA 0. Its rank identifies the node handling the storage lookup and cannot predict DRAM placement.
- **Restoration.** Explicit `prefetch(keys)` and layer-wise lookups that trigger prefetch can recover the session from the file in separate mode. With stable backends and enough capacity, an object originally on the preferred backend returns there. Rank selection runs again. Objects that originally fell back use current capacity.

Here only the shared file remains. The storage rank performing the lookup may differ from the rank holding the new DRAM replica.

```mermaid
sequenceDiagram
    participant C as MemCache client
    participant M as MetaService
    participant S as LocalService performing stat
    participant D as LocalService with target DRAM
    participant F as UBS-IO shared filesystem
    C->>M: prefetch(keys)
    M->>S: Batch query sizes and session IDs
    S->>F: Read shared file trailer
    F-->>S: Object size and session ID
    S-->>M: Return results per key
    M->>M: Order backends and allocate DRAM
    M->>D: Read selected keys into allocated DRAM
    D->>F: Read value by key
    F-->>D: KV data
    D-->>M: Copy complete
    M-->>C: Return prefetch result
```

### 3.4 Configuration and API

Identify nodes with `ock.mmc.local_service.backend_id`. Each key’s session ID triggers affinity on write, so even clusters using `ock.mmc.alloc_strategy = random` can enable it per request.

Python and C++ callers pass one `ReplicateConfig.sessionIds` entry per key in key order. Pass one entry for a single write. Each ID allows up to 128 bytes and excludes NUL. The example uses an initialized `store`. The first two blocks share a session and the third uses the existing policy.

```python
from memcache_hybrid import ReplicateConfig

config = ReplicateConfig()
config.sessionIds = ["chat-42", "chat-42", ""]
ret = store.put_batch(["block-a", "block-b", "block-c"], [b"a", b"b", b"c"], config)
```

Nonempty IDs take precedence even over `preferredLocalServiceIDs`. Empty strings retain existing placement for individual keys. Omitting `sessionIds` or passing an empty list keeps the previous policy for the whole batch, preserving old calls. C uses `mmc_put_options.sessionIds` and `sessionIdCount` with the same semantics. [Python API](../../memcache_python_api.md) · [C++ API](../../memcache_c++_api.md) · [C API](../../memcache_c_api.md)

### 3.5 Operational considerations

#### 3.5.1 Reliability and recovery

- **Rank or backend failure.** MetaService removes failed ranks and updates topology for the medium. New blocks still prefer the backend if eligible ranks remain. If all leave, affected sessions move to the next HRW node. Other backends retain their relative order. Recover lost single-copy blocks from accessible SSD replicas or recompute missing prefixes in the application.
- **Allocation and write failure.** If an attempt falls short of the replica count, release its blobs and expand the candidates in node order. Report final failure to the client. A replica becomes readable after a successful PUT copy and `MMC_WRITE_OK`. On `MMC_WRITE_FAIL`, MetaService cleans up by key to prevent partial reads.
- **MetaService restart.** Combined mode restores ranks from LocalService SSD descriptors. In separate mode a surviving LocalService reconnects and sends backed-up memory descriptors and session IDs. MetaService reconstructs each key’s location and session. Shared file-only objects recover their session from the trailer by key during restoration.

#### 3.5.2 Observability and testing

Record keys per session and configure distinct backend IDs. With sufficient capacity and no evictions, enumerate keys with `get_all_keys` and query readable DRAM ranks with `batch_query_keys?keys=...`. The MetaService DEBUG log `Session topology mapping` maps ranks to backends. Group by session to check placement across turns and distribution within each node.

To test shared restoration, record initial DRAM locations, evict the test keys and confirm with `batch_get_key_info(keys, flag=0)` that only SSD descriptors remain. Call `prefetch` with keys alone. Query DRAM ranks again, map to backends, compare placement per key and verify the original values. [REST queries](../../memcache_restful_api.md)

## 4. Implementation and verification

### 4.1 Single-node failure on A3 2P2D

The A3 2P2D setup used two Prefill and two Decode nodes with four ranks each, Qwen3-4B and 128 tokens per KV block. Random placement distributes keys independently. `local_first` uses the writer and distribution table. Session affinity uses the session ID. Each run stopped Decode node D0 at the same point and sampled for another 180 seconds. Arrows show results before and after failure.

| Metric | Random | `local_first` | Session affinity |
| --- | ---: | ---: | ---: |
| External hit rate | 97.75% → 33.00% | 97.75% → 85.98% | 97.75% → 82.93% |
| TTFT P50 (ms) | 421.59 → 477.32 | 430.35 → 447.10 | 411.08 → 429.54 |
| TTFT P95 (ms) | 496.08 → 2,398.63 | 508.22 → 2,134.32 | 486.35 → 1,669.02 |
| TTFT P99 (ms) | 1,436.86 → 3,166.95 | 1,375.95 → 2,712.11 | 1,503.83 → 2,350.06 |
| Output tokens/s | 262.93 → 250.69 | 262.10 → 250.38 | 263.26 → 250.50 |
| Successful requests/s | 2.908 → 2.794 | 2.898 → 2.791 | 2.911 → 2.792 |
| Successful / sent | 540/540 → 540/540 | 540/540 → 540/540 | 540/540 → 540/540 |

After failure, session affinity beat random placement by **49.93 percentage points** in external hit rate. P95 and P99 time to first token (TTFT) fell by **729.61 ms (30.42%)** and **816.89 ms (25.79%)** respectively. In this window `local_first` had the highest external hit rate (85.98%) and session affinity the lowest P95 and P99. All three achieved 250.38–250.69 tokens/s and completed 540/540 requests.

### 4.2 Node and rank distribution for 20,000 sessions

Four backends with eight ranks each served 20,000 sessions of 32 blocks each at 4 KiB per block, totaling 640,000 allocations. Even distribution would give each node 5,000 sessions and 160,000 blocks, or 20,000 blocks per rank.

| Node (global ranks) | Sessions | Share | Blocks | Block counts for the eight ranks in ascending order |
| --- | ---: | ---: | ---: | --- |
| backend-0 (0–7) | 5,096 | 25.48% | 163,072 | 20,188, 20,391, 20,452, 20,296, 20,514, 20,359, 20,499, 20,373 |
| backend-1 (8–15) | 4,975 | 24.88% | 159,200 | 19,870, 19,752, 20,153, 19,909, 19,896, 19,829, 20,066, 19,725 |
| backend-2 (16–23) | 4,966 | 24.83% | 158,912 | 20,153, 19,865, 19,816, 19,882, 19,758, 19,660, 19,911, 19,867 |
| backend-3 (24–31) | 4,963 | 24.82% | 158,816 | 19,837, 19,815, 19,916, 19,932, 19,806, 19,995, 19,818, 19,697 |

Each node served 24.82%–25.48% of sessions and exactly 32 blocks per session. The 32 ranks held 19,660–20,514 blocks each, a deviation of −1.70% to +2.57% from 20,000. This test used equal block counts and sizes. In production, long sessions and varying block sizes also affect bytes per node.

## 5. Limitations and risks

- **Capacity fallback can widen the impact of failure.** A session may span nodes when its preferred backend fills up. New keys can return when space becomes available. Existing blocks stay in place.
- **Node IDs define affinity boundaries.** Two physical hosts sharing an ID form a single candidate. Changing the ID after restart may change the preferred node.
- **Long sessions can create hotspots.** HRW orders nodes by session, so a long session keeps consuming preferred-node capacity. Affected sessions may need to recompute missing prefixes after failure.

## 6. Open questions

The failure test measured aggregate external hit rate, TTFT and throughput. Counting sessions affected by a Decode node failure requires per-session prefix hit lengths before and after failure, correlated with prior block locations.

## Appendix

| Entry point | Responsibility |
| --- | --- |
| `MmcClientDefault::DoPut` | Request target blobs with session IDs, write data and report status |
| `BuildAffinityOrder` | Score candidate backends by HRW and sort them |
| `MmcMetaService::FillSessionAffinityOptions` | Expand ranks by node, record boundaries and shuffle the preferred node’s ranks |
| `MmcMetaManager::AllocWithNodeFallback` | Shuffle the next node’s ranks and extend candidates on capacity fallback |
| `MmcLocalityStrategy::AssignByRankOrder` | Try ranks in order, skip exclusions and allocate blobs |
| `MmcMetaManager::PrepareBatchRewarmBlob` | Allocate destinations for SSD-only objects in separate mode and group reads by actual DRAM rank |
