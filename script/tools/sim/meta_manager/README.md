# MetaManager simulator

Sequential block read simulator against the native C++ MetaManager.

## Setup

Requires Linux, Python 3.10+, a C++17 compiler and Make/Ninja.

```bash
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -e .
```

## Common arguments

| Argument                      | Meaning                                                       | Default       |
| ----------------------------- | ------------------------------------------------------------- | ------------- |
| `--pools COUNT:SIZE,...`      | Allocator groups: `COUNT` pools of capacity `SIZE` each       | `1:20GiB`     |
| `--lease-ttl-ms MS`           | Lease duration in milliseconds                                | `10000`       |
| `--min-water-level PERCENT`   | Low eviction watermark                                        | `80`          |
| `--max-water-level PERCENT`   | High eviction watermark                                       | `90`          |
| `--eviction-policy POLICY`    | Eviction policy: `lru` or `sharded_lru`                       | `sharded_lru` |
| `--lru-shards N`              | Shard count for `sharded_lru`                                 | `16`          |
| `--detailed-stats`            | Collect additional metrics (pool, keys, sizes, timings)       | `False`       |
| `--memory-plot PATH`          | Path for the optional memory and cached-key plots             | `None`        |
| `--profile`                   | Collect C++ heap allocations with Heaptrack                   | `False`       |
| `--latency-sample-interval N` | Group native latency reports by `N` completed reads           | `0`           |
| `--memory-sample-interval N`  | Sample RSS every `N` completed reads and report each interval | `0`           |
| `--progress-bar`              | Display a progress bar                                        | `False`       |

An interval of `0` gives the final summary only.

Heaptrack requires a separate installation. Captures are saved in `build/profiles/`.

## Random simulator - `sim_random.py`

| Argument                         | Meaning                                    | Default  |
| -------------------------------- | ------------------------------------------ | -------- |
| `--seed N`                       | Seed for workload generation               | `0`      |
| `--num-reads N`                  | Number of reads to generate                | Required |
| `--num-blocks N`                 | Number of distinct blocks                  | Required |
| `--size-weights SIZE:WEIGHT,...` | Relative weights for assigning block sizes | Required |
| `--hot-block-fraction F`         | Fraction of blocks in the hot set          | `0.2`    |
| `--hot-read-probability P`       | Probability of reading a hot block         | `0.8`    |

## Sequential simulator - `sim_sequential.py`

| Argument            | Meaning                     | Default  |
| --------------------| --------------------------- | -------- |
| `--num-reads N`     | Number of reads to generate | Required |
| `--block-size SIZE` | Bytes per each block        | Required |

## Trace simulator - `sim_trace.py`

| Argument                        | Meaning                            | Default  |
| ------------------------------- | ---------------------------------- | -------- |
| `--trace-path PATH`             | Input JSONL trace file             | Required |
| `--line N`                      | Trace line to read (zero-based)    | `0`      |
| `--model-block-size MODEL:SIZE` | Bytes per block from a given model | Required |

## Bundled examples

```bash
bash examples/random_example.sh
bash examples/sequential_example.sh
bash examples/trace_example.sh
```

## Examples

This command shows code (4 lines on either side) around the five largest MemCache sources in a capture.

```bash
python tools/heap_sources.py /path/to/capture.zst --memcache-only |
    head -n 5 |
    python tools/heap_context.py --margin 4
```
