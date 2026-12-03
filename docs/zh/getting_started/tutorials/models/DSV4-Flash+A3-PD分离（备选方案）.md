# DSV4-Flash+A3-PD分离（备选方案）

## 概述

[MemCache](https://gitcode.com/Ascend/memcache) It is a high-performance distributed KV Cache cache system designed for the AI reasoning scene, which achieves finer refinements for the arctic nodes, servers, and provides better High Availability capabilities, and an open-source reasoning framework for receiving vllm-ascend, SGLang, MindIE, etc.

DeepSeek-V4 拥有百万字超长上下文，在 Agent 能力、世界知识和推理性能上均实现国内与开源领域的领先。相比 DeepSeek-V4-Pro，DeepSeek-V4-Flash 在世界知识储备方面稍逊一筹，但展现出了接近的推理能力。而由于模型参数和激活更小，相较之下 V4-Flash 能够提供更加快捷、经济的 API 服务。
使用MemCache作为vLLM KV Pool后端，可以实现高效的KV Cache存储和请求间复用，从而大幅优化长文本、高复用（prefix cache）场景下的TTFT和吞吐水平。

## Deployment View

Adoption of the programme**Integrated deployment**, based on PCIE shared memory to achieve single-node L2 pool: LocalService is loaded with the vLLM process, each node is a stand-alone memory pool and each pulls up MetaService without sharing KV Cache data between the P and D nodes; request forwarding proxy distribution to P/ D nodes upon request.

```mermaid
flowchart TB
    classDef vllm fill:#ffe0b2,stroke:#ef6c00,stroke-width:2px
    classDef client fill:#fff59d,stroke:#f9a825,stroke-width:2px
    classDef ls fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef meta fill:#e3f2fd,stroke:#1976d2,stroke-width:2px
    classDef proxy fill:#ffebee,stroke:#d32f2f,stroke-width:2px

    subgraph P["P Node (independent memory pool per node)"]
        MP["MetaService process (this node)"]:::meta
        VP["The vLLM Prefill process <br/> contains LocalService (host_shm)"]:::vllm
        VP -- "127.0.0.1:5000" --> MP
    end
    subgraph D["D Node (independent memory pool per node)"]
        MD["MetaService process (this node)"]:::meta
        VD["vLLM Decode process <br/> built into LocalService (host_shm)"]:::vllm
        VD -- "127.0.0.1:5000" --> MD
    end
    X["Request to forward agent <br/>Q1QX"]:::proxy
    X --> VP
    X --> VD

    subgraph LG["Legend (dram.size = contribution per process)"]
        direction LR
        LG1["Integration deployment (per card process) <br/> vLLM process embedded LocalService contribution memory <br/>Q3QX = contribution per process (per card)"]:::vllm
        LG2["MetaService"]:::meta
        LG3["Request forwarding proxy"]:::proxy
    end
```

| Component | Location of deployment | Profile | Key Profile |
| --- | --- | --- | --- |
| MetaService | One for each node. | `mmc-meta.conf` | `ock.mmc.meta_service_url`、`ock.mmc.meta_service.config_store_url` |
| LocalService | All nodes loaded with vLLM process | `mmc-local.conf` | `ock.mmc.local_service.protocol = host_shm`、`ock.mmc.local_service.dram.size` |
| Request forwarding proxy | Any machine with access to the P/D node | `load_balance_proxy_server_example.py` (provided by vllm-ascend, can be encapsulated as `start_proxy.sh` pull-up) | `--host`, `--port`, `--prefiller-hosts`, `--decoder-hosts` etc. Fill in by actual P/ D node IP and port |

## 环境说明

【模型权重】：[DeepSeek-V4-Flash-w8a8-mtp](https://www.modelscope.cn/models/Eco-Tech/DeepSeek-V4-Flash-w8a8-mtp)

> [! TIP] Attention.
> Because MemCache's preferred option on A3 (multi-machine collation based on HCCS transmission) requires a switchboard CC package, NPU-driven solids and operating systems, it is difficult for some client offices to complete upgrades, and in this case the MemCache option (one-machine L2 collide based on PCIE transmission) has been adopted to address the problem of undersofdance incompatibility.

【OS内核版本】：无特殊要求

【NPU驱动固件】：无特殊要求

【L1 1520 CC】：无特殊要求

## 测试结果

【硬件规格】：Atlas 900 A3 SuperPoD 四机64卡

【测试工具】：aisbench

![memcache_ttft_compare.png](https://raw.gitcode.com/user-images/assets/7672915/919887de-21f6-43e2-8e46-ea8f34f2687f/memcache_ttft_compare.png 'memcache_ttft_compare.png')

## 部署

### 1. 拉取vllm-ascend官方镜像

Pull up the vllm-ascend official mirror.

```shell
docker pull quay.io/ascend/vllm-ascend:v0.23.0rc1
```

> [! NOTE] Remarks
> <span style="color: #e60000; '>The current vllm-ascend version of v23.0 rc1 has known compatibility problems </span > when opening memcache on A3 as the back end of the memory pool, either by changing the following code in the mirror or by combining it in the form of git patches to avoid the problem. The issue has now been repaired in the vllm-ascend repository and is expected to be formally resolved in the next release version.

```diff
--- a/vllm_ascend/distributed/kv_transfer/kv_pool/ascend_store/pool_worker.py
+++ b/vllm_ascend/distributed/kv_transfer/kv_pool/ascend_store/pool_worker.py
@@ -737,8 +737,6 @@ class KVPoolWorker:
         )
         # Initialize store, register buffers, and start transfer threads
         # directly here (like main) — no separate init_backend handshake.
-        if hasattr(self.m_store, "init_store"):
-            self.m_store.init_store()
         self.m_store.register_buffer(ptrs, lengths)
         self._start_kv_transfer_threads()
```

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

- [memfabric](https://pypi.org/project/memfabric-hybrid/#history)

- [memcache](https://pypi.org/project/memcache-hybrid/#history)

安装其他非正式发布版可以直接源码编译安装，参考 [官方编译文档](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/install_run.md) 即可。

### 3. 准备MemCache配置文件

MemCache由MetaService和LocalService两个组件构成，其中LocalService负责内存申请、数据读写和传输，MetaService作为独立进程启动，通过TCP与LocalService建立连接，负责元数据管理、数据淘汰、主备切换（高可用等功能）。

At startup, the configurations of MetaService, LocalService are imported from the respective configuration files. The default configuration files are in the memcache whl package config directory (see specific paths through `pip show memcache_hybrid`).

```text
/usr/local/lib/python3.11/site-packages/memcache_hybrid/config
```

**本案采用了每个节点独立作为一个内存池的方案，每个节点都需要拉起metaservice。**

#### 准备 MetaService 配置文件

Prepare mmc-meta.conf at all nodes.

```ini
## IP 需要修改为启动节点IP
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## IP 需要修改为启动节点IP
ock.mmc.meta_service.config_store_url = tcp://127.0.0.1:6000

## HTTP service url
ock.mmc.meta_service.metrics_url = http://127.0.0.1:8000

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## For more configuration options and advanced parameters, please refer to the official documentation: [MemCache Configuration Guide](https://gitcode.com/Ascend/memcache/blob/master/doc/memcache_config.md)
```

#### LocalService 配置文件

Prepare mmc-local.conf configuration files at each node to adjust memory capacity to the actual situation.

```ini
## 配置为MetaService启动节点IP
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## 配置为MetaService启动节点IP
ock.mmc.local_service.config_store_url = tcp://127.0.0.1:6000

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## 使用基于共享内存的池化方案
ock.mmc.local_service.protocol = host_shm

## 每卡配置24GB内存，可根据环境实际共享内存容量调整（df -h查询）
ock.mmc.local_service.dram.size = 24GB

## For more configuration options and advanced parameters, please refer to the official documentation: [MemCache Configuration Guide](https://gitcode.com/Ascend/memcache/blob/master/doc/memcache_config.md)
```

### 4. 准备推理服务启动相关脚本

#### 4.1 服务拉起辅助脚本

Prepare script launch_online_dp.py for each node.

```python
import argparse
import multiprocessing
import os
import subprocess
import sys

def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--dp-size",
        type=int,
        required=True,
        help="Data parallel size."
    )
    parser.add_argument(
        "--tp-size",
        type=int,
        default=1,
        help="Tensor parallel size."
    )
    parser.add_argument(
        "--dp-size-local",
        type=int,
        default=-1,
        help="Local data parallel size."
    )
    parser.add_argument(
        "--dp-rank-start",
        type=int,
        default=0,
        help="Starting rank for data parallel."
    )
    parser.add_argument(
        "--dp-address",
        type=str,
        required=True,
        help="IP address for data parallel master node."
    )
    parser.add_argument(
        "--dp-rpc-port",
        type=str,
        default=12345,
        help="Port for data parallel master node."
    )
    parser.add_argument(
        "--vllm-start-port",
        type=int,
        default=9000,
        help="Starting port for the engine."
    )
    return parser.parse_args()

args = parse_args()
dp_size = args.dp_size
tp_size = args.tp_size
dp_size_local = args.dp_size_local
if dp_size_local == -1:
    dp_size_local = dp_size
dp_rank_start = args.dp_rank_start
dp_address = args.dp_address
dp_rpc_port = args.dp_rpc_port
vllm_start_port = args.vllm_start_port

def run_command(visible_devices, dp_rank, vllm_engine_port):
    command = [
        "bash",
        "./run_dp_template.sh",
        visible_devices,
        str(vllm_engine_port),
        str(dp_size),
        str(dp_rank),
        dp_address,
        dp_rpc_port,
        str(tp_size),
    ]
    subprocess.run(command, check=True)

if __name__ == "__main__":
    template_path = "./run_dp_template.sh"
    if not os.path.exists(template_path):
        print(f"Template file {template_path} does not exist.")
        sys.exit(1)

    processes = []
    num_cards = dp_size_local * tp_size
    for i in range(dp_size_local):
        dp_rank = dp_rank_start + i
        vllm_engine_port = vllm_start_port + i
        visible_devices = ",".join(str(x) for x in range(i * tp_size, (i + 1) * tp_size))
        process = multiprocessing.Process(target=run_command,
                                        args=(visible_devices, dp_rank,
                                                vllm_engine_port))
        processes.append(process)
        process.start()

    for process in processes:
        process.join()
```

#### 4.2 vLLM启动脚本

Prepare script `run_dp_template.sh` for each node.

**P Node**

```shell
unset ftp_proxy
unset https_proxy
unset http_proxy

nic_name="xxxx" # 改成实际网卡名称
local_ip=xx.xx.xx.1 # 改成实际网卡IP

export HCCL_IF_IP=$local_ip
export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name

export VLLM_RPC_TIMEOUT=3600000
export VLLM_EXECUTE_MODEL_TIMEOUT_SECONDS=30000
export HCCL_EXEC_TIMEOUT=204
export HCCL_CONNECT_TIMEOUT=120

export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export HCCL_BUFFSIZE=2560
export TASK_QUEUE_ENABLE=1

export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export HCCL_OP_EXPANSION_MODE="AIV"
export LD_PRELOAD=/usr/lib/aarch64-linux-gnu/libjemalloc.so.2:$LD_PRELOAD
export ASCEND_RT_VISIBLE_DEVICES=$1

export PYTHONHASHSEED=0
# 修改配置文件为实际路径，此处为示例
export MMC_LOCAL_CONFIG_PATH=/xxx/mmc-local.conf
# 此环境变量可减少部分kvcache读写量，在某些场景下可优化性能，但也可能影响前缀命中率，建议实测按需设置。
# 不设置为默认行为，设置0为最激进策略，其他值可设置为最小可命中token数的倍数，以dsv4模型block_size=128为例，可以设置为16384的倍数。
# vllm环境变量参考https://docs.vllm.com.cn/en/latest/configuration/env_vars/?h=environment
export VLLM_PREFIX_CACHE_RETENTION_INTERVAL=0

# 修改权重路径为实际路径，此处为示例
vllm serve /root/.cache/modelscope/hub/models/vllm-ascend/DeepSeek-V4-Flash-w8a8-mtp \
    --host 0.0.0.0 \
    --port $2 \
    --data-parallel-size $3 \
    --data-parallel-rank $4 \
    --data-parallel-address $5 \
    --data-parallel-rpc-port $6 \
    --tensor-parallel-size $7 \
    --enable-expert-parallel \
    --seed 1024 \
    --served-model-name dsv4 \
    --max-model-len 1048576 \
    --max-num-batched-tokens 8192 \
    --max-num-seqs 16 \
    --no-disable-hybrid-kv-cache-manager \
    --model-loader-extra-config='{"enable_multithread_load": "true", "num_threads": 128}' \
    --safetensors-load-strategy 'prefetch' \
    --speculative-config '{"num_speculative_tokens": 1,"method": "mtp","enforce_eager": true}' \
    --trust-remote-code \
    --block-size 128 \
    --tokenizer-mode deepseek_v4 \
    --tool-call-parser deepseek_v4 \
    --enable-auto-tool-choice \
    --reasoning-parser deepseek_v4 \
    --gpu-memory-utilization 0.85 \
    --quantization ascend \
    --enforce-eager \
    --additional-config '{"enable_cpu_binding": true, "enable_shared_expert_dp": true,  "enable_dsa_cp": true}' \
    --kv-transfer-config \
    '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_producer",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeHybridConnector",
                    "kv_role": "kv_producer",
                    "kv_port": "30000",
                    "kv_connector_extra_config": {
                        "prefill": {
                            "dp_size": 4,
                            "tp_size": 4
                        },
                        "decode": {
                            "dp_size": 16,
                            "tp_size": 1
                        }
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_producer",
                    "kv_connector_extra_config": {
                        "lookup_rpc_port":"0",
                        "backend": "memcache"
                    }
                }
            ]
        }
    }' 2>&1 | tee pd_p1.log
```

**D Node**

```shell
unset ftp_proxy
unset https_proxy
unset http_proxy

nic_name="xxxx" # 改成实际网卡名称
local_ip=xx.xx.xx.2 # 改成实际网卡IP

export LD_PRELOAD=/usr/lib/aarch64-linux-gnu/libjemalloc.so.2:$LD_PRELOAD
export HCCL_OP_EXPANSION_MODE="AIV"
export TASK_QUEUE_ENABLE=1

export VLLM_RPC_TIMEOUT=3600000
export VLLM_EXECUTE_MODEL_TIMEOUT_SECONDS=30000
export HCCL_EXEC_TIMEOUT=204
export HCCL_CONNECT_TIMEOUT=1200

export HCCL_IF_IP=$local_ip
export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name

export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export HCCL_BUFFSIZE=1024

export ASCEND_RT_VISIBLE_DEVICES=$1
export PYTHONHASHSEED=0
# 修改配置文件为实际路径，此处为示例
export MMC_LOCAL_CONFIG_PATH=/xxx/mmc-local.conf
# 此环境变量可减少部分kvcache读写量，在某些场景下可优化性能，但也可能影响前缀命中率，建议实测按需设置。
# 不设置为默认行为，设置0为最激进策略，其他值可设置为最小可命中token数的倍数，以dsv4模型block_size=128为例，可以设置为16384的倍数。
# vllm环境变量参考https://docs.vllm.com.cn/en/latest/configuration/env_vars/?h=environment
export VLLM_PREFIX_CACHE_RETENTION_INTERVAL=0

# 修改权重路径为实际路径，此处为示例
vllm serve /root/.cache/modelscope/hub/models/vllm-ascend/DeepSeek-V4-Flash-w8a8-mtp \
    --host 0.0.0.0 \
    --port $2 \
    --data-parallel-size $3 \
    --data-parallel-rank $4 \
    --data-parallel-address $5 \
    --data-parallel-rpc-port $6 \
    --tensor-parallel-size $7 \
    --enable-expert-parallel \
    --seed 1024 \
    --served-model-name dsv4 \
    --max-model-len 1048576 \
    --max-num-batched-tokens 120 \
    --max-num-seqs 60 \
    --async-scheduling \
    --block-size 128 \
    --no-disable-hybrid-kv-cache-manager \
    --safetensors-load-strategy 'prefetch' \
    --trust-remote-code \
    --tokenizer-mode deepseek_v4 \
    --model-loader-extra-config='{"enable_multithread_load": "true", "num_threads": 128}' \
    --tool-call-parser deepseek_v4 \
    --enable-auto-tool-choice \
    --reasoning-parser deepseek_v4 \
    --gpu-memory-utilization 0.9 \
    --quantization ascend \
    --speculative-config '{"num_speculative_tokens": 1,"method": "mtp","enforce_eager": true}' \
    --compilation-config '{"cudagraph_mode": "FULL_DECODE_ONLY"}' \
    --kv-transfer-config \
    '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_consumer",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeHybridConnector",
                    "kv_role": "kv_consumer",
                    "kv_port": "30100",
                    "kv_connector_extra_config": {
                        "prefill": {
                            "dp_size": 4,
                            "tp_size": 4
                        },
                        "decode": {
                            "dp_size": 16,
                            "tp_size": 1
                        }
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_consumer",
                    "kv_connector_extra_config": {
                        "lookup_rpc_port":"0",
                        "backend": "memcache"
                    }
                }
            ]
        }
    }' \
    --additional-config '{
        "ascend_compilation_config":{
            "enable_npugraph_ex":true,
            "enable_static_kernel":false
        },
        "enable_cpu_binding":true,
        "multistream_overlap_shared_expert":true,
        "recompute_scheduler_enable":true
    }' 2>&1 | tee pd_d.log
```

#### 4.3 请求转发脚本

在任一节点上准备以下文件：

1. Get agent from vllm-ascend repository[load_balance_proxy_server_example.py](https://github.com/vllm-project/vllm-ascend/blob/main/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py).

2. Prepares to start a shell script for this py script, assuming the name `start_proxy.sh`, to configure ip and port according to the actual situation (number of examples and parallel mode).

    ```shell
    unset http_proxy
    unset https_proxy
    python load_balance_proxy_server_example.py \
    --port 8025 \
    --host <proxy_ip> \
    --prefiller-hosts \
        <p_ip> \
        <p_ip> \
        <p_ip> \
        <p_ip> \
    --prefiller-ports \
        7100 7101 7102 7103 \
    --decoder-hosts \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
        <d_ip> \
    --decoder-ports \
        7100 7101 7102 7103 7104 7105 7106 7107 7108 7109 7110 7111 7112 7113 7114 7115 \
    ```

### 5. 拉起服务

#### 5.1 拉起MetaService服务

Yes.**All**Node pulls up the MetaService metadata management service and changes the configuration file path to the actual path.

```shell
export MMC_META_CONFIG_PATH=/xxx/mmc-meta.conf
python3 -c "from memcache_hybrid import MetaService; MetaService.main()"
```

#### 5.2 拉起VLLM推理服务

Draw up service at nodes using orders similar to the following:

**P Node**

```shell
python launch_online_dp.py --dp-size 4 --tp-size 4 --dp-size-local 4 --dp-rank-start 0 --dp-address <p_ip> --dp-rpc-port 12321 --vllm-start-port 7100
```

**D Node**

```shell
python launch_online_dp.py --dp-size 16 --tp-size 1 --dp-size-local 16 --dp-rank-start 0 --dp-address <d_ip> --dp-rpc-port 12321 --vllm-start-port 7100
```

#### 5.3 拉起请求转发脚本

```shell
bash start_proxy.sh
```

## 详细数据

**基线（不启用池化）**

| 输入 | 输出 | 并发 | 总请求数 | 前缀数 | 前缀重复率 | TTFT(ms) | TPOT(ms) |
| ---- | ---- | ---- | -------- | ------ | ---------- | -------- | -------- |
| 64K  | 1024 | 80   | 320      | 80     | 30%        | 16835.4  | 25.4     |
| 64K  | 1024 | 80   | 320      | 80     | 50%        | 15627.7  | 25.8     |
| 64K  | 1024 | 100  | 400      | 100    | 30%        | 24489.6  | 25.1     |
| 64K  | 1024 | 100  | 400      | 100    | 50%        | 24474.3  | 25.8     |
|      |      |      |          |        |            |          |          |
| 128K | 1024 | 80   | 320      | 80     | 30%        | 57755.3  | 24.0     |
| 128K | 1024 | 80   | 320      | 80     | 50%        | 56368.8  | 23.9     |
| 128K | 1024 | 100  | 400      | 100    | 30%        | 75295.0  | 23.9     |
| 128K | 1024 | 100  | 400      | 100    | 50%        | 75377.0  | 23.8     |

**启用memcache**

| 输入 | 输出 | 并发 | 总请求数 | 前缀数 | 前缀重复率 | TTFT(ms) | TPOT(ms) |
| ---- | ---- | ---- | -------- | ------ | ---------- | -------- | -------- |
| 64K  | 1024 | 80   | 320      | 80     | 30%        | 15672.2  | 25.5     |
| 64K  | 1024 | 80   | 320      | 80     | 50%        | 9988.6   | 26.6     |
| 64K  | 1024 | 80   | 320      | 80     | 70%        | 9625.7   | 26.3     |
| 64K  | 1024 | 80   | 320      | 80     | 90%        | 6499.8   | 26.8     |
| 64K  | 1024 | 100  | 400      | 100    | 30%        | 23302.1  | 25.8     |
| 64K  | 1024 | 100  | 400      | 100    | 50%        | 11167.7  | 27.2     |
| 64K  | 1024 | 100  | 400      | 100    | 70%        | 11055.9  | 27.5     |
| 64K  | 1024 | 100  | 400      | 100    | 90%        | 7008.4   | 27.5     |
| 64K  | 1024 | 120  | 480      | 120    | 30%        | 30834.6  | 25.6     |
| 64K  | 1024 | 120  | 480      | 120    | 50%        | 16037.9  | 27.3     |
| 64K  | 1024 | 120  | 480      | 120    | 70%        | 15837.2  | 27.3     |
| 64K  | 1024 | 120  | 480      | 120    | 90%        | 7739.3   | 27.8     |
| 64K  | 1024 | 140  | 560      | 140    | 30%        | 39402.4  | 25.5     |
| 64K  | 1024 | 140  | 560      | 140    | 50%        | 21184.3  | 27.5     |
| 64K  | 1024 | 140  | 560      | 140    | 70%        | 27952.3  | 26.9     |
| 64K  | 1024 | 140  | 560      | 140    | 90%        | 8419.5   | 28.2     |
|      |      |      |          |        |            |          |          |
| 128K | 1024 | 80   | 320      | 80     | 30%        | 63597.40 | 23.70    |
| 128K | 1024 | 80   | 320      | 80     | 50%        | 39609.40 | 24.90    |
| 128K | 1024 | 80   | 320      | 80     | 70%        | 26776.40 | 25.90    |
| 128K | 1024 | 80   | 320      | 80     | 90%        | 9041.0   | 27.20    |
| 128K | 1024 | 100  | 400      | 100    | 30%        | 84653.60 | 23.70    |
| 128K | 1024 | 100  | 400      | 100    | 50%        | 52333.30 | 25.20    |
| 128K | 1024 | 100  | 400      | 100    | 70%        | 37833.30 | 26.10    |
| 128K | 1024 | 100  | 400      | 100    | 90%        | 9955.10  | 28.10    |
| 128K | 1024 | 120  | 480      | 120    | 30%        | 111618.6 | 23.6     |
| 128K | 1024 | 120  | 480      | 120    | 50%        | 68280.6  | 25.0     |
| 128K | 1024 | 120  | 480      | 120    | 70%        | 49319.1  | 26.1     |
| 128K | 1024 | 120  | 480      | 120    | 90%        | 19934.5  | 28.1     |
| 128K | 1024 | 140  | 560      | 140    | 30%        | 131692.9 | 23.7     |
| 128K | 1024 | 140  | 560      | 140    | 50%        | 84138.8  | 24.8     |
| 128K | 1024 | 140  | 560      | 140    | 70%        | 60551.2  | 26.0     |
| 128K | 1024 | 140  | 560      | 140    | 90%        | 24689.0  | 28.1     |
