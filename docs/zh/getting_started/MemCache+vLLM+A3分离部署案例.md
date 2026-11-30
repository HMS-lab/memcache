# MemCache +vLLM+A3 disaggregated deployment Case

## Overview

On an A3 system with 2 TB of RAM, `device_sdma` can pool only about 680 GB by default because of [address range overlap](https://gitcode.com/Ascend/memfabric_hybrid/wiki/FAQ.md#2-%E8%B0%83%E7%94%A8halmemcreate%E8%BF%94%E5%9B%9E%E9%94%99%E8%AF%AF%E7%A0%81-6). To increase capacity, upgrade the BIOS and adjust the configuration as described in [Expanding available memory on A3](../user_guide/deployment_guide/MemCache扩大A3可用内存空间.md).

Under `integrated deployment` (MemCache and vllm in the same process), MemCache was unable to apply for sufficient memory space because the reasoning framework first loads weight and then initializes kvconector and then initializes MemCache.[Typical F.A.Q.](https://gitcode.com/Ascend/memfabric_hybrid/wiki/FAQ.md#2-%E8%B0%83%E7%94%A8halmemcreate%E8%BF%94%E5%9B%9E%E9%94%99%E8%AF%AF%E7%A0%81-6).

At this point you can apply for maximum memory space using `disaggregated deployment` (MemCache and vllm are not in the same process):

Step 1: Before starting the reasoning process, start the memcache independence process at each node, i.e. the memory contribution of the independent process.

The second step is to start the process of reasoning, at which point the memcache does not contribute to memory.

The deployment chart is as follows:
![memcache_separated_deployment.png](https://raw.gitcode.com/user-images/assets/7672915/faac25cd-1e48-4d5d-9649-eb5fad1850b3/memcache_separated_deployment.png 'memcache_separated_deployment.png')

## Operation Method

This post assumes that readers already have the conventional ability to pull up the reasoning framework +memcache.

### 1. Scan to confirm the available internal stock of environmental sdma

Ensure that “buff/cache” items shown as free-h are kept to a minimum

![image.png](https://raw.gitcode.com/user-images/assets/7672915/838d16fc-206d-4bad-9488-12d71cc93a49/image.png 'image.png')

The file cache can be removed by the following command: <span style="color: #e60,000;"!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!

```shell
echo 3 > /proc/sys/vm/drop_caches
```

Run[mem_scan.py](https://gitcode.com/Ascend/memfabric_hybrid/blob/master/src/smem/python/memfabric_hybrid/memfabric_hybrid/mem_scan.py) to scan available physical memory:

`python3 mem_scan.py`

![image.png](https://raw.gitcode.com/user-images/assets/7672916/348c0854-4efb-4803-8222-f6bf19589fa1/image.png 'image.png')

### 2. Prepare Profile

It is assumed that at least 600 GB RAMs are available in the environment as scanned in the last step.

In the `mmc-local.conf` used by the inference process, set `ock.mmc.local_service.dram.size` to `0` and add `ock.mmc.local_service.max.dram.size = 1024GB`.

```ini
# Update the configuration
ock.mmc.local_service.dram.size = 0GB

# Add the following configuration
ock.mmc.local_service.max.dram.size = 1024GB
```

A profile of the reasoning process is then copied for use in the memcache independent process, assuming that it is named " mmc-local-standalone.conf " (which can be named by any name), and that ock.mmc.local_service.dram.size is modified to account for the application of the independent process memory.

```ini
# Update the configuration
ock.mmc.local_service.dram.size = 600GB

# Add the following configuration
ock.mmc.local_service.max.dram.size = 1024GB
```

### 3. Prepare scripts.

Prepare the following script for each node, assuming the name memcache_standalone.py

```python
import time

from memcache_hybrid import DistributedObjectStore


if __name__ == "__main__":
    store = DistributedObjectStore()
    res = store.init(0)
    if res != 0:
        print(f"Failed to initialize memcache, res = {res}", flush=True)
        exit(1)
    print("Successfully initialized memcache. ", flush=True)

    while True:
        time.sleep(1)
```

### 4. Pull up.

1. First, it pulls the metaservice from the original scheme.

    ```shell
    export MMC_META_CONFIG_PATH=[mmc-meta.conf PATH]
    python3 -c 'from memcache_hybrid import MetaService; MetaService.main()'
    ```

2. Then pull up the memcache independence process.

    ```shell
    export MMC_LOCAL_CONFIG_PATH="mmc-local-standalone.conf"
    python3 memcache_standalone.py
    ```

    **Wait for all nodes to start successfully (see print "Successfully printed memcache.")**

3. Finally, the reasoning process started as it had been.
