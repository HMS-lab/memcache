# Prefix Leaf Eviction Audit Notes

## Status

Audit completed on branch `feature/prefix-parent-api-contract`.

Implemented after the audit:

- cross-shard detached-child bookkeeping repair;
- newly exposed ready-parent requeueing;
- global oldest-leaf selection across prefix-index shards;
- policy-token revalidation before preferred eviction and requeue after an unsuccessful preferred attempt;
- benchmark per-key update validation, cleanup of successful allocations after a partial allocation failure, actual
  component-write accounting, production-equivalent sharded-LRU selection, and a direct final MetaService metric
  snapshot.

Not implemented: logical K/V group eviction. `BatchAllocWithParents` does not carry an explicit stable logical-page or
component-group identifier, so inferring coupling from physical key spelling or parallel paths would silently change
the generic API's meaning. Add an explicit internal grouping contract before implementing this policy.

The implementation is memory-safe as a best-effort policy hint: `MetaContainer`, object metadata, media state, and
leases remain authoritative. It is not yet correct as a logical K/V-page eviction policy, and current benchmark
results do not demonstrate a prefix-eviction benefit.

## Confirmed root causes of poor benchmark results

1. **K and V are independent eviction units.**
   - Physical paths are intentionally separate (`*_k` and `*_v`).
   - Prefix candidate selection and preferred eviction operate on one physical key at a time.
   - A logical page can retain K while V is evicted, or vice versa.
   - This directly explains high `partial_pages`; it is a partial-cache-hit metric, not proof of corruption.

2. **Prefix candidates are not globally oldest leaves.**
   - `PrefixTreeIndex::PopLeafCandidate()` starts from a rotating shard and returns the first valid shard-local leaf.
   - Ordinary sharded LRU instead derives a global oldest set across shards.
   - Prefix eviction can therefore evict a newer leaf while an older leaf exists in another index shard.

3. **The synthetic benchmark structurally favors ordinary LRU.**
   - With `shared_prefix=100%`, `shared_prefix_pages=5`, and `request_pages=6`, only the final page varies.
   - All five shared pages are requested every time, so normal LRU naturally retains them.
   - With 32 KiB components and 16 MiB capacity, approximately 251 complete K/V leaf pairs fit:
     - fanout 512 predicts roughly 91.5% page hit rate; observed LRU is 90.85%.
     - fanout 1024 predicts roughly 87.4% page hit rate; observed LRU is 87.07%.
   - At 100% sharing `rootCount` has no effective impact because all requests use root 0.
   - `prefixDepth` above `requestPages` is not exercised.

4. **Partial-page repair reports attempted component writes, not necessarily physical writes.**
   - A repair request includes every component from the first incomplete page onward.
   - Already-present components can return `MMC_DUPLICATED_OBJECT`; they are not rewritten.
   - The original benchmark nevertheless counted every requested component as written.
   - `MMC_REPEAT_ALLOC` lease creation is guarded by `ALLOC_FLAGS_GVA_MALLOC_MASK`; the benchmark uses flags `0`, so
     duplicate repair does not create repeat-allocation leases in this benchmark.

5. **Prefix bookkeeping has measurable potential overhead.**
   - Every successful read calls `Touch()` and appends a lazy heap entry.
   - Heap entries become stale after later accesses and are removed only when popped.
   - Prefix metrics publication calls `GetStats()`, which scans all nodes to calculate orphan count.

## Confirmed implementation defects

1. **Wrong-shard detached-child bookkeeping**
   - File: `src/memcache/csrc/meta_service/mmc_prefix_tree_index.cpp`
   - On removing a non-leaf node, detached child counts are stored in `parentShard`, but later recovered from the
     registering key's shard. A recreated parent may lose its child-count hint.

2. **Newly exposed ready parents do not become candidates**
   - File: `src/memcache/csrc/meta_service/mmc_prefix_tree_index.cpp`
   - Removing the final child decrements `childCountHint`, but does not add the now-leaf ready parent to the heap.

3. **Candidate freshness is not validated at eviction**
   - File: `src/memcache/csrc/meta_service/mmc_meta_manager.cpp`
   - The index returns `{key, generation, accessSequence}` but the provider passes only `key` to the container.
   - The container revalidates key identity and media, but not prefix generation, recency, or leaf status.

4. **Candidates are destructively consumed if not evicted**
   - File: `src/memcache/csrc/meta_service/mmc_prefix_tree_index.cpp`
   - A candidate is popped before tier filtering and before eviction. Tier mismatch, an active lease, or a move-down can
     remove it from future prefix consideration until a later access pushes another heap entry.

5. **Force-fragmentation complete deletion can leave a stale prefix node**
   - File: `src/memcache/csrc/meta_service/mmc_meta_manager.cpp`
   - `ForceReleaseKey()` erases empty metadata without calling `RemovePrefixNodeIfMatch()`.

## `partial_pages` semantics

Defined only in `example/meta_service_bench/bench_meta_service.cpp`:

- Counted once per request at the first logical page with between one and `componentCount - 1` readable components.
- It counts request observations, not unique pages and not individual K/V events.
- It is not incremented more than once per request.
- It does not itself indicate corruption: one physical component remains valid and accessible.

## Benchmark limitations and correctness issues

1. A failed allocation within `DoBatchPutWithParents()` originally returned immediately and could leave previously
   successful allocations without a subsequent `WRITE_OK` or `WRITE_FAIL` state update.
2. The original benchmark ignored per-key `BatchUpdateResponse.results_` values.
3. The benchmark leaves `lruType` at its zero-initialized monolithic-LRU value, while the normal library default is
   sharded LRU.
4. HTTP metric sampling has produced zero samples, so eviction attempts, successes, fallbacks, stale heap pops, and
   real index occupancy have not been measured in the affected runs.
5. Experiment C does not pressure aggregate capacity: four 16 MiB ranks provide about 64 MiB for a roughly 32 MiB
   fanout-512 workload. It is primarily a cold-start/concurrency check, not an eviction test.

## Required fix order

1. Fix index correctness first:
   - detached child counts in the correct shard;
   - requeue a ready parent when its final child is removed;
   - remove stale index node after complete force eviction.
2. Make prefix candidate selection globally oldest across index shards.
3. Preserve candidate generation/access information to eviction and revalidate policy eligibility immediately before
   use; requeue rejected candidates where still eligible.
4. Introduce internal logical K/V sibling-group eviction without changing the public parent-aware API.
5. Correct benchmark state/response handling and capture direct metrics before comparing policies again.
6. Add focused tests before performance claims:
   - K/V atomic group eviction;
   - sequential leaf removal exposing a parent;
   - cross-shard non-leaf removal/recreation;
   - global oldest leaf ordering;
   - candidate touch/recreation/child-registration race;
   - lease-rejected candidate retry;
   - complete force-eviction index cleanup;
   - integrated prefix-to-LRU fallback.

## Validation status

Attempted focused unit test command:

```bash
bash script/run_ut.sh MmcPrefixTreeIndexTest
```

It could not configure locally because CMake could not find pybind11 at `/share/cmake/pybind11`; no unit test result
is available from this machine. Use the repository build/test scripts in an environment with pybind11 before merging.
