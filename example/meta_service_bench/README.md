# MetaService metadata benchmark

This tool runs MetaService and simulated local-service clients in separate child processes. It measures metadata RPC performance without device memory transfers or NPU hardware. Mock BM registration supplies HBM capacity for synthetic workloads and L3 DRAM capacity for trace replay. Backup requests are acknowledged without copying cached data.

Processes appear as `bench_coord` (coordinator), `meta_service` (server), and `bench_client_0`,
`bench_client_1`, etc. (clients, numbered from zero) in `top` and `ps`, including command-line display
(`top -c`). Linux short process names are limited to 15 visible characters; the command-line title
retains the full name when the original argument storage has enough space.

Each client process retains its `MetaNetClient` connection for registration, synthetic warmup, and server callbacks. A separate MemFabric connection submits trace warmup and measured requests asynchronously. Its handshake uses an invalid rank so it does not replace the registered connection. Request messages carry the registered rank where required.

All processes finish registration, validated warmup, and async connection setup before the coordinator releases the startup barrier. Once a process drains its workload, it stops its timer and waits at the teardown barrier with its clients connected. Clients disconnect only after every process has drained its requests, including dependent Updates. Both barriers are outside workload measurement. Setup errors, failed warmup, or a client exiting before a barrier completes abort the run and release waiting peers.

Ctrl+C and SIGTERM request cleanup of clients, MetaService, and perf. The coordinator waits for its
children, retries interrupted waits, and kills and reaps children that exceed the shutdown timeout.
Native children also receive a parent-death signal if the coordinator exits unexpectedly. MetaService
blocks shutdown signals before creating service threads so its main thread can perform graceful shutdown.

The Python runner uses private process groups for the benchmark and off-CPU collector. It acts as a
Linux child subreaper, adopts orphaned descendants, and stops and reaps those groups on completion,
errors, Ctrl+C, and SIGTERM. This prevents exited descendants from remaining as `<defunct>` processes
when a coordinator or collector wrapper exits early. Killing the runner itself with SIGKILL bypasses
cleanup; its remaining children must then be reaped by the system's parent process. Existing zombies
from older runs can only be reaped by their current parent; rerunning the updated benchmark cannot remove them.

## Prefix-tree Workload Simulator

The benchmark also provides a synthetic prefix-cache workload for testing MetaService metadata without SGLang or NPU
hardware. It generates deterministic logical page paths shared by multiple simulated requests, for example:

```text
request 1: A → B → C → D
request 2: A → B → C → E
request 3: A → B → F
```

Each logical page expands into physical component keys. With the default two components this creates independent K/V
paths such as:

```text
A_k → B_k → C_k → D_k
A_v → B_v → C_v → D_v
```

For every synthetic request the benchmark issues `BatchGet` for all physical keys, determines the longest complete
prefix (all components of every page must be readable), and writes only the missing suffix. The physical write layout
is component-major, for example `keys=[C_k,D_k,C_v,D_v]`. Parent-aware mode uses
`BatchAllocWithParentsRequest` with `parents=[B_k,B_v]`; legacy mode sends the same keys through `BatchAllocRequest`.

This supports three directly comparable modes with the same request sequence, keys, component layout and rank memory
capacity: legacy allocation + LRU (A), parent-aware allocation + LRU (B), and parent-aware allocation + Prefix Leaf
Eviction (C). In B, prefix-index maintenance is disabled, so it measures the parent-aware API overhead independently
from the index. C enables normal watermark eviction that prefers ready prefix-tree leaves before ordinary LRU.

### Prefix workload options

| Option | Description |
|---|---|
| `--workload prefix_tree` | Enable the prefix-tree simulator. Default is the existing random put/get workload. |
| `--prefix-roots N` | Number of independent prefix roots. |
| `--prefix-depth N` | Maximum supported request depth. |
| `--prefix-fanout N` | Number of possible branches at each non-shared page. |
| `--shared-prefix-percent N` | Percentage of requests using the hot shared prefix. |
| `--shared-prefix-pages N` | Number of pages in that hot prefix. |
| `--request-pages N` | Logical page count per generated request. |
| `--components N` | Physical components per logical page; `2` means K and V. |
| `--seed N` | Deterministic request generator seed. |
| `--prefix-eviction` | Enable prefix-leaf preference for normal watermark eviction. Default: off. |
| `--fifo-eviction` | Use insertion-order FIFO instead of access-order LRU for ordinary eviction. Default: off. |
| `--tree-eviction` | Use medium-local tree leaves as the only eviction policy, without read-side recency maintenance. Cannot be combined with the previous two flags. Default: off. |
| `--prefix-allocation legacy` | Use the original non-parent-aware `BatchAllocRequest`; use with LRU only (A). |
| `--prefix-allocation parent-aware` | Use `BatchAllocWithParentsRequest`; use without prefix eviction for B and with it for C. Default. |
| `--require-eviction` | Return failure unless the final direct MetaService snapshot reports at least one eviction. |
| `--validate-prefix-workload` | Run the pure generator self-check and exit. |

Tree-only example:

```bash
./bench_meta_service --workload prefix_tree --prefix-allocation parent-aware --tree-eviction --require-eviction
```

### Examples

```bash
# Verify the deterministic generator without starting MetaService.
./build/example/meta_service_bench/bench_meta_service --validate-prefix-workload

# Small deterministic parent-aware run: one rank and one worker.
./build/example/meta_service_bench/bench_meta_service \
    --workload prefix_tree -p 1 -t 1 -n 100 \
    --prefix-roots 1 --prefix-depth 4 --request-pages 4 \
    --prefix-fanout 8 --shared-prefix-percent 100 --shared-prefix-pages 3 \
    --components 2 -c 64

# Concurrent pressure run. `--require-eviction` prevents a no-pressure run from being reported as a pressure result.
# This uses 1 MiB blobs so the 8 possible leaves plus the shared prefix exceed the 16 MiB capacity of every rank.
./build/example/meta_service_bench/bench_meta_service \
    --workload prefix_tree --prefix-allocation parent-aware --require-eviction -p 4 -t 4 -n 10000 \
    --prefix-roots 1 --prefix-depth 6 --prefix-fanout 8 --shared-prefix-percent 100 \
    --shared-prefix-pages 5 --request-pages 6 --components 2 --seed 42 -s 1048576 -c 16

# A/B/C: keep all options after the executable identical.
# A: original allocation API + LRU.
./build/example/meta_service_bench/bench_meta_service \
    --workload prefix_tree --prefix-allocation legacy --require-eviction -p 4 -t 4 -n 10000 \
    --prefix-roots 1 --prefix-depth 6 --prefix-fanout 8 --shared-prefix-percent 100 \
    --shared-prefix-pages 5 --request-pages 6 --components 2 --seed 42 -s 1048576 -c 16

# B: parent-aware allocation + LRU, with PrefixTreeIndex maintenance disabled.
./build/example/meta_service_bench/bench_meta_service \
    --workload prefix_tree --prefix-allocation parent-aware --require-eviction -p 4 -t 4 -n 10000 \
    --prefix-roots 1 --prefix-depth 6 --prefix-fanout 8 --shared-prefix-percent 100 \
    --shared-prefix-pages 5 --request-pages 6 --components 2 --seed 42 -s 1048576 -c 16

# C: parent-aware allocation + Prefix Leaf Eviction.
./build/example/meta_service_bench/bench_meta_service \
    --workload prefix_tree --prefix-allocation parent-aware --prefix-eviction --require-eviction \
    -p 4 -t 4 -n 10000 --prefix-roots 1 --prefix-depth 6 --prefix-fanout 8 \
    --shared-prefix-percent 100 --shared-prefix-pages 5 --request-pages 6 --components 2 --seed 42 -s 1048576 -c 16

# Profile C, then inspect PrefixTreeIndex and metric-publication symbols.
./build/example/meta_service_bench/bench_meta_service \
    --workload prefix_tree --prefix-allocation parent-aware --prefix-eviction --require-eviction --perf --perf-freq 999 \
    -p 4 -t 4 -n 10000 --prefix-roots 1 --prefix-depth 6 --prefix-fanout 8 \
    --shared-prefix-percent 100 --shared-prefix-pages 5 --request-pages 6 --components 2 --seed 42 -s 1048576 -c 16
perf report --stdio -i perf.data | grep -E 'PrefixTreeIndex|PublishPrefixTreeMetrics|std::.*priority_queue'
```

The report includes request/page hit counts, complete-request hits, pages/components written, partial physical pages,
and lookup/write failures. It also shows full hits, misses and partial pages by tree depth, plus the distribution of
contiguous complete-prefix lengths. The direct MetaService snapshot reports heap pushes/pops, access refreshes,
touch updates, candidate validations and invalid stale pops. A partial page means only a subset of its physical
components was readable; it is never counted as a prefix-cache hit.

## Build and verify

From the repository root, use the supported build entrypoint:

```bash
bash script/build_and_pack_run.sh --build_mode DEBUG --incremental --build_cpp_example ON
./build/example/meta_service_bench/bench_meta_service_async_test
./build/example/meta_service_bench/bench_meta_service_barrier_test
./build/example/meta_service_bench/bench_meta_service_latency_test
```

An activated Python 3.11 virtual environment is selected automatically:

```bash
python3.11 -m venv .venv311
source .venv311/bin/activate
python -m pip install pybind11
bash script/build_and_pack_run.sh --build_mode DEBUG --incremental --build_cpp_example ON
```

Alternatively, pass `--python /absolute/path/to/python3.11`. The selected interpreter supplies its own headers and shared-library paths, including base-installation paths for a venv. Matching Python development files are required. Incremental builds refresh the Python selection; manual CMake cache edits are unnecessary.

The local test executable is built with the example and is not installed in the runtime package. Building requires the repository dependencies, including pybind11, spdlog, and MemFabric. Standalone CMake integration is retained for existing users with installed libraries exporting internal symbols; the in-tree static-library build is recommended.

Runner tests use PyYAML to validate workload examples and fake processes to check profiling handshakes:

```bash
python3 -B example/meta_service_bench/runner_test.py
```

## Grafana dashboard for benchmark clients

Import [bench_clients_dashboard.json](bench_clients_dashboard.json) in Grafana. Select the Prometheus
data source, job and instance that scrape the **benchmark** at `http://<benchmark-host>:16180/metrics`.
If that target already supplies the MetaService panels, the same scrape supplies the client panels
after rebuilding the benchmark. No runner options or extra exporters are needed. The endpoint
is available while the benchmark's MetaService is running. To check it locally during a run, use

```bash
curl -fsS http://127.0.0.1:16180/metrics | grep '^memcache_bench_'
```

Start with a 1–5 second Prometheus scrape interval for replay. The dashboard refreshes every 5 seconds.
`--metrics-interval-ms` controls the coordinator's own polling only. Short runs can finish between
scrapes. To inspect an earlier run, set the dashboard end time to a successful scrape within that run.

The overview covers the whole instance. **Active clients** counts processes inside their measured
workload at scrape time, including replay waits and the final write drain. Warmup and the teardown
barrier are excluded. The **Client details** selector defaults to all ranks in the run (up to 32).
Each rank gets a separate row and retains its totals after it drains. Reload after changing the
process count to refresh the list.

| Panel | Meaning |
|---|---|
| Input Prompt KV Cache Size (SGLang) and latest submissions | One accepted synthetic Put/Get batch or one replay model request. The client records wall-clock time and logical size. Synthetic size is keys × blob size. Replay size is full prompt pages × model page bytes, including cached prefixes and excluding decode output. |
| Written | Simulated bytes acknowledged by successful write updates. Each successful object counts even in a partially failed batch. Reads, warmup, skipped objects and aborted transfers contribute zero. The benchmark copies no payload. |
| Current conversations | For `reply-traces`, each active conversation shows its one-based JSONL record number and completed decodes / total requests. Idle gaps keep the conversation active. |
| Conversations done / total | A conversation finishes at the last decode. Queued writes can still be draining. Each client visits the entire file, so the overview counts one visit per client per record. |
| RPC round-trip latency | Cumulative mean and maximum by stage across the client's workers. Workers publish the existing sample count, sum and maximum with three atomic stores per timed reply. The dashboard computes a weighted mean. Exact percentiles remain in the final pooled report. |

Each scrape captures up to **16 recent submissions per client**. The timeline plots observed sizes at
their submission times. Zoom in to query more frequent snapshots. Bursts can overwrite entries between
scrapes, and identical points can overlap. Request and byte counters cover the whole measured run.
Use the final report's `Written bytes` or the runner's `written_bytes` for the ending total.

The live buffer uses fixed slots. Timestamps, sizes and conversation numbers are sample values,
so Prometheus series counts stay bounded as the run grows. Timeline recording adds one wall-clock
read and shared-memory stores per logical request. Scraping adds aggregation and formatting work
to the benchmark's HTTP server. Measure the effect on the target host before comparing close results.

## Replay SemiAnalysis JSONL traces

From the benchmark directory, set the binary and trace paths in [config.trace.example.yml](config.trace.example.yml)
and run `python3 runner.py --config config.trace.example.yml`. Relative `traces_file` paths resolve from the
runner's working directory. Each JSONL record is a session. During measurement every client visits
the full file once, admitting sessions in a shuffled order derived from `shuffle_seed` and the client rank.
One workload thread advances multiple active sessions while others wait for transfer, prefill,
decode, or an idle gap. Within each session, it flattens subagent groups and serves requests in
timestamp order, with one request in progress per session. The coordinator indexes file offsets
before launch. Each client seeks to a record and parses it when admitting that session.

- Set `workload.mode: reply-traces` and provide `workload.traces_file`. The loader accepts records with
  `block_size: 64` and `hash_id_scope: local`. A full page corresponds to 64 input tokens. Some records
  also include an ID for their final partial page. Replay looks up and stores full prompt pages.
  Keys encode the complete prefix within a trace and model. Replay inserts the same fixed
  64-character hexadecimal mock SHA-256 as the synthetic benchmark into every key, giving
  `trace:<session>:<mock_sha256>:<prefix_id>_k` and the corresponding `_v` key.
  [SemiAnalysis dataset](https://huggingface.co/datasets/semianalysisai/cc-traces-weka-with-subagents-052726-256k)
- `workload.warmup_traces` sets the number of extra sessions **per client** before measurement.
  It defaults to `0` and cannot exceed the number of JSONL records. For example, with
  `warmup_traces: 3` and 16 clients, each client replays the first three sessions in its own shuffle
  using the same concurrency, timing, batching and prefix sharing settings as measured replay.
  Each client drains its writes and waits for all clients to finish warmup. Measurement then
  restarts at the beginning of each client's shuffle, including those three sessions.
  Warmup keys start with `warmup:trace:` and measured keys start with `trace:`. Warmup objects
  occupy L3 until evicted and cannot produce measured hits. Client metrics, latency samples,
  profiling and the coordinator's MetaService deltas exclude trace warmup. Live MetaService
  counters include warmup traffic. The report and runner record the per-client warmup count.
- `workload.share_prefixes` defaults to `true`. Clients replaying the same session can reuse
  each other's pages. Set it to `false` to append the client rank to each page identifier before
  the K/V suffix, for example `trace:0:<mock_sha256>:1:client:3_k`. Repeated requests
  on the same client can still hit. All clients share the L3 capacity and eviction policy in either
  mode. The final report and runner metrics record the effective `share_prefixes` setting.
  [The 16-client example](config.trace.16clients.example.yml) isolates prefixes and uses 128 GiB
  per client (2 TiB total), 10 active sessions per client and a 20 KiB per-token KV proxy.
- Under `workload.models`, specify `model_type: GQA` and `kv_bytes_per_token` for every model name in
  the file. The token size includes both K and V. Each logical page produces two equal-sized MMC
  objects with suffixes `_k` and `_v`. The example uses Qwen3-32B's whole-model BF16 size as a proxy
  for the four Claude labels. K and V × 64 layers × 8 KV heads × 128 elements per head × 2 bytes
  gives 262,144 bytes per token, 16 MiB per page and 8 MiB per object. For a sharded footprint,
  configure the combined K and V bytes per token for one shard.
  [Qwen3-32B model configuration](https://huggingface.co/Qwen/Qwen3-32B/blob/main/config.json)
- `workload.batch_size` counts logical pages. The default of 128 pages covers 8,192 tokens and
  up to 256 MMC keys per RPC. Both components go into the same batch, in page order
  (`A_k, A_v, B_k, B_v, ...`). The valid range is 1 through 8,192 pages, given MMC's limit of
  16,384 keys. For older replay configs with `batch_size: 16384`, remove the field to use the
  new default or set it to 8192 for the largest batch.
  `workload.read_delay_ms` and `workload.write_delay_ms` each default to 500 ms per nonempty
  simulated transfer batch. Set either to zero for a run without that transfer delay.
- `workload.max_active_traces` defaults to 8 per client and accepts 1 through 64.
  `workload.max_idle_gap_ms` caps the recorded idle time before each subsequent request. It defaults
  to 5000. Use zero to remove idle gaps or `null` to preserve them. The gap starts when the previous
  request finishes decode, even if its L3 writes are pending. `workload.shuffle_seed` defaults to zero. A fixed seed and
  client rank reproduce the session admission order for the same file and shuffle implementation.
  RPC arrival order at MetaService depends on runtime scheduling.
- Replay forbids `threads`, `ops`, `blobsize`, `batch`, `queue_depth`, `keyspace`, `warmup`,
  `put_percent`, and `distribution`. Set `capacity_mb` to the mock L3 capacity **per rank**.

Each request checks for the longest contiguous prefix in L3 using batched EXISTS, then acquires read
leases with GET. A page contributes to the prefix only if both K and V are present and retrieved.
After each simulated load, `MMC_READ_FINISH` releases every acquired lease, including those for an
incomplete pair or pages after a gap caused by concurrent eviction.
Prefill takes the recorded `ttft` seconds when present. For non-streaming requests without
TTFT, replay divides `api_time` between prefill and decode in proportion to input and output token
counts. If both counts are zero, replay assigns the full duration to prefill.

After prefill, the session queues the remaining full prompt pages and starts decode. A single FIFO
write queue serves all sessions in each client process. The workload thread processes one write
batch at a time, in order, finishing a request's entire suffix before starting the next queued suffix.
When a batch reaches the front, replay checks EXISTS again and sends only missing objects to ALLOC.
If `A_k` exists and `A_v` is missing, it writes only `A_v`. After the simulated write, a batch
UPDATE with `MMC_WRITE_OK` commits the allocated objects and releases their leases.

Decode uses the remainder of `api_time` after prefill. While a write transfer timer runs, the event
loop can advance reads, prefill, decode and subsequent requests. A later request can miss a page
whose write is pending. An in-progress metadata call can delay a due UPDATE. Replay gives overdue
write completions priority when control returns to the loop and parses new sessions between leases.
Output lengths affect timing only.

The queue stores page IDs and can grow if prefill produces pages faster than the client writes them.
At 500 ms per nonempty write batch, one client can transfer at most two such batches per second
before RPC overhead. The measured workload includes draining queued writes after the last decode.
On interruption the client attempts to release active leases and discards queued work.

The full corpus contains 77,858 model requests in 470 sessions. Its recorded request durations
sum to about 5.6 days and its recorded idle gaps sum to about 99.1 days. With one active session
and the 5-second cap, the baseline is about 7 days per process before transfer and RPC overhead.
Concurrent sessions overlap this work. Additional client processes increase offered load while
each replays the whole file. For a short run, use a JSONL subset with complete session records.
The existing RPC histograms measure submission and
round-trip time for EXISTS, GET, read-finish, ALLOC, and write-completion. Transfer and compute
delays contribute to elapsed workload time. The final report gives the page size in tokens, bytes
per page for each configured model, keys per page, and the batch limit in pages and keys. The
runner saves these as `page_size_tokens`, `page_bytes_by_model`, `mmc_keys_per_page`,
`batch_size_pages` and `max_mmc_keys_per_batch`. `Get pages` (`read_pages`) counts usable contiguous
prompt pages as hits. Model request totals are separate from logical cache operations.

Production HiCache uses local prefix matching, an asynchronous backup worker, prefetch policies,
and per-rank cache layout. This replay exercises the L3 metadata path with mock storage ranks,
no KV payloads, and prefix reads starting at the first page. It considers short prefixes as well as
long prefixes, while HiCache can apply a minimum prefix length. Recorded TTFT also includes the
original deployment's effects, such as queueing, network time, and cache hits.
[SGLang Ascend MemCache integration design](https://github.com/sgl-project/sglang/issues/35620)
[HiCache prefetch threshold](https://docs.nvidia.com/dynamo/dev/knowledge-base/modular-components/backends/sg-lang/hi-cache)

## Native profiling symbols (Alloy/Pyroscope)

Built-in `--perf` recording starts after every client completes registration, warmup, and async transport
setup, before the startup barrier releases the workload. This applies to all `--perf-target` selections
(`meta`, `clients`, and `client0`). Recording stops after every client drains its workload, before the
teardown barrier releases clients to disconnect. Warmup and client teardown are excluded from `perf.data`
and the flamegraph uploaded from it by `runner.py`. A small amount of barrier and profiler startup overhead
can still be sampled. External Alloy collection keeps its own collection window.

When `offcpu.enabled` is true, `runner.py` starts its collector only after all clients finish warmup.
A private control socket holds the clients at the startup barrier until the runner acknowledges startup.
The runner stops and reaps the collector at the drained barrier before acknowledging client teardown.
The runner and benchmark executable must both include this control protocol. Collector startup or runtime
failure aborts the run rather than silently releasing an unprofiled workload.

Folded-output BCC tools do not expose a readiness signal. `offcpu.startup_wait_seconds` (default: 2)
provides a startup grace period while clients remain paused; increase it if BPF compilation and probe
attachment take longer on your host. A live collector after this delay does not prove attachment completed.
Collector initialization and small amounts of barrier overhead can be sampled, but warmup is excluded.
Pyroscope uploads use the workload window; MongoDB also stores `workload_started_at` and `workload_duration_s`
separately from the full run's existing timestamps. The off-CPU duration limit (`max_seconds`) includes collector
startup; set it longer than the expected workload plus startup time.
The collector uses `-p` to select the same process IDs as `perf.target`, including all their named worker
threads. `offcpu.comm_filter`, if set, further filters the folded output by thread name.

For optimized sampling profiles, build from the MemCache repository root on a supported host.

```bash
bash script/build_and_pack_run.sh --build_mode PROFILING --build_cpp_example ON
```

`PROFILING` uses `-O2`, `NDEBUG`, and release hardening. The benchmark and in-tree MemCache objects
use `-g3`, `-fno-omit-frame-pointer`, `-fno-optimize-sibling-calls`, and `-fasynchronous-unwind-tables`.
The executable exports dynamic symbols and includes a GNU build ID. The compiler can still inline
functions. The benchmark prints `Build mode: PROFILING` and the runner records it as `build_mode`.
Select profiling tools separately through the runner or `--perf`.

The in-tree `RELEASE` build strips the benchmark and uses the standard release compiler flags.
`DEBUG` uses `-O0` and remains the standalone default. Use the same mode for both sides of a comparison.

These settings do not rebuild externally loaded libraries. In standalone mode this includes MemCache itself;
in both modes it includes MemFabric, libc, libstdc++, and libpython. Each needs its own symbols for complete stacks.
If using the matching MemFabric source checkout, build its DEBUG package, install it, and source that installation's
environment before launching the benchmark. For this metadata-only benchmark a CPU build is sufficient:

```bash
# Run from the matching MemFabric source root, after fetching its build dependencies.
bash script/build_and_pack_run.sh --build_mode DEBUG --xpu_type NONE --build_python OFF
```

To inspect the exact benchmark executable being used (from the MemCache repository root):

```bash
readelf -W -S build/example/meta_service_bench/bench_meta_service \
  | rg '\.(debug_info|debug_line|symtab|dynsym|eh_frame|note.gnu.build-id)\s'
nm -C build/example/meta_service_bench/bench_meta_service | rg 'Worker\(|RunClient\('
```

`AccWrk` and client names in a thread-grouped profile are labels, not function names. If deep stacks resolve but
their common outermost frames are unknown, missing libc/libstdc++ thread-start symbols are one possibility.
Use an unknown frame's address and mapped module to identify the owner; the flame graph alone cannot establish
whether it belongs to the benchmark, MemFabric, a system library, or the kernel.

Alloy must be able to read the running client's executable and mapped libraries in its mount/PID namespace,
as well as matching system-library debug files (for example, Ubuntu's `libc6-dbg` and matching libstdc++ debug symbols).
Keep the profiled binaries available and do not replace them during collection. For short runs, ensure Alloy has
time to discover the client processes and read their symbols before they exit. An executable with symbols does not
repair collector access problems or missing symbols in another library. Frame pointers help older collectors;
newer implementations may unwind using `.eh_frame` instead. See the documentation matching your Alloy version:
[unknown-symbol troubleshooting](https://grafana.com/docs/pyroscope/latest/configure-client/grafana-alloy/ebpf/troubleshooting/)
and [pyroscope.ebpf configuration](https://grafana.com/docs/alloy/latest/reference/components/pyroscope/pyroscope.ebpf/).

## Run

```bash
./build/example/meta_service_bench/bench_meta_service -p 2 -t 4 -q 16 -b 32,32 --completion-mode poll
```

The CLI reports each client's progress at the start, roughly every five seconds, and at completion. Synthetic warmup
reports keys written. Trace warmup and measured replay report traces replayed and mark completion after pending writes
drain.

| Option | Meaning | Default |
| --- | --- | --- |
| `-p` | Client process count | 4 |
| `-t` | Generator threads per process | 4 |
| `-q`, `--queue-depth` | Outstanding logical operations per generator | 1 |
| `--workload-generator` | `legacy`, `randread`, `randwrite`, or `randrw` | legacy |
| `--distribution` | `uniform` or `zipf` for random modes | uniform |
| `--zipf-theta` | Finite positive Zipf exponent | required for Zipf |
| `--hot-shift-ms` | Positive interval between Zipf rotations | required for Zipf |
| `--hot-shift-keys` | Zipf rotation step, from 1 to keyspace minus 1 | 10% of keyspace rounded down, minimum 1 |
| `--completion-mode` | `poll` or `wait` when no completion is available | poll |
| `-n` | Logical operations issued per thread | 5000 |
| `-r` | Put percentage for `legacy` and `randrw`, restricted to 1–99 | 50 for legacy, required for randrw |
| `-b` | Batch range `min,max`; a single number means `1,max` | 1,32 |
| `-w` | Warmup key count | 5000 |
| `-k` | Shared key count for random modes | 20000 |
| `-s` | Blob size in bytes | 32768 |
| `-c` | Mock HBM capacity per process in MB | 16384 |
| `-l` | Library log file | bench_meta_service.log |
| `--perf` | Profile the MetaService process into perf.data | off |
| `--perf-freq` | Perf sampling frequency | 99 |
| `--metrics-interval-ms` | Metrics polling interval; zero disables | 1000 |

Maximum logical concurrency is `processes × threads × queue depth`. Within a process, `threads × queue depth` must fit the transport's 16-bit send-queue capacity. Near the end of a run the window drains naturally. Poll mode consumes CPU continuously; wait mode sleeps only when its completion queue is empty.

The `legacy` generator pre-fills the warmup keys and samples Gets from that fixed pool. Each measured Put
creates fresh keys. Warmup and Get keys use `bench_key_<64 lowercase hex characters>_<index>`. Measured Put keys use
`bench_<64 lowercase hex characters>_p<rank>_t<thread>_<counter>`. All keys share the fixed hex segment
`2e3f71ee82c2e0f4c0e5dbe107b92d368cc34dc724c15dee5862abec4d25f437`, which resembles SHA-256 text.
Before warmup and the profiling/start barrier, each client precomputes all read keys and one complete
Put prefix per worker. During the measured workload, Gets copy cached warmup keys and Puts append only
the decimal counter to their cached worker prefix. The rank/thread/counter suffix keeps each Put key unique.
No hashing or hex generation is performed.

In `randread`, `randwrite`, and `randrw` the clients warm up the first `-w` keys, then sample from
the entire `-k` keyspace. A batch contains distinct keys, even under strong Zipf skew. Require
warmup and the maximum batch size to fit the keyspace. In `randrw`, `-r` sets the chance of a Put
batch. `randread` and `randwrite` issue only their respective operation and omit `-r`.
A Put to an absent key inserts it. A Put to a present key uses MetaService's repeat-allocation path
and still sends Alloc and Update. MetaService can perform temporary allocator work before finding
the existing blob. Leave mock capacity above the expected resident set if you want to avoid eviction.

Zipf draws ranks with weights proportional to `rank^-theta` and rotates the entire ranking by the
configured step at each interval. For example, rotating 20,000 keys by 2,000 moves the hottest key
from 0 to 2,000 to 4,000. Use at least two keys. Each client starts its timer when it clears the
warmup barrier and selects one rotation per new batch. Clients can cross the boundary at slightly
different times. Full warmup gives a hit-heavy read run. Partial warmup can produce misses and lets
timed writes fill keys that future Gets can read. The random-mode report counts hits and misses per key
from server responses, with a separate error count for all other attempted read keys, including failed RPCs.

A logical Put is Alloc followed by Update, or BatchAlloc followed by BatchUpdate. Its slot remains occupied across both stages. Successful entries from partial batch allocation are updated, but any failed allocation or update makes the logical Put fail.

After Get or BatchGet, the client sends a BatchUpdate with `MMC_READ_FINISH` for every blob returned by a successful lookup, including hits in a partial batch. The update uses the original operation ID and the returned blob's rank and media type. The Get holds its logical slot until the update completes or fails. A reply with no hits needs no update. The benchmark performs no data copy.

During the workload, a queue-depth table refreshes in place every second using ANSI cursor controls,
with one fixed row per client process and one
column per generator worker. Values are instantaneous pending RPC counts (up to `--queue-depth`),
not averages or transport send-queue occupancy. A Put or a Get hit retains its logical slot across both RPCs;
the transition may briefly sample as one fewer pending RPC. The table also prints at workload start and end.
Publishing counters and printing snapshots add a small amount of monitoring overhead.

## Timing and results

Each RPC captures steady-clock timestamps:

- **T0:** immediately before `MFAccApi::NonBlockSend()`, after construction, serialization, and pending registration.
- **T1:** immediately after submission returns.
- **T2:** at entry to the direct MemFabric response callback, before the benchmark copies the temporary response buffer.

**Submission duration** is T1−T0. **Client-observed RPC round-trip latency** is T2−T0. These overlap: do not add them, or subtract submission duration to claim server-only timing. A response may arrive before submission returns.

RPC timing includes submission internals, transport queues and scheduling, network time, and server queues and processing. It excludes benchmark request construction, response copying/deserialization, completion-queue handling, and work between dependent RPCs. Client overhead still affects achieved throughput.

The report prints one RPC round-trip latency table and one submission duration table for all client processes.
Each table has rows for `put-alloc`, `put-update`, `get`, and `get-finish`, with columns for Samples, Avg (us), P50 (us),
P95 (us), P99 (us), P999 (us), Min (us), and Max (us). Latencies use microseconds and display two decimal places.
Each row pools observations from single and batch RPCs across all client threads and processes. Logical Put counts
and per-RPC outcomes appear below the tables. Each percentile is the exact observation at the one-based rank
`ceil(p × Samples)` in the pooled distribution. Samples counts RPC timing observations.

The startup configuration section shows the executable's build mode and the effective MetaService LRU type,
LRU shard count, async request workers, and TCP transport workers on separate lines. The runner stores them in
MongoDB as `build_mode`, `meta_lru_type`, `meta_lru_shard_count`, `meta_net_async_workers`, and
`meta_net_tcp_workers`. Plain LRU shows `N/A` for shards and stores that field as `null`.

For each run, the startup configuration section shows Bench name from `bench`, Iteration name from
`iterations`, and the Git commit hash and title from HEAD in the selected benchmark's `cwd`. MongoDB
stores them as `bench_name`, `iteration_name`, `git_commit`, and `git_commit_title`. Unavailable Git
fields display as `N/A` and are stored as `null`.

The runner executes `bench.rerun` rounds. Each round visits the workloads in `iterations` order and runs
each workload against all builds in `bench` order before moving to the next workload. Stdout marks each
round's beginning and end and shows the build, workload, and round number before each benchmark.

The runner pauses for 60 seconds between consecutive benchmarks, including across builds and reruns.
It previews the next build, workload and round, then counts down in place once per second in a terminal.
Redirected output shows a compact countdown. The pause falls outside benchmark timing and Grafana
annotations. The first benchmark starts immediately and the runner exits without a final pause.

Set an optional top-level `tag`, for example `tag: "metadata-baseline"`, to label every MongoDB
result from the config with the same nonempty string across all builds, workloads, and reruns.
The runner writes `tag` as the first application field in each tagged document. Omit the setting
to save results without a tag.

In Metabase, filter by `tag`. If the field is missing after a tagged run, sync the collection schema.
To show `tag` first, drag it to the top of the visualization's Columns list and save the question.
For a collection-wide default, set a custom column order in table metadata.
[Table visualization settings](https://www.metabase.com/docs/latest/questions/visualizations/table)
and [table metadata settings](https://www.metabase.com/docs/latest/data-modeling/metadata/metadata-editing).

Set the optional top-level `stdout_file` to a path such as `bench-run.log` to save a live copy of the
runner's stdout, including benchmark results, in one file for the entire invocation. Relative paths
use the runner's working directory, and the parent directory must exist. The runner inserts its UTC
start time before the extension, producing a name like `bench-run-2026-12-01_14-30-05.123456Z.log`.
If the name already exists, the runner adds a numeric suffix. Omit `stdout_file` or set it to `null`
for terminal output only.

Set `iterations.<name>.workload` to a mapping with `mode`, `keyspace`, and `warmup`. Add
`put_percent` for `legacy` and `randrw`. Random modes require a `distribution` mapping with
`type: uniform` or `type: zipf`. Zipf also takes `theta`, `hot_shift_ms`, and optional
`hot_shift_keys`. Keep `batch`, `ops`, and other existing settings at the iteration level.
See [config.example.yml](config.example.yml) for a legacy baseline, fully warmed uniform reads,
partially warmed mixed Zipf, and cold write-only Zipf. Flat legacy iterations remain accepted.
Use the nested `legacy` iteration when comparing with binaries that predate the selector.

When Grafana annotations are enabled, each launch has two annotations. Both include the build name,
workload, run number, commit hash, commit title and command with the executable's full path.

- **Startup** appears when the runner launches a benchmark after any inter-run pause. It covers trace
  indexing, registration, warmup and profiler setup. The runner closes the annotation just before
  sending the start signal. If setup fails, it closes the annotation during cleanup.
- **Measured workload** appears after the benchmark returns. It spans the earliest measured client
  start through the last client finish, including the final write drain. The benchmark reports both
  bounds as Unix milliseconds in `Workload window (Unix ms)`. The Grafana request to close startup
  and the coordinator's final setup can leave a short gap before the measured region begins.

Each Grafana request has a five-second timeout. The runner warns on request failures and continues.

Older binaries without this report line use the runner's profiling barriers, which include some
coordinator overhead. The runner logs when it uses this approximation. If neither source provides
a complete window, the runner skips the measured workload annotation.

The final report shows the mean and population standard deviation across MetaService workers in each pool
(`net_pool<N>` for MemCache async requests and `AccWrk:<N>` for TCP transport). The coordinator takes
per-thread Linux `/proc` snapshots after warmup, immediately before it releases the workload, and after all
clients drain, before teardown. CPU, user-space CPU, kernel CPU, runnable wait, and estimated sleep are
percentages of elapsed wall time per worker, with standard deviations in percentage points (pp). Voluntary and
involuntary context switches are counts per worker over that interval. The table displays every average and
standard deviation to two decimal places. The sleep estimate subtracts on-CPU runtime and run-queue wait from
elapsed time, with a floor of zero. CPU tick
granularity and scheduler counters that update at scheduling boundaries can affect short runs. The Worker count
row counts threads observed at both snapshots, and `(n=...)` shows when a metric uses fewer threads. Counts use
comma separators for thousands. Unavailable measurements, including wait and sleep on kernels without usable
per-thread scheduler counters, show as `N/A`. With MongoDB enabled the runner stores these values under
`meta_net_worker_stats`, keyed by pool and metric. Each metric contains numeric `workers`, `avg`, and `stddev`
fields, with `null` for unavailable averages and standard deviations.

The final report also shows the signed change in MetaService resident memory (RSS) between the start and end
of the workload, excluding warmup and teardown. The report scales the unit to match the size of the change.
If either snapshot is unavailable, the report shows `N/A`. With MongoDB enabled, `meta_rss_delta` stores the
displayed numeric `value` and `unit`, or `null` when the change is unavailable.

Recording stores original `double` microsecond measurements in 64 power-of-two buckets, with capacity for at least
1,024 observations reserved per bucket before measurement (3 MiB of sample capacity per generator thread across
three operations and two timing distributions). Buckets grow as needed. After every client drains and profiling stops,
each client merges its thread samples and writes the buckets to an anonymous memory-backed file.
The coordinator merges those buckets and sorts only the buckets containing requested percentile ranks.
Transfer, merging, and sorting take place outside workload timing and the built-in profiling window. Memory grows
with the number of recorded RPCs, and vector growth during recording can affect performance. P999 means P99.9.
With fewer than 1,000 samples it is the maximum.

Success requires valid response structure and successful application statuses, including all requested entries for batches. Send failures and 30-second RPC timeouts count as failures but contribute no round-trip samples. Submission calls that returned contribute submission samples. Late and duplicate completions are discarded. A broken workload connection aborts the run; requests are not automatically retried.

Logical totals and achieved logical operations/sec count each Put and Get once. Failed operations are included in the achieved operation rate. The measured duration includes waiting for the read-finish updates, whose failures and timeouts appear in the `get-finish` RPC outcome row. Initialization and warmup are outside each process's measured interval. Throughput uses the longest client process duration, as in the original benchmark.
