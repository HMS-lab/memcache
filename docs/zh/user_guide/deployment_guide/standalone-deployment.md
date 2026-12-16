# Standalone deployment guide

## Overview

Standalone deployment separates memory providers and consumers. One **provider** per machine owns its DRAM pool. One **proxy** per card consumes that pool.

| Role | MemCache component | Key setting | Processes |
| --- | --- | --- | --- |
| provider | Independent LocalService started with the `provider` role | `LocalConfig.dram_size > 0` | One per host |
| proxy | LocalService embedded in inference or a standalone per-card proxy for verification | `LocalConfig.dram_size = "0GB"` with SSD (`ock.mmc.local_service.storage.enabled`) disabled | One per card |
| Metadata | MetaService (`memcache_meta.py`) | `MetaConfig.meta_service_url` and related settings | One per cluster |

## SSD and storage settings

The provider script covers DRAM pooling only. See the tiered pooling guide for SSD. Enable SSD only on the provider contributing DRAM. Proxies contribute no DRAM, initialize no UBS IO and need no storage settings.

| Setting | Reader | Configure on | Description |
| --- | --- | --- | --- |
| `ock.mmc.local_service.storage.enabled` | LocalService | Provider only | SSD pooling defaults to `false`. Enabling requires `ock.mmc.local_service.dram.size > 0` in the same process. With proxy `dram.size = 0` initialization fails. |
| `ubsio.*` (e.g. `disk.path`, `mem.size_in_gb`, `force_new_disk`) | LocalService (UBS IO) | SSD-enabled provider only | Only LocalService initializing UBS IO reads these. Omit from proxy settings. |
| `ubsio.standalone.device_count` | LocalService (UBS IO) | SSD-enabled provider only | Count SSD-enabled LocalService processes. Use `1` for one provider per host regardless of proxies or cards. |
| `ock.mmc.storage.*` (e.g. `prefetch.enabled`, `async_flush.*`) | MetaService | MetaService | SSD restoration and asynchronous flushing. LocalService ignores these settings. |

> - **Omit `ock.mmc.local_service.storage.enabled = true` and `ubsio.*` from proxy configuration.** Keep the default `storage.enabled = false`.
> - For shared files, retain the provider’s real `dram.size` and `storage.enabled = true`. Start the proxy with `MMC_LOCAL_SERVICE_DRAM_SIZE=0`. An explicit environment override of zero disables SSD for that process and logs a warning. Setting `dram.size = 0` alongside `storage.enabled = true` **in the file** is invalid.
> - `MMC_LOCAL_SERVICE_DRAM_SIZE` overrides the file for the current process. Set it only for inference or proxy processes. Applying it to the provider would also disable memory contribution.
> - For SSD parameters, disk and version requirements see [DRAM + SSD tiered pooling](https://ascend-memcache.readthedocs.io/zh-cn/latest/user_guide/feature_guide/DRAM%2BSSD%E5%A4%9A%E7%BA%A7%E6%B1%A0%E5%8C%96/%E7%89%B9%E6%80%A7%E4%BB%8B%E7%BB%8D/) and the [configuration guide](https://ascend-memcache.readthedocs.io/zh-cn/latest/user_guide/feature_guide/DRAM%2BSSD%E5%A4%9A%E7%BA%A7%E6%B1%A0%E5%8C%96/%E9%85%8D%E7%BD%AE%E6%8C%87%E5%8D%97/).

## Deployment scripts

### MetaService script memcache_meta.py (one per cluster)

```python
#!/usr/bin/env python3
# coding=utf-8
"""Start MemCache MetaService."""

from memcache_hybrid import MetaConfig, MetaService

if __name__ == "__main__":
    config = MetaConfig()

    config.meta_service_url = "tcp://127.0.0.1:5000"
    config.config_store_url = "tcp://127.0.0.1:6000"
    config.metrics_url = "http://127.0.0.1:8000"
    config.log_level = "info"

    res = MetaService.setup(config)
    if res != 0:
        print(f"Failed to setup meta service, res = {res}", flush=True)
        exit(1)

    MetaService.main()
```

### Provider script memcache_standalone.py (one per host)

```python
#!/usr/bin/env python3
# coding=utf-8
"""Start the standalone MemCache provider."""

import argparse
import time

from memcache_hybrid import DistributedObjectStore, LocalConfig

# Select by platform, A2 device_rdma / A3 device_sdma / A5 device_urma.
PROTOCOL="device_rdma"
# Align provider memory to 2 MB or 1 GB per protocol and stay within detected available memory.
DRAM_SIZE = "600G"


def build_config():
    config = LocalConfig()

    config.meta_service_url = "tcp://127.0.0.1:5000"
    config.config_store_url = "tcp://127.0.0.1:6000"
    config.log_level = "info"
    config.deployment_mode = "standalone"
    config.protocol = PROTOCOL
    config.dram_size = DRAM_SIZE
    config.hbm_size = "0"
    return config

def main():
    store = DistributedObjectStore()
    res = store.setup(build_config())
    if res != 0:
        print(f"Failed to setup memcache, res = {res}", flush=True)
        exit(1)

    # Providers can use device-id 0.
    res = store.init(0)
    if res != 0:
        print(f"Failed to initialize memcache, res = {res}", flush=True)
        exit(1)
    print("Successfully initialized memcache. ", flush=True)

    while True:
        time.sleep(1)


if __name__ == "__main__":
    main()
```

## Startup sequence

### 1. Start one MetaService per cluster

Adjust the default IP and port for your environment. Multi-host deployments cannot use 127.0.0.1.

```bash
python3 memcache_meta.py
```

### 2. Start one provider per host

Adjust `config.protocol` and `config.dram_size` as needed.

```bash
python3 memcache_standalone.py
```

### 3. Wait for all nodes

**Continue only after every node prints `Successfully initialized memcache.`**

### 4. Start inference processes (proxies)

The inference framework starts LocalService in process. External scripts cannot inject these settings, so supply a minimal `mmc-local-inference.conf`.

```config
ock.mmc.meta_service_url = tcp://127.0.0.1:5000
ock.mmc.meta_service.config_store_url = tcp://127.0.0.1:6000
# Select by platform, A2 device_rdma / A3 device_sdma / A5 device_urma.
ock.mmc.local_service.protocol = device_rdma
ock.mmc.local_service.deployment_mode = standalone
ock.mmc.local_service.dram.size = 0GB
```

> This is the minimal proxy configuration. **Do not copy** the provider’s `ock.mmc.local_service.storage.enabled = true` or `ubsio.*` settings. Enabling storage with `dram.size = 0` prevents proxy initialization. If `MMC_LOCAL_CONFIG_PATH` points to the provider file, also set `MMC_LOCAL_SERVICE_DRAM_SIZE=0` as described under SSD and storage settings.

[ASCEND_RT_VISIBLE_DEVICES reference](https://www.hiascend.com/document/detail/zh/canncommercial/850/API/appdevgapi/aclcppdevg_03_2057.html#ZH-CN_TOPIC_0000002534405599__section1652002916114)

```bash
export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7              # Eight visible cards with matching logical and physical IDs.
export MMC_LOCAL_CONFIG_PATH=/path/mmc-local-inference.conf   # Only inference processes need the file.
export MMC_LOCAL_SERVICE_DRAM_SIZE=0                          # Contribute no memory.
# Start vLLM or other inference processes as usual.
```

## Troubleshooting proxy storage conflicts

**Symptoms** include failed initialization of embedded or per-card LocalService proxies with the following log message.

```text
ERROR [..][MMC mmc_configuration.cpp:1390 ValidateLocalServiceConfig] Conflicting configuration: ock.mmc.local_service.dram.size = 0 and ock.mmc.local_service.storage.enabled = true
```

**Cause**. The proxy uses `dram.size` of `0` while loading `storage.enabled = true`. This commonly follows copying provider SSD settings or sharing the file without a proxy DRAM override.

**Resolution**

1. Remove `ock.mmc.local_service.storage.enabled` and all `ubsio.*` entries from the proxy file, leaving `storage.enabled` at its default `false`.
2. If sharing the provider file, run `export MMC_LOCAL_SERVICE_DRAM_SIZE=0` before starting the proxy. Only an explicit environment override to `0` automatically disables SSD. Setting `dram.size = 0` in the file alone is insufficient.
3. Enable SSD only on providers and set `ubsio.standalone.device_count` to the SSD-enabled provider count (one per host in standalone mode).
