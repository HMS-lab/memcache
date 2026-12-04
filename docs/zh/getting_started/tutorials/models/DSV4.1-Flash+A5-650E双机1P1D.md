# DSV4.1-Flash+A5 650E双机1P1D

## 概述

[MemCache](https://gitcode.com/Ascend/memcache) 是针对AI推理场景设计的高性能分布式KVCache缓存系统，针对昇腾超节点、服务器的实现了精细化性能调优，提供较好的High Availability能力，同时对接到vllm-ascend、sglang、mindie等开源推理框架。

DeepSeek-V4.1-Flash是深度求索发布的新一代高效多模态模型，采用552B参数MoE架构，支持1M上下文及原生视觉理解。通过创新的Causal Encoder-Decoder非对称架构、CSA2压缩稀疏注意力及KV Cache压缩技术，实现输入与输出阶段仅激活8B/16B参数，HBM和SSD缓存需求分别降至前代的1/4和1/8，在Agent、代码及复杂推理任务中兼顾模型能力、推理速度与部署成本。

## 部署准备

### 前置要求

【硬件规格】：Atlas 650E双机

【A5机型和传输协议】：A5机型和传输协议支持列表，请参考 [MemFabric Hybrid 硬件支持 - A5](https://memfabric-hybrid.readthedocs.io/zh-cn/latest/wiki/user_guide/basic_configuration/hardware_support/#a5)。

【驱动固件】：25.6.rc3.1（注意：驱动要能配套A5 server机型）

【OS版本】openEuler 24.03 LTS SP3

【vLLM Ascend版本】0.32.0rc1

### 环境准备

DeepSeek-V4.1-Flash-1017 权重下载地址：
[*https://www.modelscope.cn/models/deepseek-ai/DeepSeek-V4.1-Flash-1017*](https://www.modelscope.cn/models/deepseek-ai/DeepSeek-V4.1-Flash-1017)

将权重下载到两个节点的宿主机 `/data/deepseek-ai/DeepSeek-V4.1-Flash`（该目录通过下文的 `/data` 挂载映射进容器）；如使用其他目录，请同步修改部署脚本中的 `MODEL_PATH`。

```shell
mkdir -p /data/deepseek-ai
modelscope download --model deepseek-ai/DeepSeek-V4.1-Flash-1017 --local_dir /data/deepseek-ai/DeepSeek-V4.1-Flash
```

拉取vllm镜像：

```shell
docker pull quay.io/ascend/vllm-ascend:v0.32.0rc1-a5
```

以下保存为start-docker-0.32rc1.sh脚本

```bash
#!/bin/bash
IMAGES_ID="$1"
NAME="$2"

# 检查参数数量（需要2个：镜像ID和容器名）
if [ $# -ne 2 ]; then
    echo "error: 需要传入2个参数，格式：$0 <镜像ID> <容器名>"
    exit 1
fi

# 检查镜像是否存在
if ! docker images --format "{{.ID}}" | grep -q "^${IMAGES_ID:0:12}$"; then
    echo "error: 镜像ID $IMAGES_ID 不存在"
    exit 1
fi

# 启动容器（变量加引号，避免特殊字符问题）
docker run --name "${NAME}" -it -d --net=host --shm-size=512g \
    --privileged=true \
    -w /data/32.0rc1-dsv41-1p1d-deploy \
    --device /dev/davinci0 \
    --device /dev/davinci1 \
    --device /dev/davinci2 \
    --device /dev/davinci3 \
    --device /dev/davinci4 \
    --device /dev/davinci5 \
    --device /dev/davinci6 \
    --device /dev/davinci7 \
    --device /dev/davinci_manager \
    --device /dev/hisi_hdc \
    --device /dev/ummu \
    --device /dev/uburma \
    -v /usr/local/Ascend/driver:/usr/local/Ascend/driver \
    -v /etc/ascend_install.info:/etc/ascend_install.info \
    -v /usr/local/sbin:/usr/local/sbin \
    -v /usr/local/dcmi:/usr/local/dcmi \
    -v /usr/local/bin/npu-smi:/usr/local/bin/npu-smi \
    -v /usr/local/sbin/npu-smi:/usr/local/sbin/npu-smi \
    -v /etc/hccn.conf:/etc/hccn.conf \
    -v /home:/home \
    -v /mnt:/mnt \
    -v /tmp:/tmp \
    -v /data:/data \
    -v /usr/share/zoneinfo/Asia/Shanghai:/etc/localtime \
    -e LC_TIME=C \
    "${IMAGES_ID}" bash
```

执行以下命令创建容器（镜像 ID 以 `docker images` 实际输出为准）：

```bash
bash start-docker-0.32rc1.sh 04c836f810f4 dsv41-1p1d-32
```

执行以下命令进入创建完成的容器：

```bash
docker exec -it dsv41-1p1d-32 bash
```

## MemCache

### 安装

vllm-ascend官方镜像中已安装memcache及其配套，可通过如下方式查询已有版本：

```shell
pip list | grep mem
```

目前推荐的稳定版本为1.3.1，安装命令为：

```shell
pip install memfabric_hybrid==1.3.1
pip install memcache_hybrid==1.3.1
```

如果因网络原因无法在线安装，可以在 [PyPI · The Python Package Index](https://pypi.org/) 下载安装包离线安装。

下载链接：

[memfabric](https://pypi.org/project/memfabric-hybrid/#history)

[memcache](https://pypi.org/project/memcache-hybrid/#history)

安装其他非正式发布版可以直接源码编译安装，参考 [官方编译文档](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/install_run.md) 即可。

### 修改MemCache配置文件

**步骤一：获取配置文件路径**

启动时MetaService、LocalService的配置由各自配置文件导入，默认配置文件在memcache的whl包config目录下。

```shell
# 获取python路径
which python
/usr/local/python3.12.16/bin/python

# 则配置文件路径为
/usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf
/usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf

# 将配置文件复制到当前的工作路径
mkdir -p /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible
cp /usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/meta.conf
cp /usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/mmc-local.conf
```

**步骤二：修改配置文件**

在主节点（IP记为**P0_node_ip**）拉起MetaService，需将mmc-meta.conf、mmc-local.conf配置文件做如下修改。

> <span style="color:red">**⚠️ 必须使用高速网卡 IP：`P0_node_ip` 必须是承载节点间数据面通信的高速网卡（如 bond0、data0 等）的 IP，严禁使用管理网卡（BMC/带外管理口、管理平面）IP，否则会导致带宽不足、性能下降甚至通信失败。**</span>

修改MetaService配置文件：

```shell
vim /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/meta.conf
```

进行如下内容修改：

```ini
## Meta service start-up url
ock.mmc.meta_service_url = tcp://<P0_node_ip>:5000
## IP 需要修改为MetaService启动节点IP

## Config store url
ock.mmc.meta_service.config_store_url = tcp://<P0_node_ip>:6000
## IP 需要修改为MetaService启动节点IP

## HTTP service url
ock.mmc.meta_service.metrics_url = http://<P0_node_ip>:8000
## IP 需要修改为MetaService启动节点IP

## Log level: debug, info, warn, error
ock.mmc.log_level = info
```

注意：以上3处 P0_node_ip 需改为启动meta_service服务节点IP。

修改LocalService配置文件：

```shell
vim /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/mmc-local.conf
```

进行如下内容修改：

```ini
## Meta service start-up url
## Keep consistent with the same name configuration in mmc-meta.conf
ock.mmc.meta_service_url = tcp://<P0_node_ip>:5000
## 配置为MetaService启动节点IP

## Config store url
## Keep consistent with the same name configuration in mmc-meta.conf
ock.mmc.local_service.config_store_url = tcp://<P0_node_ip>:6000
## 配置为MetaService启动节点IP

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## The maximum supported rank count; once ranks are connected, no further modifications are allowed — a meta restart is required
ock.mmc.local_service.world_size = 256

## Data transfer protocol options
ock.mmc.local_service.protocol = device_urma
## A5设备使用device_urma

## DRAM space usage
ock.mmc.local_service.dram.size = 128GB

ock.mmc.local_service.max.dram.size = 2048GB
## 新增配置
```

注意：其中2处 P0_node_ip 需改为启动meta_service服务节点IP。

> D 节点也需将 `mmc-local.conf` 复制到 `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/` 下，内容与 P0 节点一致（均指向 P0 上的 MetaService），仅 `mmc-meta.conf` 只需在 P0 节点使用。

### 所有节点清理缓存空间

**若部署服务前已reboot重启过节点，则可跳过此步骤。**

系统缓存空间中可能占用了部分memcache可用内存地址，执行free -h命令可查看系统缓存空间占用情况，需执行以下命令清理缓存，给memcache分配更多的可用空间。注意：若出现之前拉起模型服务速度快，清理缓存后拉起模型服务的速度变慢属于正常现象，因为缓存中的模型权重被清空，需重新加载，时间变长。

```shell
echo 3 > /proc/sys/vm/drop_caches
```

清理完成后，可执行 `free -h` 查看 buff/cache 值是否降低。

或通过脚本扫描可用空间，请参考以下链接：
[memfabric-hybrid - Wiki - AtomGit](https://gitcode.com/Ascend/memfabric_hybrid/wiki/FAQ.md#2-%E8%B0%83%E7%94%A8halmemcreate%E8%BF%94%E5%9B%9E%E9%94%99%E8%AF%AF%E7%A0%81-6)

### 启动主进程

注意：本操作只需在MetaService启动节点上执行，启动一个MetaService服务即可，不需指定具体目录执行。以下保存为start_meta_memcache.sh脚本：

```bash
#!/bin/bash
source /root/.bashrc
unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY
export INSTALL_PATH="/usr/local/python3.12.16/lib/python3.12/site-packages"
export LD_LIBRARY_PATH="$INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export MMC_META_CONFIG_PATH="/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/meta.conf"
export PYTHONHASHSEED=0
nohup python3 -c 'from memcache_hybrid import MetaService; MetaService.main()' > "/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/meta.log" 2>&1 &
```

执行以下命令启动metaservice：

```bash
bash start_meta_memcache.sh
```

## 部署DSV4.1-Flash服务

依次参照以下章节顺序，进行DeepSeek-V4.1-Flash-1017的vllm服务配置双机A5 PD分离部署。以下脚本在每个节点均放在同一工作目录 `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible` 下：

- `launch_online_dp.py`：DP 启动器，P/D 节点各一份，内容相同；
- `run_dp_template.sh`：vLLM 实例模板，P/D 节点各一份，内容不同；
- `start_prefill.sh`（P 节点）与 `start_decode.sh`（D 节点）：启动入口。

`launch_online_dp.py` 通过相对路径 `./run_dp_template.sh` 拉起子进程，且 `start_*.sh` 会先 `cd` 到自身所在目录，因此三者必须位于同一目录，否则子进程会报 `bash: ./run_dp_template.sh: No such file or directory`（退出码 127）。以下操作均在上述目录下执行。

### 本节点容器中准备脚本launch_online_dp.py

```python
import argparse
import asyncio


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dp-size", type=int, required=True)
    parser.add_argument("--tp-size", type=int, default=1)
    parser.add_argument("--dp-size-local", type=int, default=-1)
    parser.add_argument("--dp-rank-start", type=int, default=0)
    parser.add_argument("--dp-address", type=str, required=True)
    parser.add_argument("--dp-rpc-port", type=str, default="12345")
    parser.add_argument("--vllm-start-port", type=int, default=9000)
    return parser.parse_args()


async def run_rank(args, local_rank):
    dp_rank = args.dp_rank_start + local_rank
    first_device = local_rank * args.tp_size
    devices = ",".join(str(i) for i in range(first_device, first_device + args.tp_size))
    process = await asyncio.create_subprocess_exec(
        "bash", "./run_dp_template.sh", devices,
        str(args.vllm_start_port + local_rank), str(args.dp_size), str(dp_rank),
        args.dp_address, args.dp_rpc_port, str(args.tp_size),
    )
    try:
        status = await process.wait()
    finally:
        if process.returncode is None:
            process.terminate()
            await process.wait()
    if status:
        raise RuntimeError(f"DP rank {dp_rank} exited with status {status}")


async def main():
    args = parse_args()
    local_size = args.dp_size if args.dp_size_local == -1 else args.dp_size_local
    last_rank = args.dp_rank_start + local_size - 1
    if min(local_size, args.tp_size) < 1 or not 0 <= args.dp_rank_start <= last_rank < args.dp_size:
        raise ValueError("Check the DP size, local size, starting rank, and TP size.")
    async with asyncio.TaskGroup() as ranks:
        for local_rank in range(local_size):
            ranks.create_task(run_rank(args, local_rank))


if __name__ == "__main__":
    asyncio.run(main())
```

### 准备部署脚本run_dp_template.sh

> 两份脚本中的 `nic_name`、`local_ip`、`MODEL_PATH` 需按实际环境修改：`nic_name` 通过 `ifconfig` 查询实际网卡名，`local_ip` 填本节点实际 IP（P 节点示例为 `100.100.135.84`，D 节点示例为 `100.100.135.85`），`MODEL_PATH` 与实际权重落盘目录保持一致。这些值直接影响 HCCL/Gloo 初始化，照抄示例值会导致启动失败或连接超时。
>
> <span style="color:red">**⚠️ 必须使用高速网卡：`nic_name` 必须填承载节点间数据面通信的高速网卡（如 bond0、data0 等），`local_ip` 必须填该高速网卡上的 IP；严禁使用管理网卡（BMC/带外管理口、管理平面）的 IP。P/D 两节点的选择需保持一致，否则会导致带宽不足、性能下降甚至通信失败。**</span>

创建P节点vllm实例部署脚本，保存为 `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/run_dp_template.sh`（与 `launch_online_dp.py` 同目录）。

```bash
#!/usr/bin/env bash

# Arguments passed by launch_online_dp.py, in order:
# $1: Comma-separated visible NPU IDs (one ID for DP8/TP1).
# $2: API port for this rank (7100-7107).
# $3: Global DP size of this role's group (8 for DP8).
# $4: Global DP rank in this role's group (0-7 for DP8).
# $5: IP address of this role's DP coordinator.
# $6: DP coordinator RPC port (12321).
# $7: Number of NPUs per DP rank, or TP size (1).

# 修改为实际网卡名与本节点IP，此处为示例
nic_name="bond0"
local_ip="100.100.135.84"
MODEL_PATH="/data/deepseek-ai/DeepSeek-V4.1-Flash"

export VLLM_USE_V2_MODEL_RUNNER=1
export VLLM_HOST_IP="$local_ip"
export HCCL_IF_IP="$local_ip"
export GLOO_SOCKET_IFNAME="$nic_name"
export TP_SOCKET_IFNAME="$nic_name"
export HCCL_SOCKET_IFNAME="$nic_name"
export HCCL_OP_EXPANSION_MODE=CCU_SCHED
export HCCL_BUFFSIZE=1024
export HCCL_CONNECT_TIMEOUT=1200
export HCCL_EXEC_TIMEOUT=2040
export VLLM_EXECUTE_MODEL_TIMEOUT_SECONDS=3000
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export ASCEND_RT_VISIBLE_DEVICES="$1"
export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'

MEMCACHE_INSTALL_PATH="/usr/local/python3.12.16/lib/python3.12/site-packages"
MEMCACHE_CONFIG_DIR="/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible"
export MMC_LOCAL_CONFIG_PATH="$MEMCACHE_CONFIG_DIR/mmc-local.conf"
export LD_LIBRARY_PATH="$MEMCACHE_INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

exec vllm serve "$MODEL_PATH" \
    --host "$local_ip" \
    --port "$2" \
    --served-model-name dsv41 \
    --data-parallel-size "$3" \
    --data-parallel-size-local 1 \
    --data-parallel-rank "$4" \
    --data-parallel-address "$5" \
    --data-parallel-rpc-port "$6" \
    --tensor-parallel-size "$7" \
    --enable-expert-parallel \
    --max-model-len 1048576 \
    --max-num-batched-tokens 5120 \
    --max-num-seqs 16 \
    --gpu-memory-utilization 0.90 \
    --block-size 128 \
    --quantization deepseek_v4_fp8 \
    --engram-config '{"cpu_offload":true,"dp_shared_memory":true}' \
    --tokenizer-mode deepseek_v41 \
    --tool-call-parser deepseek_v41 \
    --reasoning-parser deepseek_v41 \
    --enable-auto-tool-choice \
    --trust-remote-code \
    --enable-prefix-caching \
    --swa-bounded-replay \
    --enforce-eager \
    --speculative-config '{"method":"dspark","num_speculative_tokens":5,"enforce_eager":true}' \
    --additional-config '{
        "multistream_engram_overlap": false,
        "multistream_overlap_shared_expert": true
    }' \
    --kv-transfer-config '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_producer",
        "kv_load_failure_policy": "fail",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeHybridConnector",
                    "kv_role": "kv_producer",
                    "kv_port": 26010,
                    "kv_connector_extra_config": {
                        "prefill": {
                            "dp_size": 8,
                            "tp_size": 1
                        },
                        "decode": {
                            "dp_size": 8,
                            "tp_size": 1
                        }
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_producer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "lookup_rpc_port": "0",
                        "use_layerwise": false
                    }
                }
            ]
        }
    }'
```

创建D节点vllm实例部署脚本，保存为 `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/run_dp_template.sh`（与 `launch_online_dp.py` 同目录）。

```bash
#!/usr/bin/env bash

# Arguments passed by launch_online_dp.py, in order:
# $1: Comma-separated visible NPU IDs (one ID for DP8/TP1).
# $2: API port for this rank (7100-7107).
# $3: Global DP size of this role's group (8 for DP8).
# $4: Global DP rank in this role's group (0-7 for DP8).
# $5: IP address of this role's DP coordinator.
# $6: DP coordinator RPC port (12321).
# $7: Number of NPUs per DP rank, or TP size (1).

# 修改为实际网卡名与本节点IP，此处为示例
nic_name="bond0"
local_ip="100.100.135.85"
MODEL_PATH="/data/deepseek-ai/DeepSeek-V4.1-Flash"

export VLLM_USE_V2_MODEL_RUNNER=1
export VLLM_HOST_IP="$local_ip"
export HCCL_IF_IP="$local_ip"
export GLOO_SOCKET_IFNAME="$nic_name"
export TP_SOCKET_IFNAME="$nic_name"
export HCCL_SOCKET_IFNAME="$nic_name"
export HCCL_OP_EXPANSION_MODE=CCU_SCHED
export HCCL_BUFFSIZE=1600
export HCCL_CONNECT_TIMEOUT=1200
export HCCL_EXEC_TIMEOUT=2040
export VLLM_EXECUTE_MODEL_TIMEOUT_SECONDS=3000
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export ASCEND_RT_VISIBLE_DEVICES="$1"
export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'

MEMCACHE_INSTALL_PATH="/usr/local/python3.12.16/lib/python3.12/site-packages"
MEMCACHE_CONFIG_DIR="/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible"
export MMC_LOCAL_CONFIG_PATH="$MEMCACHE_CONFIG_DIR/mmc-local.conf"
export LD_LIBRARY_PATH="$MEMCACHE_INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

exec vllm serve "$MODEL_PATH" \
    --host "$local_ip" \
    --port "$2" \
    --served-model-name dsv41 \
    --data-parallel-size "$3" \
    --data-parallel-size-local 1 \
    --data-parallel-rank "$4" \
    --data-parallel-address "$5" \
    --data-parallel-rpc-port "$6" \
    --tensor-parallel-size "$7" \
    --enable-expert-parallel \
    --max-model-len 1048576 \
    --max-num-batched-tokens 1024 \
    --max-num-seqs 64 \
    --gpu-memory-utilization 0.92 \
    --block-size 128 \
    --quantization deepseek_v4_fp8 \
    --engram-config '{"cpu_offload":true,"dp_shared_memory":true}' \
    --tokenizer-mode deepseek_v41 \
    --tool-call-parser deepseek_v41 \
    --reasoning-parser deepseek_v41 \
    --enable-auto-tool-choice \
    --trust-remote-code \
    --enable-prefix-caching \
    --no-swa-bounded-replay \
    --compilation-config '{"cudagraph_mode":"FULL_DECODE_ONLY"}' \
    --speculative-config '{"method":"dspark","num_speculative_tokens":5}' \
    --additional-config '{
        "multistream_overlap_shared_expert": true,
        "combine_quant_mode": 4,
        "scheduler_config": {
            "recompute_scheduler_enable": true
        }
    }' \
    --kv-transfer-config '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_consumer",
        "kv_load_failure_policy": "fail",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeHybridConnector",
                    "kv_role": "kv_consumer",
                    "kv_port": 27010,
                    "kv_connector_extra_config": {
                        "prefill": {
                            "dp_size": 8,
                            "tp_size": 1
                        },
                        "decode": {
                            "dp_size": 8,
                            "tp_size": 1
                        }
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_consumer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "lookup_rpc_port": "0",
                        "use_layerwise": false
                    }
                }
            ]
        }
    }'
```

### 准备启动脚本start_prefill.sh和start_decode.sh

> 脚本中的 `--dp-address` 需替换为本节点实际 IP（与部署脚本中的 `local_ip` 一致），否则本节点内 DP rank 无法建立连接。两份启动脚本分别保存到 `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/` 下，与 `run_dp_template.sh` 同级。

P节点start_prefill.sh

```bash
#!/bin/bash
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)" || exit 1
cd "$SCRIPT_DIR" || exit 1
nohup python3 launch_online_dp.py \
--dp-size 8 \
--tp-size 1 \
--dp-size-local 8 \
--dp-rank-start 0 \
--dp-address 100.100.135.84 \
--dp-rpc-port 12321 \
--vllm-start-port 7100 \
> "$SCRIPT_DIR/prefill.launcher.log" 2>&1 &
```

D节点start_decode.sh

```bash
#!/bin/bash
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)" || exit 1
cd "$SCRIPT_DIR" || exit 1
nohup python3 launch_online_dp.py \
--dp-size 8 \
--tp-size 1 \
--dp-size-local 8 \
--dp-rank-start 0 \
--dp-address 100.100.135.85 \
--dp-rpc-port 12321 \
--vllm-start-port 7100 \
> "$SCRIPT_DIR/decode.launcher.log" 2>&1 &
```

### 依次启动推理服务

在主节点（IP地址：P0_node_ip）执行以下命令启动P实例：

```bash
bash start_prefill.sh
```

在另一个节点执行以下命令启动D实例：

```bash
bash start_decode.sh
```

### 通过proxy对外提供服务ip和端口

脚本从容器中的/vllm-workspace路径下的版本文件中获取：

```shell
root@localhost:/vllm-workspace# find -name load_balance_proxy_server_example.py
./vllm-ascend/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py
```

创建proxy_1p1d.sh脚本，拉起代理转发服务，脚本内容如下：

> 脚本中的 `--prefiller-hosts`（8 个 P 实例）与 `--decoder-hosts`（8 个 D 实例）为示例 IP，需替换为两个节点的实际 IP；`--host 0.0.0.0` 监听所有网卡，可按需改为具体地址。

```bash
#!/bin/bash
# proxy：/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/proxy.log，8 P（.84:7100-7107）+ 8 D（.85:7100-7107）

unset ftp_proxy
unset https_proxy
unset http_proxy

nohup python3 /vllm-workspace/vllm-ascend/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py \
    --host 0.0.0.0 \
    --port 1999 \
    --prefiller-hosts \
        100.100.135.84 100.100.135.84 100.100.135.84 100.100.135.84 \
        100.100.135.84 100.100.135.84 100.100.135.84 100.100.135.84 \
    --prefiller-ports 7100 7101 7102 7103 7104 7105 7106 7107 \
    --decoder-hosts \
        100.100.135.85 100.100.135.85 100.100.135.85 100.100.135.85 \
        100.100.135.85 100.100.135.85 100.100.135.85 100.100.135.85 \
    --decoder-ports 7100 7101 7102 7103 7104 7105 7106 7107 \
    > /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/proxy.log 2>&1 &
```

P/D 的 launcher 通过 `nohup ... &` 后台启动，命令返回时模型仍在加载。proxy 仅按 `--max-waiting-retries`（默认 3 次）和 `--waiting-retry-interval`（默认 10s）轮询后端 `/models`，未就绪的后端会被丢弃且不再重试，因此需先等待 P、D 各 8 个实例全部就绪，再拉起 proxy。可在容器内执行以下命令等待：

```bash
prefiller_ip=100.100.135.84   # 修改为P节点实际IP
decoder_ip=100.100.135.85     # 修改为D节点实际IP
for port in 7100 7101 7102 7103 7104 7105 7106 7107; do
    until curl -sf "http://$prefiller_ip:$port/models" > /dev/null; do
        echo "waiting for prefill $port ..."
        sleep 10
    done
    until curl -sf "http://$decoder_ip:$port/models" > /dev/null; do
        echo "waiting for decode $port ..."
        sleep 10
    done
done
```

创建好脚本后，执行以下命令拉起代理服务：

```bash
bash proxy_1p1d.sh
```

## 性能测试

在650E双机上，基于DeepSeek-V4.1-Flash-1017模型、PD分离架构（8卡 Prefill + 8卡 Decode），对MemCache前缀缓存进行了4组场景的性能测试。有缓存测试数据的前缀数量种类是并发数量一半，90%前缀重复，--dp 1预热前缀测试，模拟多用户多种前缀AI Coding场景。主要结果：

| 场景 | Input Len | 实际 并发 | 有无缓存 | TTFT(ms) | TPOT(ms) | 输出吞吐(token/s) |
| --- | --- | --- | --- | --- | --- | --- |
| 64K × 64CC | 65536 | 57.78 | **有缓存** | 3065 | 8.2 | 5156.5 |
| 64K × 96CC | 65536 | 87.1 | **有缓存** | 3776 | 9.6 | 6574.7 |
| 64K × 128CC | 65536 | 115.34 | **有缓存** | 4682 | 10.3 | 7742.7 |
| 64K × 256CC | 65536 | 226.87 | **有缓存** | 15859 | 10.9 | 8617.5 |
| 128K × 64CC | 131072 | 58 | **有缓存** | 6565.8 | 7.8 | 4072.4 |
| 128K × 96CC | 131072 | 85.8 | **有缓存** | 12296.0 | 8.1 | 4265.5 |
| 128K × 128CC | 131072 | 113.89 | **有缓存** | 18193.4 | 8.2 | 4392.5 |
| 128K × 256CC | 131072 | 224.87 | **有缓存** | 42112.1 | 8.5 | 4534.7 |

作者：张贵楠、余弦
