# MemCache Python API documentation

## Overview

MemCache Python API is a high-performance distributed memory cache client that provides rich interfaces for data storage, retrieval and management. The API is based on C++ core implementation, provides a simple and easy-to-use interface through Python binding, supports multiple data transmission protocols and memory management modes, and is suitable for large-scale distributed computing environments.

### Main features

- Supports multiple transmission protocols (TCP, RDMA, SDMA, etc.).
- Supports host memory (DRAM) and device memory (HBM).
- Provides a batch operation interface to improve processing efficiency.
- Supports data copies and tiered storage.
- Provides flexible configuration options.
- Support TLS encrypted communication.

### Applicable scenarios

- Data sharing in large-scale distributed training.
- Data caching in high performance computing environments.
- Application scenarios that require low-latency data access.
- Cross-process and cross-node data exchange.

## Installation guide

### Prerequisites

- Python >= 3.8 environment (supports source code compilation)
- Supported operating systems: Linux

### Installation steps

Install the memcache_hybrid package from PyPI, which contains complete Python bindings.

```bash
pip install memcache_hybrid
```

📦 Package details: <https://pypi.org/project/memcache_hybrid/>

## core interface

### Interface overview

The Python interface encapsulates MemCache ' s client functionality and requires pre-use configuration and initiation of an independent MetaService process.

### MetaConfig class

MetaConfig is the startup configuration class of the metadata service, which is used to set the listening address, log parameters, HA switch and TLS related parameters of the MetaService.

**Function**

Create and manage metadata service startup configurations.

**Parameter description**

| Parameter name | Type | Default value | Description |
| --------- | ------ | ------- | ------ |
| meta_service_url | str | "tcp://127.0.0.1:5000" | Metadata service startup address |
| alloc_strategy | str | "random" | Global allocation strategy: `random` (random) / `arrange` (sequential) / `local_first` (local node first, then cross-node fallback). Managed centrally by MetaService; writers no longer carry individual strategies. |
| metrics_url | str | "http://127.0.0.1:8000" | Metrics HTTP service address |
| metrics_url | str | `"http://127.0.0.1:8000"` | Metrics HTTP service address |
| ha_enable | bool | false | Whether to enable high availability deployment |
| log_level | str | "info" | Log level: debug, info, warn, error |
| log_path | str | "/var/log/memcache_hybrid" | Log directory |
| log_rotation_file_size | int | 20 | Rotation size in MB, 1–500. Out-of-range integers raise `ValueError` |
| log_rotation_file_count | int | 50 | Number of log rotation files |
| log_output_target | str | "both" | screen (stdout only), file (rotating files only) or both |
| evict_threshold_high | int | 90 | evict high water mark percentage |
| evict_threshold_low | int | 80 | evict low water level percentage |
| evict_check_interval_seconds | int | 5 | Periodic eviction check interval, in seconds; when set to 0, periodic checking is disabled; in HA mode, only the elected Master performs periodic checking, Standby and nodes with unknown roles do not perform |
| lru_type | int | 1 | Metadata eviction container: `0` LRU, `1` sharded LRU, or `2` medium-local tree leaves. Tree mode does not maintain read recency and cannot be combined with prefix or FIFO eviction. |
| lru_shard_count | int | 16 | Shard count for sharded LRU or tree mode; must be a power of two in [1, 1024]. |
| fifo_eviction_enabled | bool | false | Use insertion-order FIFO instead of access-order LRU for ordinary eviction; takes effect after MetaService restarts. |
| net_pool_base | int | 16 | Number of threads in the MetaService asynchronous network thread pool; range [4, 256]. Takes effect after MetaService restarts. |
| ubs_io_enable | bool | false | Whether to enable UBS_IO |
| tls_enable | bool | false | Whether to enable TLS for metaservice |
| tls_ca_path | str | "" | TLS CA certificate path |
| tls_ca_crl_path | str | "" | TLS CA CRL path |
| tls_cert_path | str | "" | TLS certificate path |
| tls_key_path | str | "" | TLS private key path |
| tls_key_pass_path | str | "" | TLS private key password path |
| tls_package_path | str | "" | TLS package path |
| tls_decrypter_path | str | "" | TLS decryption library path |
| config_store_tls_enable | bool | false | Whether to enable TLS for config_store |
| config_store_tls_ca_path | str | "" | Config store TLS CA certificate path |
| config_store_tls_ca_crl_path | str | "" | Config store TLS CA CRL path |
| config_store_tls_cert_path | str | "" | Config store TLS certificate path |
| config_store_tls_key_path | str | "" | Config store TLS private key path |
| config_store_tls_key_pass_path | str | "" | Config store TLS private key password path |
| config_store_tls_package_path | str | "" | Config store TLS package path |
| config_store_tls_decrypter_path | str | "" | Config store TLS decryption library path |

**Example**

```python
from memcache_hybrid import MetaConfig

# Create a metadata service configuration object
config = MetaConfig()
config.meta_service_url = "tcp://127.0.0.1:5000"
config.config_store_url = "tcp://127.0.0.1:6000"
config.metrics_url = "http://127.0.0.1:8000"
config.ha_enable = False
config.log_level = "info"
config.log_path = "/tmp/memcache_hybrid"
config.log_rotation_file_size = 20
config.log_rotation_file_count = 10
config.log_output_target = "both"
config.evict_threshold_high = 90
config.evict_threshold_low = 80
config.evict_check_interval_seconds = 5
```

### MetaService class

MetaService is the metadata service class of MemCache, which is used to start the metadata service directly in the Python process. Usually, the configuration is constructed through MetaConfig first, then MetaService.setup(config) is called to set the startup parameters, and finally MetaService.main() is called to block the startup service.

#### setup

```python
MetaService.setup(config)
```

**Function**

Set the startup configuration used by MetaService.main() in the current process.

**parameter**

`config`: MetaConfig object, containing the startup configuration of the metadata service

**return value**

- `0`: Success
- Others: failed

**Usage Example**

```python
from memcache_hybrid import MetaConfig, MetaService

config = MetaConfig()
config.meta_service_url = "tcp://127.0.0.1:5000"
config.config_store_url = "tcp://127.0.0.1:6000"
config.metrics_url = "http://127.0.0.1:8000"
config.log_level = "info"

MetaService.setup(config)
```

#### main

```python
MetaService.main()
```

**Function**

Start the metadata service process directly. This is a blocking call and will not return until the service receives an exit signal.

**parameter**

none

**return value**

No return value. The service will always be blocked when it is running normally, and an exception will be thrown when the service exits abnormally.

**Exception handling**

- When the service fails to start, a RuntimeError exception will be thrown, including specific error information.
- A RuntimeError exception will be thrown when a fatal error is encountered while the service is running.
- A KeyboardInterrupt exception will be thrown when the service is interrupted by a signal.

**Usage Example**

```python
from memcache_hybrid import MetaConfig, MetaService

config = MetaConfig()
config.meta_service_url = "tcp://127.0.0.1:5000"
config.config_store_url = "tcp://127.0.0.1:6000"
config.metrics_url = "http://127.0.0.1:8000"
config.log_level = "info"

try:
    assert MetaService.setup(config) == 0, "setup meta config failed"
    MetaService.main()
except KeyboardInterrupt:
    print("MetaService stopped by user")
except RuntimeError as e:
    print(f"MetaService failed to start or encountered an error: {e}")
```

**Notes**

- `MetaService.main()` is a blocking call and is recommended to be run in a separate process.
- If `MetaService.setup(config)` is not called, the service attempts to read the configuration file pointed to by the environment variable `MMC_META_CONFIG_PATH`.
- After the service is stopped, all client connections that rely on the service will become invalid.

### LocalConfig class

LocalConfig is the configuration class of distributed memory cache, used to set various parameters of the client.

**Function**

Create and manage client configurations.

**Parameter description**

| Parameter name | Type | Default value | Description |
| --------- | ------ | ------- | ------ |
| meta_service_url | str | "tcp://127.0.0.1:5000" | The URL address of MetaService, in format as "tcp://192.168.1.1:5,000" |
| backend_id | str | "" | kv_event backend identifier (for example, Pod IP); falls back to `MMC_LOCAL_SERVICE_BACKEND_ID` when empty. |
| node_label | str | "" | The Drain node label, coded by UTF-8 with a maximum of 63 bytes. Exhaust `ValueError` when it is too long or contains NUL. Empty value back to `MMC_LOCAL_SERVICE_NODE_LABEL`. |
| role | str | "" | Node role: `writer` (P side, default) / `memory` (D side, provides memory only). An empty value preserves configuration precedence: configuration > environment variable > writer. |
| config_store_url | str | "tcp://127.0.0.1:6000" | Config store URL address |
| log_level | str | "info" | Log level: debug, info, warn, error |
| log_path | str | "/var/log/memcache_hybrid" | Log root with traces in `ptrace/` |
| log_output_target | str | "both" | screen, file or both. File path `logs/mmc_<PID>.log` |
| log_rotation_file_size | int | 20 | File size in MiB, 1–500 |
| log_rotation_file_count | int | 50 | Archive count, 1–50 |
| world_size | int | 256 | Maximum number of ranks supported |
| protocol | str | "host_rdma" | Data transmission protocol: host_rdma, host_urma, host_tcp, host_shm, device_rdma, device_urma, device_sdma |
| hcom_url | str | "tcp://127.0.0.1:7000" | HCOM URL for RDMA network |
| dram_size | str | "1GB" | DRAM space usage, supported formats such as 1GB, 2MB, etc. |
| hbm_size | str | "0" | HBM space usage |
| max_dram_size | str | "3TB" | DRAM pool ceiling shared by all local processes, not less than `dram_size` for any one process |
| max_hbm_size | str | "0" | Maximum value of hbm_size among all local processes |
| client_retry_milliseconds | int | 0 | Total retry time (ms) when client requests MetaService |
| client_timeout_seconds | int | 60 | Client requests timeout (seconds) |
| read_thread_pool_size | int | 4 | Read thread pool size |
| write_thread_pool_size | int | 4 | Write thread pool size |
| aggregate_io | bool | true | Whether to enable read/write aggregation |
| aggregate_num | int | 122 | Aggregation number |
| ubs_io_enable | bool | false | Whether to enable UBS_IO |
| tls_enable | bool | false | Whether to enable TLS for metaservice |
| tls_ca_path | str | "" | TLS CA certificate path |
| tls_ca_crl_path | str | "" | TLS CA CRL path |
| tls_cert_path | str | "" | TLS certificate path |
| tls_key_path | str | "" | TLS key path |
| tls_key_pass_path | str | "" | TLS key password path |
| tls_package_path | str | "" | TLS package path |
| tls_decrypter_path | str | "" | TLS decryption library path |
| config_store_tls_enable | bool | false | Whether to enable TLS for config_store |
| config_store_tls_ca_path | str | "" | Config store TLS CA certificate path |
| config_store_tls_ca_crl_path | str | "" | Config store TLS CA CRL path |
| config_store_tls_cert_path | str | "" | Config store TLS certificate path |
| config_store_tls_key_path | str | "" | Config store TLS key path |
| config_store_tls_key_pass_path | str | "" | Config store TLS key password path |
| config_store_tls_package_path | str | "" | Config store TLS package path |
| config_store_tls_decrypter_path | str | "" | Config store TLS decryption library path |
| hcom_tls_enable | bool | false | Whether to enable TLS for HCOM |
| hcom_tls_ca_path | str | "" | HCOM TLS CA certificate path |
| hcom_tls_ca_crl_path | str | "" | HCOM TLS CA CRL path |
| hcom_tls_cert_path | str | "" | HCOM TLS certificate path |
| hcom_tls_key_path | str | "" | HCOM TLS key path |
| hcom_tls_key_pass_path | str | "" | HCOM TLS key password path |
| hcom_tls_decrypter_path | str | "" | HCOM TLS decrypter library path |

**Example**

```python
# Create configuration object
config = LocalConfig()
config.meta_service_url = "tcp://192.168.1.1:5000"
config.protocol = "device_sdma"
config.dram_size = "2GB"
config.hbm_size = "8GB"
config.client_timeout_seconds = 30
```

### DistributedObjectStore class

DistributedObjectStore is a Python interface encapsulation class of distributed object storage, providing a complete distributed memory cache operation interface.

#### \_\_init\_\_

```python
store = DistributedObjectStore()
```

**Function**

Create a DistributedObjectStore instance.

#### setup

```python
result = store.setup(config)
```

**Function**

Set up the distributed memory cache client configuration.

**parameter**

`config`: LocalConfig object, containing all configuration parameters of the client.

**return value**

- `0`: Success
- Others: failed

#### init

```python
result = store.init(device_id, init_bm=True)
```

**Function**

Initialize the distributed memory cache client.

**parameter**

- `device_id`: NPU card user ID when using HBM (supports ASCEND_RT_VISIBLE_DEVICES mapping).
- `init_bm`: Whether to initialize BM to provide memory, the default value is True. When set to False, pure client mode will be enabled and data reading and writing operations will not be supported.

**return value**

- `0`: Success
- Others: failed

#### get_local_service_id

```python
store.get_local_service_id()
```

**Function**

Get the local service ID.

#### close

```python
store.close()
```

**Function**

Shut down and clean the distributed memory cache client.

#### put

```python
result = store.put(key, buf, replicateConfig=defaultConfig)
```

**Function**

Write the data of the specified key into the distributed memory cache.

**parameter**

- `key`: key of data, string type
- `buf`: Bytes of data to be stored
- `replicateConfig`: Replication configuration, please refer to the ReplicateConfig data structure for details.

**return value**

- `0`: Success
- Others: failed

#### put_batch

```python
def put_batch(self, keys: List[str], values: List[bytes], replicateConfig: ReplicateConfig = defaultConfig) -> int
```

**Function**

Store multiple objects in a single batch operation to increase processing efficiency.

**parameter**

- `keys` (List[str]): List of object identifiers.
- `values` (List[bytes]): List of binary data to be stored.
- `replicateConfig` (ReplicateConfig, optional): Replication configuration for all objects.

**return value**

`int`: Status code (0: success; non-zero: failure error code)

**Example**

```python
keys = ["key1", "key2", "key3"]
values = [b"value1", b"value2", b"value3"]
result = store.put_batch(keys, values)
assert result == 0, f"put_batch failed: {result}"
```

#### put_from

```python
result = store.put_from(key, buffer_ptr, size, direct=memcache_hybrid.H2G, replicateConfig=defaultConfig)
```

**Function**

Write data from a pre-allocated buffer, suitable for scenarios that require efficient memory management.

**parameter**

- `key`: The key of the data.
- `buffer_ptr`: buffer pointer.
- `size`: data size.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.H2G`: from host memory to global memory (default).
    - `memcache_hybrid.L2G`: From card memory to global memory.
- `replicateConfig`: Replication configuration, please refer to the ReplicateConfig data structure for details.

**return value**

- `0`: Success
- Others: failed

#### batch_put_from

`batch_put_from`, `batch_get_into`, `put_from_layers`, `get_into_layers` and `batch_copy` have addresses and length parameters that support one-dimensional NumPy arrays. Batch layer interfaces `batch_put_from_layers`, `batch_get_into_layers` and `batch_copy_layers` have buffer zone addresses of two-dimensional arrays with the same length and one key or GVA for each row. The GVA address for `batch_copy_layers` uses one-dimensional arrays. The NumPy reloads all addresses and length arrays of `int64` arrays of C consecutive layouts, and length elements must be positive.

```python
result = store.batch_put_from(keys, buffer_ptrs, sizes, direct=memcache_hybrid.H2G, replicateConfig=defaultConfig)
```

**Function**

Write data in batches from pre-allocated buffers to improve processing efficiency.

**parameter**

- `keys`: Key list.
- `buffer_ptrs`: List of buffer pointers.
- `sizes`: Data size list.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.H2G`: from host memory to global memory (default).
    - `memcache_hybrid.L2G`: From card memory to global memory.
- `replicateConfig`: Replication configuration, please refer to the ReplicateConfig data structure for details.

**return value**

Result list, each element represents the result of the corresponding write operation:

- `0`: Success
- Other: Error

#### batch_put_from_with_parents

```python
result = store.batch_put_from_with_parents(
    keys, parents, buffer_ptrs, sizes, direct=memcache_hybrid.H2G, replicateConfig=defaultConfig
)
```

**Function**

Write data in batches exactly as `batch_put_from`, with a validated parent-key list as the second argument.
Parent-child metadata is not applied yet. Allocation, copying, default arguments, and return values otherwise match
`batch_put_from`.

**parameter**

- `keys`: Flat list of unique keys, grouped into consecutive equal-length paths.
- `parents`: Non-empty parent-key list, one parent for each path. An empty string denotes a root path. For
  `keys=[A,B,C,D,E,F]` and `parents=[X,Y]`, the paths are `X -> A -> B -> C` and `Y -> D -> E -> F`.
- `len(keys)` must be divisible by `len(parents)`. A non-empty parent must not also occur in `keys`.
- `buffer_ptrs`, `sizes`, `direct`, `replicateConfig`: Same meaning and defaults as in `batch_put_from`.

**return value**

One result per key, in input order, exactly as in `batch_put_from`.

#### put_from_layers

```python
result = store.put_from_layers(key, buffer_ptrs, sizes, direct=memcache_hybrid.H2G, replicateConfig=defaultConfig)
```

**Function**

Write hierarchical data from multiple pre-allocated buffers, suitable for storage of complex data structures.

**parameter**

- `key`: The key of the data.
- `buffer_ptrs`: List of buffer pointers, each pointer corresponds to a data layer.
- `sizes`: Data size list, each element corresponds to the size of a data layer.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.H2G`: from host memory to global memory (default).
    - `memcache_hybrid.L2G`: From card memory to global memory.
- `replicateConfig`: Replication configuration, please refer to the ReplicateConfig data structure for details.

**return value**

- `0`: Success
- Others: failed

#### batch_put_from_layers

```python
result = store.batch_put_from_layers(keys, buffer_ptrs_list, sizes_list, direct=memcache_hybrid.H2G,
                                     replicateConfig=defaultConfig)
```

**Function**

Write hierarchical data in batches from multiple pre-allocated buffers to improve processing efficiency.

**parameter**

- `keys`: List of data keys, each key corresponds to a hierarchical data object.
- `buffer_ptrs_list`: A two-dimensional list of buffer pointers. The outer list corresponds to each key, and the inner list corresponds to each data layer pointer of each key.
- `sizes_list`: A two-dimensional list of data sizes. The outer list corresponds to each key, and the inner list corresponds to the size of each data layer for each key.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.H2G`: from host memory to global memory (default).
    - `memcache_hybrid.L2G`: From card memory to global memory.
- `replicateConfig`: Replication configuration, please refer to the ReplicateConfig data structure for details.

**return value**

Result list, each element represents the result of the corresponding write operation:

  - `0`: Success
  - Other: Error

#### get

```python
data = store.get(key)
```

**Function**

Get the data of the specified key.

**parameter**

`key`: The key of the data.

**return value**

- Returns a data byte string on success.
- Returns an empty byte string on failure.

#### get_batch

```python
def get_batch(self, keys: List[str]) -> List[bytes]
```

**Function**

Retrieve multiple objects in a single batch operation to improve processing efficiency.

**parameter**

`keys`(List[str]): List of object identifiers to retrieve.

**return value**

- `List[bytes]`: Retrieved list of binary data.
- Returns a binary data list on success and an empty binary data list on failure.

**Example**

```python
keys = ["key1", "key2", "key3"]
values = store.get_batch(keys)
for key, value in zip(keys, values):
    print(f"{key}: {len(value)} bytes")
```

#### get_into

```python
result = store.get_into(key, buffer_ptr, size, direct=memcache_hybrid.G2H)
```

**Function**

Get data directly into a pre-allocated buffer, suitable for scenarios that require efficient memory management.

**parameter**

- `key`: The key of the data.
- `buffer_ptr`: Destination buffer pointer.
- `size`: buffer size.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.G2H`: from global memory to host memory (default).
    - `memcache_hybrid.G2L`: From global memory to on-card memory.

**return value**

- `0`: Success
- Others: failed

#### batch_get_into

```python
results = store.batch_get_into(keys, buffer_ptrs, sizes, direct=memcache_hybrid.G2H)
```

**Function**

Get data into pre-allocated buffers in batches to improve processing efficiency.

**parameter**

- `keys`: Key list.
- `buffer_ptrs`: List of buffer pointers.
- `sizes`: List of buffer sizes.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.G2H`: from global memory to host memory (default).
    - `memcache_hybrid.G2L`: From global memory to on-card memory.

**return value**

Result list, each element represents the result of the corresponding operation:

- `0`: Success
- Other: Error

#### get_into_layers

```python
result = store.get_into_layers(key, buffer_ptrs, sizes, direct=memcache_hybrid.G2H)
```

**Function**

Obtain data hierarchically into pre-allocated buffers, suitable for reading complex data structures.

**parameter**

- `key`: The key of the data.
- `buffer_ptrs`: List of target buffer pointers, each pointer corresponds to a data layer.
- `sizes`: Buffer size list, each element corresponds to the size of a data layer.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.G2H`: from global memory to host memory (default).
    - `memcache_hybrid.G2L`: From global memory to on-card memory.

**return value**

- `0`: Success
- Others: failed

#### batch_get_into_layers

```python
results = store.batch_get_into_layers(keys, buffer_ptrs_list, sizes_list, direct=memcache_hybrid.G2H)
```

**Function**

Get hierarchical data into pre-allocated buffers in batches to improve processing efficiency.

**parameter**

- `keys`: List of data keys, each key corresponds to a hierarchical data object.
- `buffer_ptrs_list`: A two-dimensional list of buffer pointers. The outer list corresponds to each key, and the inner list corresponds to each target data layer pointer of each key.
- `sizes_list`: A two-dimensional list of buffer sizes. The outer list corresponds to each key, and the inner list corresponds to the size of each data layer for each key.
- `direct`: Data copy direction, optional values:
    - `memcache_hybrid.G2H`: from global memory to host memory (default).
    - `memcache_hybrid.G2L`: From global memory to on-card memory.

**return value**

Result list, each element represents the result of the corresponding operation:

- `0`: Success
- Other: Error

#### remove

```python
result = store.remove(key, flags=0)
```

**Function**

Delete the data object for the specified key.

**parameter**

- `key`: Data key to delete; must be nonempty and at most 256 bytes.
- `flags`: Deletion flags; default `0`. Unknown bits return `MMC_INVALID_PARAM`:
  - `0` (default): Remove the index entry immediately; release underlying memory and registered SSD replicas asynchronously in the background (wait for active leases to be released or expire).
  - `1` (`MMC_REMOVE_FLAG_LAZY`): Lazy deletion. Keep the index entry and mark the key for priority eviction, ordered by its first lazy-deletion mark.
    - Access through `get`/`get_key_info`/`is_exist`/`batch_add_lease` restores recency and clears the mark.
    - Data demoted to a lower tier is treated normally. For SSD-only keys without `KEEP_SSD`, use default deletion.
    - With `lruType=sharded_lru`, ordering is guaranteed only within each shard; there is no global FIFO guarantee across shards or candidate-list paths.
  - `MMC_REMOVE_FLAG_KEEP_SSD` (`2`) immediately releases memory and keeps SSD replicas. Without SSD it performs default deletion.
  - `MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD` (`3`) applies `KEEP_SSD` only to immediate removal. Memory entries use ordinary `MMC_REMOVE_FLAG_LAZY` and default eviction. Immediate fallback such as SSD-only keeps the SSD copy and succeeds.

**Notes**

- **UBS IO / SSD deletion scope**: Asynchronously attempt deletion only for `MEDIA_SSD` replicas registered with MetaService (failures produce warnings without retries).
  - `metadata_mode=aggregated`: Asynchronously delete SSD replicas whose flush has completed and whose metadata has been registered. In-flight flushes without registered metadata do not trigger UBS IO deletion.
  - `metadata_mode=separated`: MetaService does not register SSD metadata. Default deletion and `KEEP_SSD` clear only the memory tier; UBS IO / SSD data is retained.
- **Local cache**: A return value of `0` clears GVA tracking records in this process, including successful lazy deletion.
- **Soft pins.** Protected objects return `MMC_OBJECT_SOFT_PINNED` without changing replicas or deletion state. Forced `remove_all` ignores pins.

**return value**

- `0`: Success (excludes background asynchronous release and SSD deletion results).
- Otherwise: A negative error code, such as `MMC_INVALID_PARAM` or `MMC_UNMATCHED_KEY`.

#### remove_batch

```python
results = store.remove_batch(keys, flags=0)
```

**Function**

Delete multiple keys in order. The server processes each key separately; the batch is not atomic.

**parameter**

- `keys`: List of nonempty keys, each at most 256 bytes. An empty input returns `[]`.
- `flags`: Deletion flags; default `0`, with the same meaning as `remove`. Unknown bits return `MMC_INVALID_PARAM` for each key on the server:
  - `0`: Remove index entries immediately; release underlying memory and registered SSD replicas asynchronously (wait for active leases to be released or expire).
  - `1` (`MMC_REMOVE_FLAG_LAZY`): Lazy deletion (priority eviction; access clears the mark; SSD-only keys use default deletion; see `remove`).
  - `MMC_REMOVE_FLAG_KEEP_SSD` (`2`) immediately releases memory and keeps SSD replicas. Without SSD it performs default deletion.
  - `MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD` (`3`) behaves like `MMC_REMOVE_FLAG_LAZY` for memory objects. `KEEP_SSD` affects only immediate removal such as SSD-only fallback, preserving normal eviction.

**Notes**

- **SSD scope**: `aggregated` asynchronously attempts deletion only for registered SSD replicas (in-flight, unregistered flushes do not trigger deletion); `separated` clears only memory and retains UBS IO data.
- **Invalid keys in a batch**: Empty or oversized keys (> 256 bytes) are filtered locally and assigned `MMC_INVALID_PARAM`, without affecting valid keys in the batch.
- **Local cache**: Keys with result `0` have their GVA tracking records cleared in this process, including successful lazy deletion.
- **Soft pins.** Protected keys return `MMC_OBJECT_SOFT_PINNED` without deletion or state changes. Forced `remove_all` ignores pins.

**return value**

A result list with the same length as `keys` (empty input returns `[]`):

- `0`: The corresponding key was deleted successfully.
- A negative error code: Failure, such as `MMC_INVALID_PARAM` or `MMC_UNMATCHED_KEY`. If the client is uninitialized or the batch RPC fails, every entry contains the same error code.

#### soft_pin_add

```python
results = store.soft_pin_add(keys, ttl_ms=1800000)
```

**Purpose**

Increment soft pin references in bulk. Positive unexpired counts protect objects. Eviction prefers unpinned objects.

Success promotes the key to the LRU head like `get` and clears lazy deletion. While protected, `remove` and `remove_batch` with `0`, `LAZY`, `KEEP_SSD` or `LAZY | KEEP_SSD` return `MMC_OBJECT_SOFT_PINNED` without changing replicas, eviction order or deletion state.

**Parameters**

`keys` accepts up to 16384 keys of 1–256 bytes each. An oversized batch or any invalid key returns `MMC_INVALID_PARAM` for every entry.

`ttl_ms` specifies milliseconds, default `1800000` (30 minutes). `0` never expires. Repeated finite adds retain the latest deadline and longest renewal interval. Indefinite protection takes precedence.

`get`, `is_exist` and `batch_is_exist` renew active hot keys only with less than half the TTL left. Access cannot revive expired protection. Periodic watermark checks clear expired references and restore ordinary eligibility before each pass. Deadlines still apply when checks are off.

**Return value**

Each list entry is the corresponding operation’s status code.

- `0` indicates success.
- Negative values indicate errors such as missing keys.
- `MMC_UNMATCHED_STATE` means the object lacks a `READABLE` non-SSD replica in the memory LRU, including SSD-only, evicting, missing memory and `ALLOCATED` writes. Failed additions retain no reference.

#### soft_pin_dec

```python
results = store.soft_pin_dec(keys)
```

**Purpose**

Decrement soft pin references in bulk. Reaching `0` restores ordinary eviction.

**Parameters**

`keys` accepts up to 16384 keys of 1–256 bytes each. An oversized batch or any invalid key returns `MMC_INVALID_PARAM` for every entry.

**Return value**

Each list entry is the corresponding operation’s status code.

- `0` indicates success.
- Negative values indicate failure. Zero or expired counts return `MMC_UNMATCHED_STATE` and missing keys return `MMC_OBJECT_NOT_EXISTS`. Existing references can still be decremented during migration or after transition to SSD-only.

With `client_retry_milliseconds` at its default `0`, `soft_pin_add` and `soft_pin_dec` send once with ID `0`, bypassing replay storage. Positive budgets reuse a stable nonzero ID on retries. Cache hits return the first result. Retention follows the client retry budget. The cache holds up to 65536 requests, storing one code for uniform results or up to 4194304 per-key codes across mixed results. New multi-key requests check quota against the entire batch. At capacity, accepted requests remain replayable within the window. New IDs return `MMC_EXCEED_CAPACITY` per key without changing counts. After expiry the same ID starts a new request. Uninitialized or deregistered clients return one `MMC_CLIENT_NOT_INIT` per key. Empty input returns an empty list.

#### remove_all

```python
result = store.remove_all()
```

**Function**

Clear all key-value metadata currently managed by MetaService and asynchronously release associated data.

**Notes**

- **No `flags` support**: There are no lazy-deletion or SSD-retention options. Clear every key from the index, including keys marked for lazy deletion.
- **Asynchronous release**: A return value of `0` only means the index and this process's GVA tracking have been cleared and background tasks submitted. Active leases must be released or expire.
- **SSD scope**: `aggregated` asynchronously attempts deletion only for registered SSD replicas (in-flight, unregistered flushes do not trigger deletion; failures only produce warnings); `separated` retains UBS IO data.
- **Concurrency**: With `lruType=sharded_lru`, each shard is locked and cleared separately; a globally atomic snapshot is not guaranteed during concurrent writes.

**return value**

- `0`: Clear request completed (excludes background asynchronous release and SSD deletion results; the client returns `0` once the RPC succeeds).
- Otherwise: Failure (client uninitialized or RPC failed).

#### is_exist

```python
result = store.is_exist(key)
```

**Function**

Check whether the specified key exists.

**parameter**

`key`: The key to check.

**return value**

- `1`: exists
- `0`: does not exist
- Other: Error

#### batch_is_exist

```python
results = store.batch_is_exist(keys)
```

**Function**

Check whether keys exist in batches to improve processing efficiency.

**parameter**

`keys`: List of keys to check.

**return value**

The result list, each element represents the existence status of the corresponding key:

- `1`: exists
- `0`: does not exist
- Other: Error

#### get_key_info

```python
key_info = store.get_key_info(key, flag=0)
```

**Function**

Get the data information of the specified key.

**parameter**

- `key`: Keys for data.
- `flag`: Query sign, the Python interface default value is `GET_KEY_INFO_FOR_LAYER_WISE` (LayerWise mode query, from SSD when no DRAM is available).

**return value**

`KeyInfo` object, including the following methods:

  - `size()`: Get the data size.
  - `loc_list()`: Get a list of data locations.
  - `type_list()`: Get a list of data types.
  - `gva_list()`: Get the GVA list corresponding to each blob.
  - `__str__()`: Get the string representation of the information.

#### batch_get_key_info

```python
key_infos = store.batch_get_key_info(keys, flag=0)
```

**Function**

Obtain data information of multiple keys in batches to improve processing efficiency.

**parameter**

- `keys`: List of data keys.
- `flag`: Query sign, the Python interface default value is `GET_KEY_INFO_FOR_LAYER_WISE` (LayerWise mode query, from SSD when no DRAM is available).

**return value**

List of `KeyInfo` objects, each object contains the following methods:

  - `size()`: Get the data size.
  - `loc_list()`: Get a list of data locations.
  - `type_list()`: Get a list of data types.
  - `gva_list()`: Get the GVA list corresponding to each blob.
  - `__str__()`: Get the string representation of the information.

#### prefetch

```python
result = store.prefetch(keys, src_media=2, dst_media=1, flags=0)
```

**Function**

Rewarm specified keys from source media to target media. Currently only SSD→DRAM (`src_media=2, dst_media=1`) is supported, other combinations are not supported yet.

**parameter**

- `keys`: Key list to be warmed up.
- `src_media`: Source media type (0=HBM, 1=DRAM, 2=SSD), default `2` (SSD), reserved parameters.
- `dst_media`: Target media type, default `1` (DRAM), reserved parameters.
- `flags`: reserved flag, must be `0`.

**return value**

- `int`: `0` indicates success, other values ​​indicate failure.

**Example**

```python
result = store.prefetch(["key1", "key2"])
assert result == 0
```

#### evict

```python
result = store.evict(keys, src_media=1, dst_media=2, flags=0)
```

**Function**

Deports the specified keys from the source media to the target media. Currently only DRAM→SSD (`src_media=1, dst_media=2`) is supported, other combinations are not supported yet. When the SSD is unavailable or the DRAM usage is higher than the recovery waterline, the data on the DRAM will be deleted directly.

**parameter**

- `keys`: List of keys to be evicted.
- `src_media`: Source media type (0=HBM, 1=DRAM, 2=SSD), default `1` (DRAM), reserved parameters.
- `dst_media`: Target media type, default `2` (SSD), reserved parameters.
- `flags`: reserved flag, must be `0`.

**return value**

- `int`: `0` indicates success, other values ​​indicate failure.

**Example**

```python
result = store.evict(["key1", "key2"])
assert result == 0
```

#### GVA related interfaces and constants

##### get_key_info / batch_get_key_info Supplementary Note

- Omitting `flag` selects layer-wise lookup and restores from SSD as needed.
- Explicit `flag=0` queries metadata only. In separate SSD metadata mode a shared SSD-only key returns its size and one SSD location with the lookup rank and GVA `0`.
- `KeyInfo` In addition to `size()`, `loc_list()`, and `type_list()`, `gva_list()` is also provided to return the GVA list corresponding to each blob.

```python
key_info = store.get_key_info(key)
key_infos = store.batch_get_key_info(keys)
gvas = key_info.gva_list()
```

##### batch_add_lease

```python
results = store.batch_add_lease(keys, leaseTtlMs=0)
```

**Function**

Add read leases for multiple keys in batches, and record the read lease status required for subsequent GVA reads.

**parameter**

- `keys`: The key list to be added to the read lease cannot be empty.
- `leaseTtlMs`: The lease time to be increased, in milliseconds, the default is `0`. Use the meta-side configuration item when it is `0`
  `ock.mmc.meta.lease_ttl_ms`.

**return value**

`List[int]`: Each element represents the processing result of the corresponding key. `0` represents success, and other values ​​represent failure. The length of the returned list is consistent with `keys`.

**Instructions for use**

- This interface returns the error code of each key and does not return `KeyInfo`.
- This interface is a non-transactional interface; the failure of a certain key will not roll back the read leases that have been successfully added to other keys.
- When `leaseTtlMs` is `0`, the meta side uses the value of the configuration item `ock.mmc.meta.lease_ttl_ms` to increase the lease.
- The caller should only continue to perform subsequent GVA-based reading processes for keys whose return value is `0`.
- Typical usage is to first obtain GVA through `batch_get_key_info(keys, flag=0)`, and then call `batch_add_lease(keys)`
  Establish read lease status for subsequent GVA-based read processes.
- When the same process calls the same key repeatedly, the existing read lease in the current process will be reused and renewed on the meta side;
  Call `batch_remove_lease` once after finishing reading to release it.

```python
key_infos = store.batch_get_key_info(keys, flag=0)
gvas = [info.gva_list()[0] for info in key_infos]
results = store.batch_add_lease(keys)
valid_indices = [idx for idx, ret in enumerate(results) if ret == 0]
store.batch_copy(
    [gvas[idx] for idx in valid_indices],
    [buffer_ptrs[idx] for idx in valid_indices],
    [sizes[idx] for idx in valid_indices],
    direct=SMEMB_COPY_G2L,
)
store.batch_remove_lease([keys[idx] for idx in valid_indices])
```

##### batch_remove_lease

```python
ret = store.batch_remove_lease(keys)
```

**Function**

Remove the read leases of multiple keys in batches and clear the corresponding GVA read status in the current process.

**parameter**

`keys`: The key list to remove the read lease, cannot be empty.

**return value**

- `int`: `0` indicates that the local read lease check has passed and the lease removal request sending process has been triggered.
- Other values ​​indicate failure.

**Instructions for use**

After the caller completes the GVA-based read, it should call this interface to explicitly release the read lease established by `batch_add_lease`.

##### batch_alloc

```python
gvas = store.batch_alloc(keys, sizes, media=1, leaseTtlMs=0, replicateConfig=defaultConfig)
```

**Function**

Apply for global memory for multiple keys in batches and return the starting GVA corresponding to each key.

**parameter**

- `keys`: Key list to apply for memory.
- `sizes`: The data size list corresponding to each key, the length must be consistent with `keys`.
- `media`: The requested media type, the default value is `1` (`MEDIA_DRAM`); `0` represents `MEDIA_HBM`.
- `leaseTtlMs`: The lease time to be increased, in milliseconds, the default is `0`. When it is `0`, use the meta-side configuration item `ock.mmc.meta.lease_ttl_ms`.

- Optional `replicateConfig` requires `replicaNum` of 1. Set `sessionIds` for per-key session affinity.

**return value**

- `List[int]`: Each element is the starting GVA corresponding to a key.
- On a readable SSD hit with no available memory GVA, the corresponding element is `2**64 - 1` (`UINT64_MAX`). The caller skips writing that key.
- When allocation fails or the parameters are invalid, the corresponding element is `0`.
- The caller must filter out both sentinel values before converting to a NumPy integer array, copying data, or sending write-completion notifications.

##### batch_copy

```python
result = store.batch_copy(gva_ptrs, buffer_ptrs, sizes, direct=SMEMB_COPY_G2L, flag=0)
```

**Function**

Performs data copies between GVA addresses and local buffers in batches.

> [!NOTE] Description
> The write direction (`SMEMB_COPY_L2G`/`SMEMB_COPY_H2G`) only copies data and does not flip the blob status corresponding to GVA to READABLE; the caller must call `batch_write_finish` again to explicitly notify the write completion.

**parameter**

- `gva_ptrs`: GVA address list.
- `buffer_ptrs`: A list of local buffer pointers, which must correspond to `gva_ptrs` one-to-one.
- `sizes`: The size list of each copy, the length must be consistent with `gva_ptrs`.
- `direct`: Data copy direction, common values ​​include:
    - `SMEMB_COPY_L2G` (`0`): Local HBM -> Global Memory.
    - `SMEMB_COPY_G2L` (`1`): Global Memory -> Local HBM.
    - `SMEMB_COPY_G2H` (`2`): Global Memory -> Local Host DRAM.
    - `SMEMB_COPY_H2G` (`3`): Local Host DRAM -> Global Memory.
- `flag`: copy flag, default 0. The read direction setting `GET_DATA_FOR_LAYER_WISE` can skip the GVA tracker validity check and directly perform DMA copy.

**return value**

- `0`: Success
- Others: failed

##### batch_copy_layers

```python
result = store.batch_copy_layers(gva_ptrs, buffer_ptrs, sizes, direct=SMEMB_COPY_G2L, flag=0)
```

**Function**

Performs batch copies of hierarchical data between GVA addresses and local buffers.

> [!NOTE] Description
> Consistent with `batch_copy`, the writing direction only copies data and does not flip the blob state; `batch_write_finish` needs to be called after writing.

**Parameters**

- `gva_ptrs`: List of starting GVAs for each object.
- `buffer_ptrs`: Two-dimensional buffer pointer list, the outer layer corresponds to the object, and the inner layer corresponds to the buffers of each layer of the object.
- `sizes`: Two-dimensional size list, the size of each layer will be accumulated sequentially starting from the corresponding starting GVA.
- `direct`: Data copy direction, the meaning is consistent with `batch_copy`.
- `flag`: copy flag, the meaning is the same as `batch_copy`.

The outer lengths of `gva_ptrs`, `buffer_ptrs` and `sizes` must be equal, and the lengths of `buffer_ptrs[i]` and `sizes[i]` of each object must be equal; if they do not match, a failure is returned and no data copy is performed.

**return value**

- `0`: Success
- Others: failed

##### batch_write_finish

```python
results = store.batch_write_finish(keys, res)
```

**Function**

The writing of the visible notification MetaService given key has been completed.

> [!NOTE] Description
>
> - The caller must call this interface when the `batch_copy`/ `batch_copy_layers` writing direction is completed, so that MetaService will flip the corresponding blob from `ALLOCATED` to `READABLE`, and then other processes will be able to read data in the `batch_get_key_info`/ `batch_copy` reading direction.
> - For a key that is already at `READABLE`, calling it again is idempotent and returns success directly.
> - Returns `MMC_UNMATCHED_KEY` for unallocated keys.

**parameter**

- `keys`: The completed key list has been written.
- `res`: with `keys` This is a long story for every key written result.`0` Expression of success (reciprocal) `MMC_WRITE_OK`,blob flipped `READABLE`No, I'm not. `0` Expression of failure (reciprocal) `MMC_WRITE_FAIL`，MetaService The blob is to be removed.

**return value**

- `List[int]`: The actual update results for this key for each element of MetaService, which is equal to `keys`.
- `0` indicates success.

> [!NOTE] Typical GVA cross-process reading process:
>
> - Writing process: `batch_alloc` -> `batch_copy` / `batch_copy_layers` (writing data) -> `batch_write_finish` explicitly notifies the writing completion, and the blob is converted to READABLE.
> - Read process: `batch_get_key_info(...)` acquires GVA -> `batch_add_lease(...)` adds read lease and prepares GVA read status -> `batch_copy` / `batch_copy_layers` (read) -> `batch_remove_lease(...)` explicitly releases read lease.

##### register_buffer

```python
result = store.register_buffer(buffer_ptr, size)
```

**Function**

Register a memory buffer for accelerated operation of Device RDMA.

**parameter**

- `buffer_ptr`: buffer pointer
- `size`: buffer size

**Return value**

- `0`: Success
- Others: failed

##### unregister_buffer

```python
result = store.unregister_buffer(buffer_ptr, size)
```

**Function**

Unregister the memory buffer for accelerated operation of Device RDMA.

**parameter**

- `buffer_ptr`: buffer pointer
- `size`: buffer size

**return value**

- `0`: Success
- Others: failed

## Usage example

### Basic usage examples (recommended)

The following example shows how to configure and use DistributedObjectStore using LocalConfig:

```python
from memcache_hybrid import LocalConfig, DistributedObjectStore, ReplicateConfig

# Create configuration object
config = LocalConfig()
config.meta_service_url = "tcp://192.168.1.1:5000"
config.config_store_url = "tcp://192.168.1.1:6000"
config.protocol = "device_sdma"
config.dram_size = "10GB"
config.hbm_size = "5GB"
config.client_timeout_seconds = 30

# Initialize storage client
store = DistributedObjectStore()
result = store.setup(config)  # Set configuration
if result != 0:
    raise Exception(f"Failed to setup store: {result}")

result = store.init(device_id=0, init_bm=True)
if result != 0:
    raise Exception(f"Failed to init store: {result}")

# Perform data operations
# Create a replication configuration
replica_cfg = ReplicateConfig()
replica_cfg.replicaNum = 3
replica_cfg.preferredLocalServiceIDs = [101, 102, 103]

# Store data
buffer = bytearray(b"example_data")
result = store.put("key1", buffer, replica_cfg)
if result != 0:
    raise Exception(f"Failed to put data: {result}")

# Retrieve data
data = store.get("key1")
print(f"Retrieved data: {data}")

# Check if the data exists
exists = store.is_exist("key1")
print(f"Data exists: {exists}")

# Delete data
result = store.remove("key1")
if result != 0:
    raise Exception(f"Failed to remove data: {result}")

# close connection
store.close()
```

### Configure using environment variables

The following example shows how to configure the client using environment variables (compatible with legacy methods):

`export MMC_LOCAL_CONFIG_PATH=/path/to/local_config.conf`

```python
import os
from memcache_hybrid import DistributedObjectStore

# Create and initialize the client
store = DistributedObjectStore()
result = store.init(device_id=0)
if result != 0:
    raise Exception(f"Failed to init store: {result}")

# Perform data operations
buffer = bytearray(b"example_data")
result = store.put("key1", buffer)
if result != 0:
    raise Exception(f"Failed to put data: {result}")

# Retrieve data
data = store.get("key1")
print(f"Retrieved data: {data}")

# close connection
store.close()
```

### Batch operation example

The following example shows how to use batch operations to improve processing efficiency:

```python
from memcache_hybrid import LocalConfig, DistributedObjectStore

# Create configuration and client
config = LocalConfig()
config.meta_service_url = "tcp://192.168.1.1:5000"
config.protocol = "device_sdma"

store = DistributedObjectStore()
store.setup(config)
store.init(device_id=0, init_bm=True)

# Store data in batches
keys = ["key1", "key2", "key3", "key4", "key5"]
values = [b"value1", b"value2", b"value3", b"value4", b"value5"]
result = store.put_batch(keys, values)
if result != 0:
    raise Exception(f"Failed to put batch: {result}")

# Retrieve data in batches
retrieved_values = store.get_batch(keys)
for key, value in zip(keys, retrieved_values):
    print(f"{key}: {value}")

# Check whether data exists in batches
existence = store.batch_is_exist(keys)
print(f"Existence: {existence}")

# Delete data in batches
results = store.remove_batch(keys)
print(f"Remove results: {results}")

# close connection
store.close()
```

## Data structures and enumeration types

### BmCopyType enumeration type

Enumeration type used to specify the data copy direction:

- `H2G`: from host memory to global memory.
- `L2G`: From card memory to global memory.
- `G2H`: from global memory to host memory.
- `G2L`: From global memory to on-card memory.
- `AUTO`: Automatically select the copy direction according to the memory type.

### LocalConfig configuration class

Client configuration structure for distributed memory cache client settings. See the [LocalConfig class](#localconfig-class) parameter reference.

### ReplicateConfig configuration class

Client write and allocation settings control replication, storage instance selection and session affinity.

- `replicaNum`: The number of copies, the maximum is 8, the default is 1.
- `preferredLocalServiceIDs`: Forcibly allocated instance ID list, the list size must be less than or equal to replicaNum.
- Optional `sessionIds` defaults to `[]` for existing placement. Otherwise supply one string per key in order, one for a single write. Each allows at most 128 bytes without `\0`. Empty strings retain existing placement and may be mixed with IDs.

**Usage notes**

- For session affinity alone set `sessionIds` and leave `replicaNum` and `preferredLocalServiceIDs` at their defaults.
- **Session affinity overrides `preferredLocalServiceIDs`** for all put methods and `batch_alloc`. Empty IDs use the preferred instances or the original default when unspecified.

## error code

| Error code | Description |
|-------|-----------|
| 0 | Operation successful |
| -1 | General error |
| -3000 | invalid parameter |
| -3001 | memory allocation failure |
| -3002 | object creation failed |
| -3003 | service is not started |
| -3004 | operation timeout |
| -3005 | Repeated call |
| -3006 | object already exists |
| -3007 | object does not exist |
| -3008 | not initialized |
| -3009 | Duplicate network serial number |
| -3010 | Network serial number not found |
| -3011 | has notified |
| -3012 | internal error |
| -3013 | exceeds capacity limit |
| -3014 | connection not found |
| -3015 | Network request handle not found |
| -3016 | Insufficient memory |
| -3017 | is not connected to the metadata service |
| -3018 | is not connected to the local service |
| -3019 | client is not initialized |
| -3101 | status does not match |
| -3102 | key does not match |
| -3103 | return value does not match |
| -3104 | The lease has not expired |
| -3105 | Metadata backup failed |

## Things to note

- All keys shall be non-empty and long < = 256 bytes.
- Supports both synchronous and asynchronous operation modes.
- Batch operations can significantly improve processing efficiency and are recommended for large-scale data operations.
- TLS configuration needs to ensure that the certificate path and permissions are correct.
- Clients need to maintain network connectivity with MetaService.
- Setting init_bm to False during initialization will start pure client mode and does not support data reading and writing operations.
