# GLM-4.7+A2双机混部

## 概述

[MemCache](https://gitcode.com/Ascend/memcache) It is a high-performance distributed KV Cache cache system designed for the AI reasoning scene, which achieves finer refinements for the arctic nodes, servers, and provides better High Availability capabilities, and an open-source reasoning framework for receiving vllm-ascend, SGLang, MindIE, etc.

GLM-4.7 系列是智谱的高智能模型，面向 **Agentic Coding** 场景强化了编码能力、长程任务规划与工具协同，并在多个公开基准的当期榜单中取得开源模型中的出色表现。使用MemCache作为vLLM KV Pool后端，可以实现高效的KV Cache存储和请求间复用，从而大幅优化长文本、高复用（prefix cache）场景下的TTFT和吞吐水平。

## Deployment View

Both A2 nodes run examples of P/D hybrid reasoning, using**Integrated deployment**LocalService loads and contributes to DRAM with the vLLM process, all examples are connected to the same MetaService, using `device_rdma` for cross-node KV Cache transfer; requests are received directly from the vLLM instance without requesting a forwarding agent.

```mermaid
flowchart TB
    classDef vllm fill:#ffe0b2,stroke:#ef6c00,stroke-width:2px
    classDef client fill:#fff59d,stroke:#f9a825,stroke-width:2px
    classDef ls fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef meta fill:#e3f2fd,stroke:#1976d2,stroke-width:2px
    classDef proxy fill:#ffebee,stroke:#d32f2f,stroke-width:2px

    subgraph N1["Node 1 (A2)"]
        V1["vLLM hybrid instance <br/> built-in LocalService (device_rdma) <br/>dram.size = 80GB"]:::vllm
    end
    subgraph N2["Node 2 (A2)"]
        V2["vLLM hybrid instance <br/> built-in LocalService (device_rdma) <br/>dram.size = 80GB"]:::vllm
    end
    M["MetaService process <br/> deployed at any node"]:::meta
    V1 -- "meta_service_url" --> M
    V2 -- "meta_service_url" --> M

    subgraph LG["Legend (dram.size = contribution per process)"]
        direction LR
        LG1["Integration deployment (per card process) <br/> vLLM process embedded LocalService contribution memory <br/>Q3QX = contribution per process (per card)"]:::vllm
        LG2["MetaService"]:::meta
    end
```

| Component | Location of deployment | Profile | Key Profile |
| --- | --- | --- | --- |
| MetaService | Select any node | `mmc.conf` (shared with LocalService) | `ock.mmc.meta_service_url`、`ock.mmc.meta_service.config_store_url`、`ock.mmc.meta_service.metrics_url` |
| LocalService | Two nodes loaded with vLLM process | `mmc.conf` (shared with MetaService) | `ock.mmc.meta_service_url`、`ock.mmc.local_service.protocol = device_rdma`、`ock.mmc.local_service.dram.size` |

## 环境说明

【硬件规格】Atlas 800T A2 双机16卡

<span style="color:#e60000;">注意：采用本文的部署方案必须满足以下底软版本要求</span>

【NPU驱动固件】最低要求为25.5.1 [下载地址](https://www.hiascend.com/hardware/firmware-drivers/old/community?product=4&model=32&cann=All&driver=Ascend+HDK+25.5.1)

## 部署

This deployment uses the environment and scripts from [GLM-4.7_vLLM-ascend](https://ai.gitcode.com/Ascend-SACT/GLM-4.7_vLLM-ascend/tree/main).

【CANN软件】CANN 8.5

【推理框架】vLLM

```text
torch                             2.9.0+cpu
torch_npu                         2.9.0
torchvision                       0.24.0
transformers                      4.57.6
triton-ascend                     3.2.0
vllm                              0.14.1+empty               /vllm-workspace/vllm
vllm_ascend                       0.14.0rc2.dev68+gf55ded242 /vllm-workspace/vllm-ascend
```

### 1. Install MemFabric

在线安装：

```shell
pip install memfabric_hybrid==1.3.1 --force-reinstall --no-deps
pip install memcache_hybrid==1.3.1 --force-reinstall --no-deps
```

如果因网络原因无法在线安装，可以在 [PyPI · The Python Package Index](https://pypi.org/) 下载安装包离线安装。

Installation of other non-official release versions for direct source compilation, reference [Official Compiled Document](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/install_run.md).

### 2. 修改配置文件

MemCache由MetaService和LocalService两个组件构成，其中LocalService集成到推理框架中随推理进程一同启动，负责内存申请、数据读写和传输，MetaService作为独立进程启动，通过TCP与LocalService建立连接，负责元数据管理、数据淘汰、主备切换（高可用等功能）。

The configuration of MetaService, LocalService at startup is imported from the configuration file. For integration deployment, the two components share a configuration file and point to the same document through their respective environmental variables, and the process automatically ignores each other ' s exclusive configuration.

#### MemCache profile (MetaService shared with LocalService)

Select any node to act as the MetaService start node, prepare the same profile `mmc.conf` for each node, change IP from `ock.mmc.meta_service_url` and `ock.mmc.meta_service.config_store_url` to MetaService start node IP, and change memory capacity to the actual situation. `ock.mmc.local_service.config_store_url` is compatible with aliases and a separate LocalService configuration file needs to be maintained; LocalService automatically inherits the values of the Meta key when sharing one document.

```ini
## Use the IP address of the MetaService node.
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## Use the IP address of the MetaService node.
ock.mmc.meta_service.config_store_url = tcp://127.0.0.1:6000

## HTTP service url
ock.mmc.meta_service.metrics_url = http://127.0.0.1:8000

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## 使用卡侧RDMA网络传输协议 是A2集群典型配置
ock.mmc.local_service.protocol = device_rdma

## 每个推理进程提供80GB池化空间
ock.mmc.local_service.dram.size = 80GB
```

More configurations for reference[Official documents](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/memcache_config.md).

### 3. 准备vLLM服务启动脚本

**node0**

```shell
local_ip="<NODE0_IP>"
nic_name="enp189s0f0"

export HCCL_IF_IP=$local_ip

#export PYTHONPATH=/workspace/vllm:$PYTHONPATH
export PYTHONPATH=/vllm-workspace/vllm:$PYTHONPATH

export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name
export HCCL_BUFFSIZE=1024
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export VLLM_USE_V1=1
export HCCL_OP_EXPANSION_MODE=AIV
export VLLM_VERSION=0.14.1
export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export VLLM_ASCEND_ENABLE_TOPK_OPTIMIZE=1
export VLLM_ASCEND_BALANCE_SCHEDULING=1
export VLLM_ASCEND_ENABLE_FLASHCOMM1=1

export LD_PRELOAD=/usr/lib/aarch64-linux-gnu/libjemalloc.so.2:$LD_PRELOAD

export VLLM_TORCH_PROFILER_DIR=/home
export VLLM_TORCH_PROFILER_WITH_STACK=0

export MMC_LOCAL_CONFIG_PATH=/usr/local/lib/python3.11/site-packages/memcache_hybrid/config/mmc.conf

vllm serve /data/GLM-4.7-w8a8/ \
    --host 0.0.0.0 \
    --port 8013 \
    --enable-expert-parallel \
    --tensor-parallel-size 8 \
    --data_parallel_size 2 \
    --data-parallel-size-local 1 \
    --data-parallel-address <NODE0_IP> \
    --data-parallel-rpc-port 13345  \
    --seed 1024 \
    --served-model-name GLM-4.7-w8a8 \
    --max-model-len 133120 \
    --max-num-batched-tokens 8192 \
    --max-num-seqs 32 \
    --async-scheduling \
    --quantization ascend \
    --trust-remote-code \
    --gpu-memory-utilization 0.9 \
    --speculative-config '{"num_speculative_tokens": 3, "model":"/data/GLM-4.7-w8a8/", "method":"mtp"}' \
    --compilation-config '{"cudagraph_capture_sizes": [1,4,8,16,32,64], "cudagraph_mode": "FULL_DECODE_ONLY"}' \
    --additional-config '{"ascend_compilation_config": {"fuse_qknorm_rope": true}, "ascend_fusion_config": {"fusion_ops_gmmswigluquant": false}, "multistream_overlap_shared_expert":"true", "enable_shared_expert_dp": "true"}' \
    --kv-transfer-config \
    '{
        "kv_connector": "AscendStoreConnector",
        "kv_role": "kv_both",
        "kv_connector_extra_config": {
            "backend": "memcache",
            "mooncake_rpc_port":"0"
        }
    }' 2>&1 | tee output.log

```

**node1**

```shell
local_ip="<NODE1_IP>" # Change to actual online card IP
nic_name="enp189s0f0" # Change to actual webcard name

export HCCL_IF_IP=$local_ip

#export PYTHONPATH=/workspace/vllm:$PYTHONPATH
export PYTHONPATH=/vllm-workspace/vllm:$PYTHONPATH

export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name
export HCCL_BUFFSIZE=1024
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export VLLM_USE_V1=1
export HCCL_OP_EXPANSION_MODE=AIV
export VLLM_VERSION=0.14.1
export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export VLLM_ASCEND_ENABLE_TOPK_OPTIMIZE=1
export VLLM_ASCEND_BALANCE_SCHEDULING=1
export VLLM_ASCEND_ENABLE_FLASHCOMM1=1

export LD_PRELOAD=/usr/lib/aarch64-linux-gnu/libjemalloc.so.2:$LD_PRELOAD

export VLLM_TORCH_PROFILER_DIR=/home
export VLLM_TORCH_PROFILER_WITH_STACK=0

export MMC_LOCAL_CONFIG_PATH=/usr/local/lib/python3.11/site-packages/memcache_hybrid/config/mmc.conf

vllm serve /data/GLM-4.7-w8a8/ \
    --host 0.0.0.0 \
    --port 8013 \
    --headless \
    --enable-expert-parallel \
    --tensor-parallel-size 8 \
    --data_parallel_size 2 \
    --data-parallel-size-local 1 \
    --data-parallel-start-rank 1 \
    --data-parallel-address <NODE1_IP> \
    --data-parallel-rpc-port 13345  \
    --seed 1024 \
    --served-model-name GLM-4.7-w8a8 \
    --max-model-len 133120 \
    --max-num-batched-tokens 8192 \
    --max-num-seqs 32 \
    --async-scheduling \
    --quantization ascend \
    --trust-remote-code \
    --gpu-memory-utilization 0.9 \
    --speculative-config '{"num_speculative_tokens": 3, "model":"/data/GLM-4.7-w8a8/", "method":"mtp"}' \
    --compilation-config '{"cudagraph_capture_sizes": [1,4,8,16,32,64], "cudagraph_mode": "FULL_DECODE_ONLY"}' \
    --additional-config '{"ascend_compilation_config": {"fuse_qknorm_rope": true}, "ascend_fusion_config": {"fusion_ops_gmmswigluquant": false}, "multistream_overlap_shared_expert":"true", "enable_shared_expert_dp": "true"}' \
    --kv-transfer-config \
    '{
        "kv_connector": "AscendStoreConnector",
        "kv_role": "kv_both",
        "kv_connector_extra_config": {
            "backend": "memcache",
            "mooncake_rpc_port":"0"
        }
    }' 2>&1 | tee output.log

```

**需要根据环境做相应修改的包括：**

- local_ip: Local IP address.
- nic_name: Local card name.
- data-parallel-address: both write the IP of the DP parallel main node.
- Weight path.

**Compared to the baseline script, the MF is enabled only with the following two changes:**

1. 添加了环境变量导入MemCache LocalService配置文件路径（这里给的是whl包默认配置文件路径）

    ```shell
    export MMC_LOCAL_CONFIG_PATH=/usr/local/lib/python3.11/site-packages/memcache_hybrid/config/mmc.conf
    ```

2. 添加 kv-transfer-config 启动参数

    ```shell
    --kv-transfer-config \
        '{
            "kv_connector": "AscendStoreConnector",
            "kv_role": "kv_both",
            "kv_connector_extra_config": {
                "backend": "memcache"
            }
        }'
    ```

### 4. 拉起服务

First, there is the need to pull up the MetaService metadata management service.

```shell
export MMC_META_CONFIG_PATH=/usr/local/lib/python3.11/site-packages/memcache_hybrid/config/mmc.conf
python3 -c "from memcache_hybrid import MetaService; MetaService.main()"
```

Scripts are then used to pull up the reasoning service and wait until the start is complete.

## 测试

Recommended VLLM official multi-wheel session test tool [vllm/benchmarks/multi_turn/README.md at main · vllm-project/vllm](https://github.com/vllm-project/vllm/blob/main/benchmarks/multi_turn/README.md).

Key parameters, such as the number of dialogues, the number of rounds, the output per round, can be configured in generate_multi_turn.json, for example, using the following first set of data:

```json
{
    "filetype": "generate_conversations",
    "num_conversations": 16,
    "text_files": ["pg1184.txt"],
    "print_stats": false,
    "prompt_input": {
        "num_turns": {
            "distribution": "constant",
            "value": 20
        },
        "prefix_num_tokens": {
            "distribution": "constant",
            "value": 10240
        },
        "num_tokens": {
            "distribution": "constant",
            "value": 10240
        }
    },
    "prompt_output": {
        "num_tokens": {
            "distribution": "constant",
            "value": 1024
        }
    }
}
```

Start the test with the following command:

```shell
python benchmark_serving_multi_turn.py \
    --model /data/GLM-4.7-w8a8/ \
    --served-model-name GLM-4.7-w8a8 \
    --input-file generate_multi_turn.json \
    --num-clients 8 \
    --max-active-conversations 16 \
    --no-early-stop \
    --request-timeout-sec 600 \
    -u http://<ip>:<port>                    # 推理服务启动的ip port
```

Where `--num-clients` is the number of simultaneous rounds.

**A2双机实测结果**

| MF      | 轮数 | 每轮输入 | 每轮输出 | 并发 | 总会话数 | HBM命中率 | DRAM命中率 | mean ttft (ms) | mean tpot (ms) | 总耗时 (s) |
| ------- | ---- | -------- | -------- | ---- | -------- | --------- | ---------- | -------------- | -------------- | ---------- |
| disable | 20   | 10240    | 1024     | 8    | 16       | 17.8%     | /          | 18320.94       | 126.96         | 2835.736   |
| enable  | 20   | 10240    | 1024     | 8    | 16       | 10.25%    | 55.75%     | 7646.07        | 65.63          | 1451.111   |
| disable | 20   | 9216     | 1024     | 8    | 20       | 24.15%    | /          | 15152.60       | 109.57         | 2647.894   |
| enable  | 20   | 9216     | 1024     | 8    | 20       | 21.25%    | 52.9%      | 6182.19        | 60.95          | 1411.294   |
| disable | 40   | 4096     | 1024     | 8    | 20       | 27.85%    | /          | 15090.55       | 107.69         | 5130.660   |
| enable  | 40   | 4096     | 1024     | 8    | 20       | 23.1%     | 60.85%     | 4253.99        | 48.70          | 2210.721   |

The average TTFT decline can be as high as 60 ~70%.

## 指标观察

The collection of data for the following indicators in the vLLM log allows for the mapping of trends in operational indicators.

```text
GPU KV cache usage: XX%, Prefix cache hit rate: XX%, External prefix cache hit rate: XX%
```

![A three-stage shift in GPU KV Cache usage and HBM hit rate, DRAM hit rate with sequence growth](https://raw.gitcode.com/user-images/assets/7672915/b3ec1e88-c776-453e-9fec-8909a7321f54/metrics-trend.png 'metrics-trend.png')

**Analysis**

- In the first phase, the usage rate of GPU KV Cache and the hit rate of HBM were increased in step with the length of the sequence.
- In the second phase, the use of GPU KV Cache reached more than 90 per cent, and Prefix Cache, a cache on the side of Device, was released, at a time when the HBM hit rate began to decline (dRAM hit rate started to rise when the memory pool was opened).
- Phase III, GPU KV Cache remained at more than 90 per cent, HBM was close to zero and DRAM continued to increase.

外部命中率越高，性能收益越明显。
