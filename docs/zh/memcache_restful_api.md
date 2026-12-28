# MemCache Hybrid RESTful API Documentation

This document defines the target contract of the MemCache Hybrid REST interface; if an interface is not currently implemented, the status will be noted in the corresponding entry.

- The default HTTP address comes from the configuration item `ock.mmc.meta_service.metrics_url`
- Default value: `http://127.0.0.1:8000`; host supports any IP or domain name
- Support independently enabling mTLS through the `ock.mmc.metrics.tls.*` configuration item
- The `Content-Type` of successful response is independently agreed by each interface.
- Business errors also return `HTTP 200`; the client needs to determine whether it is successful through the `success` field in the response body.
- Error returns uniformly use JSON format; `error_message` will change according to specific error scenarios.
- `error_message` returns the actual error cause; in scenarios such as when the interface is not implemented, `Not supported` can be returned
- If the successful response contains `timestamp`, its meaning is defined by the corresponding interface; `timestamp` in the error response indicates the error response generation time, and `0` in the example is only a placeholder value

The SDK method `batch_put_from_with_parents` uses a separate client-to-MetaService allocation RPC and validates
equal-length parent paths before forwarding them to MetaService. It currently writes exactly like `batch_put_from`:
parent-child relationships are not applied or exposed through REST, and the REST endpoints below are unchanged.

## 1 `GET /metadata?key=...`

### Purpose

Read the specified metadata value as is; upon success, the original content is returned directly without additional JSON packaging.

### curl

```bash
curl "http://127.0.0.1:8000/metadata?key=demo_key"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `key` | String | Yes | The metadata key to be read |

### Successful Examples

`text/plain; charset=utf-8`:

```text
demo metadata value
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| returns the value as it is | directly returns the metadata value on success without reorganizing the outer JSON | interface contract |
| Success `Content-Type` | The example in this article uses `text/plain; charset=utf-8` | Example convention |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 2 `PUT /metadata?key=...`

### Purpose

Writes the specified metadata value as raw text.

### curl

```bash
curl -X PUT "http://127.0.0.1:8000/metadata?key=demo_key" \
  --data 'demo metadata value'
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `key` | String | Yes | The metadata key to be written |

### Request body

The original text corresponding to `key`; the server writes the received body as it is without schema verification.

It is recommended to use `Content-Type: text/plain; charset=utf-8` for the request body.

### Successful Examples

`text/plain; charset=utf-8`:

```text
metadata updated
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| `metadata updated` | metadata fixed text after successful writing | interface successful return convention |
| Write the | request body as it is without schema verification and save it as the original text | Interface contract |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 3 `DELETE /metadata?key=...`

### Purpose

Delete the specified metadata key.

### curl

```bash
curl -X DELETE "http://127.0.0.1:8000/metadata?key=demo_key"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `key` | String | Yes | The metadata key to be deleted |

### Successful Examples

`text/plain; charset=utf-8`:

```text
metadata deleted
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| `metadata deleted` | metadata fixed text after successful deletion | interface successful return convention |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 4 `GET /health`

### Purpose

Returns HTTP service health status, HA status, and service readiness status.

### curl

```bash
curl "http://127.0.0.1:8000/health"
```

### Request parameters

none

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `status` | Health status; fixed to `ok` when successful | The interface successfully returns the convention |
| `role` | Current role, value `leader / standby / unknown` | HA status snapshot |
| `ha_state` | Current HA status, value `starting / standby / serving / unknown` | HA status snapshot |
| `service_ready` | Whether the HTTP service is ready | Service running status |
| `leader_address` | leader address; fixed when there is no stable source `unknown` | HA status snapshot |
| `view_version` | View version; fixed when no stable source `0` | HA state snapshot |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 5 `GET /metrics`

### Purpose

Export MemCache capacity, operations, KV events, client bandwidth and UBS IO disk health in Prometheus text format.

### curl

```bash
curl "http://127.0.0.1:8000/metrics"
```

Filter the result by labels to see rank 0 reporting status and disk metrics for `/data/disk0`.

```bash
curl -s "http://127.0.0.1:8000/metrics" | grep -F -e 'memcache_metric_stale{rank="0"}' -e '{rank="0",disk_path="/data/disk0"'
```

### Request parameters

none

### Successful Examples

In this excerpt, `/data/disk0` on `rank="0"` sampled successfully. The disk is healthy but has used 85% of its rated life, triggering an endurance warning. Reports from `rank="1"` are stale.

`text/plain; version=0.0.4`:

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

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| `# HELP` / `# TYPE` | Metric description and type. A `counter` accumulates and a `gauge` reflects current or last reported values. A group with just `# HELP` and `# TYPE` has no qualifying samples | Prometheus text format |
| Metric row | Labels appear in braces and values at the end. Each label combination has separate statistics. `memcache_get_requests_total 68` includes 66 successes, 1 failure and 1 miss | Operations |
| Client reports | `memcache_metric_stale{rank="0"} 0` indicates current data. Rank 1 reports `1`, so its bandwidth, UBS IO resources and disk metrics are omitted | `MmcClientMetricStore` |
| Disk status | For a given `rank` and `disk_path`, `disk_status` of `0` means healthy. `sample_status{status="ok"}` of `1` indicates successful SMART sampling. `alert_active` independently indicates alerts | UBS IO disk and SMART status |
| Disk alerts | Identify disks by `rank` and `disk_path` and match alerts, readings and thresholds by `rule` and `severity`. Here `rule="endurance_warning"` has `alert_active` of `1` with 85% observed and an 80% threshold. The other five rules show `0` | UBS IO per-disk health summary |

**Indicator Description**

Tables follow output order. Server rank details default to off. Set `MMC_ENABLE_PER_RANK_METRICS` to `1`, `true`, `ON` or `on` to prepend nonzero details for valid ranks on supported metrics. For example, `memcache_get_requests_total{rank="0"} 30` counts 30 requests already in the total. Client metrics always include `rank`.

**Capacity**

| indicator | type | label | data source | meaning |
|---|---|---|---|---|
| `memcache_segment_capacity_bytes` | gauge | `segment` | `RestSegmentSnapshot::totalBytes` | Segment capacity in bytes. `segment` uses `rank-<rank>-<medium>`, e.g. `rank-0-hbm` |
| `memcache_segment_allocated_bytes` | gauge | `segment` | `RestSegmentSnapshot::usedBytes` | Allocated segment bytes |
| `memcache_segment_fragmentation_bytes` | gauge | `segment` | `RestSegmentSnapshot::fragmentationBytes` | segment internal fragmentation (total block size minus the sum of active blob logical request bytes, including alignment and max mode amplification) |
| `memcache_total_capacity_bytes` | gauge | `medium`=`hbm`\|`dram`\|`ssd` | `RestUsageSnapshot::totalBytes` | Total bytes per medium. Always show `hbm` and `dram`. Aggregate `ssd` across current reports and show it only for nonzero capacity or usage |
| `memcache_allocated_bytes` | gauge | `medium`=`hbm`\|`dram`\|`ssd` | `RestUsageSnapshot::usedBytes` | Allocated bytes per medium under the same conditions as `memcache_total_capacity_bytes` |

**Operations**

`<op>` names the operation. Count requests, successes and failures separately per operation, with misses for some operations.

| Operation | `<op>` values | Emits `not_found_total` |
|---|---|---|
| Allocation | `alloc`, `batch_alloc` | No |
| Read and delete | `get`, `batch_get`, `remove`, `batch_remove` | Yes |
| Update and query | `update_state`, `batch_update_state`, `query`, `batch_query` | Yes |
| Key existence | `exist_key`, `batch_exist_key` | Yes |
| Delete all, list keys, mount and unmount | `remove_all`, `get_all_keys`, `mount`, `unmount` | No |

Count each batch call once and include items in individual metrics. Any item outside `MMC_OK` and `MMC_UNMATCHED_KEY` fails the batch. Otherwise even all misses count as batch success. A `BatchGet` with two hits and one miss increments `memcache_batch_get_requests_total` and `memcache_batch_get_successes_total` by 1 each, `memcache_get_requests_total` by 3, `memcache_get_successes_total` by 2 and `memcache_get_not_found_total` by 1.

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_<op>_requests_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::<op>RequestCount` | Total calls, including corresponding batch items for individual metrics |
| `memcache_<op>_successes_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::<op>SuccessCount` | Successes, counting individual `MMC_OK` responses |
| `memcache_<op>_failures_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::<op>FailureCount` | Failures including `MMC_DUPLICATED_OBJECT`, excluding `MMC_UNMATCHED_KEY` |
| `memcache_<op>_not_found_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::<op>NotFoundCount` | Misses. `MMC_UNMATCHED_KEY` counts toward individual misses only when aggregating batch items |
| `memcache_local_first_fallback_total` | counter | — | `MmcMetaMetricSnapshot::localFirstFallbackCount` | Random allocation retries after local-first failure, regardless of outcome |

**Eviction, flushing, hits and restoration**

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_evict_operations_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::evictCount` | Total evictions |
| `memcache_evict_running` | gauge | — | `MmcMetaManager::evictCheck_` | Whether eviction is running (1 = yes, 0 = no) |
| `memcache_flush_blobs_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::asyncFlushBlobAdded` | Blobs asynchronously flushed to SSD |
| `memcache_flush_bytes_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::asyncFlushBlobBytes` | Bytes asynchronously flushed to SSD |
| `memcache_get_hits_dram_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::getHitDramCount` | Get keys served directly from readable HBM or DRAM without restoration |
| `memcache_get_hits_ssd_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::getHitSsdCount` | Get keys successfully leased for direct SSD access or restored after SSD hits |
| `memcache_query_hit_keys_total` | counter | — | `MmcMetaMetricSnapshot::queryHitKeysCount` | Valid key results from `Query` and `BatchQuery`, potentially several per batch |
| `memcache_rewarm_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::rewarmCount` | SSD to DRAM restorations |
| `memcache_rewarm_failed_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::rewarmFailCount` | Failed restorations |
| `memcache_rewarm_bytes_total` | counter | Optional `rank` | `MmcMetaMetricSnapshot::rewarmBytesCount` | Cumulative restored bytes |
| `memcache_rewarm_bytes_current` | gauge | Optional `rank` | `MmcMetaMetricSnapshot::rewarmBytesCurrent` | Bytes currently held by restored data, decremented on release |
| `memcache_stored_keys` | gauge | — | `MmcMetaMetricSnapshot::keyCount` | Currently stored key number |

**KV events**

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_kv_events_published_total` | counter | — | `KvEventStats::publishedEvents` | Total number of published KV events |
| `memcache_kv_events_published_by_type_total` | counter | `type`=`stored`\|`removed`\|`cleared` | `KvEventStats::publishedStoredEvents` and related fields | Published events by type (stored, removed or cleared) |
| `memcache_kv_events_published_by_medium_total` | counter | `medium`=`hbm`\|`dram`\|`ssd`\|`unknown` | `KvEventStats::publishedHbmEvents` and related fields | Published events by medium. Omit missing media and count unrecognized nonempty values as `unknown` |
| `memcache_kv_events_dropped_total` | counter | — | `KvEventStats::droppedEvents` | Events dropped under queue pressure or on send failure |
| `memcache_kv_events_dropped_stored_total` | counter | — | `KvEventStats::droppedStoredEvents` | Dropped `stored` events |
| `memcache_kv_events_dropped_high_priority_total` | counter | — | `KvEventStats::droppedHighPriorityEvents` | Dropped high-priority events (`removed`, `cleared`) |
| `memcache_kv_events_skipped_unparsed_total` | counter | — | `KvEventStats::skippedUnparsedKeys` | Failures to parse `block_hashes` from keys. Events can still be published |
| `memcache_kv_events_queue_size` | gauge | — | `KvEventStats::queueSize` | Current number of queue events |
| `memcache_kv_events_queue_capacity` | gauge | — | `KvEventStats::queueCapacity` | Soft queue limit. Drop new `stored` events at capacity but admit high-priority events even beyond it |
| `memcache_kv_events_publisher_active` | gauge | — | `KvEventStats::publisherActive` | Publisher active (1) or inactive (0) |
| `memcache_kv_events_last_sequence` | gauge | — | `KvEventStats::lastSequence` | Last attempted ZMQ batch sequence, initially 0 |

**Client reporting status**

Clients report every 30 seconds. Meta records the last receipt per rank. Ranks without reports or with removed records have no client metrics. If all reports expire, only `memcache_metric_stale` remains among client metrics.

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_metric_stale` | gauge | `rank` | `RankMetricView::stale` | 1 if the last report is over 90 seconds old, otherwise 0. Only current ranks emit the following client metrics |

**Disk health and alerts**

`disk_path` identifies the configured disk on a rank. The prefix is `memcache_ubs_io_disk_`. Labels `status`, `rule` and `severity` identify SMART sample status, alert rule and severity.

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_ubs_io_disk_alert_active` | gauge | `rank`,`disk_path`,`rule`,`severity` | `alarmFlags`, `criticalWarning` | Active rule (1) or inactive (0). Multiple rules can trigger on one disk |
| `memcache_ubs_io_disk_alert_observed_percent` | gauge | `rank`,`disk_path`,`rule`,`severity` | `percentageUsed`, `availableSpare` | Active alert reading as percentage of life used or spare capacity remaining |
| `memcache_ubs_io_disk_alert_threshold_percent` | gauge | `rank`,`disk_path`,`rule`,`severity` | Endurance threshold or `spareThreshold` | Matching threshold (%) for the same `rank`, `disk_path`, `rule` and `severity` |
| `memcache_ubs_io_disk_available_spare` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::availableSpare` | Remaining available spare (%) |
| `memcache_ubs_io_disk_critical_warning` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::criticalWarning` | Raw decimal NVMe SMART Critical Warning value. Multiple bits can be set |
| `memcache_ubs_io_disk_percentage_used` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::percentageUsed` | Estimated rated life used, possibly above 100%. Here 85% of life is used while rank SSD usage is 25% (25 GiB / 100 GiB) |
| `memcache_ubs_io_disk_sample_failures` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::consecutiveFailures` | Consecutive sample failures capped at 255 |
| `memcache_ubs_io_disk_sample_status` | gauge | `rank`,`disk_path`,`status` | `UbsioDiskHealthInfo::sampleStatus` | Emit only the current status with value 1. Internal success code 0 emits `status="ok"` with value 1 |
| `memcache_ubs_io_disk_spare_threshold` | gauge | `rank`,`disk_path` | `UbsioDiskHealthInfo::spareThreshold` | Device-reported available spare threshold (%) |

**Disk sampling status**

UBS IO normally samples every 5 minutes. Consecutive failures count SMART samples, independent of `/metrics` queries. `memcache_metric_stale` tracks client reports and `memcache_ubs_io_disk_sample_status` tracks the latest per-disk SMART sample. A disk may be `stale` even while its client reports.

| `status` | Meaning | Output |
|---|---|---|
| `initializing` | No sample yet | Status and consecutive failures |
| `unsupported` | Device or path lacks SMART support | Status and consecutive failures |
| `permission_denied` | All controllers denied the first sample. Polling stopped | Per-disk status and failure count fixed at 1. No readings or rules |
| `unavailable` | Retrying after failure without a successful reading | Status, consecutive failures and `collection_failure` if active |
| `ok` | Latest sample succeeded | Status, consecutive failures, four readings and six rule states |
| `stale` | Latest sample failed after earlier success | Keep four last good readings and corresponding alerts. Update consecutive failures and collection alert |
| No health summary | Missing snapshot or unmatched path | Omit SMART metrics for this disk, including `status="absent"`. Disk status and bandwidth remain available |

The four SMART readings are `percentage_used`, `available_spare`, `spare_threshold` and `critical_warning`. `alert_active` of `0` means inactive. A missing row means no rule state was available.

**SMART sampling permission denied**

UBS IO stops polling when all configured paths pass revalidation and every NVMe controller initially returns `-EACCES` (-13) or `-EPERM` (-1). Until the hosting process restarts the client reports permission status per disk. Disk status, capacity and bandwidth remain available.

```text
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="permission_denied"} 1
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 1
```

Monitor `memcache_ubs_io_disk_sample_status{status="permission_denied"} == 1` immediately. This condition bypasses the three-failure threshold and `collection_failure`. Partial denial, path changes, missing device nodes, I/O errors, timeouts and later permission loss still use normal retries.

This state uses health summary code 6 without changing message length. Older MetaService versions ignore it. During rolling upgrades update MetaService before LocalService running the new UBS IO. See [MemCache client metrics dashboard](user_guide/monitoring/MemCache%20Client%20%E6%80%A7%E8%83%BD%E6%8C%87%E6%A0%87%E7%9C%8B%E6%9D%BF.md#smart-sampling-permission-denied) for recovery.

**Disk alert rules**

| `rule` | `severity` | Trigger and recovery | Reading / threshold (%) |
|---|---|---|---|
| `collection_failure` | `warning` | Three consecutive failures. Success resets the count and clears the alert | — |
| `endurance_warning` | `warning` | Two consecutive successful samples with life used at least 80% and below 100%. Clears below 80% or on escalation | Life used / 80 |
| `endurance_critical` | `critical` | Immediate at 100% life used. Clears below 100% | Life used / 100 |
| `device_health` | `warning` | Spare below device threshold or any `critical_warning` bit 0, 2, 3, 4 or 5 set. Clears when all conditions resolve | Remaining spare / device threshold only for low spare |
| `temperature` | `warning` | Follows bit 1 of `critical_warning` | — |
| `media_errors` | `warning` | Cumulative media errors increase. Clears after two successful samples without increase. Establish baseline on first sample or counter rollback | — |

Emit `alert_observed_percent` and `alert_threshold_percent` together only for endurance or low spare alerts. With 8% spare and a 10% threshold, `device_health` reports `8` and `10`.

| `critical_warning` bit | Decimal value | Meaning | Rule |
|---|---|---|---|
| bit 0 | `1` | Available spare below threshold | `device_health` |
| bit 1 | `2` | Abnormal temperature | `temperature` |
| bit 2 | `4` | Reduced reliability | `device_health` |
| bit 3 | `8` | Read-only media | `device_health` |
| bit 4 | `16` | Volatile memory backup failure | `device_health` |
| bit 5 | `32` | Read-only or unreliable persistent memory region | `device_health` |

A `critical_warning` of `6` sets bits 1 and 2, activating `temperature` and `device_health`. With sufficient spare neither emits percentages. Use `bioServer show diskalarm` in the corresponding process for serial number, sample time and media error delta.

The following SMART metrics show three consecutive failures before any success, omitting `# HELP` and `# TYPE`.

```text
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="collection_failure",severity="warning"} 1
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 3
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="unavailable"} 1
```

After an earlier success, three consecutive failures report `stale` and activate `collection_failure` while retaining prior endurance readings and alerts. This excerpt shows 100% life used on the last good sample with both critical endurance and collection failure alerts.

```text
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="collection_failure",severity="warning"} 1
memcache_ubs_io_disk_alert_active{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 1
memcache_ubs_io_disk_alert_observed_percent{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 100
memcache_ubs_io_disk_alert_threshold_percent{rank="0",disk_path="/data/disk0",rule="endurance_critical",severity="critical"} 100
memcache_ubs_io_disk_percentage_used{rank="0",disk_path="/data/disk0"} 100
memcache_ubs_io_disk_sample_failures{rank="0",disk_path="/data/disk0"} 3
memcache_ubs_io_disk_sample_status{rank="0",disk_path="/data/disk0",status="stale"} 1
```

**Client bandwidth and latency**

`operation` is `batch_put`, `batch_get` or `batch_exist`. Successful reports reset window bytes, duration and call count. Failures accumulate until the next report. Zero cumulative bytes suppress `memcache_bandwidth_bytes`, `memcache_bandwidth_bytes_cum_total` and `memcache_bandwidth_bytes_per_sec` for that operation. `batch_exist` tracks only duration and latency.

Here `batch_put` transferred 65536 bytes in 125 ms total, giving `65536 / 0.125 = 524288` B/s.

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_bandwidth_bytes` | gauge | `rank`,`operation`=`batch_put`\|`batch_get` | `BandwidthMetricData::totalBytes` | Bytes successfully transferred in the window |
| `memcache_bandwidth_duration_ms` | gauge | `rank`,`operation`=`batch_put`\|`batch_get`\|`batch_exist` | `BandwidthMetricData::totalDurationMs` | Sum of call durations in the window in milliseconds, dropping fractional milliseconds |
| `memcache_bandwidth_bytes_cum_total` | counter | `rank`,`operation`=`batch_put`\|`batch_get` | `BandwidthMetricData::cumTotalBytes` | Cumulative number of bytes transferred (cumulative since startup) |
| `memcache_bandwidth_duration_ms_cum_total` | counter | `rank`,`operation`=`batch_put`\|`batch_get`\|`batch_exist` | `BandwidthMetricData::cumTotalDurationMs` | Cumulative call duration in milliseconds since startup |
| `memcache_bandwidth_latency_seconds` | gauge | `rank`,`operation`=`batch_put`\|`batch_get`\|`batch_exist`,`quantile`=`P50`\|`P90`\|`P99`\|`Avg` | `BandwidthMetricData::latencyP50`/`P90`/`P99`/`Avg` | Latency in seconds. `P50`, `P90` and `P99` are sample percentiles and `Avg` is the window mean |
| `memcache_bandwidth_bytes_per_sec` | gauge | `rank`,`operation`=`batch_put`\|`batch_get` | `BandwidthMetricData::bytesPerSec` | Successful window bytes divided by cumulative call seconds (B/s), or 0 for zero duration |

**UBS IO resources and per-disk bandwidth**

Capacity and usage aggregate by rank in bytes. When UBS IO is unavailable or resource lookup fails all six totals are zero and disk samples are absent. Each rank reports up to 16 disks. Invalid bandwidth can also appear as zero. The API omits `bandwidthValid`.

| Metric | Type | Labels | Source | Meaning |
|---|---|---|---|---|
| `memcache_ubs_io_disk_capacity_bytes` | gauge | `rank` | `UbsIoMetricData::diskCap` | SSD total capacity |
| `memcache_ubs_io_disk_used_bytes` | gauge | `rank` | `UbsIoMetricData::diskUsed` | SSD used capacity |
| `memcache_ubs_io_mem_capacity_bytes` | gauge | `rank` | `UbsIoMetricData::memCap` | Total memory capacity |
| `memcache_ubs_io_mem_used_bytes` | gauge | `rank` | `UbsIoMetricData::memUsed` | Memory used capacity |
| `memcache_ubs_io_disk_num` | gauge | `rank` | `UbsIoMetricData::diskNum` | Total number of disks |
| `memcache_ubs_io_fault_disk_num` | gauge | `rank` | `UbsIoMetricData::faultDiskNum` | Disks with nonzero status. SMART alerts alone do not count as disk failures |
| `memcache_ubs_io_disk_status` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::status` | UBS IO disk status (0 healthy, 1 faulty). Any nonzero value counts as a fault |
| `memcache_ubs_io_disk_read_bandwidth_bytes_per_sec` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::readBandwidth` | Disk read bandwidth (B/s) |
| `memcache_ubs_io_disk_write_bandwidth_bytes_per_sec` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::writeBandwidth` | Disk write bandwidth (B/s) |
| `memcache_ubs_io_disk_total_bandwidth_bytes_per_sec` | gauge | `rank`,`disk_path` | `UbsIoPerDiskMetric::totalBandwidth` | Combined disk read and write bandwidth (B/s) |

### Error example

Failures such as segment or key count lookup still return `HTTP 200` with a JSON body. Missing client reports or failed disk SMART samples leave other metrics available.

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "Internal server error",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | `Internal server error` on metric generation failure | Global error format |
| `timestamp` | Unix seconds when generating the error response. `0` is a placeholder | Global error format |

## 6 `GET /metrics/summary`

### Purpose

Returns a single-line text summary in fixed field order. It belongs to the statistics summary interface. Fields that are currently unavailable allow return of placeholder values ​​according to the downgrade policy.

The return format is a single line of text, consisting of `key=value` fragments separated by spaces; the field order is fixed, no line breaks, and no JSON packaging.

### curl

```bash
curl "http://127.0.0.1:8000/metrics/summary"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
keys=2 evict=0 rewarm=0 rewarm_fail=0 rewarm_bytes_total=0 rewarm_bytes_current=0 flush_blobs=0 flush_bytes=0 get_hit_dram=0 get_hit_ssd=0 query_hit_keys=0 hbm_used=360KiB/5.0GiB (0.01%) dram_used=0B/5.0GiB (0.00%) ssd_used=0B/0B alloc_req=68 alloc_success=68 alloc_fail=0 batch_alloc_req=0 batch_alloc_success=0 batch_alloc_fail=0 get_req=68 get_success=68 get_fail=0 get_not_found=0 batch_get_req=0 batch_get_success=0 batch_get_fail=0 batch_get_not_found=0 remove_req=0 remove_success=0 remove_fail=0 remove_not_found=0 batch_remove_req=0 batch_remove_success=0 batch_remove_fail=0 batch_remove_not_found=0 remove_all_req=0 remove_all_success=0 remove_all_fail=0 update_state_req=0 update_state_success=0 update_state_fail=0 update_state_not_found=0 batch_update_state_req=0 batch_update_state_success=0 batch_update_state_fail=0 batch_update_state_not_found=0 query_req=12 query_success=11 query_fail=0 query_not_found=1 batch_query_req=3 batch_query_success=3 batch_query_fail=0 batch_query_not_found=1 get_all_keys_req=4 get_all_keys_success=4 get_all_keys_fail=0 exist_key_req=0 exist_key_success=0 exist_key_fail=0 exist_key_not_found=0 batch_exist_key_req=0 batch_exist_key_success=0 batch_exist_key_fail=0 batch_exist_key_not_found=0 mount_req=0 mount_success=0 mount_fail=0 unmount_req=0 unmount_success=0 unmount_fail=0
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| Single line of text | Must be a single line when successful and cannot be split by line breaks | The interface successfully returns |
| format | `key=value` string separated by spaces, field order is fixed | Statistical summary interface contract |
| Successful example fields | Successful example should contain all fields of the current contract | Statistical summary interface contract |
| Fixed field order | in this order: `keys`,`evict`,`rewarm`,`rewarm_fail`,`rewarm_bytes_total`,`rewarm_bytes_current`,`flush_blobs`,`flush_bytes`,`get_hit_dram`,`get_hit_ssd`,`query_hit_keys`,`hbm_used`,`dram_used`,`ssd_used`,`alloc_req`,`alloc_success`,`alloc_fail`,`batch_alloc_req`,`batch_alloc_success`,`batch_alloc_fail`,`get_req`,`get_success`,`get_fail`,`get_not_found`,`batch_get_req`,`batch_get_success`,`batch_get_fail`,`batch_get_not_found`,`remove_req`,`remove_success`,`remove_fail`,`remove_not_found`,`batch_remove_req`,`batch_remove_success`,`batch_remove_fail`,`batch_remove_not_found`,`remove_all_req`,`remove_all_success`,`remove_all_fail`,`update_state_req`,`update_state_success`,`update_state_fail`,`update_state_not_found`,`batch_update_state_req`,`batch_update_state_success`,`batch_update_state_fail`,`batch_update_state_not_found`,`query_req`,`query_success`,`query_fail`,`query_not_found`,`batch_query_req`,`batch_query_success`,`batch_query_fail`,`batch_query_not_found`,`get_all_keys_req`,`get_all_keys_success`,`get_all_keys_fail`,`exist_key_req`,`exist_key_success`,`exist_key_fail`,`exist_key_not_found`,`batch_exist_key_req`,`batch_exist_key_success`,`batch_exist_key_fail`,`batch_exist_key_not_found`,`mount_req`,`mount_success`,`mount_fail`,`unmount_req`,`unmount_success`,`unmount_fail` | Statistical summary interface contract |
| Capacity fields | `hbm_used`, `dram_used`, and `ssd_used` use `used/total (xx.xx%)`. The capacity units are `B`, `KiB`, `MiB`, `GiB`, `TiB`, `PiB`, and `EiB` (base 1024). Values below 10 show one decimal place and other values are rounded to integers. Utilization shows two decimal places. If capacity is zero (for example, SSD is unconfigured), the value is `0B/0B` without a percentage. For exact bytes use `memcache_total_capacity_bytes` and `memcache_allocated_bytes` from `/metrics`. | Stats summary response format |
| per-rank field | When `MmcMetaMetricManager::IsPerRankEnabled()` is turned on, the per-rank field is appended in the form of `<base>_by_rank_<rank>=<val>` after the above fixed field (each rank One item), covering evictions/warming/flush/hits: `evict_by_rank`, `get_hit_dram_by_rank`, `get_hit_ssd_by_rank`, `rewarm_by_rank`, `rewarm_fail_by_rank`, `rewarm_bytes_by_rank`, `rewarm_bytes_current_by_rank`, `flush_blobs_by_rank`, `flush_bytes_by_rank`| per-rank statistical contract |
| Result semantics | `*_success` indicates `MMC_OK`; `*_fail` indicates a real error (including `MMC_DUPLICATED_OBJECT`); `*_not_found` indicates `MMC_UNMATCHED_KEY` and is excluded from failures. Batch fields count API calls, while batch sub-operations also contribute to the corresponding non-batch fields. For a batch call, real errors take precedence; increment Batch `*_not_found` only when there is no real error and a sub-operation returns `MMC_UNMATCHED_KEY`. | Statistical summary interface contract |
| placeholder value strategy | Fields that currently cannot provide real values ​​are still retained in the success body, and `0`, `0B/0B` or null value placeholders can be used | Downgrade rule |

**Field description**

The following table explains field by field in output order.

| field | format | data source | meaning |
|---|---|---|---|
| `keys` | uint | `MmcMetaMetricSnapshot::keyCount` | Currently stored key number |
| `evict` | uint | `MmcMetaMetricSnapshot::evictCount` | Total number of eviction operations |
| `rewarm` | uint | `MmcMetaMetricSnapshot::rewarmCount` | Total number of SSD→DRAM rewarming operations |
| `rewarm_fail` | uint | `MmcMetaMetricSnapshot::rewarmFailCount` | Number of failed warm-up operations |
| `rewarm_bytes_total` | uint (bytes) | `MmcMetaMetricSnapshot::rewarmBytesCount` | Cumulative number of temperature recovery bytes |
| `rewarm_bytes_current` | uint (bytes) | `MmcMetaMetricSnapshot::rewarmBytesCurrent` | The number of bytes currently in transit |
| `flush_blobs` | uint | `MmcMetaMetricSnapshot::asyncFlushBlobAdded` | Asynchronous flush Total number of blobs written to SSD |
| `flush_bytes` | uint (bytes) | `MmcMetaMetricSnapshot::asyncFlushBlobBytes` | Asynchronous flush Total number of bytes written to SSD |
| `get_hit_dram` | uint | `MmcMetaMetricSnapshot::getHitDramCount` | Get The number of keys returned by directly hitting the readable block (HBM/DRAM) without triggering recovery |
| `get_hit_ssd` | uint | `MmcMetaMetricSnapshot::getHitSsdCount` | Number of SSD Get hits that obtained a direct-read lease or successfully moved the key back to memory |
| `query_hit_keys` | uint | `MmcMetaMetricSnapshot::queryHitKeysCount` | Number of keys for which Query/BatchQuery successfully returns a valid query result |
| `hbm_used` | `used/total (xx.xx%)` (human-readable, e.g. `360KiB/5.0GiB (0.01%)`) | `RestUsageSnapshot`(hbm) | HBM used/total capacity and utilization |
| `dram_used` | `used/total (xx.xx%)` (human-readable, e.g. `26GiB/4.1TiB (0.62%)`) | `RestUsageSnapshot`(dram) | DRAM used/total capacity and utilization |
| `ssd_used` | `used/total (xx.xx%)` (human-readable, e.g. `0B/0B`) | `RestUsageSnapshot`(ssd) | SSD used/total capacity and utilization; `0B/0B` without a percentage when no SSD is configured |
| `<op>_req` | uint | `MmcMetaMetricSnapshot::<op>RequestCount` | `<op>` Total number of interface calls |
| `<op>_success` | uint | `MmcMetaMetricSnapshot::<op>SuccessCount` | `<op>` Number of successes (`MMC_OK`) |
| `<op>_fail` | uint | `MmcMetaMetricSnapshot::<op>FailureCount` | `<op>` Number of failures (real errors, including `MMC_DUPLICATED_OBJECT`) |
| `<op>_not_found` | uint | `MmcMetaMetricSnapshot::<op>NotFoundCount` | `<op>` Number of misses (`MMC_UNMATCHED_KEY`), not included in fail |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 7 `GET /metrics/ptracer`

### Purpose

Export the current ptracer raw text output.

### curl

```bash
curl "http://127.0.0.1:8000/metrics/ptracer"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
TIME                   NAME                                    BEGIN          GOOD_END       BAD_END        ON_FLY         P50(us)        P99(us)        P999(us)       AVG(us)        MAX(us)
2026-01-05 14:57:03    TP_MMC_META_PUT                         8              8              0              0              31.880         110.250        131.870        59.379         131.870
2026-01-05 14:57:03    TP_MMC_META_GET                         8              8              0              0              14.820         55.000         62.020         31.398         62.020
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| ptracer text | Keep the current ptracer text output format when successful | The interface returns successfully |
| alloc/free dot | If alloc/free dot is added, it will also be exposed through this interface | ptracer output range |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 8 `GET /role`

### Purpose

Returns the current character text.

### curl

```bash
curl "http://127.0.0.1:8000/role"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
leader
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| `leader` / `standby` / `unknown` | Current role text | HA status mapping result |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 9 `GET /ha_status`

### Purpose

Returns the current HA status text. Returns `unknown` when mapping cannot be stabilized.

### curl

```bash
curl "http://127.0.0.1:8000/ha_status"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
serving
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| `starting` / `standby` / `serving` / `unknown` | Current HA status text | HA status snapshot |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 10 `GET /leader`

### Purpose

Returns whether the leader exists, its address and view version. The `role` field is not included in the response; fields that cannot currently provide stable values ​​are allowed to return default values.

### curl

```bash
curl "http://127.0.0.1:8000/leader"
```

### Request parameters

none

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "present": true,
  "leader_address": "unknown",
  "view_version": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `present` | Whether the existence of the leader can be confirmed currently | HA status snapshot |
| `leader_address` | leader address; fixed when there is no stable source `unknown` | HA status snapshot |
| `view_version` | View version; fixed when no stable source `0` | HA state snapshot |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 11 `GET /query_key?key=...`

### Purpose

Query the metadata information of a single key, including object size, access attributes, and blob distribution information.

### curl

```bash
curl "http://127.0.0.1:8000/query_key?key=key_a"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `key` | String | Yes | The key name to be queried |

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `key` | Current query key | HTTP interface return field |
| `size` | Total object size | `MemObjQueryInfo::size_` |
| `prot` | Deprecated, always 0 | `MemObjQueryInfo::prot_` |
| `numBlobs` | Number of blobs corresponding to the current object | `MemObjQueryInfo::numBlobs_` |
| `valid` | Is the current key valid? | `MemObjQueryInfo::valid_` |
| `blobs` | blob description information list | `MemObjQueryInfo::blobs_` |
| `blobs[].rank` | blob is in rank | `MmcMemBlobDesc::rank_` |
| `blobs[].medium` | The media type string where the blob is located | `MmcMemBlobDesc::mediaType_` |
| `blobs[].gva` | Global virtual address of the blob | `MmcMemBlobDesc::gva_` |
| `blobs[].state` | The status of the blob on the meta side | `MmcMemBlobDesc::state_` |
| `blobs[].leaseTimeoutTtlMs` | Remaining read lease TTL, in milliseconds | `MmcMemBlobDesc::leaseTimeoutTtlMs_` |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 12 `GET /batch_query_keys?keys=...`

### Purpose

Query the metadata information of multiple keys in batches; the field definition of a single key is consistent with `/query_key`.

### curl

```bash
curl "http://127.0.0.1:8000/batch_query_keys?keys=key_a,key_b"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `keys` | String | Yes | comma separated key list |

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the interface level call is successful; in the successful example, it is `true` | Success body contract |
| `data` | Query result array returned in request order | Success body contract |
| `data[].key` | The key | corresponding to the current result is consistent with `/query_key` |
| `data[].size` | The total size of the object | is consistent with `/query_key` |
| `data[].prot` | Deprecated, always 0 | Matches `/query_key` |
| `data[].numBlobs` | The number of blobs corresponding to the current object | is consistent with `/query_key` |
| `data[].valid` | Is the current key valid? | is consistent with `/query_key` |
| `data[].blobs` | blob description information list | is consistent with `/query_key` |
| `data[].blobs[].rank` | blob is in rank | consistent with `/query_key` |
| `data[].blobs[].medium` | The media type string where the blob is located | is consistent with `/query_key` |
| `data[].blobs[].gva` | The global virtual address of the blob | is consistent with `/query_key` |
| `data[].blobs[].state` | The status of the blob on the meta side | is consistent with `/query_key` |
| `data[].blobs[].leaseTimeoutTtlMs` | Remaining read lease TTL, in milliseconds | is consistent with `/query_key` |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the interface level request is successful; the error scenario is fixed to `false` | Global unified error return rules |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 13 `DELETE /key?key=...`

### Purpose

Delete metadata for the specified business KV Cache key in MetaService, and release or demote associated data according to `flags`.

- **Asynchronous release**: Default deletion synchronously removes the index entry; underlying memory and registered SSD replicas are released asynchronously (wait for active leases to be released or expire).
- **SSD scope**: `aggregated` asynchronously attempts deletion only for registered SSD replicas (in-flight, unregistered flushes do not trigger deletion; failures only produce warnings); `separated` retains UBS IO data.
- **Client caches**: REST deletion does not notify clients to clear their process-local GVA tracking caches.

### curl

```bash
# Default deletion: clear the index synchronously; release memory and registered SSD replicas asynchronously.
curl -X DELETE "http://127.0.0.1:8000/key?key=demo_key"

# Lazy deletion: only Demote the key and wait for natural eviction.
curl -X DELETE "http://127.0.0.1:8000/key?key=demo_key&flags=1"

# Retain the SSD replica: release memory-tier blobs and demote the key to SSD-only.
curl -X DELETE "http://127.0.0.1:8000/key?key=demo_key&flags=2"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `key` | String | Yes | Business KV Cache key to delete |
| `flags` | UInt32 | No | Default `0`. `1` enables lazy deletion (`MMC_REMOVE_FLAG_LAZY`), `2` retains SSD on immediate deletion (`MMC_REMOVE_FLAG_KEEP_SSD`). Unknown bits fail. Combined flags use ordinary `LAZY` eviction for memory keys. `KEEP_SSD` takes effect only on immediate fallback such as SSD-only, which succeeds. Sharded LRU (`lruType=sharded_lru`) prioritizes lazy keys in first-marked order within a shard. Cross-shard and candidate list paths cannot guarantee strict FIFO |

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "success": true,
  "message": "key deleted"
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the success scenario is fixed as `true` | The interface successfully returns the convention |
| `message` | Success prompt information | Interface success return convention |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 14 `DELETE /all_keys`

### Purpose

Clear all business KV Cache key metadata currently managed by MetaService and asynchronously release associated data.

- **No `flags` support**: There are no lazy-deletion or SSD-retention options. Clear every key from the index, including keys marked for lazy deletion.
- **Asynchronous release**: `success: true` only means the index has been cleared and background tasks submitted. Active leases must be released or expire.
- **SSD scope**: `aggregated` asynchronously attempts deletion only for registered SSD replicas (in-flight, unregistered flushes do not trigger deletion; failures only produce warnings); `separated` retains UBS IO data.
- **Concurrency and caches**: With `lruType=sharded_lru`, each shard is locked and cleared separately (the operation is not globally atomic). Clients are not notified to clear their local GVA tracking caches.

### curl

```bash
curl -X DELETE "http://127.0.0.1:8000/all_keys"
```

### Request parameters

none

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "success": true,
  "message": "all keys deleted"
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the success scenario is fixed as `true` | The interface successfully returns the convention |
| `message` | Success prompt information | Interface success return convention |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 15 `GET /get_all_keys`

### Purpose

List all object keys.

### curl

```bash
curl "http://127.0.0.1:8000/get_all_keys"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
key_1
key_2
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| One key per line | Returns the key list; spliced ​​line by line, with a newline at the end; when the list is empty, the body can also be empty | The interface successfully returns the convention |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 16 `GET /get_all_segments`

### Purpose

List all `segment_id`. The current version returns text line by line and does not return a JSON array.

### curl

```bash
curl "http://127.0.0.1:8000/get_all_segments"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
rank-0-hbm
rank-1-hbm
rank-0-dram
rank-1-dram
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| One per line `segment_id` | Returns line by line when successful `segment_id` text | Fixed successful body shape |
| `segment_id` naming | naming format is `rank-<rank>-<medium-lower>` | global field rule |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 17 `GET /query_segment?segment=...`

### Purpose

Query the capacity usage information of the specified segment.

### curl

```bash
curl "http://127.0.0.1:8000/query_segment?segment=rank-0-hbm"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `segment` | String | Yes | target `segment_id` |

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `segment` | The queried `segment_id` | interface successfully returns the convention |
| `medium`=`HBM`\|`DRAM`\|`SSD` | segment media type, example is `HBM` or `DRAM` | segment information |
| `total_bytes` | segment total capacity, unit `bytes` | segment information |
| `used_bytes` | Used capacity, unit `bytes` | segment information |
| `remaining_bytes` | Remaining capacity, unit `bytes` | Calculated from total amount and used amount |
| `fragmentation_bytes` | Internal fragmentation, unit `bytes` (total block size minus the sum of active blob logical request bytes) | segment information |
| `remaining_ratio` | Remaining proportion, range `[0,1]` | Calculated from capacity |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 18 `POST /api/v1/drain_jobs`

### Purpose

Drain all HBM and DRAM replicas registered under the source `node_label` to target nodes. This asynchronous endpoint returns `status=submitted` immediately. MetaService runs the migration in the background. Poll `GET /api/v1/drain_jobs/query` for progress and results.

### curl

```bash
curl -X POST "http://127.0.0.1:8000/api/v1/drain_jobs" \
  -H "Content-Type: application/json" \
  -d '{"node_label": "node-a", "target_node_labels": ["node-b"]}'
```

### Request parameters

Request body (`application/json`)

| Field | Type | Required | Description |
|---|---|---|---|
| `node_label` | String | Yes | Nonempty source label. Must exactly match the registered label, use at most 63 UTF-8 bytes, and contain no NUL. |
| `target_node_labels` | Array[String] | No | Target labels, each at most 63 UTF-8 bytes with no NUL. MetaService selects the targets automatically if the field is omitted, `null`, or empty. |
| `max_concurrency` | Integer | No | Maximum concurrent migrations for this job. Defaults to 8 when omitted or `null`. Values below 1 are treated as 1. Maximum value is `UINT32_MAX`. All jobs share 16 migration threads. |

A label can match multiple ranks. MetaService takes the union of matches and uses the valid targets if some labels have no matches. For each memory tier, it excludes source ranks and ranks already draining. Workers drop any target that starts draining during the job and try other candidates. If every candidate becomes unavailable, the migration counts as a failure.

### Successful Examples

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

Successful submission returns a job ID. Poll the endpoint in section 19 for status and migration progress. Terminal states are `done`, `failed`, and `cancelled`.

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether submission succeeded | Standard response format |
| `status` | `submitted` on success | Endpoint |
| `drain_id` | Job UUID used to query progress and statistics in section 19 | `MmcDrainStats::id` |
| `src_ranks` | Ranks to drain | Matched from `node_label` |
| `dst_ranks` | Target ranks. Empty when MetaService selects them automatically. | Matched from `target_node_labels` |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "Missing or invalid 'node_label' in request body",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Always `false` | Standard error format |
| `error_message` | Reason for failure | Endpoint |
| `timestamp` | Time the error response was generated | Standard error format |

| Scenario | HTTP Status Code | `error_message` |
|---|---|---|
| Request body is not valid JSON | 400 | `Invalid JSON body` |
| `node_label` is missing or empty | 400 | `Missing or invalid 'node_label' in request body` |
| `target_node_labels` is not a string array | 400 | `'target_node_labels' must be an array of strings` |
| `max_concurrency` is not an integer or exceeds `UINT32_MAX` | 400 | `'max_concurrency' must be an integer no greater than UINT32_MAX` |
| A source or target label exceeds 63 bytes or contains NUL | 400 | `node label must be at most 63 bytes and contain no NUL` |
| No rank matches the source label | 400 | `no rank matches node_label[<label>]` |
| No rank matches any specified target label | 400 | `no rank matches target_node_labels` |
| MetaService is unavailable or encounters a runtime error | 200 | For example, `meta service unavailable` |

If source and target ranks overlap, submission can return HTTP 200 and the background job can subsequently become `failed`. Use the query endpoint for migration results.

## 19 `GET /api/v1/drain_jobs/query`

### Purpose

Query the ranks currently draining and the status and statistics of asynchronous Drain jobs.

MetaService stores job records in memory and clears them on restart. Query a job by `drain_id`. Frozen ranks remain draining after completion or cancellation until the entire rank is unregistered.

### curl

```bash
# Query the job using the drain_id returned at submission (recommended).
curl "http://127.0.0.1:8000/api/v1/drain_jobs/query?drain_id=3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73"
# Omit drain_id to return all jobs.
curl "http://127.0.0.1:8000/api/v1/drain_jobs/query"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `drain_id` | String | No | Job UUID returned by `POST /api/v1/drain_jobs`. When provided, the endpoint returns that job only, or HTTP 404 if it cannot find it. |

### Successful Examples

For a single `drain_id`, each statistic is a top-level field.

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

An unknown `drain_id` returns **404 Not Found**.

```json
{
  "success": false,
  "error_message": "drain job not found, drain_id=3f2a9c1d-...",
  "timestamp": 1794368042
}
```

Omit `drain_id` to list all jobs.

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

Example with no recorded jobs and no draining ranks

```json
{
  "success": true,
  "draining_ranks": [],
  "count": 0,
  "drains": []
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request succeeded | Standard response format |
| `draining_ranks` | Current draining ranks in ascending order | `MmcGlobalAllocator::GetDrainingRanks` |
| `count` | Number of draining ranks | Length of `draining_ranks` |
| `drain_id` | Job UUID. A top-level field when querying a single job. | `MmcDrainStats::id` |
| `status` | `submitted` means queued or running. `done` means the migration process finished. `failed` means the job failed. `cancelled` means the job stopped after cancellation. | `MmcDrainStats::status` |
| `total_keys` / `total_blobs` | Keys and blobs scheduled for migration, counting source HBM and DRAM replicas only | Snapshot and migration plan |
| `moved_blobs` / `moved_bytes` | Blobs and bytes already moved, available while the job runs | Migration progress |
| `successful_keys` | Keys with all planned replicas migrated and no subsequent whole-key removal by this task’s OOM retries | At completion |
| `evicted_keys` | Fully migrated keys subsequently removed in full by this task’s OOM retries. Exclude partial releases. Count each key once and keep transferred blobs and bytes in totals | At completion |
| `skipped_keys` | Keys skipped because source replicas disappeared or for similar reasons | Final totals |
| `failed_keys` | Keys that failed for reasons other than insufficient space, such as no eligible target or a copy error | Final totals |
| `oom_keys` | Keys that remained unmigrated for lack of space after evicting cold replicas in LRU order on target and draining ranks and retrying | Final totals |
| `cancelled_keys` | Keys with replicas whose first attempt or subsequent out-of-memory retry did not run because the job was cancelled | Final totals |
| `drains` | Status and statistics for all jobs. Returned only when `drain_id` is omitted. | `MmcMetaManager::GetDrainStats` |

A job can reach `done` with nonzero `failed_keys` or `oom_keys`. When a job completes or is cancelled, each scheduled key falls into one outcome category. Successfully transferred replicas contribute to `moved_blobs` and `moved_bytes`.

## 20 `POST /api/v1/drain_jobs/cancel`

### Purpose

Set the cancellation flag on a running Drain job and return immediately. Workers check the flag before taking the next blob. Replicas already migrated stay in place. Frozen source ranks remain draining until the entire rank is unregistered.

### curl

```bash
curl -X POST "http://127.0.0.1:8000/api/v1/drain_jobs/cancel" \
  -H "Content-Type: application/json" \
  -d '{"drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73"}'
```

### Request parameters

Request body (`application/json`)

| Field | Type | Required | Description |
|---|---|---|---|
| `drain_id` | String | Yes | UUID returned by `POST /api/v1/drain_jobs` for the job to cancel |

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "success": true,
  "status": "cancelling",
  "drain_id": "3f2a9c1d-7b4e-4a51-9c02-8d1f6e5b0a73"
}
```

`cancelling` indicates acceptance of the request. Poll the query endpoint in section 19 until the job reaches a terminal state. In-flight blob attempts and RPCs finish first. If cancellation stops the migration, the query returns `cancelled`.

### Example of error

| Scenario | HTTP Status Code | `error_message` |
|---|---|---|
| Request body is not valid JSON | 400 | `Invalid JSON body` |
| `drain_id` is missing or empty | 400 | `Missing or invalid 'drain_id' in request body` |
| Unknown `drain_id` | 404 | `drain job not found, drain_id=<uuid>` |
| Job has already reached `done`, `failed`, or `cancelled` | 409 | `drain job already finished, drain_id=<uuid>` |

## 21 `GET /api/v1/segments/status?segment=...`

### Purpose

Query the status of the specified segment. The current version only returns `OK`.

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/segments/status?segment=rank-0-hbm"
```

### Request parameters

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `segment` | String | Yes | target `segment_id` |

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "success": true,
  "segment": "rank-0-hbm",
  "status": 1,
  "status_name": "OK"
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Interface call success mark; when successful, it is `true` | Success body contract |
| `segment` | Queryed `segment_id` | Request parameter echo |
| `status` | Current status code; the current version is fixed to `1` | Current interface behavior |
| `status_name` | Current state name; current version is fixed to `OK` | Current interface behavior |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 22 `GET /api/v1/capacity/usage`

### Purpose

Returns overall capacity usage. The media mapping relationship is `HBM -> npu`, `DRAM -> cpu`; if there is no corresponding media, `0` is returned and is not considered an error.

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/capacity/usage"
```

### Request parameters

none

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `timestamp` | Successful response timestamp; `0` in the example is a placeholder value, and the field with the same name in the error response indicates the error response generation time | Extended interface common field |
| `data_source_ready` | Whether the underlying data source is ready | Statistics interface downgrade rules |
| `degraded` | Return whether it is currently downgraded | Statistical interface downgrade rule |
| `npu` | HBM dimension capacity statistics | `HBM -> npu` Mapping rules |
| `cpu` | DRAM dimension capacity statistics | `DRAM -> cpu` Mapping rules |
| `*_bytes` | Capacity field units are all `bytes` | Global unit rule |
| `usage_ratio` | Use scale, range `[0,1]` | Global unit rules |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 23 `GET /api/v1/capacity/segment_remaining`

### Purpose

Returns the remaining capacity of each segment.

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/capacity/segment_remaining"
```

### Request parameters

none

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `timestamp` | Successful response timestamp; `0` in the example is a placeholder value, and the field with the same name in the error response indicates the error response generation time | Extended interface common field |
| `data_source_ready` | Whether the underlying data source is ready | Statistics interface downgrade rules |
| `degraded` | Return whether it is currently downgraded | Statistical interface downgrade rule |
| `segments` | segment remaining capacity list | interface successful return agreement |
| `segment_name` | segment name, format `rank-<rank>-<medium-lower>` | global field rule |
| `total_bytes` / `used_bytes` / `remaining_bytes` / `fragmentation_bytes` | Capacity field units are `bytes` | Global unit rule |
| `remaining_ratio` | Remaining proportion, range `[0,1]` | Global unit rule |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 24 `GET /api/v1/analysis/alloc_free_latency`

### Purpose

Returns ptracer text results related to alloc/free latency. This interface displays alloc/free related statistical rows, and the data source is consistent with `/metrics/ptracer`.

### curl

```bash
curl "http://127.0.0.1:8000/api/v1/analysis/alloc_free_latency"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
TIME                   NAME                                    BEGIN          GOOD_END       BAD_END        ON_FLY         P50(us)        P99(us)        P999(us)       AVG(us)        MAX(us)
2026-01-05 14:57:03    TP_MMC_META_ALLOC                         8              8              0              0              31.880         110.250        131.870        59.379         131.870
2026-01-05 14:57:03    TP_MMC_META_REMOVE                         8              8              0              0              14.820         55.000         62.020         31.398         62.020
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| alloc/free related ptracer rows | returns alloc/free related statistical rows, the text format is consistent with ptracer output | The interface successfully returns the convention |
| `TP_MMC_META_ALLOC` / `TP_MMC_META_REMOVE` | ptracer dotted names in the example | ptracer output |
| `P50(us)` / `P99(us)` / `P999(us)` / `AVG(us)` / `MAX(us)` | Delay statistics field, the units are `us` | ptracer output |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 25 `GET /kv_events/status`

### Purpose

Returns the running status and statistics of KV Event Publisher.

### curl

```bash
curl "http://127.0.0.1:8000/kv_events/status"
```

### Request parameters

none

### Successful Examples

`application/json; charset=utf-8`:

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

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `enabled` | KV Event function is enabled (configuration + build switch) | Runtime status |
| `publisher_active` | Whether the publishing thread is running normally | Real-time status |
| `published_batches` | Total number of batches released | Cumulative statistics |
| `published_events` | Total number of published events | Cumulative statistics |
| `published_by_type` | Release statistics grouped by event type (stored / removed / cleared) | Cumulative statistics |
| `published_by_medium` | Release statistics grouped by storage medium (hbm/dram/ssd/unknown) | Cumulative statistics |
| `last_sequence` | Last released ZMQ serial number | Real-time status |
| `dropped_events` | Total number of events discarded due to queue full | Cumulative statistics |
| `dropped_stored_events` | Number of discarded stored type events | Cumulative statistics |
| `dropped_high_priority_events` | Number of discarded high priority events (removed/cleared) | Cumulative statistics |
| `skipped_unparsed_keys` | Number of keys that cannot be parsed into hash | Cumulative statistics |
| `queue_size` | Number of events in the current queue | Real-time status |
| `queue_capacity` | Maximum queue capacity (configuration value) | Configuration parameters |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; here is only a format example | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 26 `POST /memory/evict`

### Purpose

Evict the specified KV cache. Determine behavior based on the `locations` field:

- **`locations` or `locations` is not specified as `null`**: Delete key globally (all levels)
- **With non-null `locations`**, only DRAM to SSD eviction is supported. Release DRAM directly if SSD space is insufficient. Skip missing keys, keys without eligible DRAM replicas, active soft pins and active DRAM read/write leases. Unfinished DRAM writes alone are reclaimable after write lease expiry.

### curl

```bash
# Delete globally (without specifying locations)
curl -X POST "http://127.0.0.1:8000/memory/evict" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4..."]}'

# Global lazy deletion (locations omitted, flags=1)
curl -X POST "http://127.0.0.1:8000/memory/evict" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4..."], "flags": 1}'

# Evict DRAM replicas with locations specified
curl -X POST "http://127.0.0.1:8000/memory/evict" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4..."], "locations": ["LocalCPUBackend"]}'
```

### Request parameters

The request body is in JSON format:

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `chunk_hashes` | Array[String] | Yes | List of chunk hashes to evict |
| `locations` | Array[String] | No | Omit or set to `null` for global removal. Only non-null presence selects eviction mode. List contents do not select media |
| `flags` | UInt32 | No | Global deletion only. Default `0`, `1` lazy, `2` retain SSD. Unknown bits fail. Combined flags preserve ordinary lazy eviction for memory and keep SSD only on immediate fallback such as SSD-only. Nonzero flags with `locations` fail. Explicit `0` equals omission. Lazy FIFO follows first marking within each shard only |

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "status": "success",
  "num_evicted": 1,
  "num_marked": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `status` | Operation status; always `success` on success | Successful response contract |
| `num_evicted` | With non-null `locations`, count distinct keys accepted for release or demotion, excluding skips even if asynchronous work remains. Global deletion counts memory released by `KEEP_SSD` and full immediate deletion on SSD-only lazy fallback. Repeating `KEEP_SSD` on SSD-only with or without `LAZY` changes neither count | Success response |
| `num_marked` | Memory chunks marked lazy only. They remain accessible until pressure causes natural eviction. Always `0` with non-null `locations` | Success response |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; such as `Invalid JSON body`, `Missing 'chunk_hashes' in request body`, etc. | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 27 `POST /memory/prefetch`

### Purpose

Prefetch the specified KV cache. Front-load data from lower tiers (such as SSD) to higher tiers (such as DRAM) to speed subsequent access.

### curl

```bash
curl -X POST "http://127.0.0.1:8000/memory/prefetch" \
  -H "Content-Type: application/json" \
  -d '{"chunk_hashes": ["a1b2c3d4...", "e5f6g7h8..."], "lookup_id": "req_001"}'
```

### Request parameters

The request body is in JSON format:

| Parameter name | Type | Required | Description |
|---|---|---|---|
| `chunk_hashes` | Array[String] | Yes | Chunk hash list to be prefetched |
| `lookup_id` | String | No | Prefetch request identifier, used for tracking; if not specified, returns an empty string |

### Successful Examples

`application/json; charset=utf-8`:

```json
{
  "status": "prefetch_started",
  "lookup_id": "req_001",
  "num_chunks": 2
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `status` | Operation status; fixed to `prefetch_started` when successful | The interface successfully returns |
| `lookup_id` | Request identifier, echo the value passed in by the client | Request parameter echo |
| `num_chunks` | The number of chunks prefetched this time | The interface successfully returns the convention |

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "actual error reason",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|---|---|---|
| `success` | Whether the request is successful; the error scenario is fixed to `false` | Global unified error return rule |
| `error_message` | Actual error cause; such as `Invalid JSON body`, `Missing 'chunk_hashes' in request body`, etc. | Global error return format rules |
| `timestamp` | Timestamp field in error return format | Global error return format rules |

## 28 `GET /livez`

### Purpose

Lightweight survival probe, designed for Kubernetes probes (exec + curl). It only determines that the process is alive and that the HTTP server can handle the request. It does not perform HA status query, lock, or serialize JSON. When the process is frozen by `SIGSTOP`, the handler cannot be executed, and the probe times out and fails → triggers a container restart.

### curl

```bash
curl "http://127.0.0.1:8000/livez"
```

### Request parameters

none

### Successful Examples

`text/plain; charset=utf-8`:

```text
ok
```

**Explanation**

| Content | Meaning | Source |
|---|---|---|
| `ok` | The body returned is fixed when the process is alive and the HTTP server processes the request normally. | The interface successfully returns the convention |
| success `Content-Type` | `text/plain; charset=utf-8` | The interface successfully returns the convention |
| HTTP status code | Fixed `200` | Interface successful return convention |

### Error example

No JSON error response. When the process is abnormal (such as `SIGSTOP`, deadlock, crash), a response cannot be returned. The probe side will show a timeout or connection failure, and the above body will not be returned.

## 29 `GET /api/v1/mf/cluster_status`

### Purpose

Returns a MemFabric cluster status view: the config store server state machine, sets of live and reconnected ranks, heartbeat freshness, and
a group manager link summary. The default response is a **summary view** (`linkSummary` counts only, without abnormal-link details).
It omits the full link matrix and has O(N) output size, supporting continuous polling by Prometheus or dashboards at 30-second intervals.
When `linkSummary.abnormalLinks > 0`, append `?unstable=true` to retrieve abnormal-link details in `unstableLinks`.

- Optional query parameter `unstable`: only the exact value `true` takes effect. Other values (`false`, misspellings, etc.) are treated as if the parameter were absent, **without an error**. Other unknown query
  parameters are also ignored.
- An empty `mf_cluster` array (`[]`) means this process has no config store. This is a normal response (`status: "ok"`), distinct from an error response.

### curl

```bash
# Default: summary view (without unstableLinks details)
curl "http://127.0.0.1:8000/api/v1/mf/cluster_status"

# Drill down: abnormal-link details (useful when abnormalLinks > 0)
curl "http://127.0.0.1:8000/api/v1/mf/cluster_status?unstable=true"
```

### Request parameters

| Parameters         | Type     | Selected | Description                                                                                      |
|------------|--------|----|---------------------------------------------------------------------------------------------|
| `unstable` | string | No | Only the exact value `true` adds `unstableLinks` details and, if truncated, `unstableTruncated` to `groupManager`. Other values are equivalent to omitting the parameter. |

### Successful example

`application/json; charset=utf-8`:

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

**Explanation**

Server-level fields:

| Field | Meaning |
|----------------------------|----------------------------------------------------------------------------------------|
| `status` | Always `ok`; see the error example below for error scenarios |
| `mf_cluster` | Array of stores; may be empty (no store, not an error) |
| `server.state` | Main server state machine: `SS_INITED` / `SS_RECOVERING` / `SS_RECOVERED` / `SS_NORMAL` / `SS_EXITED` |
| `server.worldSize` | Agreed cluster size, fixed when the first rank connects. Before it is fixed, the value is `4294967295` (`UINT32_MAX`); serialization as `-1` is deferred. |
| `server.listen` | Config store server listening address (`ip:port`) |
| `server.backendAliveRanks` | Live ranks at the backend layer, in ascending order |
| `server.aliveRanks`        | Rank set (up-sequence); non-conformity with `backendAliveRanks` is "connected but backend dead" half-dead                    |
| `server.reconnectedRanks` | Ranks that have reconnected since startup |
| `server.lastHeartbeat[]` | Heartbeat freshness per rank: `{"rank": uint, "sinceLastMs": int64}`. The interval is in milliseconds since the last heartbeat; entries are sorted by rank in ascending order. |
| `groupManager` | `null` when this process has no group manager |

groupManager-level fields:

| Field | Meaning |
|------------------------------|--------------------------------------------------------------------------------------------------------|
| `maxRanks` | Group manager matrix capacity |
| `ranks[]` | Non-IDLE rank states: `{"rank": uint, "state": "RANK_CHECKED_IN"/"RANK_ACTIVE"}`, sorted by rank in ascending order |
| `linkSummary.activeRanks` | Number of ranks in `RANK_ACTIVE` |
| `linkSummary.connectedLinks` | Number of links in `LINK_CONNECTED`, counted as ordered pairs |
| `linkSummary.expectedLinks` | Expected link count: `activeRanks × (activeRanks − 1)`. Uses activeRanks rather than worldSize so incomplete joins do not reduce the completion rate. |
| `linkSummary.completionRate` | `connectedLinks / expectedLinks`, in `[0,1]`; returns `1.0` when `expectedLinks` is 0 |
| `linkSummary.abnormalLinks` | Number of links whose endpoint ranks are both live (in `aliveRanks`) but whose state is not `LINK_CONNECTED`. Excludes expected IDLE links with a dead peer. Values above 0 warrant drilling down with `?unstable=true`. |
| `unstableLinks[]` | Abnormal-link details, **included only with `?unstable=true`**. Absent from the default response; inclusion rules follow. |

unstableLinks inclusion rules (the union of these conditions, evaluated in a single server-side traversal of the link matrix):

- Condition 1: The link is in an intermediate state: `LINK_EXCHANGING` / `LINK_EXCHANGED` / `LINK_CONNECTING` (being established or potentially stuck; remaining in `EXCHANGED` is abnormal).
- Condition 2: The link is `LINK_IDLE` and **both endpoint ranks are live** (a missing expected connection). IDLE links with a dead endpoint are expected and excluded.
- `LINK_CONNECTED` links are excluded. Link-flapping detection belongs to the event/log layer; snapshots have no history.

Each entry contains:

| Field | Meaning |
|---------------|------------------------------------------------------------------------------|
| `src` / `dst` | Source/destination rankId |
| `state` | Current link state: `LINK_IDLE` / `LINK_EXCHANGING` / `LINK_EXCHANGED` / `LINK_CONNECTING` |
| `retry` | Retry count for the current transition |
| `elapsedMs` | Milliseconds spent in the current state; `-1` for an IDLE disconnected link with no active transition |

**Output size limit**: `unstableLinks` contains at most **256** entries (`kUnstableLinksMaxEntries`, defined in
MemFabric `smem_tcp_config_store_server.h`). Excess entries are truncated after sorting by `(retry descending, elapsedMs descending)`
(most likely to be in front of the line of death) and add `"unstableTruncated": <omitted count>` to the response (only when cut-off actually occurs).
This limit is part of the public behavior contract; changes require a documentation update.

Example fields added to `groupManager` with `?unstable=true`:

```json
"unstableLinks": [
{"src": 5, "dst": 8, "state": "LINK_EXCHANGING", "retry": 2, "elapsedMs": 4100}
],
"unstableTruncated": 127
```

### Error example

`application/json; charset=utf-8`:

```json
{
  "success": false,
  "error_message": "internal server error",
  "timestamp": 0
}
```

**Explanation**

| Field | Meaning | Source |
|-----------------|----------------------------------------------------------------------------------------------|------------|
| `success` | Whether the request succeeded; always `false` for errors | Global error response rules |
| `error_message` | Actual error reason. Returns `internal server error` when an underlying call returns a code other than `SMEM_OK` or `SMEM_NOT_EXIST`, or JSON parsing fails. | Global error response format rules |
| `timestamp` | Error response generation time; `0` in this example is a placeholder | Global error response format rules |

Note: No config store in this process **is not an error**. The response is `status: "ok"` with `mf_cluster: []`.
