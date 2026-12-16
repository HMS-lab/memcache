# Drain data migration design

**Author** @huawei_zixiqu<br>
**Created** 2026-11-07<br>
**Updated** 2026-11-24

***

# 1. Overview

## 1.1 Overview

Before scaling down a cluster, shutting down a node, or performing hardware maintenance, submit a Drain job to move the HBM and DRAM replicas under a given `node_label` to other ranks. Use the returned job ID to check progress or request cancellation. Existing readable replicas on draining ranks remain accessible, and new allocations bypass those ranks.

## 1.2 Motivation

Drain moves replicas in advance so operators can determine when a node is ready to take offline. Capacity constraints and concurrent deletions can leave some data unmigrated. The job reports these outcomes separately.

## 1.3 Scope

Drain runs through the HTTP management API. MetaService keeps jobs and statistics in memory. Persistent jobs, failover, throttling, batch RPCs, SSD replica migration, and a Python Drain API are future work.

# 2. Case analysis

| Scenario | Expected behavior |
| --- | --- |
| Select source nodes | Match registered ranks by exact `node_label`. One label can match multiple ranks. |
| Select target nodes | Combine ranks from all target labels. MetaService selects targets automatically when the list is omitted, `null`, or empty. |
| Exclude draining ranks from allocations | New allocations skip draining ranks. Forced allocation on a draining rank fails. |
| Submit and query jobs | Submission returns `drain_id` immediately. Use that ID to query status, progress, and final statistics. |
| Cancel | Workers check for cancellation before the next blob. Replicas already migrated stay in place. |
| rank write-off | Clear the frozen tags after a complete write-off, including 0Gwriter. Reuse the new process of the same rank to be allocated normally |

# 3. Overall design

## 3.1 module and call chain

```text
POST /api/v1/drain_jobs → MmcHttpServer → MmcRestApiFacade::DrainJob
  → Exactly resolve source and target labels MmcMetaMgrProxy::SubmitDrain
    → MmcMetaManager registers the job → MetaService’s general thread pool runs the Drain coordinator
    → The dedicated drain_pool moves blobs → Report job status and statistics

GET /api/v1/drain_jobs/query → MmcRestApiFacade::QueryDrainJob → Query job statistics and draining ranks
POST /api/v1/drain_jobs/cancel → MmcRestApiFacade::CancelDrainJob → Set the job’s cancellation flag
```

`MmcMetaService` handles LocalService registration and media mount, and calls manager through proxy. Node tags, Backend ID, role, medium and SSD capabilities are centrally registered in `MmcRankInfo` at manager. Manager publishes kv_event at metadata change and maintains the rank and backend index required for node relative and distribution.

## 3.2 Key Data Structure

| Data Structure | Purpose |
| --- | --- |
| `MmcRankInfo` | Save rank, node tags, Backend ID, roles, media and SSD capabilities |
| `MmcGlobalAllocator::drainingRanks_` | rank level freeze collections for screening when assigning and moving selected targets |
| `MmcDrainStats` | Save task ID, demark, status, number of plans, move progress and final statistics |
| `DrainBlobTask` | Each corresponds to a pending source, Blob, with an index of key, source location, size and belonging to key |

## Life cycle of 3.3 driving state

| Phase | Behaviour |
| --- | --- |
| Enter | Backstage coordination task calling `TryStartDraining`, pick up the source rank at once. Same rank can only be collected by one job |
| Maintenance | Freezed rank keeping running after normal end, failure or cancellation of task |
| Exit | `UnregisterRank` calls `StopDraining` during the entire rank write-off. Some media are still frozen while offloaded, and 0G write-off is cleared |

If the cancelled sign is seen before the job is sent to the source rank, it ends directly with `cancelled`. To reassign a frozen node, the whole rank must be cancelled and re-registered.

# 4. Detailed design

## 4.1 distribution quarantine

`MmcGlobalAllocator::Alloc` adds drawing rank to the exclusion pool. `ALLOC_FORCE_BY_RANK` directly rejects when pointing at driving rank, and `ALLOC_LOCAL_FIRST` reapplies exclusion pools when returning to random distribution. The migration target allocation also follows this entry point.

## 4.2 Phase-out and Local Metadata Backup

| Path | Achieved |
| --- | --- |
| Water Level/LRU Phase-out | Dismantling in LRU order, including all readable copies at key. Skip the key when there is an active lease |
| Forced debris eviction | Remove Draining rank from the debris rank list |
| Time-Screeching | Skipping rank |
| LocalService metadata backup | Manager Call source rank `DrainRank` to clear the backup queue to be sent and wait for the task in progress. The backup is used for reconnecting LocalService to recreate metadata |

If a copy of the source in the snapshot is eliminated from the watermark or removed from the client, Drain will record the copy of the source as `skipped` if it is found to have disappeared during the migration. SSD will be used as an extended cache of DRAM.

## 4.3 `MmcMetaManager::Drain` execution process

1. Checks the cancel and source, target rank list. If the same task has the same source and the target, the background task ends with `failed`.
2. The source of the atom is rank and freezes its distribution and metadata backup. The frozen source rank skips, and if all is frozen, it ends with `done` and counts as zero. Check the watermark after freezing and triggers a different eviction if necessary.
3. Collects the key of the hit source rank by `IterateIf`. Read a copy by key and lock to generate a migration task for each source HBM/ DRAM Blob.
4. Press HBM and DRAM to select the mounted rank target, respectively, to exclude the source rank and the running rank. Select the target in a visible manner and then cross the target list.
5. Submits the worker to the stand-alone thread pool, retrieving the Blob task. Each worker randomly selects the target from the candidate, and finds that the target has reached its candidate and removes and rechecks it from the candidate. Excludes the frozen target's number of non-consumptive re-tests; when the medium's target is frozen, the corresponding task count fails. `MMC_NOT_ENOUGH_MEMORY` (`-3016`) attempts a maximum of 10 times (including the first time) per round, and only one retrys. Other errors end the current Blob's attempt.
6. After each round of worker exits, the Blob bytes of OOM are aggregated by media, with 105% (upward to byte) as the target for this round. The cold copy is phased out in the order of the LRU on the target rank and the current drying rank, and out of range or there are active leases. After cumulative release bytes reach the target or candidate is exhausted, only the Blob bytes of OOM are retried and the source copy is counted as skipping when they have been phased out. The release of the medium is zero, or the last round is tried when other eviction exceeds one second.
7. Summarizes the result of the key level. The normal run-through ends with `done`, where individual key failed or OOM. The data is saved when `cancelled` is cancelled.

`max_concurrency` defaults 8 and less than 1 by 1. The maximum number of workrs for a single job is the minimum number of people requesting co-operation, waiting to move Blob numbers, and the size of a thread pool. All jobs share 16 migration routes. Meta stops receiving submissions and requests to cancel an uncompleted task and waits for coordination tasks and moving workker to destroy the workspace when it exits.

## 4.4 and parallel `IterateIf`

When you inject a shard thread pool, `MmcMetaContainerShardedLRU::IterateIf` press a read-only word in parallel, and each shard writes its own results and consolidates them when it is finished. Debris sorting reuses this path, filtering in parallel, then creating a serial index.

## 4.5 Migration of individual copies

`MoveBlob` Finds readable source copies, allocates space on the target rank of the same medium, and sends `CopyBlob` RPC to the target LocalService. The target copy is registered as readable only to remove and release a copy of the source, and then release kv_event. Keep a copy of the source when the distribution or copy fails for subsequent processing. Dragin swaps the medium rank with `updateLru=false` and keeps the LRU position of key.

# 5. Interface compacts

Full field, example and HTTP return code [RST interface document](../../memcache_restful_api.md) Section 18-20.

## 5.1 Commit

`POST /api/v1/drain_jobs`. The simplest request is `{"node_label":"node-a"}`. The label is coded with a maximum of 63 bytes by UTF-8, and the NUL is forbidden to match accurately with the registered tag. Unknown source labels, none of the visible target labels are matched, and the parameters are returned to HTTP 400 illegally. Submit `status=submitted`, `drain_id`, `src_ranks` and `dst_ranks` successfully.

## 5.2 Query

`GET /api/v1/drain_jobs/query?drain_id=<uuid>` Returns the flat count of a single task. `drain_id` Back `drains`、`draining_ranks` and freeze the rank number `count`. Unknown task returns HTTP 404. The task is in queue and execution `submitted`Finals include: `done`、`failed` and `cancelled`。

## 5.3 Cancel

`POST /api/v1/drain_jobs/cancel`, request `{"drain_id":"<uuid>"}`. Continue searching for the mission finality when `cancelling` is received. Worker check the cancelled mark at the Blob border and still needs to return in transit to RPC. The frozen source rank maintains drawing. Unknown tasks return HTTP 404 and closed tasks return HTTP 409.

# 6. Anomalous and Border

| Scenario | Behaviour |
| --- | --- |
| A copy of the source disappears while constructing a task or moving | Include `skipped_keys` |
| There is no target available for a medium | The key is included in `failed_keys`. The task state is still `done` when the process is properly running |
| Target space is inadequate | Retry exhausting `oom_keys`. A copy may still be left at the source rank, `done` only means that the task is running out |
| Some of the target labels are not matched | Skip unmatched tags, use the remaining valid target. All do not match returns HTTP 400 |
| Two job shared source rank | Every rank migration from first-receiving job only |
| Two job shared target rank | Competition for the same target capacity and global migration routes |
| SSD Copy | Drain only moves HBM/DRAM copies. Only the key of a SSD copy does not count the planned migration |
| SSD Return to Warming | The in situ SSD path to warm will fail at the distribution stage if it is assigned by force to draining rank. The SSD metadata separation path will be selected by allocator, using other available rank |

# 7. Deservable

Submits log log logs to record the number of source tags, source and target rank numbers, and the degree to which requests are issued. After migration starts, the number of keys and Blobs is recorded, and the result of migration is recorded at the end. When target space is insufficient, single Blob retrys Warn. Each round of INFO records tasks ID, rotation, migration success and OOM number of Blobs, OOM bytes, phasing out the number of key and the number of assigned bytes that are actually released. The query statistics will account for the spent key in `oom_keys`.

Planning fixes `total_keys` and `total_blobs`. Execution updates `moved_blobs` and `moved_bytes`. Completion or cancellation assigns each planned key one outcome. Cancellation preventing any replica’s first move or subsequent OOM retry counts toward `cancelled_keys`. Completed moves still count. Classify other keys in order of OOM, other failure, skipped, evicted after migration and success. Match successfully moved key names against whole keys deleted by each OOM retry in this task. Count each fully migrated and subsequently removed key once in `evicted_keys`. Partial release leaves the key present. `moved_blobs` and `moved_bytes` retain completed transfers.

# 8. Performance

Moves a single Blob to call a copy of the RPC. Each workingr receives a task independently, each workingr handles his own Blob. The copy of the RPC is 60 seconds out of time. Thread pool limits the number of migrations that are carried out at the same time. The snapshot cost varies with the size of the metadata and the number of hits on key.

4 MiB Blob's two machine tests were completed and 25,600 Blobs were fully moved at 4 hours, taking time to 3.395 seconds and successfully moving 100 GiB. Successfully migrating 95.23 GiB and time to 1.977 seconds at 8 visible times, of which 1,222 keys were not moved due to insufficient target space. The amount actually moved depends on available space, source data and shared resource loads.

# 9. Test

| Example | Overwrite Point |
| --- | --- |
| `TestMmcGlobalAllocator.DrainExcludesRanksFromAlloc` | Distribution excluded rank, mandatory assignment of draining rank distribution failed, local-first retreat continues to exclude |
| `TestMmcGlobalAllocator.ForceUnmountKeepsRankDraining` | Force unmounting of single medium to keep rank frozen |
| `MmcMetaServiceHttpTest.DrainFreezeFollowsRankRegistration` | 0Gwriter write-off clean-up, re-entry with the same number, unfrozen with the last medium unloaded |
| `MmcMetaServiceHttpTest.DrainJob_*` | Request to verify, query, cancel the error branch and walk migration statistics |
| `TestMmcMetaManager.StopWaitsForCoordinatorsAndIndependentDrainWorkers` | Cancel, wait for coordination, and then destroy the migration route pool. |
| `TestMmcMetaContainerShardedLRU.IterateIfParallelMatchesSerial` | Parallel run-through is consistent with serial results |
| `TestMmcConfiguration.NodeLabelBoundaries` | Label length boundaries and illegal input rejections |

Two machines verify that independent deployments, co-process deployments, relabelling, and cancellation and target space are insufficient. A new process can be used normal PUT/GET when 0G write-off is verified with `world_size=1`. A combined version of UT is 867 pass and skip, 75.5 % coverage, and branch coverage 45.0 %.

# 10. Current Limit

The task log is lost after the Meta process or the end of the manager life cycle. The migration has been cancelled and rank continues to wait for write-off. The migration range is HBM/DRAM. The same medium moves each Blob using a separate RPC interface to provide task statistics and logs.

`BmRegister` encodes `nodeLabel` and NDS file slot in descending order after the required fields are already in place. Slot is coded when 0, indicating that the file slot is not set. The same version of Meta and LocalService is used for updating and restarting.

# 11. Key Code Position

| Module | Documentation |
| --- | --- |
| HTTP interface | `RegisterDrainJobEndpoints` for `src/memcache/csrc/meta_service/mmc_http_server.cpp` |
| Tab Parsing, Querying and Cancel | `src/memcache/csrc/meta_service/mmc_rest_api_facade.cpp` |
| Job, migration and runk registration | `src/memcache/csrc/meta_service/mmc_meta_manager.cpp` |
| Allocation and freezing | `src/memcache/csrc/meta_service/mmc_global_allocator.h` |
| rank Broken chain and medium unmounted | `src/memcache/csrc/meta_service/mmc_meta_service.cpp` |
| Local metadata stepback | `src/memcache/csrc/meta_service/mmc_meta_backup_mgr_default.cpp` |
