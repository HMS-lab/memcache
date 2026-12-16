# MemCache Hybrid RESTful API 文档

本文档定义 MemCache Hybrid REST 接口的目标契约；如某接口当前未实现，会在对应条目标注状态。

- 默认 HTTP 地址来自配置项 `ock.mmc.meta_service.metrics_url`
- 默认值：`http://127.0.0.1:8000`；host 支持任意 IP 或域名
- 支持通过 `ock.mmc.metrics.tls.*` 配置项独立开启 mTLS
- 成功响应的 `Content-Type` 由各接口单独约定
- 业务错误也返回 `HTTP 200`；客户端需通过响应体中的 `success` 字段判断是否成功
- 错误返回统一使用 JSON 格式；`error_message` 会随具体错误场景变化
- `error_message` 返回实际错误原因；未实现接口等场景可返回 `Not supported`
- 若成功响应包含 `timestamp`，其含义由对应接口定义；错误响应中的 `timestamp` 表示错误响应生成时间，示例中的 `0` 仅为占位值

## 1 `GET /metadata?key=...`

### 作用

按原样读取指定 metadata value；成功时直接返回原始内容，不额外包装 JSON。

### curl

```bash
curl "http://127.0.0.1:8000/metadata?key=demo_key"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `key` | String | 是 | 要读取的 metadata key |

### 成功示例

`text/plain; charset=utf-8`：

```text
demo metadata value
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| 原样返回 value | 成功时直接返回 metadata value，不重组外层 JSON | 接口契约 |
| 成功 `Content-Type` | 本文示例使用 `text/plain; charset=utf-8` | 示例约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 2 `PUT /metadata?key=...`

### 作用

按原始文本写入指定 metadata value。

### curl

```bash
curl -X PUT "http://127.0.0.1:8000/metadata?key=demo_key" \
  --data 'demo metadata value'
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `key` | String | 是 | 要写入的 metadata key |

### 请求体

`key` 对应的原始文本；服务端按收到的 body 原样写入，不做 schema 校验。

请求体建议使用 `Content-Type: text/plain; charset=utf-8`。

### 成功示例

`text/plain; charset=utf-8`：

```text
metadata updated
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| `metadata updated` | metadata 写入成功后的固定文本 | 接口成功返回约定 |
| 原样写入 | 请求体不做 schema 校验，按原文保存 | 接口契约 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 3 `DELETE /metadata?key=...`

### 作用

删除指定 metadata key。

### curl

```bash
curl -X DELETE "http://127.0.0.1:8000/metadata?key=demo_key"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `key` | String | 是 | 要删除的 metadata key |

### 成功示例

`text/plain; charset=utf-8`：

```text
metadata deleted
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| `metadata deleted` | metadata 删除成功后的固定文本 | 接口成功返回约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 4 `GET /health`

### 作用

返回 HTTP 服务健康状态、HA 状态和服务就绪状态。

### curl

```bash
curl "http://127.0.0.1:8000/health"
```

### 请求参数

无

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "status": "ok",
  "role": "leader",
  "ha_state": "serving",
  "service_ready": true,
  "leader_address": "unknown",
  "view_version": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `status` | 健康状态；成功时固定为 `ok` | 接口成功返回约定 |
| `role` | 当前角色，取值 `leader / standby / unknown` | HA 状态快照 |
| `ha_state` | 当前 HA 状态，取值 `starting / standby / serving / unknown` | HA 状态快照 |
| `service_ready` | HTTP 服务是否已准备就绪 | 服务运行状态 |
| `leader_address` | leader 地址；无稳定来源时固定 `unknown` | HA 状态快照 |
| `view_version` | 视图版本；无稳定来源时固定 `0` | HA 状态快照 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 5 `GET /metrics`

### 作用

以 Prometheus 文本格式导出 MemCache 的容量、业务调用、KV 事件、客户端带宽和 UBS IO 磁盘健康等监控指标。

### curl

```bash
curl "http://127.0.0.1:8000/metrics"
```

仅查看 rank 0 的上报状态和 `/data/disk0` 的逐盘指标时，可按标签过滤返回结果。

```bash
curl -s "http://127.0.0.1:8000/metrics" | grep -F -e 'memcache_metric_stale{rank="0"}' -e '{rank="0",disk_path="/data/disk0"'
```

### 请求参数

无

### 成功示例

以下节选一次查询的返回结果。`rank="0"` 上的 `/data/disk0` 采样成功，磁盘状态正常，已消耗额定寿命的 85%，触发寿命预警。`rank="1"` 的上报已过期。

`text/plain; version=0.0.4`：

```text
# HELP memcache_segment_capacity_bytes Segment total capacity in bytes
# TYPE memcache_segment_capacity_bytes gauge
memcache_segment_capacity_bytes{segment="rank-0-hbm"} 5368709120
# HELP memcache_segment_allocated_bytes Segment allocated bytes
# TYPE memcache_segment_allocated_bytes gauge
memcache_segment_allocated_bytes{segment="rank-0-hbm"} 368640
# HELP memcache_segment_fragmentation_bytes Segment internal fragmentation bytes (chunked minus requested)
# TYPE memcache_segment_fragmentation_bytes gauge
memcache_segment_fragmentation_bytes{segment="rank-0-hbm"} 4096
# HELP memcache_total_capacity_bytes Total capacity by medium in bytes
# TYPE memcache_total_capacity_bytes gauge
memcache_total_capacity_bytes{medium="hbm"} 5368709120
memcache_total_capacity_bytes{medium="dram"} 0
memcache_total_capacity_bytes{medium="ssd"} 107374182400
# HELP memcache_allocated_bytes Allocated bytes by medium
# TYPE memcache_allocated_bytes gauge
memcache_allocated_bytes{medium="hbm"} 368640
memcache_allocated_bytes{medium="dram"} 0
memcache_allocated_bytes{medium="ssd"} 26843545600
# HELP memcache_local_first_fallback_total Total number of Alloc fallbacks when local-first ranks unavailable
# TYPE memcache_local_first_fallback_total counter
memcache_local_first_fallback_total 0
# HELP memcache_get_requests_total Total number of Get requests
# TYPE memcache_get_requests_total counter
memcache_get_requests_total 68
# HELP memcache_get_successes_total Total number of Get successes
# TYPE memcache_get_successes_total counter
memcache_get_successes_total 66
# HELP memcache_get_failures_total Total number of Get failures
# TYPE memcache_get_failures_total counter
memcache_get_failures_total 1
# HELP memcache_get_not_found_total Total number of Get not found results
# TYPE memcache_get_not_found_total counter
memcache_get_not_found_total 1
# HELP memcache_evict_operations_total Total number of eviction operations
# TYPE memcache_evict_operations_total counter
memcache_evict_operations_total 0
# HELP memcache_evict_running Whether eviction (GC) is currently running (1=yes, 0=no)
# TYPE memcache_evict_running gauge
memcache_evict_running 0
# HELP memcache_flush_blobs_total Total number of SSD blobs registered via async flush
# TYPE memcache_flush_blobs_total counter
memcache_flush_blobs_total 0
# HELP memcache_flush_bytes_total Total bytes flushed to SSD via async flush
# TYPE memcache_flush_bytes_total counter
memcache_flush_bytes_total 0
# HELP memcache_get_hits_dram_total Total number of Get hits served from DRAM
# TYPE memcache_get_hits_dram_total counter
memcache_get_hits_dram_total 66
# HELP memcache_get_hits_ssd_total Total number of Get hits served from SSD (direct read or rewarm)
# TYPE memcache_get_hits_ssd_total counter
memcache_get_hits_ssd_total 0
# HELP memcache_query_hit_keys_total Total number of keys hit by Query and BatchQuery
# TYPE memcache_query_hit_keys_total counter
memcache_query_hit_keys_total 2
# HELP memcache_rewarm_total Total number of SSD->DRAM rewarm operations
# TYPE memcache_rewarm_total counter
memcache_rewarm_total 0
# HELP memcache_rewarm_failed_total Total number of failed SSD->DRAM rewarm operations
# TYPE memcache_rewarm_failed_total counter
memcache_rewarm_failed_total 0
# HELP memcache_rewarm_bytes_total Total bytes rewarmed from SSD to DRAM
# TYPE memcache_rewarm_bytes_total counter
memcache_rewarm_bytes_total 0
# HELP memcache_rewarm_bytes_current Current bytes occupied by rewarmed data
# TYPE memcache_rewarm_bytes_current gauge
memcache_rewarm_bytes_current 0
# HELP memcache_stored_keys Current number of stored keys
# TYPE memcache_stored_keys gauge
memcache_stored_keys 2
# HELP memcache_kv_events_published_total Total KV cache events published
# TYPE memcache_kv_events_published_total counter
memcache_kv_events_published_total 0
# HELP memcache_kv_events_published_by_type_total Total KV cache events published by event type
# TYPE memcache_kv_events_published_by_type_total counter
memcache_kv_events_published_by_type_total{type="stored"} 0
memcache_kv_events_published_by_type_total{type="removed"} 0
memcache_kv_events_published_by_type_total{type="cleared"} 0
# HELP memcache_kv_events_published_by_medium_total Total KV cache events published by storage medium
# TYPE memcache_kv_events_published_by_medium_total counter
memcache_kv_events_published_by_medium_total{medium="hbm"} 0
memcache_kv_events_published_by_medium_total{medium="dram"} 0
memcache_kv_events_published_by_medium_total{medium="ssd"} 0
memcache_kv_events_published_by_medium_total{medium="unknown"} 0
# HELP memcache_kv_events_dropped_total Total KV cache events dropped on queue pressure
# TYPE memcache_kv_events_dropped_total counter
memcache_kv_events_dropped_total 0
# HELP memcache_kv_events_dropped_stored_total Total KV cache stored events dropped on full queue
# TYPE memcache_kv_events_dropped_stored_total counter
memcache_kv_events_dropped_stored_total 0
# HELP memcache_kv_events_dropped_high_priority_total Total KV cache removed or cleared events dropped after hard queue limit
# TYPE memcache_kv_events_dropped_high_priority_total counter
memcache_kv_events_dropped_high_priority_total 0
# HELP memcache_kv_events_skipped_unparsed_total Total KV cache events that could not derive block_hashes from object key
# TYPE memcache_kv_events_skipped_unparsed_total counter
memcache_kv_events_skipped_unparsed_total 0
# HELP memcache_kv_events_queue_size Current KV cache event queue size
# TYPE memcache_kv_events_queue_size gauge
memcache_kv_events_queue_size 0
# HELP memcache_kv_events_queue_capacity Configured KV cache event soft queue capacity
# TYPE memcache_kv_events_queue_capacity gauge
memcache_kv_events_queue_capacity 65536
# HELP memcache_kv_events_publisher_active Whether KV event publishing is active
# TYPE memcache_kv_events_publisher_active gauge
memcache_kv_events_publisher_active 1
# HELP memcache_kv_events_last_sequence Last published KV event ZMQ sequence
# TYPE memcache_kv_events_last_sequence gauge
memcache_kv_events_last_sequence 0
# HELP memcache_metric_stale Client metric stale status (1 = stale, 0 = fresh)
# TYPE memcache_metric_stale gauge
memcache_metric_stale{rank="0"} 0
memcache_metric_stale{rank="1"} 1
# HELP memcache_ubs_io_disk_alert_active Whether the disk alarm rule is active (1 = active, 0 = inactive)
# TYPE memcache_ubs_io_disk_alert_active gauge
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="collection_failure",severity="warning"} 0
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="endurance_warning",severity="warning"} 1
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 0
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="device_health",severity="warning"} 0
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="temperature",severity="warning"} 0
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="media_errors",severity="warning"} 0
# HELP memcache_ubs_io_disk_alert_observed_percent Observed disk endurance or spare capacity (%)
# TYPE memcache_ubs_io_disk_alert_observed_percent gauge
memcache_ubs_io_disk_alert_observed_percent{rank="0",disk_path="/data/disk0",rule="endurance_warning",severity="warning"} 85
# HELP memcache_ubs_io_disk_alert_threshold_percent Threshold for the active disk alarm (%)
# TYPE memcache_ubs_io_disk_alert_threshold_percent gauge
memcache_ubs_io_disk_alert_threshold_percent{rank="0",disk_path="/data/disk0",rule="endurance_warning",severity="warning"} 80
# HELP memcache_ubs_io_disk_available_spare Remaining NVMe spare capacity in percent
# TYPE memcache_ubs_io_disk_available_spare gauge
memcache_ubs_io_disk_available_spare{rank="0",disk_path="/data/disk0"} 100
# HELP memcache_ubs_io_disk_critical_warning NVMe SMART critical warning bit mask
# TYPE memcache_ubs_io_disk_critical_warning gauge
memcache_ubs_io_disk_critical_warning{rank="0",disk_path="/data/disk0"} 0
# HELP memcache_ubs_io_disk_percentage_used Estimated percentage of rated NVMe endurance used
# TYPE memcache_ubs_io_disk_percentage_used gauge
memcache_ubs_io_disk_percentage_used{rank="0",disk_path="/data/disk0"} 85
# HELP memcache_ubs_io_disk_sample_failures Consecutive SMART sample failures (up to 255)
# TYPE memcache_ubs_io_disk_sample_failures gauge
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 0
# HELP memcache_ubs_io_disk_sample_status Current SMART sample status (1 for the named status)
# TYPE memcache_ubs_io_disk_sample_status gauge
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="ok"} 1
# HELP memcache_ubs_io_disk_spare_threshold NVMe available spare threshold in percent
# TYPE memcache_ubs_io_disk_spare_threshold gauge
memcache_ubs_io_disk_spare_threshold{rank="0",disk_path="/data/disk0"} 10
# HELP memcache_bandwidth_bytes Client bandwidth window bytes transferred
# TYPE memcache_bandwidth_bytes gauge
memcache_bandwidth_bytes{rank="0",operation="batch_put"} 65536
# HELP memcache_bandwidth_duration_ms Client bandwidth window duration in milliseconds
# TYPE memcache_bandwidth_duration_ms gauge
memcache_bandwidth_duration_ms{rank="0",operation="batch_put"} 125
# HELP memcache_bandwidth_bytes_cum_total Client bandwidth cumulative bytes transferred
# TYPE memcache_bandwidth_bytes_cum_total counter
memcache_bandwidth_bytes_cum_total{rank="0",operation="batch_put"} 262144
# HELP memcache_bandwidth_duration_ms_cum_total Client bandwidth cumulative duration in milliseconds
# TYPE memcache_bandwidth_duration_ms_cum_total counter
memcache_bandwidth_duration_ms_cum_total{rank="0",operation="batch_put"} 500
# HELP memcache_bandwidth_latency_seconds Client bandwidth operation latency in seconds
# TYPE memcache_bandwidth_latency_seconds gauge
memcache_bandwidth_latency_seconds{rank="0",operation="batch_put",quantile="Avg"} 0.125
# HELP memcache_bandwidth_bytes_per_sec Client bandwidth instantaneous bytes per second
# TYPE memcache_bandwidth_bytes_per_sec gauge
memcache_bandwidth_bytes_per_sec{rank="0",operation="batch_put"} 524288
# HELP memcache_ubs_io_disk_capacity_bytes Client UBS IO SSD total capacity in bytes
# TYPE memcache_ubs_io_disk_capacity_bytes gauge
memcache_ubs_io_disk_capacity_bytes{rank="0"} 107374182400
# HELP memcache_ubs_io_disk_used_bytes Client UBS IO SSD used bytes
# TYPE memcache_ubs_io_disk_used_bytes gauge
memcache_ubs_io_disk_used_bytes{rank="0"} 26843545600
# HELP memcache_ubs_io_mem_capacity_bytes Client UBS IO memory total capacity in bytes
# TYPE memcache_ubs_io_mem_capacity_bytes gauge
memcache_ubs_io_mem_capacity_bytes{rank="0"} 0
# HELP memcache_ubs_io_mem_used_bytes Client UBS IO memory used bytes
# TYPE memcache_ubs_io_mem_used_bytes gauge
memcache_ubs_io_mem_used_bytes{rank="0"} 0
# HELP memcache_ubs_io_disk_num Client UBS IO total disk count
# TYPE memcache_ubs_io_disk_num gauge
memcache_ubs_io_disk_num{rank="0"} 1
# HELP memcache_ubs_io_fault_disk_num Client UBS IO fault disk count
# TYPE memcache_ubs_io_fault_disk_num gauge
memcache_ubs_io_fault_disk_num{rank="0"} 0
# HELP memcache_ubs_io_disk_status Client UBS IO per-disk status (0=normal, non-zero=fault)
# TYPE memcache_ubs_io_disk_status gauge
memcache_ubs_io_disk_status{rank="0",disk_path="/data/disk0"} 0
# HELP memcache_ubs_io_disk_read_bandwidth_bytes_per_sec Client UBS IO per-disk read bandwidth
# TYPE memcache_ubs_io_disk_read_bandwidth_bytes_per_sec gauge
memcache_ubs_io_disk_read_bandwidth_bytes_per_sec{rank="0",disk_path="/data/disk0"} 1048576
# HELP memcache_ubs_io_disk_write_bandwidth_bytes_per_sec Client UBS IO per-disk write bandwidth
# TYPE memcache_ubs_io_disk_write_bandwidth_bytes_per_sec gauge
memcache_ubs_io_disk_write_bandwidth_bytes_per_sec{rank="0",disk_path="/data/disk0"} 524288
# HELP memcache_ubs_io_disk_total_bandwidth_bytes_per_sec Client UBS IO per-disk total bandwidth
# TYPE memcache_ubs_io_disk_total_bandwidth_bytes_per_sec gauge
memcache_ubs_io_disk_total_bandwidth_bytes_per_sec{rank="0",disk_path="/data/disk0"} 1572864
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| `# HELP` / `# TYPE` | 分别表示指标说明和类型。`counter` 为累计值，`gauge` 为当前值或最近一次上报的统计值。某组只有 `# HELP` 和 `# TYPE` 时，表示本次没有符合输出条件的样本 | Prometheus 文本格式 |
| 指标行 | 花括号内为标签，行末为数值。相同指标名下的不同标签组合分别统计。示例中 `memcache_get_requests_total 68` 表示共请求 68 次，其中成功 66 次、失败 1 次、未命中 1 次 | 业务调用统计 |
| 客户端上报 | `memcache_metric_stale{rank="0"} 0` 表示 rank 0 的上报未过期。rank 1 的值为 `1`，本次查询不再返回该 rank 的带宽、UBS IO 资源和逐盘指标 | `MmcClientMetricStore` |
| 磁盘状态 | 同一 `rank` 和 `disk_path` 下，`disk_status` 为 `0` 表示磁盘状态正常，`sample_status{status="ok"}` 为 `1` 表示 SMART 采样成功。告警是否生效由 `alert_active` 单独表示 | UBS IO 磁盘状态和 SMART 采样结果 |
| 磁盘告警 | 先按 `rank` 和 `disk_path` 确定磁盘，再按 `rule` 和 `severity` 关联告警、观测值及阈值。示例中 `rule="endurance_warning"` 对应的 `alert_active` 为 `1`，观测值为 85%，预警阈值为 80%。其余 5 条规则均为 `0` | UBS IO 逐盘健康摘要 |

**指标说明**

下表按输出顺序分组说明。服务端按 rank 的明细统计默认关闭。开启 `MMC_ENABLE_PER_RANK_METRICS`（`1`、`true`、`ON` 或 `on`）后，支持按 rank 统计的指标在返回结果开头额外输出有效 rank 的非零明细。例如，`memcache_get_requests_total{rank="0"} 30` 表示总请求中有 30 次归属于 rank 0，已包含在总数中。客户端上报的指标始终带 `rank` 标签，不受此开关影响。

**容量**

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_segment_capacity_bytes` | gauge | `segment` | `RestSegmentSnapshot::totalBytes` | segment 总容量（字节），`segment` 格式为 `rank-<rank>-<介质>`，如 `rank-0-hbm` |
| `memcache_segment_allocated_bytes` | gauge | `segment` | `RestSegmentSnapshot::usedBytes` | segment 已分配容量（字节） |
| `memcache_segment_fragmentation_bytes` | gauge | `segment` | `RestSegmentSnapshot::fragmentationBytes` | segment 内部碎片（切块总量减活跃 blob 逻辑请求字节之和，含对齐与 max 模式放大） |
| `memcache_total_capacity_bytes` | gauge | `medium`=`hbm`\|`dram`\|`ssd` | `RestUsageSnapshot::totalBytes` | 按介质汇总的总容量（字节）。`hbm` 和 `dram` 始终输出。`ssd` 汇总未过期的客户端上报，仅在总容量或已用容量非零时输出 |
| `memcache_allocated_bytes` | gauge | `medium`=`hbm`\|`dram`\|`ssd` | `RestUsageSnapshot::usedBytes` | 按介质汇总的已分配容量（字节），输出条件同 `memcache_total_capacity_bytes` |

**业务调用**

`<op>` 为操作名。同一操作分别统计请求、成功和失败次数，部分操作还统计未命中次数。

| 操作 | `<op>` 取值 | 是否输出 `not_found_total` |
|---|---|---|
| 分配 | `alloc`、`batch_alloc` | 否 |
| 读取、删除 | `get`、`batch_get`、`remove`、`batch_remove` | 是 |
| 状态更新、查询 | `update_state`、`batch_update_state`、`query`、`batch_query` | 是 |
| 判断 key 是否存在 | `exist_key`、`batch_exist_key` | 是 |
| 全量删除、获取所有 key、挂载和卸载 | `remove_all`、`get_all_keys`、`mount`、`unmount` | 否 |

Batch 接口按调用次数统计，子项同时计入对应的单项指标。按子项结果汇总时，只要有一项返回 `MMC_OK` 和 `MMC_UNMATCHED_KEY` 以外的错误，整批就计为失败。其余情况计为成功，包括全部未命中。例如，一次 `BatchGet` 返回 2 个成功和 1 个未命中，`memcache_batch_get_requests_total` 和 `memcache_batch_get_successes_total` 各增加 1，`memcache_get_requests_total` 增加 3，`memcache_get_successes_total` 增加 2，`memcache_get_not_found_total` 增加 1。

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_<op>_requests_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::<op>RequestCount` | 接口调用总次数，单项指标包含批量调用中对应的子项 |
| `memcache_<op>_successes_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::<op>SuccessCount` | 成功次数。单项返回 `MMC_OK` 时计入 |
| `memcache_<op>_failures_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::<op>FailureCount` | 失败次数，包含 `MMC_DUPLICATED_OBJECT` 等错误，不含 `MMC_UNMATCHED_KEY` |
| `memcache_<op>_not_found_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::<op>NotFoundCount` | 未命中次数。`MMC_UNMATCHED_KEY` 计入单项未命中，按子项汇总时不增加整批未命中次数 |
| `memcache_local_first_fallback_total` | counter | — | `MmcMetaMetricSnapshot::localFirstFallbackCount` | 本地优先分配失败后改用随机分配重试的次数，重试成功或失败均计入 |

**驱逐、刷盘、命中和回温**

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_evict_operations_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::evictCount` | 驱逐操作总数 |
| `memcache_evict_running` | gauge | — | `MmcMetaManager::evictCheck_` | 是否正在执行淘汰（GC）（1=是，0=否） |
| `memcache_flush_blobs_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::asyncFlushBlobAdded` | 异步 flush 写入 SSD 的 blob 总数 |
| `memcache_flush_bytes_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::asyncFlushBlobBytes` | 异步 flush 写入 SSD 的字节总数 |
| `memcache_get_hits_dram_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::getHitDramCount` | Get 直接命中可读块（HBM/DRAM）返回的 key 数，不触发回温 |
| `memcache_get_hits_ssd_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::getHitSsdCount` | Get 命中 SSD 后成功取得直读租约或成功回温的 key 数 |
| `memcache_query_hit_keys_total` | counter | — | `MmcMetaMetricSnapshot::queryHitKeysCount` | `Query` 和 `BatchQuery` 成功返回有效结果的 key 总数，一次 `BatchQuery` 可命中多个 key |
| `memcache_rewarm_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::rewarmCount` | SSD→DRAM 回温操作总数 |
| `memcache_rewarm_failed_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::rewarmFailCount` | 失败的回温操作数 |
| `memcache_rewarm_bytes_total` | counter | 可选 `rank` | `MmcMetaMetricSnapshot::rewarmBytesCount` | 累计回温字节数 |
| `memcache_rewarm_bytes_current` | gauge | 可选 `rank` | `MmcMetaMetricSnapshot::rewarmBytesCurrent` | 回温数据当前占用的字节数，释放时扣减 |
| `memcache_stored_keys` | gauge | — | `MmcMetaMetricSnapshot::keyCount` | 当前已存储 key 数 |

**KV 事件**

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_kv_events_published_total` | counter | — | `KvEventStats::publishedEvents` | 已发布 KV 事件总数 |
| `memcache_kv_events_published_by_type_total` | counter | `type`=`stored`\|`removed`\|`cleared` | `KvEventStats::publishedStoredEvents` 等 | 分别统计写入、删除和清空事件的发布数 |
| `memcache_kv_events_published_by_medium_total` | counter | `medium`=`hbm`\|`dram`\|`ssd`\|`unknown` | `KvEventStats::publishedHbmEvents` 等 | 按介质统计发布数。未携带介质的事件不计入分组，无法识别的非空介质计入 `unknown` |
| `memcache_kv_events_dropped_total` | counter | — | `KvEventStats::droppedEvents` | 因队列压力或发送失败而丢弃的事件总数 |
| `memcache_kv_events_dropped_stored_total` | counter | — | `KvEventStats::droppedStoredEvents` | 丢弃的 `stored` 类型事件数 |
| `memcache_kv_events_dropped_high_priority_total` | counter | — | `KvEventStats::droppedHighPriorityEvents` | 丢弃的高优先级（`removed`、`cleared`）事件数 |
| `memcache_kv_events_skipped_unparsed_total` | counter | — | `KvEventStats::skippedUnparsedKeys` | 无法从对象 key 解析出 `block_hashes` 的次数，事件仍可发布 |
| `memcache_kv_events_queue_size` | gauge | — | `KvEventStats::queueSize` | 当前队列事件数 |
| `memcache_kv_events_queue_capacity` | gauge | — | `KvEventStats::queueCapacity` | 队列软容量上限。达到上限后丢弃新入队的 `stored` 事件，高优先级事件仍可入队，队列长度可超过该值 |
| `memcache_kv_events_publisher_active` | gauge | — | `KvEventStats::publisherActive` | 发布功能是否已激活（1=是，0=否） |
| `memcache_kv_events_last_sequence` | gauge | — | `KvEventStats::lastSequence` | 最近一次尝试发送的 ZMQ 事件批次序列号，尚未发送时为 0 |

**客户端上报状态**

客户端每 30 秒上报一次。Meta 按 rank 记录最近一次收到上报的时间。尚未收到上报或记录已移除时，该 rank 没有客户端指标。所有上报均过期时，客户端指标中只保留 `memcache_metric_stale`。

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_metric_stale` | gauge | `rank` | `RankMetricView::stale` | 距最近一次上报超过 90 秒时为 1，否则为 0。仅上报未过期的 rank 输出下列客户端指标 |

**磁盘健康和告警**

`disk_path` 为该 rank 的配置盘路径。以下指标均以 `memcache_ubs_io_disk_` 为前缀。`status` 表示 SMART 采样状态，`rule` 表示告警规则，`severity` 表示该规则的告警级别。

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_ubs_io_disk_alert_active` | gauge | `rank`,`disk_path`,`rule`,`severity` | `alarmFlags`、`criticalWarning` | 该规则当前是否生效（1=生效，0=未生效）。同一块盘可同时触发多条规则 |
| `memcache_ubs_io_disk_alert_observed_percent` | gauge | `rank`,`disk_path`,`rule`,`severity` | `percentageUsed`、`availableSpare` | 已触发告警的观测值。寿命告警取已消耗寿命百分比，备用空间不足取剩余备用空间百分比 |
| `memcache_ubs_io_disk_alert_threshold_percent` | gauge | `rank`,`disk_path`,`rule`,`severity` | 寿命阈值或 `spareThreshold` | 与观测值对应的阈值（%），按相同的 `rank`、`disk_path`、`rule` 和 `severity` 配对 |
| `memcache_ubs_io_disk_available_spare` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::availableSpare` | 剩余可用备用空间（%） |
| `memcache_ubs_io_disk_critical_warning` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::criticalWarning` | NVMe SMART 的 Critical Warning 原始值，以十进制输出，可同时置多个位 |
| `memcache_ubs_io_disk_percentage_used` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::percentageUsed` | 设备估算的额定寿命消耗百分比，可超过 100。示例中寿命已消耗 85%，该 rank 的 SSD 容量使用率为 25%（25 GiB / 100 GiB） |
| `memcache_ubs_io_disk_sample_failures` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::consecutiveFailures` | 连续采集失败次数，超过 255 时显示 255 |
| `memcache_ubs_io_disk_sample_status` | gauge | `rank`,`disk_path`,`status` | `UbsioDiskHealthInfo::sampleStatus` | 只输出当前状态对应的一行，值固定为 1。例如采样成功的内部状态码为 0，输出 `status="ok"`，指标值为 1 |
| `memcache_ubs_io_disk_spare_threshold` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::spareThreshold` | 设备报告的可用备用空间阈值（%） |

**磁盘采样状态**

UBS IO 正常采样间隔为 5 分钟。连续采集失败次数按 SMART 采样次数统计，多次查询 `/metrics` 不会增加该值。`memcache_metric_stale` 判断客户端上报是否过期，`memcache_ubs_io_disk_sample_status` 表示单盘最近一次 SMART 采样结果。客户端仍在上报时，单盘也可能处于 `stale` 状态。

| `status` | 含义 | 输出内容 |
|---|---|---|
| `initializing` | 正在初始化，尚无采样结果 | 采样状态、连续采集失败次数 |
| `unsupported` | 当前设备或路径不支持 SMART 采集 | 采样状态、连续采集失败次数 |
| `permission_denied` | 首次采样时所有控制器均拒绝访问，SMART 轮询已停止 | 逐盘输出采样状态和固定为 1 的失败次数，不输出 SMART 读数或告警规则 |
| `unavailable` | 采集失败，尚无成功读数，仍在重试 | 采样状态、连续采集失败次数。采集失败告警生效时另输出 `collection_failure` |
| `ok` | 最近一次采样成功 | 采样状态、连续采集失败次数、4 项 SMART 读数和 6 条告警规则的状态 |
| `stale` | 本次采集失败，有历史成功读数 | 保留最近一次成功的 4 项读数及相应告警，更新连续采集失败次数和采集失败告警 |
| 无健康摘要 | 未提供快照或未匹配到配置盘路径 | 省略该盘全部 SMART 指标，不输出 `status="absent"`。仍可查询该盘状态和读写带宽 |

4 项 SMART 读数为 `percentage_used`、`available_spare`、`spare_threshold` 和 `critical_warning`。`alert_active` 为 `0` 表示该规则未生效，缺少该行表示本次没有该规则的状态。

**SMART 采样权限不足**

当所有配置路径均通过复核，且首轮读取所有 NVMe 控制器均返回 `-EACCES`（-13）或 `-EPERM`（-1）时，UBS IO 停止轮询。客户端继续上报每块盘的权限状态，直到承载 UBS IO 的进程重启。磁盘状态、容量和带宽仍可查询。例如：

```text
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="permission_denied"} 1
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 1
```

权限不足时无需等待 3 次失败。请直接监控 `memcache_ubs_io_disk_sample_status{status="permission_denied"} == 1`，此时不会触发 `collection_failure`。若仅部分盘被拒绝、路径发生变化、设备节点缺失、发生 I/O 错误或超时，或在后续轮次才失去权限，仍按原有机制重试。

该状态使用现有健康摘要的状态码 6，报文长度不变。旧版 MetaService 会忽略该值。滚动升级时先升级 MetaService，再升级运行新版 UBS IO 的 LocalService。排查与恢复步骤见 [MemCache Client 性能指标看板](user_guide/monitoring/MemCache%20Client%20性能指标看板.md#smart-采样权限不足)。

**磁盘告警规则**

| `rule` | `severity` | 生效和恢复条件 | 观测值 / 阈值（%） |
|---|---|---|---|
| `collection_failure` | `warning` | 连续采集失败达到 3 次时生效，采集成功后清零并解除 | — |
| `endurance_warning` | `warning` | 连续 2 次成功采样的已消耗寿命均达到 80% 且低于 100% 时生效。低于 80% 或升级为严重告警时解除 | 已消耗寿命 / 80 |
| `endurance_critical` | `critical` | 已消耗寿命达到 100% 时立即生效，低于 100% 时解除 | 已消耗寿命 / 100 |
| `device_health` | `warning` | 剩余备用空间低于设备阈值，或 `critical_warning` 的 bit 0、2、3、4、5 任一置位时生效。所有条件消失后解除 | 仅备用空间不足时输出剩余备用空间 / 设备阈值 |
| `temperature` | `warning` | `critical_warning` 的 bit 1 置位时生效，清零时解除 | — |
| `media_errors` | `warning` | 介质错误累计数增加时生效，连续 2 次成功采样未增加时解除。首次采样或计数回退时重新建立基准 | — |

仅在寿命告警或备用空间不足生效时，成对输出 `alert_observed_percent` 和 `alert_threshold_percent`。例如，剩余备用空间为 8%，设备阈值为 10% 时，`device_health` 对应的观测值为 `8`，阈值为 `10`。

| `critical_warning` 位 | 十进制位值 | 含义 | 对应规则 |
|---|---|---|---|
| bit 0 | `1` | 可用备用空间低于阈值 | `device_health` |
| bit 1 | `2` | 温度异常 | `temperature` |
| bit 2 | `4` | 设备可靠性下降 | `device_health` |
| bit 3 | `8` | 介质进入只读状态 | `device_health` |
| bit 4 | `16` | 易失性存储器备份装置故障 | `device_health` |
| bit 5 | `32` | 持久内存区域只读或不可靠 | `device_health` |

例如，`critical_warning` 为 `6` 表示 bit 1 和 bit 2 同时置位，`temperature` 和 `device_health` 均生效。若剩余备用空间正常，此时两条规则均不输出百分比观测值和阈值。设备序列号、采样时间和介质错误增量可在对应进程通过 `bioServer show diskalarm` 查看。

首次成功采样前连续采集失败 3 次时，该盘的 SMART 指标如下（省略 `# HELP` 和 `# TYPE` 行）。

```text
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="collection_failure",severity="warning"} 1
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 3
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="unavailable"} 1
```

若已有成功读数，连续采集失败 3 次时 `status` 为 `stale`。此时 `collection_failure` 同样生效，仍可看到此前的寿命读数及告警。例如，最近一次成功采样时已消耗寿命为 100%，寿命严重告警与采集失败告警同时生效，返回结果如下（节选）。

```text
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="collection_failure",severity="warning"} 1
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 1
memcache_ubs_io_disk_alert_observed_percent{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 100
memcache_ubs_io_disk_alert_threshold_percent{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 100
memcache_ubs_io_disk_percentage_used{rank="0",disk_path="/data/disk0"} 100
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 3
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="stale"} 1
```

**客户端带宽和时延**

`operation` 取 `batch_put`、`batch_get` 或 `batch_exist`。每次成功上报后清空窗口字节数、耗时和调用次数，上报失败时这些统计量累计到下次上报。累计字节数为 0 时，省略该操作的 `memcache_bandwidth_bytes`、`memcache_bandwidth_bytes_cum_total` 和 `memcache_bandwidth_bytes_per_sec` 样本。`batch_exist` 只统计耗时和时延。

示例中 `batch_put` 在本次窗口内传输 65536 字节，累计耗时 125 ms，带宽为 `65536 / 0.125 = 524288` B/s。

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_bandwidth_bytes` | gauge | `rank`,`operation`=`batch_put`\|`batch_get` | `BandwidthMetricData::totalBytes` | 窗口内成功传输的字节数 |
| `memcache_bandwidth_duration_ms` | gauge | `rank`,`operation`=`batch_put`\|`batch_get`\|`batch_exist` | `BandwidthMetricData::totalDurationMs` | 窗口内各次调用的耗时之和（毫秒），不足 1 毫秒的部分舍去 |
| `memcache_bandwidth_bytes_cum_total` | counter | `rank`,`operation`=`batch_put`\|`batch_get` | `BandwidthMetricData::cumTotalBytes` | 累计传输字节数（自启动起累计） |
| `memcache_bandwidth_duration_ms_cum_total` | counter | `rank`,`operation`=`batch_put`\|`batch_get`\|`batch_exist` | `BandwidthMetricData::cumTotalDurationMs` | 自启动起各次调用的累计耗时（毫秒） |
| `memcache_bandwidth_latency_seconds` | gauge | `rank`,`operation`=`batch_put`\|`batch_get`\|`batch_exist`,`quantile`=`P50`\|`P90`\|`P99`\|`Avg` | `BandwidthMetricData::latencyP50`/`P90`/`P99`/`Avg` | 调用时延（秒）。`P50`、`P90`、`P99` 为本次采集的第 50、90、99 百分位，`Avg` 为窗口内平均耗时 |
| `memcache_bandwidth_bytes_per_sec` | gauge | `rank`,`operation`=`batch_put`\|`batch_get` | `BandwidthMetricData::bytesPerSec` | 窗口内成功传输的字节数除以累计调用耗时（秒），单位为 B/s。累计耗时为 0 时取 0 |

**UBS IO 资源和单盘带宽**

资源容量和使用量按 rank 汇总，单位为字节。UBS IO 未就绪或资源查询失败时，6 项汇总指标均为 0，没有逐盘样本。每个 rank 最多上报 16 块盘。单盘带宽采集无效时也可能返回 0，接口不单独输出 `bandwidthValid`。

| 指标 | 类型 | 标签 | 数据来源 | 含义 |
|---|---|---|---|---|
| `memcache_ubs_io_disk_capacity_bytes` | gauge | `rank` | `UbsIoMetricData::diskCap` | SSD 总容量 |
| `memcache_ubs_io_disk_used_bytes` | gauge | `rank` | `UbsIoMetricData::diskUsed` | SSD 已用容量 |
| `memcache_ubs_io_mem_capacity_bytes` | gauge | `rank` | `UbsIoMetricData::memCap` | 内存总容量 |
| `memcache_ubs_io_mem_used_bytes` | gauge | `rank` | `UbsIoMetricData::memUsed` | 内存已用容量 |
| `memcache_ubs_io_disk_num` | gauge | `rank` | `UbsIoMetricData::diskNum` | 磁盘总数 |
| `memcache_ubs_io_fault_disk_num` | gauge | `rank` | `UbsIoMetricData::faultDiskNum` | 单盘状态非零的磁盘数，SMART 告警不会直接计入故障磁盘数 |
| `memcache_ubs_io_disk_status` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::status` | UBS IO 返回的单盘状态（0=正常，1=故障），非零状态计入故障磁盘数 |
| `memcache_ubs_io_disk_read_bandwidth_bytes_per_sec` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::readBandwidth` | 单盘读带宽（B/s） |
| `memcache_ubs_io_disk_write_bandwidth_bytes_per_sec` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::writeBandwidth` | 单盘写带宽（B/s） |
| `memcache_ubs_io_disk_total_bandwidth_bytes_per_sec` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::totalBandwidth` | 单盘读、写带宽之和（B/s） |

### 错误示例

获取 segment 信息或 key 数量等操作失败时，接口仍返回 `HTTP 200`，响应体为 JSON。客户端未上报或单盘 SMART 采集失败时，接口仍可正常返回其他指标。

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "Internal server error",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 生成监控指标失败时返回 `Internal server error` | 全局错误返回格式规则 |
| `timestamp` | 错误响应生成时的 Unix 时间戳（秒），示例中的 `0` 为占位值 | 全局错误返回格式规则 |

## 6 `GET /metrics/summary`

### 作用

返回固定字段顺序的单行文本摘要。属于统计汇总接口，当前无法提供的字段允许按降级策略返回占位值。

返回格式为单行文本，使用空格分隔的 `key=value` 片段组成；字段顺序固定，不换行，不做 JSON 包装。

### curl

```bash
curl "http://127.0.0.1:8000/metrics/summary"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
keys=2 evict=0 rewarm=0 rewarm_fail=0 rewarm_bytes_total=0 rewarm_bytes_current=0 flush_blobs=0 flush_bytes=0 get_hit_dram=0 get_hit_ssd=0 query_hit_keys=0 hbm_used=360KiB/5.0GiB (0.01%) dram_used=0B/5.0GiB (0.00%) ssd_used=0B/0B alloc_req=68 alloc_success=68 alloc_fail=0 batch_alloc_req=0 batch_alloc_success=0 batch_alloc_fail=0 get_req=68 get_success=68 get_fail=0 get_not_found=0 batch_get_req=0 batch_get_success=0 batch_get_fail=0 batch_get_not_found=0 remove_req=0 remove_success=0 remove_fail=0 remove_not_found=0 batch_remove_req=0 batch_remove_success=0 batch_remove_fail=0 batch_remove_not_found=0 remove_all_req=0 remove_all_success=0 remove_all_fail=0 update_state_req=0 update_state_success=0 update_state_fail=0 update_state_not_found=0 batch_update_state_req=0 batch_update_state_success=0 batch_update_state_fail=0 batch_update_state_not_found=0 query_req=12 query_success=11 query_fail=0 query_not_found=1 batch_query_req=3 batch_query_success=3 batch_query_fail=0 batch_query_not_found=1 get_all_keys_req=4 get_all_keys_success=4 get_all_keys_fail=0 exist_key_req=0 exist_key_success=0 exist_key_fail=0 exist_key_not_found=0 batch_exist_key_req=0 batch_exist_key_success=0 batch_exist_key_fail=0 batch_exist_key_not_found=0 mount_req=0 mount_success=0 mount_fail=0 unmount_req=0 unmount_success=0 unmount_fail=0
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| 单行文本 | 成功时必须为单行，不能换行拆分 | 接口成功返回约定 |
| 格式 | 以空格分隔的 `key=value` 串，字段顺序固定 | 统计摘要接口契约 |
| 成功示例字段 | 成功示例应包含当前约定的全部字段 | 统计摘要接口契约 |
| 字段顺序固定 | 依次为 `keys`、`evict`、`rewarm`、`rewarm_fail`、`rewarm_bytes_total`、`rewarm_bytes_current`、`flush_blobs`、`flush_bytes`、`get_hit_dram`、`get_hit_ssd`、`query_hit_keys`、`hbm_used`、`dram_used`、`ssd_used`、`alloc_req`、`alloc_success`、`alloc_fail`、`batch_alloc_req`、`batch_alloc_success`、`batch_alloc_fail`、`get_req`、`get_success`、`get_fail`、`get_not_found`、`batch_get_req`、`batch_get_success`、`batch_get_fail`、`batch_get_not_found`、`remove_req`、`remove_success`、`remove_fail`、`remove_not_found`、`batch_remove_req`、`batch_remove_success`、`batch_remove_fail`、`batch_remove_not_found`、`remove_all_req`、`remove_all_success`、`remove_all_fail`、`update_state_req`、`update_state_success`、`update_state_fail`、`update_state_not_found`、`batch_update_state_req`、`batch_update_state_success`、`batch_update_state_fail`、`batch_update_state_not_found`、`query_req`、`query_success`、`query_fail`、`query_not_found`、`batch_query_req`、`batch_query_success`、`batch_query_fail`、`batch_query_not_found`、`get_all_keys_req`、`get_all_keys_success`、`get_all_keys_fail`、`exist_key_req`、`exist_key_success`、`exist_key_fail`、`exist_key_not_found`、`batch_exist_key_req`、`batch_exist_key_success`、`batch_exist_key_fail`、`batch_exist_key_not_found`、`mount_req`、`mount_success`、`mount_fail`、`unmount_req`、`unmount_success`、`unmount_fail` | 统计摘要接口契约 |
| 容量字段 | `hbm_used` / `dram_used` / `ssd_used` 格式为 `used/total (xx.xx%)`：`used`/`total` 为人类可读容量（`B`/`KiB`/`MiB`/`GiB`/`TiB`/`PiB`/`EiB`，1024 进制，数值 <10 保留 1 位小数，否则取整），`(xx.xx%)` 为使用率（2 位小数）；`total` 为 0（未配置 SSD）时只输出 `0B/0B`，不带百分比；需要精确字节请使用 `/metrics` 的 `memcache_total_capacity_bytes` / `memcache_allocated_bytes` | 统计摘要接口契约 |
| per-rank 字段 | 开启 `MmcMetaMetricManager::IsPerRankEnabled()` 时，在上述固定字段后以 `<base>_by_rank_<rank>=<val>` 形式追加 per-rank 字段（每个 rank 一项），覆盖驱逐/回温/flush/命中：`evict_by_rank`、`get_hit_dram_by_rank`、`get_hit_ssd_by_rank`、`rewarm_by_rank`、`rewarm_fail_by_rank`、`rewarm_bytes_by_rank`、`rewarm_bytes_current_by_rank`、`flush_blobs_by_rank`、`flush_bytes_by_rank`| per-rank 统计契约 |
| 结果口径 | `*_success` 表示 `MMC_OK`；`*_fail` 表示真实错误（包括 `MMC_DUPLICATED_OBJECT`）；`*_not_found` 表示 `MMC_UNMATCHED_KEY`，不计入 fail；Batch 字段为接口调用级统计，Batch 子项同时累计到对应非 Batch 字段；Batch 调用级统计中真实错误优先，只有无真实错误且存在子项 `MMC_UNMATCHED_KEY` 时才增加 Batch `*_not_found` | 统计摘要接口契约 |
| 占位值策略 | 当前无法提供真实值的字段仍保留在成功体中，可使用 `0`、`0B/0B` 或空值占位 | 降级规则 |

**字段说明**

下表按输出顺序逐字段说明。

| 字段 | 格式 | 数据来源 | 含义 |
|---|---|---|---|
| `keys` | uint | `MmcMetaMetricSnapshot::keyCount` | 当前已存储 key 数量 |
| `evict` | uint | `MmcMetaMetricSnapshot::evictCount` | 驱逐操作总数 |
| `rewarm` | uint | `MmcMetaMetricSnapshot::rewarmCount` | SSD→DRAM 回温操作总数 |
| `rewarm_fail` | uint | `MmcMetaMetricSnapshot::rewarmFailCount` | 失败的回温操作数 |
| `rewarm_bytes_total` | uint (bytes) | `MmcMetaMetricSnapshot::rewarmBytesCount` | 累计回温字节数 |
| `rewarm_bytes_current` | uint (bytes) | `MmcMetaMetricSnapshot::rewarmBytesCurrent` | 当前在途回温字节数 |
| `flush_blobs` | uint | `MmcMetaMetricSnapshot::asyncFlushBlobAdded` | 异步 flush 写入 SSD 的 blob 总数 |
| `flush_bytes` | uint (bytes) | `MmcMetaMetricSnapshot::asyncFlushBlobBytes` | 异步 flush 写入 SSD 的字节总数 |
| `get_hit_dram` | uint | `MmcMetaMetricSnapshot::getHitDramCount` | Get 直接命中可读块（HBM/DRAM）返回的 key 数，不触发回温 |
| `get_hit_ssd` | uint | `MmcMetaMetricSnapshot::getHitSsdCount` | Get 命中 SSD 后成功取得直读租约或成功回温的 key 数 |
| `query_hit_keys` | uint | `MmcMetaMetricSnapshot::queryHitKeysCount` | Query/BatchQuery 成功返回有效查询结果的 key 数 |
| `hbm_used` | `used/total (xx.xx%)`（人类可读，如 `360KiB/5.0GiB (0.01%)`） | `RestUsageSnapshot`(hbm) | HBM 已用/总容量及使用率 |
| `dram_used` | `used/total (xx.xx%)`（人类可读，如 `26GiB/4.1TiB (0.62%)`） | `RestUsageSnapshot`(dram) | DRAM 已用/总容量及使用率 |
| `ssd_used` | `used/total (xx.xx%)`（人类可读，如 `0B/0B`） | `RestUsageSnapshot`(ssd) | SSD 已用/总容量及使用率；未配置 SSD 时为 `0B/0B`（无百分比） |
| `<op>_req` | uint | `MmcMetaMetricSnapshot::<op>RequestCount` | `<op>` 接口调用总次数 |
| `<op>_success` | uint | `MmcMetaMetricSnapshot::<op>SuccessCount` | `<op>` 成功次数（`MMC_OK`） |
| `<op>_fail` | uint | `MmcMetaMetricSnapshot::<op>FailureCount` | `<op>` 失败次数（真实错误，含 `MMC_DUPLICATED_OBJECT`） |
| `<op>_not_found` | uint | `MmcMetaMetricSnapshot::<op>NotFoundCount` | `<op>` 未命中次数（`MMC_UNMATCHED_KEY`），不计入 fail |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 7 `GET /metrics/ptracer`

### 作用

导出当前 ptracer 原始文本输出。

### curl

```bash
curl "http://127.0.0.1:8000/metrics/ptracer"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
TIME                   NAME                                    BEGIN          GOOD_END       BAD_END        ON_FLY         P50(us)        P99(us)        P999(us)       AVG(us)        MAX(us)
2026-01-05 14:57:03    TP_MMC_META_PUT                         8              8              0              0              31.880         110.250        131.870        59.379         131.870
2026-01-05 14:57:03    TP_MMC_META_GET                         8              8              0              0              14.820         55.000         62.020         31.398         62.020
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| ptracer 文本 | 成功时保持当前 ptracer 文本输出格式 | 接口成功返回约定 |
| alloc/free 打点 | 如新增 alloc/free 打点，也通过该接口暴露 | ptracer 输出范围 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 8 `GET /role`

### 作用

返回当前角色文本。

### curl

```bash
curl "http://127.0.0.1:8000/role"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
leader
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| `leader` / `standby` / `unknown` | 当前角色文本 | HA 状态映射结果 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 9 `GET /ha_status`

### 作用

返回当前 HA 状态文本。无法稳定映射时返回 `unknown`。

### curl

```bash
curl "http://127.0.0.1:8000/ha_status"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
serving
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| `starting` / `standby` / `serving` / `unknown` | 当前 HA 状态文本 | HA 状态快照 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 10 `GET /leader`

### 作用

返回 leader 是否存在及其地址和视图版本。响应中不包含 `role` 字段；当前无法提供稳定值的字段允许返回默认值。

### curl

```bash
curl "http://127.0.0.1:8000/leader"
```

### 请求参数

无

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "present": true,
  "leader_address": "unknown",
  "view_version": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `present` | 当前是否能确认 leader 存在 | HA 状态快照 |
| `leader_address` | leader 地址；无稳定来源时固定 `unknown` | HA 状态快照 |
| `view_version` | 视图版本；无稳定来源时固定 `0` | HA 状态快照 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 11 `GET /query_key?key=...`

### 作用

查询单个 key 的元数据信息，包括对象大小、访问属性和 blob 分布信息。

### curl

```bash
curl "http://127.0.0.1:8000/query_key?key=key_a"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `key` | String | 是 | 要查询的键名 |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "key": "key_a",
  "size": 100,
  "prot": 0,
  "numBlobs": 2,
  "valid": true,
  "blobs": [
    {
      "rank": 0,
      "medium": "HBM",
      "gva": 0,
      "state": 0,
      "leaseTimeoutTtlMs": 0
    },
    {
      "rank": 1,
      "medium": "DRAM",
      "gva": 0,
      "state": 0,
      "leaseTimeoutTtlMs": 0
    }
  ]
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `key` | 当前查询的 key | HTTP 接口返回字段 |
| `size` | 对象总大小 | `MemObjQueryInfo::size_` |
| `prot` | 已废弃字段，恒为 0 | `MemObjQueryInfo::prot_` |
| `numBlobs` | 当前对象对应的 blob 数量 | `MemObjQueryInfo::numBlobs_` |
| `valid` | 当前 key 是否有效 | `MemObjQueryInfo::valid_` |
| `blobs` | blob 描述信息列表 | `MemObjQueryInfo::blobs_` |
| `blobs[].rank` | blob 所在 rank | `MmcMemBlobDesc::rank_` |
| `blobs[].medium` | blob 所在介质类型字符串 | `MmcMemBlobDesc::mediaType_` |
| `blobs[].gva` | blob 的全局虚拟地址 | `MmcMemBlobDesc::gva_` |
| `blobs[].state` | blob 在 meta 侧的状态 | `MmcMemBlobDesc::state_` |
| `blobs[].leaseTimeoutTtlMs` | 剩余读租约 TTL，单位毫秒 | `MmcMemBlobDesc::leaseTimeoutTtlMs_` |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 12 `GET /batch_query_keys?keys=...`

### 作用

批量查询多个 key 的元数据信息；单个 key 的字段定义与 `/query_key` 保持一致。

### curl

```bash
curl "http://127.0.0.1:8000/batch_query_keys?keys=key_a,key_b"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `keys` | String | 是 | 逗号分隔的 key 列表 |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "success": true,
  "data": [
    {
      "key": "key_a",
      "size": 100,
      "prot": 0,
      "numBlobs": 1,
      "valid": true,
      "blobs": [
        {
          "rank": 0,
          "medium": "HBM",
          "gva": 0,
          "state": 0,
          "leaseTimeoutTtlMs": 0
        }
      ]
    },
    {
      "key": "key_b",
      "size": 0,
      "prot": 0,
      "numBlobs": 0,
      "valid": false,
      "blobs": []
    }
  ]
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 接口级调用是否成功；成功示例中为 `true` | 成功体契约 |
| `data` | 按请求顺序返回的查询结果数组 | 成功体契约 |
| `data[].key` | 当前结果对应的 key | 与 `/query_key` 保持一致 |
| `data[].size` | 对象总大小 | 与 `/query_key` 保持一致 |
| `data[].prot` | 已废弃字段，恒为 0 | 与 `/query_key` 保持一致 |
| `data[].numBlobs` | 当前对象对应的 blob 数量 | 与 `/query_key` 保持一致 |
| `data[].valid` | 当前 key 是否有效 | 与 `/query_key` 保持一致 |
| `data[].blobs` | blob 描述信息列表 | 与 `/query_key` 保持一致 |
| `data[].blobs[].rank` | blob 所在 rank | 与 `/query_key` 保持一致 |
| `data[].blobs[].medium` | blob 所在介质类型字符串 | 与 `/query_key` 保持一致 |
| `data[].blobs[].gva` | blob 的全局虚拟地址 | 与 `/query_key` 保持一致 |
| `data[].blobs[].state` | blob 在 meta 侧的状态 | 与 `/query_key` 保持一致 |
| `data[].blobs[].leaseTimeoutTtlMs` | 剩余读租约 TTL，单位毫秒 | 与 `/query_key` 保持一致 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 接口级请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 13 `DELETE /key?key=...`

### 作用

删除 MetaService 中指定业务 KV Cache key 的元数据，并按 `flags` 释放或降级关联数据。

- **异步释放**：默认删除同步摘除索引，底层内存与已登记 SSD 副本后台异步释放（有活跃租约时等待释放或超时）。
- **SSD 边界**：`aggregated` 仅异步尽力删已登记 SSD 副本（刷盘在途未登记不触发，失败仅告警）；`separated` 不删 UBS IO。
- **客户端缓存**：通过 REST 删除不会主动通知各客户端清理进程内本地 GVA 追踪缓存。

### curl

```bash
# 默认删除：同步清索引，内存与已登记 SSD 副本异步释放
curl -X DELETE "http://127.0.0.1:8000/key?key=demo_key"

# 懒删除：key 只做 Demote，等待自然淘汰
curl -X DELETE "http://127.0.0.1:8000/key?key=demo_key&flags=1"

# 保留 SSD 副本：仅释放内存层 blob，key 降级为 SSD-only
curl -X DELETE "http://127.0.0.1:8000/key?key=demo_key&flags=2"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `key` | String | 是 | 要删除的业务 KV Cache key |
| `flags` | UInt32 | 否 | 删除标志位，缺省为 `0`；`1` 为懒删除（`MMC_REMOVE_FLAG_LAZY`），`2` 为立即删除时保留 SSD 副本（`MMC_REMOVE_FLAG_KEEP_SSD`），未知位返回错误；`KEEP_SSD` 仅作用于立即删除、不改变自然淘汰逻辑，因此两者同时置位时，位于内存层的 key 等同于单独使用 `LAZY`（按普通懒删除与默认淘汰逻辑处理），仅在 key 仅有 SSD 副本等退化为立即删除的场景下保留 SSD 副本并返回成功；分片 LRU（`lruType=sharded_lru`）下懒删除 key 仍优先淘汰，但只在同一分片内按首次懒删除顺序淘汰，跨分片及按候选列表处理的路径不保证严格 FIFO |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "success": true,
  "message": "key deleted"
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；成功场景固定为 `true` | 接口成功返回约定 |
| `message` | 成功提示信息 | 接口成功返回约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 14 `DELETE /all_keys`

### 作用

清空 MetaService 当前管理的全部业务 KV Cache key 元数据，并异步释放关联数据。

- **不支持 `flags`**：无懒删除或保留 SSD 选项，直接清除索引内全部 key（含已标记懒删除的 key）。
- **异步释放**：返回 `success: true` 仅表示索引已清且后台任务已提交；有活跃租约时会等待释放或超时。
- **SSD 边界**：`aggregated` 仅异步尽力删已登记 SSD 副本（刷盘在途未登记不触发，失败仅告警）；`separated` 不删 UBS IO。
- **并发与缓存**：`lruType=sharded_lru` 下逐分片加锁清空（非全局原子）；不会通知各客户端清理本地 GVA 追踪缓存。

### curl

```bash
curl -X DELETE "http://127.0.0.1:8000/all_keys"
```

### 请求参数

无

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "success": true,
  "message": "all keys deleted"
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；成功场景固定为 `true` | 接口成功返回约定 |
| `message` | 成功提示信息 | 接口成功返回约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 15 `GET /get_all_keys`

### 作用

列出全部对象 key 列表。

### curl

```bash
curl "http://127.0.0.1:8000/get_all_keys"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
key_1
key_2
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| 每行一个 key | 返回 key 列表；逐行拼接，末尾可带换行；列表为空时 body 也可为空 | 接口成功返回约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 16 `GET /get_all_segments`

### 作用

列出全部 `segment_id`。当前版本逐行返回文本，不返回 JSON 数组。

### curl

```bash
curl "http://127.0.0.1:8000/get_all_segments"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
rank-0-hbm
rank-1-hbm
rank-0-dram
rank-1-dram
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| 每行一个 `segment_id` | 成功时逐行返回 `segment_id` 文本 | 固定成功体形态 |
| `segment_id` 命名 | 命名格式为 `rank-<rank>-<medium-lower>` | 全局字段规则 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 17 `GET /query_segment?segment=...`

### 作用

查询指定 segment 的容量占用信息。

### curl

```bash
curl "http://127.0.0.1:8000/query_segment?segment=rank-0-hbm"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `segment` | String | 是 | 目标 `segment_id` |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "segment": "rank-0-hbm",
  "medium": "HBM",
  "total_bytes": 5368709120,
  "used_bytes": 368640,
  "remaining_bytes": 5368340480,
  "fragmentation_bytes": 4096,
  "remaining_ratio": 0.9999313354
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `segment` | 查询到的 `segment_id` | 接口成功返回约定 |
| `medium`=`HBM`\|`DRAM`\|`SSD` | segment 介质类型，示例为 `HBM` 或 `DRAM` | segment 信息 |
| `total_bytes` | segment 总容量，单位 `bytes` | segment 信息 |
| `used_bytes` | 已使用容量，单位 `bytes` | segment 信息 |
| `remaining_bytes` | 剩余容量，单位 `bytes` | 由总量与已用量计算 |
| `fragmentation_bytes` | 内部碎片，单位 `bytes`（切块总量减活跃 blob 逻辑请求字节之和） | segment 信息 |
| `remaining_ratio` | 剩余比例，范围 `[0,1]` | 由容量计算 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 18 `POST /api/v1/drain_jobs`

### 作用

排空（drain）一个 `node_label` 下的全部 HBM/DRAM 副本到目标节点。**异步接口**：请求只负责提交任务并立即返回（`status=submitted`），迁移在 meta 后台线程中执行；进度与结果通过 `GET /api/v1/drain_jobs/query` 轮询获取。

### curl

```bash
curl -X POST "http://127.0.0.1:8000/api/v1/drain_jobs" \
  -H "Content-Type: application/json" \
  -d '{"node_label": "node-a", "target_node_labels": ["node-b"]}'
```

### 请求参数

请求体 `application/json`：

| 字段 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `node_label` | String | 是 | 非空源标签，按注册标签精确匹配，UTF-8 编码最多 63 字节，禁止 NUL |
| `target_node_labels` | Array[String] | 否 | 目标标签列表，每项 UTF-8 编码最多 63 字节，禁止 NUL。缺省、`null` 或空数组时由 Meta 自动选择 |
| `max_concurrency` | Integer | 否 | 每个任务的迁移并发上限，缺省或 `null` 时为 8，小于 1 按 1，最大可表示值为 `UINT32_MAX`。所有任务共享 16 个迁移线程 |

同一目标标签可匹配多个 rank，多个标签取 rank 并集。部分目标标签匹配不到时使用其余有效目标。迁移按介质排除源和 draining rank。任务执行中，目标 rank 若开始 draining，worker 会剔除该目标并尝试其余候选。所有候选都被冻结时，对应迁移计入失败。

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "success": true,
  "status": "submitted",
  "drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73",
  "src_ranks": [1],
  "dst_ranks": [2]
}
```

提交成功返回任务 ID。按 §19 轮询该任务的 `status` 和搬迁进度，终态为 `done`、`failed` 或 `cancelled`。

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 任务是否提交成功 | 统一返回规则 |
| `status` | 提交成功时为 `submitted` | 接口实现 |
| `drain_id` | 任务 uuid，用于 §19 精确查询该任务的进度与统计 | `MmcDrainStats::id` |
| `src_ranks` | 被排空的 rank 列表 | 由 `node_label` 解析得到 |
| `dst_ranks` | 目标 rank 列表（未指定时为空，由 meta 自动选择） | 由 `target_node_labels` 解析得到 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "Missing or invalid 'node_label' in request body",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 固定 `false` | 统一错误格式 |
| `error_message` | 失败原因，见下表 | 接口实现 |
| `timestamp` | 错误响应生成时间 | 统一错误格式 |

| 场景 | HTTP 状态码 | `error_message` |
|---|---|---|
| 请求体非合法 JSON | 400 | `Invalid JSON body` |
| 缺 `node_label` 或为空 | 400 | `Missing or invalid 'node_label' in request body` |
| `target_node_labels` 非字符串数组 | 400 | `'target_node_labels' must be an array of strings` |
| `max_concurrency` 非整数或超过 UINT32_MAX | 400 | `'max_concurrency' must be an integer no greater than UINT32_MAX` |
| 任意源或目标标签超过 63 字节或含 NUL | 400 | `node label must be at most 63 bytes and contain no NUL` |
| `node_label` 匹配不到 rank | 400 | `no rank matches node_label[<label>]` |
| 指定的目标标签均匹配不到 rank | 400 | `no rank matches target_node_labels` |
| meta service 未就绪 / 运行期失败 | 200 | `meta service unavailable` 等 |

源和目标 rank 重合时，提交可成功返回 HTTP 200，随后后台任务状态变为 `failed`。每个 key 的迁移结果通过查询接口获取。

## 19 `GET /api/v1/drain_jobs/query`

### 作用

查询**当前处于 draining（排空）状态的 rank 列表**，以及所有 drain 任务的统计与状态（用于轮询异步 drain）。

Meta 在内存中保留任务记录，支持按 `drain_id` 查询，进程重启后记录丢失。已冻结的 rank 在任务结束或取消后仍保持 draining，直到整个 rank 注销。

### curl

```bash
# 按 uuid 查询单个任务（推荐，与 submit 返回的 drain_id 对应）
curl "http://127.0.0.1:8000/api/v1/drain_jobs/query?drain_id=3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73"
# 不带 drain_id 时返回全部任务
curl "http://127.0.0.1:8000/api/v1/drain_jobs/query"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `drain_id` | String | 否 | `POST /api/v1/drain_jobs` 返回的任务 uuid；指定时只返回该任务，未找到返回 404 |

### 成功示例

按 `drain_id` 查询单个任务（**字段平铺**，每个统计项都是顶层字段）：

```json
{
  "success": true,
  "drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73",
  "status": "done",
  "total_keys": 8,
  "successful_keys": 7,
  "evicted_keys": 1,
  "skipped_keys": 0,
  "failed_keys": 0,
  "oom_keys": 0,
  "cancelled_keys": 0,
  "total_blobs": 8,
  "moved_blobs": 8,
  "moved_bytes": 8388608
}
```

`drain_id` 查不到时返回 **404 Not Found**：

```json
{
  "success": false,
  "error_message": "drain job not found, drain_id=3f2a9c1d-...",
  "timestamp": 1794368042
}
```

不带 `drain_id` 时返回全部任务：

```json
{
  "success": true,
  "draining_ranks": [1],
  "count": 1,
  "drains": [
    {
      "drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73",
      "status": "done",
      "total_keys": 8,
      "successful_keys": 7,
      "evicted_keys": 1,
      "skipped_keys": 0,
      "failed_keys": 0,
      "oom_keys": 0,
      "cancelled_keys": 0,
      "total_blobs": 8,
      "moved_blobs": 8,
      "moved_bytes": 8388608
    }
  ]
}
```

无任务记录且无 rank 处于 draining 时：

```json
{
  "success": true,
  "draining_ranks": [],
  "count": 0,
  "drains": []
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功 | 统一返回规则 |
| `draining_ranks` | 当前 draining 的 rank 列表（升序） | `MmcGlobalAllocator::GetDrainingRanks` |
| `count` | draining rank 数量 | 列表长度 |
| `drain_id` | 任务 uuid（仅按 uuid 查询时出现在顶层） | `MmcDrainStats::id` |
| `status` | `submitted` 为排队或执行中，`done` 为迁移流程结束，`failed` 为任务级失败，`cancelled` 为取消结束 | `MmcDrainStats::status` |
| `total_keys` / `total_blobs` | 计划迁移的 key 和 Blob 数，仅统计源上的 HBM/DRAM 副本 | 快照和迁移计划 |
| `moved_blobs` / `moved_bytes` | 已成功搬迁的 Blob 数和字节数，执行中可查询 | 迁移进度 |
| `successful_keys` | 计划副本均已迁移，且此后未被本任务的 OOM 重试整键删除的 key 数 | 结束时汇总 |
| `evicted_keys` | 计划副本均已迁移，随后被本任务的 OOM 重试整键删除的 key 数。释放部分副本后 key 仍存在时，不计入此项。每个 key 只计一次，已搬运的 Blob 和字节仍计入搬迁量 | 结束时汇总 |
| `skipped_keys` | 源副本在迁移时已消失等跳过情况 | 结束时汇总 |
| `failed_keys` | 非空间不足引起的失败，例如无可用目标或拷贝失败 | 结束时汇总 |
| `oom_keys` | 目标空间不足，按 LRU 在目标与 draining rank 上释放冷副本并重试后，仍因空间不足未迁移的 key 数 | 结束时汇总 |
| `cancelled_keys` | 因取消而仍有副本未执行首次迁移或后续 OOM 重试的 key 数 | 结束时汇总 |
| `drains` | 所有 drain 任务的统计与状态（仅不带 `drain_id` 时返回） | `MmcMetaManager::GetDrainStats` |

`done` 表示迁移流程结束，`failed_keys` 或 `oom_keys` 仍可大于 0。正常结束或取消时，每个计划 key 归入一个结果类别，已转移的副本计入 `moved_blobs` 和 `moved_bytes`。

## 20 `POST /api/v1/drain_jobs/cancel`

### 作用

对还未结束的 Drain 任务设置取消标志并立即返回。迁移线程在领取下一个 Blob 前检查取消标志，已搬迁的副本保留。已经冻结的源 rank 继续保持 draining，直到整个 rank 注销。

### curl

```bash
curl -X POST "http://127.0.0.1:8000/api/v1/drain_jobs/cancel" \
  -H "Content-Type: application/json" \
  -d '{"drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73"}'
```

### 请求参数

请求体 `application/json`：

| 字段 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `drain_id` | String | 是 | 要取消的任务 uuid（`POST /api/v1/drain_jobs` 返回） |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "success": true,
  "status": "cancelling",
  "drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73"
}
```

`cancelling` 表示请求已受理。继续调用 §19 的查询接口，直到任务进入终态。在途的 Blob 尝试和 RPC 会先结束，取消成功停止迁移时查询状态为 `cancelled`。

### 错误示例

| 场景 | HTTP 状态码 | `error_message` |
|---|---|---|
| 请求体非合法 JSON | 400 | `Invalid JSON body` |
| 缺 `drain_id` 或为空 | 400 | `Missing or invalid 'drain_id' in request body` |
| `drain_id` 不存在 | 404 | `drain job not found, drain_id=<uuid>` |
| 任务已结束（done/failed/cancelled） | 409 | `drain job already finished, drain_id=<uuid>` |

## 21 `GET /api/v1/segments/status?segment=...`

### 作用

查询指定 segment 的状态。当前版本仅返回 `OK`。

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/segments/status?segment=rank-0-hbm"
```

### 请求参数

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `segment` | String | 是 | 目标 `segment_id` |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "success": true,
  "segment": "rank-0-hbm",
  "status": 1,
  "status_name": "OK"
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 接口调用成功标记；成功时为 `true` | 成功体契约 |
| `segment` | 查询到的 `segment_id` | 请求参数回显 |
| `status` | 当前状态码；当前版本固定为 `1` | 当前接口行为 |
| `status_name` | 当前状态名称；当前版本固定为 `OK` | 当前接口行为 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 22 `GET /api/v1/capacity/usage`

### 作用

返回整体容量使用情况。介质映射关系为 `HBM -> npu`、`DRAM -> cpu`；无对应介质时返回 `0`，不视为错误。

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/capacity/usage"
```

### 请求参数

无

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "timestamp": 0,
  "data_source_ready": true,
  "degraded": false,
  "npu": {
    "total_bytes": 0,
    "used_bytes": 0,
    "free_bytes": 0,
    "usage_ratio": 0
  },
  "cpu": {
    "total_bytes": 0,
    "used_bytes": 0,
    "free_bytes": 0,
    "usage_ratio": 0
  }
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `timestamp` | 成功响应时间戳；示例中的 `0` 为占位值，错误响应中同名字段表示错误响应生成时间 | 扩展接口通用字段 |
| `data_source_ready` | 底层数据源是否已准备就绪 | 统计接口降级规则 |
| `degraded` | 当前是否为降级返回 | 统计接口降级规则 |
| `npu` | HBM 维度容量统计 | `HBM -> npu` 映射规则 |
| `cpu` | DRAM 维度容量统计 | `DRAM -> cpu` 映射规则 |
| `*_bytes` | 容量字段单位均为 `bytes` | 全局单位规则 |
| `usage_ratio` | 使用比例，范围 `[0,1]` | 全局单位规则 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 23 `GET /api/v1/capacity/segment_remaining`

### 作用

返回各 segment 的剩余容量情况。

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/capacity/segment_remaining"
```

### 请求参数

无

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "timestamp": 0,
  "data_source_ready": true,
  "degraded": false,
  "segments": [
    {
      "segment_name": "rank-0-hbm",
      "medium": "HBM",
      "total_bytes": 0,
      "used_bytes": 0,
      "remaining_bytes": 0,
      "fragmentation_bytes": 0,
      "remaining_ratio": 0
    }
  ]
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `timestamp` | 成功响应时间戳；示例中的 `0` 为占位值，错误响应中同名字段表示错误响应生成时间 | 扩展接口通用字段 |
| `data_source_ready` | 底层数据源是否已准备就绪 | 统计接口降级规则 |
| `degraded` | 当前是否为降级返回 | 统计接口降级规则 |
| `segments` | segment 剩余容量列表 | 接口成功返回约定 |
| `segment_name` | segment 名称，格式 `rank-<rank>-<medium-lower>` | 全局字段规则 |
| `total_bytes` / `used_bytes` / `remaining_bytes` / `fragmentation_bytes` | 容量字段单位均为 `bytes` | 全局单位规则 |
| `remaining_ratio` | 剩余比例，范围 `[0,1]` | 全局单位规则 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 24 `GET /api/v1/analysis/alloc_free_latency`

### 作用

返回 alloc/free 延迟相关的 ptracer 文本结果。该接口展示 alloc/free 相关统计行，数据来源与 `/metrics/ptracer` 保持一致。

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/analysis/alloc_free_latency"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
TIME                   NAME                                    BEGIN          GOOD_END       BAD_END        ON_FLY         P50(us)        P99(us)        P999(us)       AVG(us)        MAX(us)
2026-01-05 14:57:03    TP_MMC_META_ALLOC                         8              8              0              0              31.880         110.250        131.870        59.379         131.870
2026-01-05 14:57:03    TP_MMC_META_REMOVE                         8              8              0              0              14.820         55.000         62.020         31.398         62.020
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| alloc/free 相关 ptracer 行 | 返回 alloc/free 相关统计行，文本格式与 ptracer 输出保持一致 | 接口成功返回约定 |
| `TP_MMC_META_ALLOC` / `TP_MMC_META_REMOVE` | 示例中的 ptracer 打点名称 | ptracer 输出 |
| `P50(us)` / `P99(us)` / `P999(us)` / `AVG(us)` / `MAX(us)` | 延迟统计字段，单位均为 `us` | ptracer 输出 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 25 `GET /kv_events/status`

### 作用

返回 KV Event Publisher 的运行状态和统计信息。

### curl

```bash
curl "http://127.0.0.1:8000/kv_events/status"
```

### 请求参数

无

### 成功示例

`application/json; charset=utf-8`：

```json
{
   "dropped_events":0,
   "dropped_high_priority_events":0,
   "dropped_stored_events":0,
   "enabled":true,
   "last_sequence":0,
   "published_batches":0,
   "published_by_medium":{
      "dram":0,
      "hbm":0,
      "ssd":0,
      "unknown":0
   },
   "published_by_type":{
      "cleared":0,
      "removed":0,
      "stored":0
   },
   "published_events":0,
   "publisher_active":true,
   "queue_capacity":65536,
   "queue_size":0,
   "skipped_unparsed_keys":0
}

```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `enabled` | KV Event 功能是否启用（配置 + 构建开关） | 运行时状态 |
| `publisher_active` | 发布线程是否正常运行 | 实时状态 |
| `published_batches` | 已发布的批次总数 | 累计统计 |
| `published_events` | 已发布的事件总数 | 累计统计 |
| `published_by_type` | 按事件类型（stored / removed / cleared）分组的发布统计 | 累计统计 |
| `published_by_medium` | 按存储介质（hbm / dram / ssd / unknown）分组的发布统计 | 累计统计 |
| `last_sequence` | 最后发布的 ZMQ 序列号 | 实时状态 |
| `dropped_events` | 因队列满丢弃的事件总数 | 累计统计 |
| `dropped_stored_events` | 丢弃的 stored 类型事件数 | 累计统计 |
| `dropped_high_priority_events` | 丢弃的高优先级事件数（removed / cleared） | 累计统计 |
| `skipped_unparsed_keys` | 无法解析为 hash 的 key 数量 | 累计统计 |
| `queue_size` | 当前队列中的事件数量 | 实时状态 |
| `queue_capacity` | 队列最大容量（配置值） | 配置参数 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；此处仅为格式示例 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 26 `POST /memory/evict`

### 作用

驱逐指定的 KV cache。根据 `locations` 字段决定行为：

- **未指定 `locations` 或 `locations` 为 `null`**：全局删除 key（所有层级）
- **`locations` 存在且不为 `null`** 时，仅支持从 DRAM 驱逐到 SSD。SSD 空间不足时直接释放 DRAM 副本。跳过缺失的 key、没有可驱逐 DRAM 副本的 key、有效 soft pin 对象和存在有效 DRAM 读写租约的对象。只有未完成写入的 DRAM 副本时，写租约过期后可回收。

### curl

```bash
# 全局删除（不指定 locations）
curl -X POST "http://127.0.0.1:8000/memory/evict" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4..."]}'

# 全局懒删除（不指定 locations，flags=1）
curl -X POST "http://127.0.0.1:8000/memory/evict" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4..."], "flags": 1}'

# 驱逐 DRAM 副本（指定 locations）
curl -X POST "http://127.0.0.1:8000/memory/evict" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4..."], "locations": ["LocalCPUBackend"]}'
```

### 请求参数

请求体为 JSON 格式：

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `chunk_hashes` | Array[String] | 是 | 要驱逐的 chunk hash 列表 |
| `locations` | Array[String] | 否 | 省略或设为 `null` 时执行全局删除。当前仅根据该字段是否存在且非 `null` 选择驱逐方式，列表内容不参与介质选择 |
| `flags` | UInt32 | 否 | 仅在未指定 `locations`（全局删除）时生效的删除标志位，缺省为 `0`；`1` 为懒删除，`2` 为保留 SSD 副本，未知位返回错误；两者同时置位时，`KEEP_SSD` 仅作用于立即删除，不改变自然淘汰逻辑。内存层对象按普通懒删除处理，SSD-only 等退化为立即删除的场景才保留 SSD 副本；与 `locations` 同时出现且取值非 `0` 时返回错误（显式传 `0` 等价于不传）；分片 LRU 下懒删除 key 仅在同一分片内按首次懒删除顺序淘汰，跨分片不保证严格 FIFO |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "status": "success",
  "num_evicted": 1,
  "num_marked": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `status` | 操作状态；成功时固定为 `success` | 接口成功返回约定 |
| `num_evicted` | 本次驱逐的 chunk 数量。带非 `null` 的 `locations` 时，按服务端已接受释放或降级的不同 key 计数，跳过的 key 不计入，异步搬迁或释放可能尚未完成。全局删除时，`KEEP_SSD` 释放内存层和 SSD-only key 上懒删除退化为立即全量删除均计入此项。SSD-only key 再次执行 `KEEP_SSD`（含与 `LAZY` 同时置位）时，两个计数均不增加 | 接口成功返回约定 |
| `num_marked` | 本次仅被标记为懒删除的内存层 chunk 数量。这些 key 仍可访问，待内存压力自然淘汰。带非 `null` 的 `locations` 时固定为 `0` | 接口成功返回约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；如 `Invalid JSON body`、`Missing 'chunk_hashes' in request body` 等 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 27 `POST /memory/prefetch`

### 作用

预取指定的 KV cache。将数据从低层级（如 SSD）提前加载到高层级（如 DRAM），以加速后续访问。

### curl

```bash
curl -X POST "http://127.0.0.1:8000/memory/prefetch" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4...", "e5f6g7h8..."], "lookup_id": "req_001"}'
```

### 请求参数

请求体为 JSON 格式：

| 参数名 | 类型 | 必填 | 描述 |
|---|---|---|---|
| `chunk_hashes` | Array[String] | 是 | 要预取的 chunk hash 列表 |
| `lookup_id` | String | 否 | 预取请求标识符，用于追踪；不指定时返回空字符串 |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "status": "prefetch_started",
  "lookup_id": "req_001",
  "num_chunks": 2
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `status` | 操作状态；成功时固定为 `prefetch_started` | 接口成功返回约定 |
| `lookup_id` | 请求标识符，回显客户端传入的值 | 请求参数回显 |
| `num_chunks` | 本次预取的 chunk 数量 | 接口成功返回约定 |

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**解释**

| 字段 | 含义 | 来源 |
|---|---|---|
| `success` | 请求是否成功；错误场景固定为 `false` | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；如 `Invalid JSON body`、`Missing 'chunk_hashes' in request body` 等 | 全局错误返回格式规则 |
| `timestamp` | 错误返回格式中的时间戳字段 | 全局错误返回格式规则 |

## 28 `GET /livez`

### 作用

轻量存活探针，专供 Kubernetes 探针（exec + curl）使用。仅判断进程存活且 HTTP server 能处理请求，不做 HA 状态查询、不加锁、不序列化 JSON。进程被 `SIGSTOP` 冻结时该 handler 无法执行，探针超时失败 → 触发容器重启。

### curl

```bash
curl "http://127.0.0.1:8000/livez"
```

### 请求参数

无

### 成功示例

`text/plain; charset=utf-8`：

```text
ok
```

**解释**

| 内容 | 含义 | 来源 |
|---|---|---|
| `ok` | 进程存活且 HTTP server 正常处理请求时固定返回的 body | 接口成功返回约定 |
| 成功 `Content-Type` | `text/plain; charset=utf-8` | 接口成功返回约定 |
| HTTP 状态码 | 固定 `200` | 接口成功返回约定 |

### 错误示例

无 JSON 错误响应。进程异常（如被 `SIGSTOP`、死锁、崩溃）时无法返回响应，探针侧表现为超时或连接失败，不返回上述 body。

## 29 `GET /api/v1/mf/cluster_status`

### 作用

返回 MemFabric 集群状态视图：config store server 状态机、存活/重连 rank 集合、心跳新鲜度与
group manager 链路摘要。默认响应为**折叠视图**（仅 `linkSummary` 计数摘要，不含异常明细），
不输出全量链路矩阵，规模为 O(N)，可支撑 Prometheus/看板 30s 级常驻轮询；
`linkSummary.abnormalLinks > 0` 时可追加 `?unstable=true` 下钻获取 `unstableLinks` 异常明细。

- 可选查询参数 `unstable`：仅精确 `true` 生效，其余取值（`false`/拼写错误等）一律视为不带参数，**不报错**；其他未知 query
  参数同样忽略
- `mf_cluster` 为空数组（`[]`）表示本进程内无 config store，属正常语义（`status: "ok"`），与错误响应可区分

### curl

```bash
# 默认：折叠视图（无 unstableLinks 明细）
curl "http://127.0.0.1:8000/api/v1/mf/cluster_status"

# 下钻：异常链路明细（abnormalLinks > 0 时才有价值）
curl "http://127.0.0.1:8000/api/v1/mf/cluster_status?unstable=true"
```

### 请求参数

| 参数         | 类型     | 必选 | 描述                                                                                      |
|------------|--------|----|---------------------------------------------------------------------------------------------|
| `unstable` | string | 否  | 仅精确 `true` 时在 `groupManager` 内追加 `unstableLinks` 明细及（发生截断时的）`unstableTruncated`；其余取值等价于不带参数 |

### 成功示例

`application/json; charset=utf-8`：

```json
{
  "status": "ok",
  "mf_cluster": [
    {
      "type": "tcp",
      "model": "server",
      "connect": true,
      "server": {
        "state": "SS_NORMAL",
        "worldSize": 4,
        "listen": "127.0.0.1:6000",
        "backendAliveRanks": [
          1,
          2
        ],
        "aliveRanks": [
          0,
          1,
          2
        ],
        "reconnectedRanks": [
          1
        ],
        "lastHeartbeat": [
          {
            "rank": 0,
            "sinceLastMs": 1200
          }
        ],
        "groupManager": {
          "maxRanks": 4,
          "ranks": [
            {
              "rank": 0,
              "state": "RANK_ACTIVE"
            }
          ],
          "linkSummary": {
            "activeRanks": 2,
            "connectedLinks": 2,
            "expectedLinks": 2,
            "completionRate": 1.000,
            "abnormalLinks": 0
          }
        }
      }
    }
  ]
}
```

**解释**

server 级字段：

| 字段                         | 含义                                                                                     |
|----------------------------|----------------------------------------------------------------------------------------|
| `status`                   | 恒为 `ok`；错误场景见下方错误示例                                                                    |
| `mf_cluster`               | store 数组；可能为空数组（无 store，非错误）                                                           |
| `server.state`             | server 主状态机：`SS_INITED` / `SS_RECOVERING` / `SS_RECOVERED` / `SS_NORMAL` / `SS_EXITED` |
| `server.worldSize`         | 集群约定规模（首个 rank 连接时固定）；未固定时为 `4294967295`（`UINT32_MAX`，序列化为 `-1` 为暂缓规划项）                |
| `server.listen`            | config store server 监听地址（`ip:port`）                                                    |
| `server.backendAliveRanks` | backend 层存活的 rank 集合（升序）                                                               |
| `server.aliveRanks`        | 连接层存活的 rank 集合（升序）；与 `backendAliveRanks` 不一致即为“连接在但 backend 死”的半死状态                    |
| `server.reconnectedRanks`  | 启动后发生过重连的 rank 集合                                                                      |
| `server.lastHeartbeat[]`   | 每 rank 心跳新鲜度，元素 `{"rank": uint, "sinceLastMs": int64}`（距上次心跳的毫秒间隔，按 rank 升序）           |
| `groupManager`             | 进程内无 group manager 时为 `null`                                                           |

groupManager 级字段：

| 字段                           | 含义                                                                                                     |
|------------------------------|--------------------------------------------------------------------------------------------------------|
| `maxRanks`                   | GM 矩阵容量                                                                                                |
| `ranks[]`                    | 非 IDLE rank 状态，元素 `{"rank": uint, "state": "RANK_CHECKED_IN"/"RANK_ACTIVE"}`，按 rank 升序                 |
| `linkSummary.activeRanks`    | 处于 `RANK_ACTIVE` 的 rank 数                                                                              |
| `linkSummary.connectedLinks` | 状态为 `LINK_CONNECTED` 的链路数（有序对计）                                                                        |
| `linkSummary.expectedLinks`  | 期望链路数 = `activeRanks × (activeRanks − 1)`；基数为 activeRanks，未 join 完成时不用 worldSize 压低完成率                 |
| `linkSummary.completionRate` | `connectedLinks / expectedLinks`，范围 `[0,1]`；`expectedLinks` 为 0 时输出 `1.0`                              |
| `linkSummary.abnormalLinks`  | 两端 rank 均存活（∈ `aliveRanks`）但链路非 `LINK_CONNECTED` 的数量；不含对端已死的 IDLE（那是预期状态）；大于 0 即值得 `?unstable=true` 下钻 |
| `unstableLinks[]`            | 异常链路明细，**仅 `?unstable=true` 时出现**（默认响应不含此字段）；收录规则见下                                                    |

unstableLinks 收录规则（取并集，在 server 侧对链路矩阵单次遍历判定）：

- 条件①：链路处于中间态 `LINK_EXCHANGING` / `LINK_EXCHANGED` / `LINK_CONNECTING`（正在建立、可能卡住；`EXCHANGED` 停留即异常）
- 条件②：链路为 `LINK_IDLE` 且**双端 rank 均存活**（该有链路却没有的真正断链；单端已死的 IDLE 属预期状态，不收录）
- `LINK_CONNECTED` 不收录（抖动检测属事件层/日志，快照层无历史）

每项元素：

| 字段            | 含义                                                                           |
|---------------|------------------------------------------------------------------------------|
| `src` / `dst` | 源/目的 rankId                                                                  |
| `state`       | 当前链路态：`LINK_IDLE` / `LINK_EXCHANGING` / `LINK_EXCHANGED` / `LINK_CONNECTING` |
| `retry`       | 当前转换已重试次数                                                                    |
| `elapsedMs`   | 当前状态已持续毫秒数；IDLE 断链（无活跃转换）时为 `-1`                                             |

**输出规模控制**：`unstableLinks` 输出条目上限为 **256**（`kUnstableLinksMaxEntries`，定义于
memfabric `smem_tcp_config_store_server.h`）。超出时按 `(retry 降序, elapsedMs 降序)` 截断
（最可能卡死的排最前），并在响应中追加 `"unstableTruncated": <被截掉的数量>`（仅在截断实际发生时出现）。
该阈值是对外行为契约，修改需走文档变更。

`?unstable=true` 时 `groupManager` 内追加的字段示例：

```json
"unstableLinks": [
{"src": 5, "dst": 8, "state": "LINK_EXCHANGING", "retry": 2, "elapsedMs": 4100}
],
"unstableTruncated": 127
```

### 错误示例

`application/json; charset=utf-8`：

```json
{
  "success": false,
  "error_message": "internal server error",
  "timestamp": 0
}
```

**解释**

| 字段              | 含义                                                                                           | 来源         |
|-----------------|----------------------------------------------------------------------------------------------|------------|
| `success`       | 请求是否成功；错误场景固定为 `false`                                                                       | 全局统一错误返回规则 |
| `error_message` | 实际错误原因；本接口在下层调用失败（非 `SMEM_OK` 且非 `SMEM_NOT_EXIST` 返回码）或 JSON 解析失败时返回 `internal server error` | 全局错误返回格式规则 |
| `timestamp`     | 错误响应生成时间；示例中的 `0` 仅为占位值                                                                      | 全局错误返回格式规则 |

注意：本进程内无 config store **不是错误**，返回 `status: "ok"` + `mf_cluster: []`。
