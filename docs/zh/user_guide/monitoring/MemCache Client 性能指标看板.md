# MemCache Client performance dashboard

## 1. 简介

MemCache provides open boxes to use **Client end indicator panel**, core dimensions indicators such as BATCH_PUT / BATCH_GET operation timed out, data transfer bandwidth, and UBS IO storage resources that cover each Rank. The panel indicator data are derived from the indicator capture framework embedded in the Client end, reported to Meta Service through the 30s cycle Push and exposed in Prometheus format via the `/metrics` endpoint.

> **Prerequisites**: For Prometheus + Grafana deployment and initial integration, first see the [MemCache integration with Grafana + Prometheus guide](https://ascend-memcache.readthedocs.io/zh-cn/latest/user_guide/monitoring/memcache%E5%AF%B9%E6%8E%A5Grafana%2BPrometheus%E4%BD%BF%E7%94%A8%E6%95%99%E7%A8%8B/).

## 2. 看板导入

### 2.1 配置 Prometheus

在 `prometheus.yml` 中添加指向 `/metrics` 端点的 scrape 配置：

```yaml
scrape_configs:
  - job_name: 'memcache-client'
    scrape_interval: 15s
    static_configs:
      - targets: ['<meta_host>:<port>']
    metrics_path: '/metrics'
```

### 2.2 导入 Grafana

1. Adds the Prometheus as the data source.
2. Import preset Dashboard:[example/metrics/memcache_dashboard_client_metrics.json](https://gitcode.com/Ascend/memcache/blob/master/example/metrics/memcache_dashboard_client_metrics.json).

## 3. 看板概览

### 3.1 PUT / GET Performance（30s Window）

用于观察各 Rank Client 端 30 秒窗口内的 PUT/GET 操作延时和瞬时带宽。

| 面板 | 对应操作 | 说明 |
|------|----------|------|
| **Get Latency** | BatchGet 操作 | Client 端 30 秒窗口内 BatchGet 操作的延迟分位数（P50 / P90 / P99 / Avg），单位秒 |
| **Get Bytes** | BatchGet 操作 | Client 端 30 秒窗口内 BatchGet 操作的传输字节数（totalBytes） |
| **Get Bandwidth** | BatchGet 操作 | Client 端 30 秒窗口内 BatchGet 操作的瞬时带宽（B/s） |
| **Put Latency** | BatchPut 操作 | Client 端 30 秒窗口内 BatchPut 操作的延迟分位数（P50 / P90 / P99 / Avg），单位秒 |
| **Put Bytes** | BatchPut 操作 | Client 端 30 秒窗口内 BatchPut 操作的传输字节数（totalBytes） |
| **Put Bandwidth** | BatchPut 操作 | Client 端 30 秒窗口内 BatchPut 操作的瞬时带宽（B/s） |

每个延迟面板按 `rank` × `quantile` 维度展示多条曲线：**P50 / P90 / P99 / Avg**，带宽面板按 `rank` 维度展示。可通过 Rank 筛选聚焦特定节点，通过 Quantile 筛选不同分布曲线。

### 3.2 PUT / GET Performance（Cumulative）

用于观察各 Rank Client 端自进程启动以来的累计传输量和生命周期平均吞吐。

| 面板 | 内容 | 说明 |
|------|------|------|
| **Cumulative Latency** | 累计 IO 耗时 | 进程启动以来总 IO 耗时（秒） |
| **Cumulative Bytes** | 累计传输字节数 | 进程启动以来总传输字节数 |
| **Cumulative Bandwidth** | 生命周期平均带宽 | 生命周期平均吞吐率（B/s） |

累计面板按 `rank` × `operation` 维度展示（batch_put / batch_get），支持 `$rank` 过滤。

### 3.3 UBS IO Storage

用于观察各 Rank Client 端 UBS IO WriteCache 的存储资源使用率、盘健康状态及每盘带宽。

| 面板 | 指标内容 | 说明 |
|------|----------|------|
| **SSD Capacity & Usage** | SSD 总容量 vs 已使用量 | 展示 `disk_capacity_bytes` 和 `disk_used_bytes`，观察 SSD 空间水位 |
| **Memory Capacity & Usage** | 内存总容量 vs 已使用量 | 展示 `mem_capacity_bytes` 和 `mem_used_bytes`，观察内存空间水位 |
| **Per-Disk Read Bandwidth** | Bandwidth per Disk (B/s) | Show read-and-pull with `disk_path` tags, fast track-read slow drive |
| **Per-Disk Write Bandwidth** | Bandwidth per disc (B/s) | `disk_path` displays written-off as a tag-by-disk, fast-positioned slow drive |
| **Per-Disk Total Bandwidth** | Total bandwidth per plate (B/s) | Show the total throughput as `disk_path` tag by disk (read-write total) |
| **Disk Count & Faults** | 总盘数 vs 故障盘数 | 监控盘健康，故障盘数 > 0 触发告警 |

所有面板均支持 `$rank` 筛选，每盘带宽面板额外支持 `$disk_path` 筛选。

### 3.4 效果图展示

![image.png](https://raw.gitcode.com/user-images/assets/10261984/fa5e1ff3-0e1e-496f-82c4-f79b502e199d/image.png 'image.png')

![image.png](https://raw.gitcode.com/user-images/assets/7672915/1e883311-f43e-4c2d-81b6-92b6afbe443b/image.png 'image.png')

## 4. 看板使用方法

### 4.1 变量筛选

看板顶部提供四个下拉筛选器：

| 变量 | 说明 | 用法 |
|------|------|------|
| **Datasource** | 选择 Prometheus 数据源 | 导入时自动匹配，无需手动调整 |
| **Rank (Client)** | 按 Client Rank 筛选，支持多选/全选 | 影响下方所有面板（窗口带宽/延迟 + 累计 + UBS IO）。逐 Rank 勾选可定位单节点异常 |
| **Quantile** | 按延时分位数筛选，支持多选/全选 | 仅影响 30s Window 延迟面板（Get Latency / Put Latency），可取值为 `P50`、`P90`、`P99`、`Avg` |
| **Disk Path** | 按块设备路径筛选，支持多选/全选 | 仅影响 Per-Disk 带宽面板（读/写/总带宽） |

### 4.2 图例说明

所有面板图例以 Table 模式显示在底部，自动计算 **mean**（窗口均值）和 **lastNotNull**（最新非空值）。鼠标悬停时以 multi 模式同时展示所有序列当前值。

- 延迟面板：`{{rank}} @ {{quantile}}`
- 带宽面板：`{{rank}} @ {{operation}}`
- 容量面板：`{{rank}} @ capacity` 和 `{{rank}} @ used` 双曲线对比
- 每盘带宽面板：`{{rank}} @ {{disk_path}}`
- 盘健康面板：`{{rank}} @ total` 和 `{{rank}} @ fault` 双曲线对比

### 4.3 刷新策略

看板默认每 10 秒自动刷新，可通过右上角下拉框调整。

## 5. 性能问题排查指南

### 5.1 延时异常排查

**场景一：Client 传输延时偏高**

1. Open **Get Latency** / **Put Latency** Panel (30s Windows).
2. Checks `P99` and `Avg` only through the Quantile drop-down box to see whether the tail delay continues to go up.
3. Checking through the Rank drop-down box to distinguish between global deterioration or single nodes anomalies.
4. P99 significantly above P50: There may be occasional large key operations or network shaking.
5. Single node anomaly: Check the network link state or load of the node.

**场景二：所有 Rank 延迟同步升高**

1. 可能原因：
   - Meta end-processing bottlenecks cause Client to wait.
   - Network congestion (consolidated bandwidth panel confirmation).
2. Cross-validation: Checks whether the time-delay panel on Meta is rising simultaneously.

### 5.2 带宽异常排查

**场景一：带宽突降**

1. Open **Get Bandwidth** / **Put Bandwidth** Panel (30s Windows).
2. Watch if the respective Rank bandwidth curves drop simultaneously.
3. 同步下降的可能原因：
   - There was an overall decline in business flows.
   - Network congestion or chain failure.
   - Meta end-processing bottlenecks cause Client to wait.
4. Single Rank Decline: Checks if the Client process is alive and the network links are normal.

**场景二：各 Rank 带宽不均衡**

1. Open **Get Bandwidth** / **Put Bandwidth** Panel.
2. Rank-by-Rank contrast bandwidth distribution, positioning hot spots Rank.
3. Cross-check to see if this Rank's delay panel is raised simultaneously.

### 5.3 累计指标异常排查

1. Open **Cumulative Latency** / **Cumulative Bytes** Panel.
2. Curves should be increased in a single tort. If they drop or are zero, this means that Client is restarted.
3. Open **Cumulative Bandwidth** Panel.
4. The average bandwidth of the life cycle continues to decline: it indicates large flows at an early stage of the process and declines at a later stage.
5. The system is stable when the cumulative amount of the transfer is consistent with the trend in window bandwidth.

### 5.4 UBS IO 存储异常排查

**场景一：SSD 使用率持续增长**

1. Open **SSD Capacity & Usage** Panel.
2. Watch if the growth rate of the `used` curve is abnormal.
3. 可能原因：
   - Writing traffic surged and failed to clear outdated data in a timely manner.
   - SSD Disc failure leading to reduced available capacity (jointly) **Disk Count & Faults** Panel cross-checked.
4. Check to see if the PUT bandwidth panel for Rank is rising simultaneously; login to confirm the actual usage of the SSD mount point.

**场景二：内存使用率异常偏高**

1. Open **Memory Capacity & Usage** Panel.
2. Possible cause: The WriteCache memory pool is configured too small, or there is a memory leak (observation of a single-twice increase in the `used` curve).
3. Queries: Checks the contents of the Client process.

**场景三：单盘读写带宽显著低于其他盘**

1. Open **Per-Disk Read/Write/Total Bandwidth** Panel.
2. A disc-by-board comparison via the `$disk_path` drop-down box.
3. One plate bandwidth is much lower than the others, and it appears that hardware is poor (low drive).

**场景四：盘故障**

1. Open **Disk Count & Faults** Panel.
2. `fault` curve > 0 indicates that there is a malfunction disk.
3. 故障定位：
   - The `$rank` filter determines the node at which point the failure occurred.
   - View the `memcache_client_ubs_io_disk_status` indicator to determine the specific malfunction disk.
4. Handling measures: Login to the corresponding node, check the state of the corresponding piece of equipment under `/dev/` and replace the hardware as necessary.

**Scenario 5. Investigate NVMe SMART alerts**

1. Query `memcache_ubs_io_disk_alert_active == 1` in Prometheus. Locate the path by `rank` and `disk_path` and check `rule` and `severity`.
2. Inspect `memcache_ubs_io_disk_sample_status` and `memcache_ubs_io_disk_sample_failures` for that path. When `stale`, endurance and spare use the last good reading. Check report age with `memcache_metric_stale`.
3. On the rank’s node run `bioServer show diskalarm` in the UBS IO process. Use the configured path to find controller, serial number, alert start time, error code and previous, current and incremental media error counts.

#### SMART sampling permission denied

Query the following Prometheus expression and locate affected processes and disks by `rank` and `disk_path`.

```promql
memcache_ubs_io_disk_sample_status{status="permission_denied"} == 1
```

All controllers denied the first read and the SMART thread exited. `sample_failures` stays at 1. `alert_active` cannot detect this condition. The disk may still function normally.

1. Search LocalService UBS IO logs (`ubsio.log.path`, default `/var/log/ubsio`) for `Disk SMART sampling disabled: reason=permission`. `first_error=-13` means `EACCES` and `first_error=-1` means `EPERM`. Both indicate restricted permissions. Neither proves whether the container is privileged.
2. Use `bioServer show diskalarm` to find the controller and per-disk errors. Replace `/dev/nvmeX` with the actual controller and run `nvme smart-log /dev/nvmeX` on the host and in the container with LocalService credentials. If the host also fails check the device and host policy first.
3. For container-only failures have the administrator check read-only character device mapping and user read access. If opening succeeds but admin commands fail, check `NVME_IOCTL_ADMIN_CMD` authorization. [Docker `rwm`](https://docs.docker.com/engine/containers/run/#runtime-privilege-and-linux-capabilities) controls only device reads, writes and node creation. [Some kernels](https://github.com/torvalds/linux/blob/v4.19/drivers/nvme/host/core.c#L1143-L1153) also check `CAP_SYS_ADMIN`. Have an administrator evaluate that risk or monitor SMART independently on the host if policy prohibits access.
4. After the container query succeeds restart the affected LocalService. Wait for a new report and verify `status="ok"` equals 1 and `sample_failures` equals 0 on the same disk. Permission changes and dashboard refreshes alone cannot restart sampling.

## 6. 注意事项

1. **编译要求**：Client 指标采集默认开启，无需额外配置开关。

2. **指标时效性**：
   - Clientend collects and reports a snapshot of indicators at every 30s to Meta.
   - Meta ends more than 90s unupdated Client indicator automatically tags and clears as stale.
   - The panel shows aggregate values for the most recent reporting cycle, non-real-time instantaneous values.
   - Each disc bandwidth is sampled by the UBS IO library on a 200 ms cycle, and Clint collects the latest sample values.

3. **上报失败处理**：窗口计数器仅在 RPC SyncCall 成功后 Reset，失败时数据自动累积至下个周期，不丢数据。

4. **Dashboard 兼容性**：看板 JSON 基于 Grafana schema v39，建议使用 Grafana 9.x 及以上版本。
