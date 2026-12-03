# DSV4-Flash+A2单机

## 概述

[MemCache](https://gitcode.com/Ascend/memcache) It is a high-performance distribution KV Cache cache system designed for the AI reasoning scene, which achieves fine fine-tuning of supernodes and servers, providing better High Availability capabilities, and an open-source reasoning framework for receiving vllm-ascend, ang, MindIE, etc.

DeepSeek-V4 拥有百万字超长上下文，在 Agent 能力、世界知识和推理性能上均实现国内与开源领域的领先。相比 DeepSeek-V4-Pro，DeepSeek-V4-Flash 在世界知识储备方面稍逊一筹，但展现出了接近的推理能力。而由于模型参数和激活更小，相较之下 V4-Flash 能够提供更加快捷、经济的 API 服务。使用MemCache作为vLLM KV Pool后端，可以实现高效的KV Cache存储和请求间复用，从而大幅优化长文本、高复用（prefix cache）场景下的TTFT和吞吐水平。

## Deployment View

Unit**Integrated deployment**: MetaService runs with the vLLM reasoning process at the same node, LocalService loads and contributes to DRAM (`dram.size`, i.e., single-card pool capacity) through `host_shm`, completes the KV Cache pool on this machine, does not involve cross-node transfer, nor does it require a request for forwarding agent.

```mermaid
flowchart TB
    classDef vllm fill:#ffe0b2,stroke:#ef6c00,stroke-width:2px
    classDef client fill:#fff59d,stroke:#f9a825,stroke-width:2px
    classDef ls fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef meta fill:#e3f2fd,stroke:#1976d2,stroke-width:2px
    classDef proxy fill:#ffebee,stroke:#d32f2f,stroke-width:2px

    subgraph N["Unit (A2 x 8)"]
        M["MetaService process"]:::meta
        V["vLLM reasoning process <br/> built into LocalService (host_shm)"]:::vllm
        V -- "meta_service_url / config_store_url" --> M
    end

    subgraph LG["Legend (dram.size = contribution per process)"]
        direction LR
        LG1["Integration deployment (per card process) <br/> vLLM process embedded LocalService contribution memory <br/>Q3QX = contribution per process (per card)"]:::vllm
        LG2["MetaService"]:::meta
    end
```

| Component | Location of deployment | Profile | Key Profile |
| --- | --- | --- | --- |
| MetaService | This is it. | `mmc-meta.conf` | `ock.mmc.meta_service_url`、`ock.mmc.meta_service.config_store_url` |
| LocalService | Load with vLLM process | `mmc-local.conf` | `ock.mmc.meta_service_url`、`ock.mmc.local_service.protocol = host_shm`、`ock.mmc.local_service.dram.size` |

## 环境说明

【硬件规格】：A2 * 1

【模型权重】：[DeepSeek-V4-Flash-w8a8-mtp](https://www.modelscope.cn/models/Eco-Tech/DeepSeek-V4-Flash-w8a8-mtp)

## 部署

### 1. 拉取vllm-ascend官方镜像

```shell
docker pull quay.io/ascend/vllm-ascend:v0.23.0rc1
```

启动容器的命令可参考 [vllm-ascend 部署 DeepSeek-V4-Flash 官方指导文档](https://docs.vllm.ai/projects/ascend/zh-cn/latest/tutorials/models/DeepSeek-V4-Flash.html) 。

### 2. 安装MemCache

vllm-ascend官方镜像中已安装memcache及其配套，可通过如下方式查询已有版本：

```shell
pip list | grep mem
```

The recommended stable version is 1.3.1. Install it with:

```shell
pip install memfabric_hybrid==1.3.1 --force-reinstall --no-deps
pip install memcache_hybrid==1.3.1 --force-reinstall --no-deps
```

如果因网络原因无法在线安装，可以在 [PyPI · The Python Package Index](https://pypi.org/) 下载安装包离线安装。

下载链接：

[memfabric](https://pypi.org/project/memfabric-hybrid/#history)

[memcache](https://pypi.org/project/memcache-hybrid/#history)

安装其他非正式发布版可以直接源码编译安装，参考 [官方编译文档](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/install_run.md) 即可。

### 3. 修改 MemCache 配置文件

MemCache由MetaService和LocalService两个组件构成，其中LocalService集成到推理框架中随推理进程一同启动，负责内存申请、数据读写和传输，MetaService作为独立进程启动，通过TCP与LocalService建立连接，负责元数据管理、数据淘汰、主备切换（高可用等功能）。

启动时MetaService、LocalService的配置由各自配置文件导入，默认配置文件在memcache的whl包config目录下

```text
/usr/local/python3.12.13/lib/python3.12/site-packages/memcache_hybrid/config/
```

#### MetaService 配置文件

```ini
## Meta service start-up url
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## Config store url
ock.mmc.meta_service.config_store_url = tcp://127.0.0.1:6000

## HTTP service url
ock.mmc.meta_service.metrics_url = http://127.0.0.1:8000

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## For more configuration options and advanced parameters, please refer to the official documentation: [MemCache Configuration Guide](https://gitcode.com/Ascend/memcache/blob/master/doc/memcache_config.md)
```

#### LocalService 配置文件

```ini
## Meta service start-up url
## Keep consistent with the same name configuration in mmc-meta.conf
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## Config store url
## Keep consistent with the same name configuration in mmc-meta.conf
ock.mmc.local_service.config_store_url = tcp://127.0.0.1:6000

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## Data transfer protocol options
ock.mmc.local_service.protocol = host_shm

## DRAM space usage
## 根据实际情况修改单卡dram的size
ock.mmc.local_service.dram.size = 80GB

## For more configuration options and advanced parameters, please refer to the official documentation: [MemCache Configuration Guide](https://gitcode.com/Ascend/memcache/blob/master/doc/memcache_config.md)
```

### 4. 准备vLLM启动脚本

```shell
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export LD_PRELOAD=/usr/lib/aarch64-linux-gnu/libjemalloc.so.2:$LD_PRELOAD
export HCCL_BUFFSIZE=1024
export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
export TASK_QUEUE_ENABLE=1
export HCCL_OP_EXPANSION_MODE="AIV"

# 此环境变量可减少部分kvcache读写量，在某些场景下可优化性能，但也可能影响前缀命中率，建议实测按需设置。
# 不设置为默认行为，设置0为最激进策略，其他值可设置为最小可命中token数的倍数，以dsv4模型block_size=128为例，可以设置为16384的倍数。
# vllm环境变量参考https://docs.vllm.com.cn/en/latest/configuration/env_vars/?h=environment
export VLLM_PREFIX_CACHE_RETENTION_INTERVAL=0

export MMC_LOCAL_CONFIG_PATH=/usr/local/python3.12.13/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf

vllm serve /home/weights/DeepSeek-V4-Flash-w8a8-mtp \
    --port 8900 \
    --max_model_len 133120 \
    --max-num-batched-tokens 8192 \
    --served-model-name dsv4 \
    --gpu-memory-utilization 0.9 \
    --block-size 128 \
    --max-num-seqs 32 \
    --data-parallel-size 1 \
    --tensor-parallel-size 8 \
    --enable-expert-parallel \
    --tokenizer-mode deepseek_v4 \
    --tool-call-parser deepseek_v4 \
    --enable-auto-tool-choice \
    --reasoning-parser deepseek_v4 \
    --safetensors-load-strategy 'prefetch' \
    --model-loader-extra-config='{"enable_multithread_load": "true", "num_threads": 128}' \
    --quantization ascend \
    --speculative-config '{"num_speculative_tokens": 1, "method": "mtp", "enforce_eager": true}' \
    --compilation-config '{"cudagraph_mode": "FULL_DECODE_ONLY"}'\
    --async-scheduling \
    --no-disable-hybrid-kv-cache-manager \
    --kv-transfer-config \
    '{
        "kv_connector": "AscendStoreConnector",
        "kv_role": "kv_both",
        "kv_connector_extra_config": {
            "backend": "memcache",
            "mooncake_rpc_port":"0"
        },
        "kv_load_failure_policy": "recompute"
    }' \
    --additional-config '
    {
        "ascend_compilation_config": {
            "enable_npugraph_ex": true,
            "enable_static_kernel": false
        },
        "enable_cpu_binding": true,
        "enable_dsa_cp": true,
        "multistream_overlap_shared_expert": true
    }' 2>&1 | tee output.log
```

**相比基线脚本，使能Memcache模式下仅涉及以下变化：**

1. 添加了环境变量导入MemCache LocalService配置文件路径（这里给的是whl包默认配置文件路径）

    ```shell
    export MMC_LOCAL_CONFIG_PATH=/usr/local/python3.12.13/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf
    ```

2. 添加了 kv-transfer-config

    ```shell
    --kv-transfer-config \
        '{
            "kv_connector": "AscendStoreConnector",
            "kv_role": "kv_both",
            "kv_connector_extra_config": {
                "backend": "memcache"
            },
            "kv_load_failure_policy": "recompute"
        }'
    ```

### 5. 拉起服务

#### 5.1 在每个节点配置大页内存

Most_shm can be pulled up without a big page, but taking a 4K page is far less efficient than a static page, and it is proposed to use static pages to pull up the service in order to obtain the best performance.

The host querys the configuration of the page by command to get Hugepagesize to calculate the number of pages that need to be configured:

```shell
grep -i huge /proc/meminfo
```

The calculation is as follows:

```ini
total_hugepages_number = dram_size_per_rank * 8 / Hugepagesize
```

例如，每卡配置100GB内存，大页大小为2MB，则总共需要大页数量为 `100*8*1024/2=409600`。

Set the number of pages by the following command:

```shell
echo 409600 > /proc/sys/vm/nr_hugepages
```

如果是非root用户可使用如下命令

```shell
echo 409600 | sudo tee /proc/sys/vm/nr_hugepages
```

**tips: If used in packagings or PODs, it is necessary to ensure that `/dev/hugepages/` directories are mapd inside containers.**

#### 5.2 拉起MetaService元数据管理服务

```shell
export MMC_META_CONFIG_PATH=/usr/local/python3.12.13/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf
python3 -c "from memcache_hybrid import MetaService; MetaService.main()"
```

#### 5.3 使用脚本拉起推理服务

## 测试

使用aisbench前缀测试工具验证：

**case1**: 50% prefix, enter token number 40K, output number token number 200 and issue 32 out of a total of 128 requests, of which 32 are different prefixes and one prefix is shared for each of the four requests.

**Test Results**

| 是否开启memcache | mean ttft(ms) | mean tpot(ms) | HBM命中率 | DRAM命中率 |
|--|--|--|--|--|
| 否 | 24735 | 226.9 | 7.46% | / |
| 是 | 11696 | 238.3 | 7.11% | 35.13% |

**case2**: 90% prefix, enter token number 128K, output token number 1 and issue 16, 64 requests, of which 16 are different prefixes and one prefix is shared every 4 requests

**Test Results**

| 是否开启memcache | mean ttft(ms) | mean tpot(ms) | HBM命中率 | DRAM命中率 |
|--|--|--|--|--|
| 否 | 109819 | / | 0% | / |
| 是 | 34991 | / | 0% | 87.5% |
