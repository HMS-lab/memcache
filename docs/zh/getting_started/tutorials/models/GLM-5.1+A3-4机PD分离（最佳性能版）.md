# GLM-5.1 +A3-4 PD separation (best performance version)

> [! TIP] Information
> **20260714 is out of date, please refer to[A3 * 4 + GLM5.1](./GLM-5.1+A3-4机PD分离.md)**

## 概述

[MemCache](https://gitcode.com/Ascend/memcache) It is a high-performance distributed KV Cache cache system designed for the AI reasoning scene, which achieves finer refinements for the arctic nodes, servers, and provides better High Availability capabilities, and an open-source reasoning framework for receiving vllm-ascend, SGLang, MindIE, etc.

**GLM-5.1** 是智谱最新旗舰模型，代码能力大大增强，**长程任务**显著提升，能够在单次任务中持续、自主地工作长达 8 小时，完成从规划、执行到迭代优化的完整闭环，交付工程级成果。使用MemCache作为vLLM KV Pool后端，可以实现高效的KV Cache存储和请求间复用，从而大幅优化长文本、高复用（prefix cache）场景下的TTFT和吞吐水平。

## Deployment View

4 A3 Node by 2P2D, adopted**Integrated deployment**LocalService for all nodes follows the vLLM process load (`dram.size = 25GB`) and uses `device_sdma` for transfer between nodes; requests for uniform transmission to P/ D nodes from the requested forwarding agent `load_balance_proxy_server_example.py` (capture as `start_proxy.sh` pull, default listening 8000 port).

```mermaid
flowchart TB
    classDef vllm fill:#ffe0b2,stroke:#ef6c00,stroke-width:2px
    classDef client fill:#fff59d,stroke:#f9a825,stroke-width:2px
    classDef ls fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef meta fill:#e3f2fd,stroke:#1976d2,stroke-width:2px
    classDef proxy fill:#ffebee,stroke:#d32f2f,stroke-width:2px

    subgraph P["P Node (P0, P1, A3)"]
        VP["vLLM Prefill Process<br/>Internal LocalService（device_sdma）<br/>dram.size = 25GB/cal"]:::vllm
    end
    subgraph D["D Nodes (D0, D1, A3)"]
        VD["vLLM Decode Process<br/>Internal LocalService（device_sdma）<br/>dram.size = 25GB/cal"]:::vllm
    end
    M["MetaService process <br/> deployed at any node"]:::meta
    X["Request for forwarding agent<br/>load_balance_proxy_server_example.py<br/>start_proxy.sh（--port 8000）"]:::proxy
    VP -- "meta_service_url" --> M
    VD -- "meta_service_url" --> M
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
| MetaService | Select any node | `mmc-meta.conf` | `ock.mmc.meta_service_url`、`ock.mmc.meta_service.config_store_url` |
| LocalService | All P/ D nodes loaded with vLLM process | `mmc-local.conf` | `ock.mmc.meta_service_url`、`ock.mmc.local_service.protocol = device_sdma`、`ock.mmc.local_service.dram.size` |
| Request forwarding proxy | Any machine with access to P/ D nodes (example `10.246.224.16`) | `start_proxy.sh` (internal call `load_balance_proxy_server_example.py`) | `--host`, `--port 8000`, `--prefiller-hosts`/ `--prefiller-ports`, `--decoder-hosts`/ `--decoder-ports` Fill in by actual P/ D node IP and port |

## 测试结果总结

在4机A3集群（每机8×910C，每张910C为双910B合封）上，基于GLM5.1 W8A8量化模型、PD分离架构（2 Prefill \* 4DP \* 8TP + 2 Decode \* 8DP \* 4TP），对MemCache前缀缓存进行了4组场景的性能测试。MMC使用 v1.1.1版本，每台机器配置500GB存储空间，总kv缓存空间2T，核心结论：

| 场景 | InputLen | OutputLen | 前缀数量 | 请求数量 | 并发 | 实际并发 | RR | 有无缓存 | TTFT平均(ms) | TTFT降幅 | TPOT平均(ms) | 吞吐(token/s) | 吞吐提升 |
|------|----------|-----------|----------|----------|------|----------|----|----------|--------------|----------|--------------|---------------|----------|
| 64K × 20CC | 65536 | 1024 | 10 | 80 | 20 | 17.67 | 0 | 无 | 35,124 | / | 21.6 | 316.1 | / |
| 64K × 20CC | 65536 | 1024 | 10 | 80 | 20 | 18.89 | 0 | 90% | 5,445 | 84.5% | 23.9 | 647.5 | 104.8% |
| 64K × 30CC | 65536 | 1024 | 15 | 120 | 30 | 26.70 | 0 | 无 | 61,898 | / | 22.1 | 323.5 | / |
| 64K × 30CC | 65536 | 1024 | 15 | 120 | 30 | 27.01 | 0 | 90% | 9,114 | 85.3% | 25.5 | 786.6 | 143.2% |
| 128K × 10CC | 131072 | 1024 | 5 | 40 | 10 | 9.10 | 0 | 无 | 51,366 | / | 20.7 | 128.4 | / |
| 128K × 10CC | 131072 | 1024 | 5 | 40 | 10 | 9.25 | 0 | 90% | 12,369 | 75.9% | 20.9 | 280.4 | 118.4% |
| 128K × 20CC | 131072 | 1024 | 10 | 80 | 20 | 17.82 | 0 | 无 | 107,496 | / | 20.3 | 142.3 | / |
| 128K × 20CC | 131072 | 1024 | 10 | 80 | 20 | 17.90 | 0 | 90% | 39,251 | 63.5% | 20.9 | 294.9 | 107.2% |

**Main conclusions**：

1. **64K 上下文**：提升并发可放大缓存收益，20 并发升至 30 并发后吞吐提升至 143.20%。
2. **同 20 并发下**，输入从 64K 拉长至 128K，TTFT 降幅由 84.5% 跌至 63.5%，缓存优化效果明显衰减。
3. **128K 超长上下文**：并发越高缓存收益越弱，并发 10 升至 20 时，TTFT 降幅、吞吐提升同步下降。因为系统并发能力的限制，当前DP4只支持4并发处理，排队抵消了一部分kvcache命中带来的收益。

## 部署

The deployment options used herein are based on: [Vllm-ascend Deployment of GLM-51 Official Guidance Document](https://docs.vllm.ai/projects/vllm-ascend-cn/zh-cn/latest/tutorials/models/GLM5.html) Modify.

【硬件配置】Atlas 900 A3 SuperPoD 四机64卡

【NPU驱动固件】25.5.1及以上

【L1 1520】1.5.0及以上

【CANN软件】CANN 8.5.1及以上

【推理框架】vLLM

【部署规格】1P1D （Prefill TP8 DP4 Decode TP4 DP8）

```text
torch                                    2.9.0+cpu
torch_npu                                2.9.0.post1+gitee7ba04
torchaudio                               2.9.0
torchvision                              0.24.0
transformers                             5.2.0
triton-ascend                            3.2.0.dev20260322
vllm                                     0.18.0+empty           /vllm-workspace/vllm
vllm_ascend                              0.18.0rc1              /vllm-workspace/vllm-ascend
```

**其中vllm和vllm-ascend需要安装补丁，操作方法如下：**

1. 修复mtp+kv pool兼容：<https://github.com/vllm-project/vllm-ascend/pull/7874>
2. KV cache传输稳定性：
   - <https://github.com/vllm-project/vllm-ascend/pull/8890>
   - <https://github.com/vllm-project/vllm-ascend/pull/8959>
   - <https://github.com/vllm-project/vllm-ascend/pull/9235>
   - <https://github.com/vllm-project/vllm-ascend/pull/7874>
3. metrics以及GLM5 chat template：<https://github.com/vllm-project/vllm/issues/39614>
4. 修复偶尔崩溃：<https://github.com/vllm-project/vllm/pull/34079>

### 1. Install MemFabric

MemCache and its companions have been installed in the official vllm-ascend mirror, and the available versions can be consulted in the following ways:

```shell
pip list | grep mem
```

The recommended stable version is 1.3.1. Install it with:

```shell
pip install memfabric_hybrid==1.3.1 --force-reinstall --no-deps
pip install memcache_hybrid==1.3.1 --force-reinstall --no-deps
```

如果因网络原因无法在线安装，可以在 [PyPI · The Python Package Index](https://pypi.org/) 下载安装包离线安装。

Installation of other non-official release versions for direct source compilation, reference [Official Compiled Document](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/install_run.md).

### 2. 修改配置文件

MemCache由MetaService和LocalService两个组件构成，其中LocalService集成到推理框架中随推理进程一同启动，负责内存申请、数据读写和传输，MetaService作为独立进程启动，通过TCP与LocalService建立连接，负责元数据管理、数据淘汰、主备切换（高可用等功能）。

On startup, the configurations of MetaService, LocalService are imported from the respective configuration files, the default configuration files are in the memcache whl package config directory.

```text
/usr/local/lib/python3.11/site-packages/memcache_hybrid/config
```

#### MetaService 配置文件

```ini
## IP 需要修改为MetaService启动节点IP
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## IP 需要修改为MetaService启动节点IP
ock.mmc.meta_service.config_store_url = tcp://127.0.0.1:6000

## HTTP service url
ock.mmc.meta_service.metrics_url = http://127.0.0.1:8000

## Log level: debug, info, warn, error
ock.mmc.log_level = info
```

#### LocalService 配置文件

```ini
## 配置为MetaService启动节点IP
ock.mmc.meta_service_url = tcp://127.0.0.1:5000

## 配置为MetaService启动节点IP
ock.mmc.local_service.config_store_url = tcp://127.0.0.1:6000

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## 超节点内sdma传输为A3典型配置
ock.mmc.local_service.protocol = device_sdma

## Each card (each vLLM inference process) contributes 25 GB. Adjust this value for your environment.
ock.mmc.local_service.dram.size = 25GB
```

More configurations can refer to official documents <https://gitcode.com/Ascend/memcache/blob/master/docs/zh/memcache_config.md>.

### 3. 准备推理服务启动相关脚本

#### 3.1 服务拉起辅助脚本

在每个节点上准备脚本 `launch_online_dp.py`：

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

#### 3.2 vLLM启动脚本

Prepare scripts on each node `run_dp_template.sh`:

**P0**

```shell
nic_name="br-provider" # change to your own nic name
local_ip="10.246.224.2" # change to your own ip

export HCCL_OP_EXPANSION_MODE="AIV"

export HCCL_IF_IP=$local_ip
export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name

export OMP_PROC_BIND=false
export OMP_NUM_THREADS=1
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export HCCL_BUFFSIZE=256

export ASCEND_AGGREGATE_ENABLE=1
export ASCEND_TRANSPORT_PRINT=1
export ACL_OP_INIT_MODE=1
export ASCEND_A3_ENABLE=1
export VLLM_NIXL_ABORT_REQUEST_TIMEOUT=300

export ASCEND_RT_VISIBLE_DEVICES=$1

export VLLM_ASCEND_ENABLE_FLASHCOMM1=1

export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export VLLM_ASCEND_ENABLE_MLAPO=1
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib

export MMC_LOCAL_CONFIG_PATH=/usr/local/python3.11.14/lib/python3.11/site-packages/memcache_hybrid/config/mmc-local.conf
export PYTHONHASHSEED=0
export VLLM_MOONCAKE_ABORT_REQUEST_TIMEOUT=180

vllm serve /model/ \
    --host 0.0.0.0 \
    --port $2 \
    --data-parallel-size $3 \
    --data-parallel-rank $4 \
    --data-parallel-address $5 \
    --data-parallel-rpc-port $6 \
    --tensor-parallel-size $7 \
    --enable-expert-parallel \
    --speculative-config '{"num_speculative_tokens": 3, "method":"deepseek_mtp"}' \
    --profiler-config \
    '{"profiler": "torch", "torch_profiler_dir": "./vllm_profile", "torch_profiler_with_stack": false}' \
    --seed 1024 \
    --served-model-name glm-5 \
    --max-model-len 200704 \
    --additional-config '{"enable_npugraph_ex": true, "fuse_muls_add": true, "multistream_overlap_shared_expert": true, "recompute_scheduler_enable": false}' \
    --max-num-batched-tokens 4096 \
    --trust-remote-code \
    --max-num-seqs 64 \
    --quantization ascend \
    --async-scheduling \
    --enable-chunked-prefill \
    --gpu-memory-utilization 0.95 \
    --enforce-eager \
    --enable-auto-tool-choice \
    --tool-call-parser glm47 \
    --reasoning-parser glm45 \
    --kv-transfer-config \
    '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_producer",
        "engine_id": "0",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeConnectorV1",
                    "kv_role": "kv_producer",
                    "kv_port": "40000",
                    "kv_connector_extra_config": {
                        "use_ascend_direct": true,
                        "prefill": {"dp_size": 4, "tp_size": 8},
                        "decode": {"dp_size": 8, "tp_size": 4}
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_producer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "lookup_rpc_port": "0"
                    }
                }
            ]
        }
    }'
```

**P1**

```shell
nic_name="br-provider" # change to your own nic name
local_ip="10.246.224.3" # change to your own ip

export HCCL_OP_EXPANSION_MODE="AIV"

export HCCL_IF_IP=$local_ip
export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name

export OMP_PROC_BIND=false
export OMP_NUM_THREADS=1
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export HCCL_BUFFSIZE=256

export ASCEND_AGGREGATE_ENABLE=1
export ASCEND_TRANSPORT_PRINT=1
export ACL_OP_INIT_MODE=1
export ASCEND_A3_ENABLE=1
export VLLM_NIXL_ABORT_REQUEST_TIMEOUT=300

export ASCEND_RT_VISIBLE_DEVICES=$1
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True

export VLLM_ASCEND_ENABLE_FLASHCOMM1=1

export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export VLLM_ASCEND_ENABLE_MLAPO=1
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib

export MMC_LOCAL_CONFIG_PATH=/usr/local/python3.11.14/lib/python3.11/site-packages/memcache_hybrid/config/mmc-local.conf
export PYTHONHASHSEED=0
export VLLM_MOONCAKE_ABORT_REQUEST_TIMEOUT=180

vllm serve /model/ \
    --host 0.0.0.0 \
    --port $2 \
    --data-parallel-size $3 \
    --data-parallel-rank $4 \
    --data-parallel-address $5 \
    --data-parallel-rpc-port $6 \
    --tensor-parallel-size $7 \
    --enable-expert-parallel \
    --speculative-config '{"num_speculative_tokens": 3, "method":"deepseek_mtp"}' \
    --profiler-config \
    '{"profiler": "torch", "torch_profiler_dir": "./vllm_profile", "torch_profiler_with_stack": false}' \
    --seed 1024 \
    --served-model-name glm-5 \
    --max-model-len 200704 \
    --additional-config '{"enable_npugraph_ex": true, "fuse_muls_add": true, "multistream_overlap_shared_expert": true, "recompute_scheduler_enable": false}' \
    --max-num-batched-tokens 4096 \
    --trust-remote-code \
    --max-num-seqs 64 \
    --gpu-memory-utilization 0.95 \
    --quantization ascend \
    --async-scheduling \
    --enable-chunked-prefill \
    --enforce-eager \
    --enable-auto-tool-choice \
    --tool-call-parser glm47 \
    --reasoning-parser glm45 \
    --kv-transfer-config \
    '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_producer",
        "engine_id": "0",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeConnectorV1",
                    "kv_role": "kv_producer",
                    "kv_port": "40000",
                    "kv_connector_extra_config": {
                        "use_ascend_direct": true,
                        "prefill": {"dp_size": 4, "tp_size": 8},
                        "decode": {"dp_size": 8, "tp_size": 4}
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_producer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "lookup_rpc_port": "1"
                    }
                }
            ]
        }
    }'
```

**D0**

```shell
nic_name="br-provider" # change to your own nic name
local_ip="10.246.224.15" # change to your own ip

export HCCL_OP_EXPANSION_MODE="AIV"

export HCCL_IF_IP=$local_ip
export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name

#Mooncake
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=1

export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export HCCL_BUFFSIZE=256

export ASCEND_AGGREGATE_ENABLE=1
export ASCEND_TRANSPORT_PRINT=1
export ACL_OP_INIT_MODE=1
export ASCEND_A3_ENABLE=1
export VLLM_NIXL_ABORT_REQUEST_TIMEOUT=300

export TASK_QUEUE_ENABLE=1

export ASCEND_RT_VISIBLE_DEVICES=$1

export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export VLLM_ASCEND_ENABLE_MLAPO=1
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib

export MMC_LOCAL_CONFIG_PATH=/usr/local/python3.11.14/lib/python3.11/site-packages/memcache_hybrid/config/mmc-local.conf
export PYTHONHASHSEED=0
export VLLM_MOONCAKE_ABORT_REQUEST_TIMEOUT=180

vllm serve /model/ \
    --host 0.0.0.0 \
    --port $2 \
    --data-parallel-size $3 \
    --data-parallel-rank $4 \
    --data-parallel-address $5 \
    --data-parallel-rpc-port $6 \
    --tensor-parallel-size $7 \
    --enable-expert-parallel \
    --speculative-config '{"num_speculative_tokens": 3,  "method":"deepseek_mtp"}' \
    --profiler-config \
    '{"profiler": "torch", "torch_profiler_dir": "./vllm_profile", "torch_profiler_with_stack": false}' \
    --seed 1024 \
    --served-model-name glm-5 \
    --max-model-len 200000 \
    --max-num-batched-tokens 32 \
    --compilation-config '{"cudagraph_mode":"FULL_DECODE_ONLY", "cudagraph_capture_sizes":[4, 8, 12, 16,20,24,28, 32]}' \
    --additional-config '{"enable_npugraph_ex": true, "fuse_muls_add": true, "multistream_overlap_shared_expert": true, "recompute_scheduler_enable": false}' \
    --trust-remote-code \
    --max-num-seqs 8 \
    --gpu-memory-utilization 0.92 \
    --async-scheduling \
    --enable-chunked-prefill \
    --quantization ascend \
    --enable-auto-tool-choice \
    --tool-call-parser glm47 \
    --reasoning-parser glm45 \
    --kv-transfer-config \
    '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_consumer",
        "engine_id": "1",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeConnectorV1",
                    "kv_role": "kv_consumer",
                    "kv_port": "40100",
                    "kv_connector_extra_config": {
                        "use_ascend_direct": true,
                        "prefill": {"dp_size": 4, "tp_size": 8},
                        "decode": {"dp_size": 8, "tp_size": 4}
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_consumer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "lookup_rpc_port": "2"
                    }
                }
            ]
        }
    }'
```

**D1**

```shell
nic_name="br-provider" # change to your own nic name
local_ip="10.246.224.17" # change to your own ip

export HCCL_OP_EXPANSION_MODE="AIV"

export HCCL_IF_IP=$local_ip
export GLOO_SOCKET_IFNAME=$nic_name
export TP_SOCKET_IFNAME=$nic_name
export HCCL_SOCKET_IFNAME=$nic_name

#Mooncake
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=1

export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export HCCL_BUFFSIZE=256

export ASCEND_AGGREGATE_ENABLE=1
export ASCEND_TRANSPORT_PRINT=1
export ACL_OP_INIT_MODE=1
export ASCEND_A3_ENABLE=1
export VLLM_NIXL_ABORT_REQUEST_TIMEOUT=300

export TASK_QUEUE_ENABLE=1

export ASCEND_RT_VISIBLE_DEVICES=$1

export VLLM_ASCEND_ENABLE_FUSED_MC2=1
export VLLM_ASCEND_ENABLE_MLAPO=1
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib

export MMC_LOCAL_CONFIG_PATH=/usr/local/python3.11.14/lib/python3.11/site-packages/memcache_hybrid/config/mmc-local.conf
export PYTHONHASHSEED=0
export VLLM_MOONCAKE_ABORT_REQUEST_TIMEOUT=180

vllm serve /model/ \
    --host 0.0.0.0 \
    --port $2 \
    --data-parallel-size $3 \
    --data-parallel-rank $4 \
    --data-parallel-address $5 \
    --data-parallel-rpc-port $6 \
    --tensor-parallel-size $7 \
    --enable-expert-parallel \
    --speculative-config '{"num_speculative_tokens": 3,  "method":"deepseek_mtp"}' \
    --profiler-config \
    '{"profiler": "torch",
    "torch_profiler_dir": "./vllm_profile",
    "torch_profiler_with_stack": false}' \
    --seed 1024 \
    --served-model-name glm-5 \
    --max-model-len 200000 \
    --max-num-batched-tokens 32 \
    --compilation-config '{"cudagraph_mode":"FULL_DECODE_ONLY", "cudagraph_capture_sizes":[4, 8, 12, 16,20,24,28, 32]}' \
    --additional-config '{"enable_npugraph_ex": true, "fuse_muls_add":true,"multistream_overlap_shared_expert":true,"recompute_scheduler_enable" : false}' \
    --trust-remote-code \
    --max-num-seqs 8 \
    --gpu-memory-utilization 0.92 \
    --async-scheduling \
    --enable-chunked-prefill \
    --quantization ascend \
    --enable-auto-tool-choice \
    --tool-call-parser glm47 \
    --reasoning-parser glm45 \
    --kv-transfer-config \
    '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_consumer",
        "engine_id": "1",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeConnectorV1",
                    "kv_role": "kv_consumer",
                    "kv_port": "40100",
                    "kv_connector_extra_config": {
                        "use_ascend_direct": true,
                        "prefill": {"dp_size": 4, "tp_size": 8},
                        "decode": {"dp_size": 8, "tp_size": 4}
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_consumer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "lookup_rpc_port": "3"
                    }
                }
            ]
        }
    }'
```

**需要根据环境做相应修改的包括：**

- local_ip: Local IP address.
- nic_name: Local card name.
- Weight path.

**Compared to the baseline script, the MF is enabled only with the following two changes:**

1. Adds an environment variable to import the MemCache LocalService profile path (here is the whl package default profile path).

    ```bash
    export MMC_LOCAL_CONFIG_PATH=/usr/local/lib/python3.11/site-packages/memcache_hybrid/config/mmc-local.conf
    ```

2. kv-transfer-config changed from only MooncakeConnectV1 to also MooncakeConnectV1+AscendStoreConnector.

   - MooncakeConnectorV1 is responsible for each request P=D transmits kvcache.
   - AscendStoreConnector is responsible for calling the memcache reading and writing interface to make the request re-trieved.

#### 3.3 请求转发脚本

Get agent from vllm-ascend repository[load_balance_proxy_server_example.py](https://github.com/vllm-project/vllm-ascend/blob/main/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py).

Start forwarding using the following scripts (requires to modify the corresponding ip, ip, port set for the actual start of the service):

```shell
unset http_proxy
unset https_proxy

python load_balance_proxy_server_example.py \
    --port 8000 \
    --host 10.246.224.16 \
    --prefiller-hosts \
        10.246.224.2 \
        10.246.224.2 \
        10.246.224.3 \
        10.246.224.3 \
    --prefiller-ports \
        6700  6701 \
        6700  6701 \
    --decoder-hosts \
        10.246.224.15 \
        10.246.224.15 \
        10.246.224.15 \
        10.246.224.15 \
        10.246.224.17 \
        10.246.224.17 \
        10.246.224.17 \
        10.246.224.17 \
    --decoder-ports \
        6721 6722 6723 6724 \
        6721 6722 6723 6724
```

### 4. 拉起服务

#### 4.1 拉起MetaService服务

任一节点拉起MetaService元数据管理服务

```shell
export MMC_META_CONFIG_PATH=/usr/local/lib/python3.11/site-packages/memcache_hybrid/config/mmc-meta.conf
python3 -c "from memcache_hybrid import MetaService; MetaService.main()"
```

#### 4.2 拉起推理服务

The reasoning service is then drawn up at each node by the following order.

**P0**

```shell
python launch_online_dp.py --dp-size 4 --tp-size 8 --dp-size-local 2 --dp-rank-start 0 --dp-address 10.246.224.2 --dp-rpc-port 63521 --vllm-start-port 6700
```

**P1**

```shell
python launch_online_dp.py --dp-size 4 --tp-size 8 --dp-size-local 2 --dp-rank-start 2 --dp-address 10.246.224.2 --dp-rpc-port 63521 --vllm-start-port 6700
```

**D0**

```shell
python launch_online_dp.py --dp-size 8 --tp-size 4 --dp-size-local 4 --dp-rank-start 0 --dp-address 10.246.224.15 --dp-rpc-port 63523 --vllm-start-port 6721
```

**D1**

```shell
python launch_online_dp.py --dp-size 8 --tp-size 4 --dp-size-local 4 --dp-rank-start 4 --dp-address 10.246.224.15 --dp-rpc-port 63523 --vllm-start-port 6721
```

Finally pull up a request for forwarding script:

```shell
bash start_proxy.sh
```

## FAQ

If you are wrong about your application memory: Try HalMemCreate Ret:-6, please.[MemCache +vLLM+A3 disaggregated deployment Document](../../MemCache+vLLM+A3分离部署案例.md).
