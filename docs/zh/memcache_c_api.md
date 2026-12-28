# MemCache API

## C接口列表

The C language interface is fully functional and includes the metaservice/localservice service launch interface, the client initialization and anti-initialization interface, the data operations interface and the log setting interface.

### 1. 服务启动停止接口

#### mmcs_meta_service_start

```c
mmc_meta_service_t mmcs_meta_service_start(mmc_meta_service_config_t *config);
```

**功能**

启动分布式内存缓存的元数据服务，该服务是全局的。

**参数**

`config`：元数据服务配置信息。

**返回值**

`mmc_meta_service_t`：元数据服务句柄（成功），NULL（失败）。

#### mmcs_meta_service_stop

```c
void mmcs_meta_service_stop(mmc_meta_service_t handle);
```

**功能**

停止分布式内存缓存的元数据服务。

**参数**

`handle`：元数据服务句柄。

#### mmcs_local_service_start

```c
mmc_local_service_t mmcs_local_service_start(mmc_local_service_config_t *config);
```

**功能**

启动分布式内存缓存的本地服务，负责本地内存对象的管理。

**参数**

`config`：本地服务配置信息。

**返回值**

`mmc_local_service_t`：本地服务句柄（成功），NULL（失败）。

#### mmcs_local_service_stop

```c
void mmcs_local_service_stop(mmc_local_service_t handle);
```

**功能**

停止分布式内存缓存的本地服务。

**参数**

`handle`：本地服务句柄。

### 2. SDK初始化和反初始化

#### mmc_setup

```c
int32_t mmc_setup(const local_config *config);
```

**功能**

初始化并校验本地配置，供后续 `mmc_init` 使用。

**参数**

`config`：本地配置（`local_config`）。

Node-affinity fields in `local_config`:

  - `backend_id`: kv_event backend identification (e. g. Pod IP), retreating from space to environment variable `MMC_LOCAL_SERVICE_BACKEND_ID`.
  - `node_label`: Drain node label, up to 63 bytes, ending with NUL. Empty value back to `MMC_LOCAL_SERVICE_NODE_LABEL`.
  - `role`: Node role: `writer` (P side, default) / `memory` (D side, provides memory only). An empty value leaves configuration precedence unchanged: `ock.mmc.local_service.role` > `MMC_LOCAL_SERVICE_ROLE` > `writer`.

**返回值**

- `0`：成功
- 其他：失败

#### mmc_init

```c
int32_t mmc_init(const mmc_init_config *config);
```

**功能**

初始化MemCache运行环境（只读客户端和可选local service）。

**参数**

`config`：初始化参数（`mmc_init_config`）。

  - `deviceId`：设备ID。
  - `initBm`：是否初始化本地服务并提供内存（`true` 启用，`false` 只读客户端）。

**返回值**

- `0`：成功
- 其他：失败

#### mmc_uninit

```c
void mmc_uninit(void);
```

**功能**

反初始化MemCache运行环境，释放相关资源。

### 3. 客户端底层初始化和反初始化（兼容接口）

#### mmcc_init

```c
int32_t mmcc_init(mmc_client_config_t *config);
```

**功能**

初始化分布式内存缓存客户端，这是一个单例模式。

**参数**

`config`: Client profile information.

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_uninit

```c
void mmcc_uninit(void);
```

**功能**

反初始化客户端，释放相关资源。

### 4. 数据操作接口

#### mmcc_register_buffer

```c
int32_t mmcc_register_buffer(uint64_t addr, uint64_t size);
```

**功能**

Register the specified address and size of the memory buffer into the BM to speed up the device RDMA operation.

**参数**

- `addr`：要注册的内存缓冲区地址。
- `size`：要注册的内存缓冲区大小。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_unregister_buffer

```c
int32_t mmcc_unregister_buffer(uint64_t addr, uint64_t size);
```

**功能**

从BM中注销指定地址和大小的内存缓冲区。

**参数**

- `addr`：要注销的内存缓冲区地址。
- `size`：要注销的内存缓冲区大小。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_local_service_id

```c
int32_t mmcc_local_service_id(uint32_t *localServiceId);
```

**功能**

获取本地服务的实例ID。

**参数**

`localServiceId`：本地服务的实例ID。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_put

```c
int32_t mmcc_put(const char *key, mmc_buffer *buf, mmc_put_options options, uint32_t flags);
```

**功能**

将指定 key 的数据放入分布式内存缓存中。

**参数**

- `key`: Keys for data, length < = 256 bytes.
- `buf`：要放入的数据缓冲区。
- Put `options` require `sessionIdCount` of `0` or `1`.
- `flags`：可选标志，保留字段。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_get

```c
int32_t mmcc_get(const char *key, mmc_buffer *buf, uint32_t flags);
```

**功能**

从分布式内存缓存中获取指定 key 的数据。

**参数**

- `key`: Keys for data, length < = 256 bytes.
- `buf`：存储获取数据的缓冲区。
- `flags`：可选标志，保留字段。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_query

```c
int32_t mmcc_query(const char *key, mmc_data_info *info, uint32_t flags);
```

**功能**

查询分布式内存缓存中指定 key 的数据信息。

**参数**

- `key`: Keys for data, length < = 256 bytes.
- `info`：存储数据信息的结构体。
- `flags`：可选标志，保留字段。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_remove

```c
int32_t mmcc_remove(const char *key, uint32_t flags);
```

**功能**

从分布式内存缓存中删除指定 key 的对象。

**参数**

- `key`: Data key; must be nonempty and at most 256 bytes.
- `flags`: Deletion flags; default `0`. Unknown bits return `MMC_INVALID_PARAM`:
  - `0` (default): Remove the index entry immediately; release underlying memory and registered SSD replicas asynchronously in the background (wait for active leases to be released or expire).
  - `MMC_REMOVE_FLAG_LAZY` (`1`): Lazy deletion. Mark for priority eviction in first-marked order; access before eviction clears the mark.
    - Data demoted to a lower tier is treated normally. For SSD-only keys without `KEEP_SSD`, use default deletion.
    - With `lruType=sharded_lru`, ordering is guaranteed only within each shard; there is no global FIFO guarantee across shards or candidate-list paths.
  - `MMC_REMOVE_FLAG_KEEP_SSD` (`2`) immediately releases memory and keeps SSD replicas. Without SSD it performs default deletion.
  - `MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD` (`3`) applies `KEEP_SSD` only to immediate removal. Memory entries use ordinary `MMC_REMOVE_FLAG_LAZY` and default eviction. Immediate fallback such as SSD-only keeps the SSD copy and succeeds.

**Notes**

- **UBS IO / SSD deletion scope**: Asynchronously attempt deletion only for `MEDIA_SSD` replicas registered with MetaService (failures produce warnings without retries).
  - `metadata_mode=aggregated`: Asynchronously delete SSD replicas whose flush has completed and whose metadata has been registered. In-flight flushes without registered metadata do not trigger UBS IO deletion.
  - `metadata_mode=separated`: MetaService does not register SSD metadata. Default deletion and `KEEP_SSD` clear only the memory tier; UBS IO / SSD data is retained.
- **Local cache**: A return value of `0` clears GVA tracking records in this process, including successful lazy deletion.

**返回值**

- `0`: Success (excludes background asynchronous release and SSD deletion results).
- Otherwise: A negative error code, such as `MMC_INVALID_PARAM` or `MMC_UNMATCHED_KEY`.

#### mmcc_exist

```c
int32_t mmcc_exist(const char *key, uint32_t flags);
```

**功能**

判断指定 key 是否存在于分布式内存缓存中。

A key exists if it has a readable replica in HBM or DRAM, or exists only in SSD. Metadata alone does not make a key readable. If prefetching is enabled and the key exists only in SSD, this call schedules an asynchronous prefetch from SSD to DRAM. Prefetching does not change the return value.

**参数**

- `key`: Keys for data, length < = 256 bytes.
- `flags`：可选标志，保留字段。

**返回值**

- `MMC_OK` (`0`): key exists.
- `MMC_UNMATCHED_KEY` (`-3102`): key does not exist (normal result, not error).
- Other: Failed, e. g. `MMC_INVALID_PARAM` (`-3000`, key empty, excessive or pointer empty), `MMC_CLIENT_NOT_INIT` (`-3019`).

#### mmcc_batch_query

```c
int32_t mmcc_batch_query(const char **keys, size_t keys_count, mmc_data_info *info, uint32_t flags);
```

**功能**

批量查询指定 keys 的 blob 信息。

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。
- `info`：输出的键的 Blob 信息。
- `flags`：操作标志。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_batch_add_lease

```c
int32_t mmcc_batch_add_lease(const char **keys, uint32_t keys_count, uint64_t lease_ttl_ms, int32_t *results);
```

**功能**

批量增加多个 key 的读租约，并记录后续 GVA 读取所需的读租约状态。

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。
- `lease_ttl_ms`：要增加的租约时间，单位为毫秒；为 `0` 时使用 MetaService 配置的默认租期。
- `results`：每个增加租约操作的结果，`0` 表示成功，其他值表示失败。

**返回值**

- `0`：调用成功，逐 key 结果见 `results`。
- 其他：失败。

#### mmcc_batch_remove_lease

```c
int32_t mmcc_batch_remove_lease(const char **keys, uint32_t keys_count);
```

**功能**

批量移除多个 key 的读租约，并清理当前进程中对应的 GVA 读取状态。

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。

**返回值**

- `0`：本地读租约检查通过并已触发移除租约请求发送流程。
- 其他：失败。

#### mmcc_batch_malloc

```c
int32_t mmcc_batch_malloc(const char **keys, uint32_t keys_count, const size_t *sizes,
                          mmc_put_options options, uint64_t lease_ttl_ms, uint64_t *gvas);
```

**功能**

Allocate GVA blobs for multiple keys. Only one replica is supported. Set `options.replicaNum` to `1`. Only the first memory replica’s starting GVA is registered and returned per key.

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。
- `sizes`：每个 key 对应的 GVA blob 大小。
- GVA allocation `options` require `sessionIdCount` of `0` or `keys_count`.
- `lease_ttl_ms`：要增加的租约时间，单位为毫秒；为 `0` 时使用 MetaService 配置的默认租期。
- `gvas`：输出的 GVA 起始地址数组；申请失败时为 `0`，可读 SSD 命中且没有可用内存 GVA 时为 `UINT64_MAX`。
  `0` 和 `UINT64_MAX` 都不能用于拷贝或写完成通知；仅对有效 GVA 执行后续写入。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_batch_copy

```c
int32_t mmcc_batch_copy(const uint64_t *gvas, void **buffers, const size_t *sizes,
                        uint32_t count, int32_t direct, uint32_t flag);
```

**功能**

批量在 GVA 地址和本地 buffer 之间进行数据拷贝。

> [!NOTE] 注意
> 写方向（如 `SMEMB_COPY_L2G`/`SMEMB_COPY_H2G`）只拷贝数据，**不会**将 GVA 对应的 blob 状态翻转为 READABLE；调用方必须再调用 `mmcc_batch_write_finish` 显式通知写完成。

**参数**

- `gvas`：GVA 起始地址数组。
- `buffers`：本地 buffer 地址数组。
- `sizes`：每段 GVA 地址要拷贝的数据大小。
- `count`：GVA 地址段数量。
- `direct`：数据拷贝方向。
- `flag`：拷贝标志位，默认 0。读方向设置 `GET_DATA_FOR_LAYER_WISE` 可跳过 GVA tracker 合法性校验，直接执行 DMA 拷贝。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_batch_write_finish

```c
int32_t mmcc_batch_write_finish(const char **keys, uint32_t keys_count,
                                const int32_t *writeResults, int32_t *outResults);
```

**功能**

The writing of the visible notification MetaService given key has been completed.

> [!NOTE] 说明
>
> - The caller must call this interface after the `mmcc_batch_copy` writing direction has been completed, so that MetaService will translate the corresponding blob from `ALLOCATED` to `READABLE`, and then other processes will be able to read the data in the `mmcc_query`/ `mmcc_batch_copy` reading direction.
> - 对于已处于 `READABLE` 的 key，再次调用为幂等并直接返回成功。
> - 对未分配过的 key 返回 `MMC_UNMATCHED_KEY`。

**参数**

- `keys`: A list of completed keys with each key length < = 256 bytes.
- `keys_count`：键的数量。
- `writeResults`: with `keys` Each key of the same length writes the result.`0` Expression of success (reciprocal) `MMC_WRITE_OK`,blob flipped `READABLE`No, I'm not. `0` Expression of failure (reciprocal) `MMC_WRITE_FAIL`，MetaService The blob is to be removed.
- `outResults`: An output array of the same length as `keys`, each element being the actual update of the key by MetaService.

**返回值**

- `0`：批量 RPC 调用本身成功。
- 其他：RPC 调用失败（此时 `outResults` 中对应位置为错误码）。

#### mmcc_batch_remove

```c
int32_t mmcc_batch_remove(const char **keys, uint32_t keys_count, int32_t *remove_results, uint32_t flags);
```

**功能**

Delete multiple keys in order. The server processes each key separately; the batch is not atomic.

**参数**

- `keys`: Key array; neither the array nor its elements may be `NULL`. Each key must be nonempty and at most 256 bytes.
- `keys_count`: Number of keys; must be greater than `0`.
- `remove_results`: Non-NULL output array recording each result (`0` for success, a negative error code for failure).
- `flags`: Deletion flags; default `0`, with the same meaning as `mmcc_remove`. Unknown bits return `MMC_INVALID_PARAM` for each key on the server:
  - `0`: Remove index entries immediately; release underlying memory and registered SSD replicas asynchronously (wait for active leases to be released or expire).
  - `MMC_REMOVE_FLAG_LAZY` (`1`): Lazy deletion (priority eviction; access clears the mark in LRU/FIFO modes; SSD-only keys use default deletion; see `mmcc_remove`). Tree mode intentionally performs no read-side maintenance, so the mark remains until the node becomes a medium-local leaf and is evicted.
  - `MMC_REMOVE_FLAG_KEEP_SSD` (`2`) immediately releases memory and keeps SSD replicas. Without SSD it performs default deletion.
  - `MMC_REMOVE_FLAG_LAZY | MMC_REMOVE_FLAG_KEEP_SSD` (`3`) behaves like `MMC_REMOVE_FLAG_LAZY` for memory objects. `KEEP_SSD` affects only immediate removal such as SSD-only fallback, preserving normal eviction.

**Notes**

- **Invalid keys in a batch**: Empty or oversized keys (> 256 bytes) are filtered locally and assigned `MMC_INVALID_PARAM` in `remove_results`, without affecting other keys.
- **SSD scope**: `aggregated` asynchronously attempts deletion only for registered SSD replicas (in-flight, unregistered flushes do not trigger deletion); `separated` clears only memory and retains UBS IO data.
- **Local cache**: Keys with `remove_results[i] == 0` have their GVA tracking records cleared in this process, including successful lazy deletion.

**返回值**

- `0`: Argument validation and the batch RPC succeeded (check `remove_results` for individual key results).
- A negative error code: The entire batch failed (client uninitialized, NULL pointer, `keys_count == 0`, RPC failure, or response length mismatch).

#### mmcc_batch_exist

```c
int32_t mmcc_batch_exist(const char **keys, uint32_t keys_count, int32_t *exist_results, uint32_t flags);
```

**功能**

Batch to determine whether multiple keys exist in a distributed memory cache, and the existential determination calibration corresponds to `mmcc_exist`.

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。
- `exist_results`: The output's existential array, distributed by the caller, is not less than `keys_count` in length; the values for each element are as follows:
    - `MMC_OK` (`0`): Existence
    - `MMC_UNMATCHED_KEY` (`-3102`): does not exist
    - `MMC_INVALID_PARAM` (`-3000`): Corrupt key is illegal (empty or excessive)
- `flags`：可选标志，保留字段。

**返回值**

- `MMC_OK` (`0`): Requests processed successfully and key-by-key status available at `exist_results`
- Other: Failed, e. g. `MMC_INVALID_PARAM` (`-3000`), `MMC_CLIENT_NOT_INIT` (`-3019`)

#### mmcc_prefetch_keys

```c
int32_t mmcc_prefetch_keys(const char **keys, uint32_t keys_count, uint16_t src_media, uint16_t dst_media,
                           uint32_t flags);
```

**功能**

将指定 keys 从源介质回温到目标介质。当前仅支持 SSD→DRAM，其他 src/dst 组合暂不支持，会返回 `MMC_INVALID_PARAM`。

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。
- `src_media`：源介质类型（`MMC_MEDIA_HBM`/`MMC_MEDIA_DRAM`/`MMC_MEDIA_SSD`），默认行为传 `MMC_MEDIA_SSD`，预留参数。
- `dst_media`：目标介质类型，默认行为传 `MMC_MEDIA_DRAM`，预留参数。
- `flags`：预留标志，必须为 `0`。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_evict_keys

```c
int32_t mmcc_evict_keys(const char **keys, uint32_t keys_count, uint16_t src_media, uint16_t dst_media,
                        uint32_t flags);
```

**功能**

将指定 keys 从源介质驱逐到目标介质。当前仅支持 DRAM→SSD，其他 src/dst 组合暂不支持，会返回 `MMC_INVALID_PARAM`。

**参数**

- `keys`: Data key arrays, each key length < = 256 bytes.
- `keys_count`：键的数量。
- `src_media`：源介质类型（`MMC_MEDIA_HBM`/`MMC_MEDIA_DRAM`/`MMC_MEDIA_SSD`），默认行为传 `MMC_MEDIA_DRAM`，预留参数。
- `dst_media`：目标介质类型，默认行为传 `MMC_MEDIA_SSD`，预留参数。
- `flags`：预留标志，必须为 `0`。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_batch_put

```c
int32_t mmcc_batch_put(const char **keys, uint32_t keys_count, const mmc_buffer *bufs,
                       const mmc_put_options *options, uint32_t flags, int *results);
```

**功能**

批量将多个数据对象放入分布式内存缓存中。

**参数**

- `keys`: Key arrays for data objects, each key length < = 256 bytes.
- `keys_count`：数组中键的数量。
- `bufs`：要放入的数据缓冲区数组。
- Batch put `options` must be non-`NULL`, with `sessionIdCount` of `0` or `keys_count`.
- `flags`：可选标志，保留字段。
- `results`：每个放置操作的结果。

**返回值**

- `0`：成功
- 其他：失败

#### mmcc_batch_put_with_parents

```c++
int32_t mmcc_batch_put_with_parents(const char **keys, const char **parents, uint32_t keysCount,
                                   uint32_t parentsCount, const mmc_buffer *bufs, mmc_put_options &options,
                                   uint32_t flags, int *results);
```

**Function**

Same write behavior as `mmcc_batch_put`, with validated parent paths forwarded through the client to MetaService.
Parent-child relationships are not applied yet.

**parameter**

- `keys`: Flat array of unique keys, grouped into consecutive equal-length paths.
- `parents`: Non-empty parent-key array, one parent per path. An empty string denotes a root path. For
  `keys=[A,B,C,D,E,F]` and `parents=[X,Y]`, the paths are `X -> A -> B -> C` and `Y -> D -> E -> F`.
- `keysCount` must be divisible by `parentsCount`. A non-empty parent must not also occur in `keys`.
- `keysCount`, `parentsCount`: Number of elements in `keys` and `parents`, respectively.
- `bufs`, `options`, `flags`, `results`: Same meaning as in `mmcc_batch_put`.

**return value**

Same return codes and per-key results as `mmcc_batch_put`.

#### mmcc_batch_get

```c
int32_t mmcc_batch_get(const char **keys, uint32_t keys_count, mmc_buffer *bufs, uint32_t flags, int *results);
```

**功能**

批量从分布式内存缓存中获取多个数据对象。

**参数**

- `keys`: Key arrays for data objects, each key length < = 256 bytes.
- `keys_count`：数组中键的数量。
- `bufs`：存储检索数据的数据缓冲区数组。
- `flags`：可选标志，保留字段。
- `results`：每个获取操作的结果。

**返回值**

- `0`：成功
- 其他：失败

### 5. 日志设置接口

#### mmc_set_extern_logger

```c
int32_t mmc_set_extern_logger(void (*func)(int level, const char *msg));
```

**功能**

Set a custom logging callback to share the caller’s logging tools and files. The callback takes precedence over ordinary output settings and passes through to MemFabric in the same process.

日志级别说明：

- `0`：DEBUG
- `1`：INFO
- `2`：WARN
- `3`：ERROR

**参数**

`func`：外部日志记录函数。

**返回值**

- `0`：成功
- 其他：失败

#### mmc_set_log_level

```c
int32_t mmc_set_log_level(int level);
```

**功能**

设置日志打印级别。

**Parameters**

`level`：日志级别。

- 0：debug
- 1：info
- 2：warn
- 3：error

**返回值**

- `0`：成功
- 其他：失败

### smem_bm_copy_type 枚举类型

用于指定数据拷贝方向的枚举类型：

- `SMEMB_COPY_L2G` (0)：从卡上内存到全局内存。
- `SMEMB_COPY_G2L` (1)：从全局内存到卡上内存。
- `SMEMB_COPY_G2H` (2)：从全局内存到主机内存。
- `SMEMB_COPY_H2G` (3)：从主机内存到全局内存。
- `SMEMB_COPY_L2GH` (4)：从卡上内存到全局主机内存。
- `SMEMB_COPY_GH2L` (5)：从全局主机内存到卡上内存。
- `SMEMB_COPY_GH2H` (6)：从全局主机内存到主机内存。
- `SMEMB_COPY_H2GH` (7)：从主机内存到全局主机内存。
- `SMEMB_COPY_G2G` (8)：从全局内存到全局内存。
- `SMEMB_COPY_AUTO` (9)：自动选择数据拷贝方向。

## 数据结构

### mmc_client_config_t

客户端配置结构体，包含以下字段：

- `discoveryURL`：发现服务URL。
- `rankId`：Rank ID。
- `rpcRetryTimeOut`: RPC retry timeout.
- `timeOut`：超时时间。
- `readThreadPoolNum`：读线程池线程数。
- `aggregateIO`: Whether or not to aggregate IO, default true.
- `writeThreadPoolNum`：写线程池线程数。
- `logLevel`：日志级别。
- `logFunc`：外部日志函数。
- `tlsConfig`：TLS配置。
- `configStoreURL`: Configure the stored URL with priority to the source `ock.mmc.meta_service.config_store_url`, and back to the compatible alias `ock.mmc.local_service.config_store_url` when not configured (both keys are configured using the meta key). In etcd HA mode, only the client (`init_bm=False`) that holds metadata and does not create BM relies on the URL to discover a dynamic port MetaService; if empty or non-`etcd://` does not enable the discovery, back to `discoveryURL` straight.
- `configStoreTlsConfig`：配置存储的TLS配置，与 `ock.mmc.local_service.config_store_tls.*` 同源；etcd HA 发现需要，缺失会导致 TLS 集群下发现失败。
- `worldSize`：世界大小，取值来源为 `ock.mmc.local_service.world_size`（默认 256）；用于创建 client-only 的配置存储。

### ReplicateConfig

Copy configuration structure with the following fields:

- `replicaNum`：副本数，最大为8，默认为1。
- `preferredLocalServiceIDs`：强制分配的实例id列表，列表大小必须小于或等于replicaNum。

### mmc_meta_service_config_t

元数据服务配置结构体，包含以下字段：

- `discoveryURL`：发现服务URL。
- `configStoreURL`：config store URL。
- `httpURL`: HTTP service URL.
- `haEnable`：是否使能高可用。
- `logLevel`：日志级别。
- `logPath`：日志文件保存路径。
- `logRotationFileSize`：轮转日志文件大小。
- `logRotationFileCount`：轮转日志文件个数。
- `evictThresholdHigh`：高水位驱逐阈值。
- `evictThresholdLow`：低水位驱逐阈值。
- `evictCheckIntervalSeconds`：周期驱逐检查间隔，单位秒；设置为0时禁用周期检查；HA模式下仅选举出的Master执行周期检查，Standby和角色未知节点不执行。
- `accTlsConfig`：元数据服务TLS配置。
- `configStoreTlsConfig`：config store的TLS配置。
- `metricsTlsConfig`：metrics HTTP 服务的 mTLS 配置。
- `enableMaxValueMode`：是否启用max-value分配模式（分配时padding到全局最大对齐值），全网统一，由MetaService统一管理；仅在BmRegister注册时生效，不可动态热更。
- `netPoolBase`：MetaService网络异步线程池线程数，有效范围[4, 256]，默认16；`0`表示使用默认值，MetaService重启后生效。
- `lruType`：元数据淘汰容器类型；`0`为LRU，`1`为分片LRU，`2`为仅使用介质局部叶节点的树淘汰。树模式不维护读访问顺序，且不能与前缀辅助淘汰或FIFO组合。
- `lruShardCount`：分片LRU或树容器的分片数，必须为[1, 1024]内的2次幂。
- `fifoEvictionEnabled`：是否使用按进入当前介质时间排序的FIFO替代访问顺序LRU；默认关闭，仅在MetaService启动时生效。

### mmc_local_service_config_t

本地服务配置结构体，包含以下字段：

- `discoveryURL`：发现服务URL。
- `deviceId`：设备ID。
- `rankId`：BM全局统一编号。
- `worldSize`：本地服务的总数。
- `bmIpPort`：BM IP端口。
- `bmHcomUrl`：BM HCOM URL。
- `backendId`：kv_event的后端标识（如Pod IP）；为空时回退到环境变量`MMC_LOCAL_SERVICE_BACKEND_ID`。
- `nodeLabel`: Drain node labels, up to 63 bytes, end with NUL. Effective configuration and environmental variables are empty, and the rank does not participate in tag matching.
- `logPath` is the log root. Performance traces go to `ptrace/ptracer_<PID>.dat` under it.
- `logOutputTarget` selects stdout (0), file (1) or both (2). The file is `logs/mmc_<PID>.log`.
- `logRotationFileSize` and `logRotationFileCount` control file size in bytes and archive count respectively.
- `createId`：创建ID。
- `dataOpType`：数据操作类型。
- `localDRAMSize`：本地DRAM大小。
- `localMaxDRAMSize`：所有本地进程DRAM大小的最大值，各本地进程DRAM大小不一致时必填。
- `localHBMSize`：本地HBM大小。
- `localMaxHBMSize`：所有本地进程HBM大小的最大值，各本地进程HBM大小不一致时必填。
- `storageEnabled`：是否启用本地SSD存储。
- `flags`：标志。
- `accTlsConfig`：本地服务的TLS配置。
- `logLevel`：日志级别。
- `logFunc`：外部日志函数。
- `hcomTlsConfig`: HCOM's TLS configuration.
- `configStoreTlsConfig`：config store的TLS配置。
- `dynamicConfigEnable`：是否开启动态配置。
- `dynamicConfigInterval`：动态配置的刷新间隔（秒）。
- `configFilePath`：配置文件路径。
- `bmIpPortDomain`：BM IP端口的原始域名形式，用于周期性重新解析。
- `tag`：标签。

### mmc_buffer

内存缓冲区结构体，包含内存地址、类型和长度信息。

- `addr`：内存地址。
- `type`：介质类型，参考MediaType。
- `offset`：偏移。
- `len`：缓冲区长度。

### mmc_put_options

Write and allocation options shared by `mmcc_put`, `mmcc_batch_put` and `mmcc_batch_malloc`

```c
typedef struct {
    uint16_t mediaType;
    affinity_policy policy;
    uint16_t replicaNum;
    int32_t preferredLocalServiceIDs[MAX_BLOB_COPIES];
    const char *const *sessionIds;
    size_t sessionIdCount;
} mmc_put_options;
```

- `mediaType` specifies the medium. See each API for allocation behavior.
- `policy`：亲和策略。
- `replicaNum` supports up to 8 replicas. Layer-wise allocation uses 1.
- `preferredLocalServiceIDs` identifies preferred local services. Set every entry to `-1` if unspecified.
- Optional `sessionIds` contains one NUL-terminated C string per key, up to 128 bytes each. `NULL` entries and empty strings retain existing placement. Keep the array and strings valid until return.
- `sessionIdCount` gives the array length. To omit sessions set `sessionIds` to `NULL` and `sessionIdCount` to `0`. Invalid arrays, counts or lengths return `MMC_INVALID_PARAM`.

Nonempty session IDs override `preferredLocalServiceIDs`. Empty IDs retain existing placement. A session prefers one node and can use others when space runs out.

### mmc_data_info

Data information includes size, blob count and a validity flag.

- `size`：数据大小。
- Deprecated `prot` always returns `0`. Reserved solely for binary layout compatibility with older applications. Do not use.
- `numBlobs`：blob数量。
- `valid`：有效性标志。
- `ranks`：各blob所在设备列表。
- `types`：各blob所在介质类型。

### mmc_tls_config

TLS配置结构体，包含以下字段：

- `tlsEnable`：TLS启用标志。
- `caPath`：根证书文件路径。
- `crlPath`：证书吊销列表文件路径。
- `certPath`：证书文件路径。
- `keyPath`：私钥文件路径。
- `keyPassPath`：私钥加密密码（口令）文件路径。
- `packagePath`：openssl动态库路径。
- `decrypterLibPath`：自定义口令解密算法动态库路径。

## 错误码

| 值     | 说明        |
|-------|-----------|
| 0     | 操作成功      |
| -1    | 一般错误      |
| -3000 | 参数无效      |
| -3001 | 内存分配失败    |
| -3002 | 对象创建失败    |
| -3003 | 服务未启动     |
| -3004 | 操作超时      |
| -3005 | 重复调用      |
| -3006 | 对象已存在     |
| -3007 | 对象不存在     |
| -3008 | 未初始化      |
| -3009 | 网络序列号重复   |
| -3010 | 网络序列号未找到  |
| -3011 | 已通知       |
| -3012 | 内部错误      |
| -3013 | 超出容量限制    |
| -3014 | 连接未找到     |
| -3015 | 网络请求句柄未找到 |
| -3016 | 内存不足      |
| -3017 | 未连接到元数据服务 |
| -3018 | 未连接到本地服务  |
| -3019 | 客户端未初始化   |
| -3101 | 状态不匹配     |
| -3102 | 键不匹配      |
| -3103 | 返回值不匹配    |
| -3104 | 租约未到期     |
| -3105 | 元数据备份失败   |

## 注意事项

- 推荐调用顺序：`mmc_setup` -> `mmc_init` -> 数据读写接口 -> `mmc_uninit`。
- All keys shall be non-empty and long < = 256 bytes.
- 批量操作可以提高处理效率。
