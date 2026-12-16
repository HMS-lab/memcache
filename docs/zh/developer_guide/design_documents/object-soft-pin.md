# Object-level soft pinning design

**Author** @lfzax1<br>
**Created** 2026-12-02<br>
**Updated** 2026-12-03

***

## 1. Overview

### 1.1 Introduction

Inference tasks can add soft pin references to ready HBM or DRAM objects. During protection, explicit deletion returns a per-key error and watermark eviction prefers ordinary objects.
All references on an object share one deadline. Releasing the last reference or reaching the deadline restores normal eviction eligibility.

### 1.2 Motivation

Concurrent requests may reuse the same KV cache and finish in any order. Reference counting lets each caller release protection independently.
A client crash can leave outstanding references. A finite default lifetime limits their duration while readers can renew protection for objects still in use.

### 1.3 Goals

- Add or remove references in batches with per-key results. Apply timed-out retries only once.
- Protect active objects, restore eviction eligibility for expired cold objects and bound work under lock during reinsertion.
- Keep protection, renewal and expiry semantics consistent across single and sharded LRUs.

**Non-goals**

- Soft pins provide no residency, durability or recovery guarantees. Leases still protect reads and writes.
- TTL controls only protection. Expiry alone neither deletes data nor migrates it between media.

## 2. Interfaces and protocol

### 2.1 C++ and Python interfaces

```cpp
auto results = store->SoftPinAdd(keys);     // Default is 1800000 ms.
auto permanent = store->SoftPinAdd(keys, 0);
auto released = store->SoftPinDec(keys);
```

```python
results = store.soft_pin_add(keys, ttl_ms=1800000)
released = store.soft_pin_dec(keys)
```

C++ `ttlMs` and Python `ttl_ms` use milliseconds and default to 30 minutes. Use `0` for indefinite protection. Explicit decrements still work.
Results match input order and length, processing duplicates individually. Adding a reference requires membership in the memory LRU and at least one readable memory replica.
References can also be decremented during migration. Missing keys return `MMC_OBJECT_NOT_EXISTS`. Decrementing zero or expired references returns `MMC_UNMATCHED_STATE`.

### 2.2 Batch RPC

After the header, `ML_BATCH_SOFT_PIN_REQ` carries keys, operation, request ID, 64-bit TTL and 32-bit retry budget, both in milliseconds. Responses contain per-key results.
The server identifies retries by request ID and verifies operation, ordered key digest, key count and TTL. Reusing an ID with a different TTL returns `MMC_INVALID_PARAM`.
Explicit deletion during protection returns `MMC_OBJECT_SOFT_PINNED` (`-3111`) for the key.

## 3. Architecture and implementation

### 3.1 Reference counts and deadlines

Three atomic metadata fields hold the reference count, monotonic deadline and renewal interval.
The deadline `softPinExpireAtMs_` publishes protection state. Writers update interval and count before publishing the deadline with release ordering.
One acquire load tells readers the state. Zero means unprotected, `UINT64_MAX` means indefinite and other positive values are finite deadlines.
Finite protection expires when current time in milliseconds reaches the deadline.

- The first add or first add after expiry starts at one with the supplied TTL. Finite deadlines saturate at `UINT64_MAX - 1`.
- Adding to an active pin increments the count and retains the later deadline and longer renewal interval independently. Any indefinite pin takes precedence, setting deadline to `UINT64_MAX` and interval to zero. CAS preserves concurrent read renewals when merging deadlines.
- The last decrement clears deadline and interval. Expiry clears all references together. Adding at the count limit returns `MMC_ERROR`.

### 3.2 Renewing hot keys

`Get`, `Exist` and batch existence checks promote LRU entries. For active finite pins with less than half the renewal interval remaining,
CAS extends the deadline to now plus that interval. Skip zero, indefinite and expired references. Accessing an expired object clears old references and restores it at the ordinary list head.

### 3.3 LRU candidates and periodic restoration

Each shard’s `metaMap_` owns keys and `ValueLruItem` nodes. Nodes store value, `keyPtr_` pointing to the map key, access sequence, medium and lazy deletion flag.
Each node inherits three distinct tag bases with independent `IntrusiveLink` predecessor and successor pointers.

| Link | Membership | Purpose |
| --- | --- | --- |
| `MainLinkTag` | Main LRU per memory medium | Access order and FIFO lazy suffix at the tail |
| `NonPinnedLinkTag` | Ordinary candidate LRU per medium | Evict ordinary objects first and determine eligibility by link state |
| `PinnedLinkTag` | Per-shard `pinnedList_` | Track references requiring inspection, including expired objects awaiting restoration |

All three indexes use `IntrusiveList`. Each circular doubly linked list has a fixed sentinel whose links point to itself when empty.
Both lazy suffixes start at their respective sentinels when empty. Traversal checks the sentinel before using C++17 `static_cast` through the corresponding tag to recover
`ValueLruItem` and read value and lazy flag directly. Candidate collection, cold sequence sampling and suffix boundary checks need no map lookups.

`Insert` constructs in place in `metaMap_` and returns on duplicates. On success it binds the key pointer, assigns a sequence and links the node.
Rehashing preserves element addresses. Nodes cannot be copied or moved. `Erase`, `EraseIfMatch`, `EraseIfEmpty`, `EraseIf` and
the `REMOVE` branches of `ApplyEvictResult` and `EvictCandidate` call `UnlinkAll` under both write locks, update suffix boundaries and scan cursor, then erase the map node.
The seventh path, `EraseAll`, clears lists, resets boundaries and cursors to sentinels, then clears the map.

To restore an ordinary candidate, `InsertNonPinnedInMainOrder` follows `MainLinkTag::prev` up to 64 steps toward the head.
Insert after the first ordinary predecessor or at the head if reached. Beyond the limit, periodic expiry restores entries at the cold end before the lazy suffix.
Explicit decrement and failed eviction restore them at the hot end. Preserve sequence and lazy suffix in both cases.

With periodic watermark checks enabled, the active node’s `evict_check` calls `ExpireSoftPins()` before watermark eviction and defragmentation.
`ExpirePinned` scans each nonempty shard’s `pinnedList_` from `expireCursor_`, skipping the sentinel and stopping after one lap.
By default each pass examines up to 4096 nodes (`maxScan`) and collects up to 4096 keys (`maxBatch`) overall. It reads expiry directly and copies only matches.
Stage two looks up batches of up to 64 keys, rechecks expiry under the object lock, clears expired references and restores eligibility. Deadlines still apply with periodic checks disabled.

Watermark eviction bounds both ordinary and pinned fallback windows. `MultiLevelElimination` adds 10% to the target, rounded up with a minimum reserve of 64,
to cover candidates lost to leases or concurrent promotion. Recalculate the fallback reserve from the remaining shortfall.
A single LRU takes tail candidates. Sharded LRU samples sequences for a global cold boundary, then collects within it. Supplemental ordinary candidates also have per-shard limits.
`EvictPinnedFallback` samples only fallback entries and tries expired objects first within the window. Exhausting it can leave eviction below target.

### 3.4 Idempotent server replay

With retries off, ID zero executes directly. With retries on, all deliveries of one batch share a nonzero ID.
The server serializes lookup, update and result publication. Hits return the first result without double counting or extending TTL.
After first completion, retain results for the retry budget (capped at 600 seconds) plus one second in flight. Budgets of at least 60 seconds get another 60-second RPC timeout. Reclaim in expiry order.
The cache holds 65536 entries. Uniform results store one status and key count. Mixed results share a limit of 4194304 per-key codes. Check full batch capacity before execution and charge actual saved codes afterward. Insufficient capacity returns `MMC_EXCEED_CAPACITY` for new batches. Existing entries remain replayable.

### 3.5 Object lifecycle

- **Lazy deletion and SSD retention.** Active pins reject ordinary deletion and all combinations of `LAZY` and `KEEP_SSD`.
  Successfully pinning a lazy entry promotes it to the head and clears lazy deletion.
- **Watermark eviction and defragmentation.** Eviction prefers ordinary entries before pinned fallback. Periodic defragmentation skips protected keys.
  Forced release after allocation failure first selects ordinary readable replicas on target ranks. For fallback each shard gathers up to `count` candidates in LRU order.
  Merge and place expired entries awaiting cleanup ahead of active pins within the window, preserving LRU order per group. Recheck pins and active leases before release.
- **Drain and node failure.** Drain frees ordinary objects first and falls back as needed. Node failure still requires removal of invalid replicas and empty metadata.
  Forced `RemoveAll` also clears the indexes.

### 3.6 Estimated memory per key

On ARM64 Linux with libstdc++ (CXX11 ABI) and glibc, `mallinfo2()` measured average resident metadata over 50,000 keys using `std::string_view` container keys, a `(rank, media)` reverse index, inline lease holders and on-demand read condition variables. Two components contribute.

- **Objects and replicas.** `MmcMemObjMeta` used 192 B (`sizeof = 184 B`, including `MmcReferable`, `sessionId_`, `blobs_`, `std::mutex`, `readWait_`, `rankBlobIndex_` and owned `key_`). Three SoftPin atomics bring it to 208 B (`sizeof = 200 B`, +16 B). Non-SSO keys add a heap allocation for `key_`. Each `MmcMemBlob` and its `blobs_` list node cost 160 B (128 B + 32 B).
- **Container indexes.** The previous single list used an 80 B map node, 32 B `std::list<const Key *>` node and 13.6 B/key in buckets, totaling about 125.6 B/key. Circular intrusive lists embed main, unpinned and expiry links in one 128 B map node, eliminating separate allocations and traversal lookups. Including buckets this costs about 141.6 B/key (+16 B/key).

| Key length | Previous container | Intrusive container | Previous total (1 / 2 replicas) | Intrusive total (1 / 2 replicas) | Net increase |
| :--- | ---: | ---: | ---: | ---: | ---: |
| 12 B (inline SSO) | 125.6 B | 141.6 B | 477.6 B / 637.6 B | 509.6 B / 669.6 B | +32.0 B |
| 48 B | 125.6 B | 141.6 B | 541.6 B / 701.6 B | 573.6 B / 733.6 B | +32.0 B |
| 64 B | 125.6 B | 141.6 B | 557.6 B / 717.6 B | 589.6 B / 749.6 B | +32.0 B |
| 128 B | 125.6 B | 141.6 B | 621.6 B / 781.6 B | 653.6 B / 813.6 B | +32.0 B |

These figures cover resident metadata allocations only. Production RSS also includes glibc fragmentation, preallocated shard buckets, allocator free segment indexes and temporary candidate buffers. Three lists and atomics add 32 B/key, or about 3.2 GB for 100 million keys (5.1%–6.7% of the single-replica total).

## 4. Concurrency and lock order

Scan order is `expireScanMutex_ → metaLock_ → lruLock_ → objMeta->Mutex()`. Ordinary operations start with the container lock. Unlinking under shard write locks needs no scan mutex.
`EraseIfEmpty` takes container and LRU write locks before the emptiness callback, which may lock the object. Unlink and erase in the same critical section.
For reference updates, verify object identity, change count and deadline under the object lock, then synchronize indexes and candidates before releasing the LRU write lock.
Restore eligibility even when a decrement after expiry reports a state mismatch.

An atomic flag limits concurrent periodic cleanup. Shard collection takes the scan mutex followed by container and LRU read locks, records the next node and releases all three.
Under the LRU write lock, `UnlinkPinned` advances the atomic cursor to the successor before unlinking its current target.
Each restoration batch takes a container read lock and LRU write lock and rechecks deadlines under the object lock. Deletion, recreation or repinning between phases therefore preserves current valid pins.
Normal hot-key renewal uses atomics alone. Only expired cleanup needs the object lock.

## 5. Diagnostics and testing

- Distinguish missing keys, state mismatches, blocked deletions and replay capacity errors per key. Capacity logs include request ID and usage.
- Use fixed monotonic milliseconds for deadline boundaries, half-period renewal, mixed TTLs, indefinite pins and overflow. Verify restart at one after expiry.
- Test access, periodic cleanup, ordinary lists and actual watermark selections on both LRUs. Replay one ID with identical parameters and changed TTL to verify original results and parameter errors respectively.
- Verify order and count after rehash, cover each unlink path and continue small scans after deleting the cursor target.
- Run concurrent inserts, deletes, promotions, demotions, pin updates, expiry scans and eviction on both LRUs under AddressSanitizer to check node lifetimes.
