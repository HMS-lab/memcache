# DeepSeek-V4.1-Flash on two Atlas 650E nodes (1P1D)

## Overview

[MemCache](https://gitcode.com/Ascend/memcache) is a high-performance distributed KV cache for AI inference. It supports pooling across Ascend accelerators and servers, offers high availability, and integrates with inference frameworks such as vLLM Ascend, SGLang, and MindIE.

DeepSeek-V4.1-Flash is a multimodal mixture-of-experts model with 552 billion parameters, a one-million-token context window, and native visual understanding. Its asymmetric Causal Encoder-Decoder architecture, CSA2 compression, and KV cache compression activate 8 billion parameters on input and 16 billion on output. HBM and SSD cache requirements drop to one-quarter and one-eighth of the previous generation’s requirements, respectively.

## Deployment preparation

### Prerequisites

- Hardware: two Atlas 650E servers

- A5 and transfer protocols: see [A5 hardware support in MemFabric Hybrid](https://memfabric-hybrid.readthedocs.io/zh-cn/latest/wiki/user_guide/basic_configuration/hardware_support/#a5).

- Driver and firmware: 25.6.rc3.1 for A5 servers

- OS: openEuler 24.03 LTS SP3

- vLLM Ascend: 0.32.0rc1

### Prepare the environment

DeepSeek-V4.1-Flash-1017 weight download address:
[*https://www.modelscope.cn/models/deepseek-ai/DeepSeek-V4.1-Flash-1017*](https://www.modelscope.cn/models/deepseek-ai/DeepSeek-V4.1-Flash-1017)

Download weights to the host `/data/deepseek-ai/DeepSeek-V4.1-Flash` of two nodes (this directory is mounted into the container via the `/data` mounted below); use other directories to synchronize changes to `MODEL_PATH` in deployed scripts.

```shell
mkdir -p /data/deepseek-ai
modelscope download --model deepseek-ai/DeepSeek-V4.1-Flash-1017 --local_dir /data/deepseek-ai/DeepSeek-V4.1-Flash
```

Pull the vllm mirror:

```shell
docker pull quay.io/ascend/vllm-ascend:v0.32.0rc1-a5
```

Save as Start-docker-0.32rc1.sh script below

```bash
#!/bin/bash
IMAGES_ID="$1"
NAME="$2"

# Check that two arguments were passed: image ID and container name.
if [ $# -ne 2 ]; then
    echo "error: expected two arguments. Usage: $0 <image-id> <container-name>"
    exit 1
fi

# Check whether the image exists.
if ! docker images --format "{{.ID}}" | grep -q "^${IMAGES_ID:0:12}$"; then
    echo "error: image ID $IMAGES_ID does not exist"
    exit 1
fi

# Start the container. Quote variables to handle special characters.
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

Create a container with the following command. Use the image ID listed by `docker images`.

```bash
bash start-docker-0.32rc1.sh 04c836f810f4 dsv41-1p1d-32
```

Enter the container with the following command.

```bash
docker exec -it dsv41-1p1d-32 bash
```

## MemCache

### Install MemCache

The official vLLM Ascend image includes MemCache and its dependencies. Check the installed version as follows.

```shell
pip list | grep mem
```

The recommended stable release for this example is 1.3.1. Install it with the following command.

```shell
pip install memfabric_hybrid==1.3.1
pip install memcache_hybrid==1.3.1
```

For offline installation, download the packages from [PyPI](https://pypi.org/) on a connected machine.

Download links:

[memfabric](https://pypi.org/project/memfabric-hybrid/#history)

[memcache](https://pypi.org/project/memcache-hybrid/#history)

To install an unreleased version from source, see the [build and installation guide](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/install_run.md).

### Modify MemCache configuration file

**Step 1: Path to the configuration file**

On startup, the configurations of MetaService, LocalService are imported from the respective configuration files, the default configuration files are in the memcache whl package config directory.

```shell
# Find the Python path.
which python
/usr/local/python3.12.16/bin/python

# The configuration file is at the following path.
/usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf
/usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf

# Copy the configuration file to the working directory.
mkdir -p /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible
cp /usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/meta.conf
cp /usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/mmc-local.conf
```

**Step 2. Edit the configuration files**

In Main Node (IP)**P0_node_ip**) Pull up MetaService with the following changes to the mmc-meta.conf, mmc-local.conf configuration file.

> <span style="color:red">**• High-speed NIC IP: `P0_node_ip` must be an IP for carrying data-faced communications between nodes (e.g., Bond0, data0 etc.) and the use of management card (BMC/outside door management, floor management) IP should be strictly prohibited, otherwise bandwidth deficiencies, performance declines or even communication failures may result.**</span>

Modify MetaService profile:

```shell
vim /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/meta.conf
```

Amend to read as follows:

```ini
## Meta service start-up url
ock.mmc.meta_service_url = tcp://<P0_node_ip>:5000
## Set this IP address to the address of the MetaService node.

## Config store url
ock.mmc.meta_service.config_store_url = tcp://<P0_node_ip>:6000
## Set this IP address to the address of the MetaService node.

## HTTP service url
ock.mmc.meta_service.metrics_url = http://<P0_node_ip>:8000
## Set this IP address to the address of the MetaService node.

## Log level: debug, info, warn, error
ock.mmc.log_level = info
```

Note: The three above P0_node_ip needs to be replaced with the startup of the meta_service service node IP.

Modify the LocalService profile:

```shell
vim /data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/mmc-local.conf
```

Amend to read as follows:

```ini
## Meta service start-up url
## Keep consistent with the same name configuration in mmc-meta.conf
ock.mmc.meta_service_url = tcp://<P0_node_ip>:5000
## Use the IP address of the MetaService node.

## Config store url
## Keep consistent with the same name configuration in mmc-meta.conf
ock.mmc.local_service.config_store_url = tcp://<P0_node_ip>:6000
## Use the IP address of the MetaService node.

## Log level: debug, info, warn, error
ock.mmc.log_level = info

## The maximum supported rank count; once ranks are connected, no further modifications are allowed — a meta restart is required
ock.mmc.local_service.world_size = 256

## Data transfer protocol options
ock.mmc.local_service.protocol = device_urma
## Use device_urma on A5 devices.

## DRAM space usage
ock.mmc.local_service.dram.size = 128GB
```

Note: Two of these P0_node_ip points need to be replaced by the startup of the meta_service service node IP.

> The D node will also need to copy `mmc-local.conf` under `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/`, which is consistent with the P0 node (all pointing to MetaService on P0), only `mmc-meta.conf` will be used at the P0 node.

### Clear Cachespace for All Nodes

**If reboot has been restarted prior to deployment, you can skip this step.**

The Linux page cache may occupy memory that MemCache needs. Run `free -h` to check cache usage, then use the following commands to free the page cache. The first model start afterward may take longer because the weights must be read from storage again.

```shell
echo 3 > /proc/sys/vm/drop_caches
```

After cleaning, you can execute `free -h` to see if the buff/cache value is reduced.

To estimate available memory with a script, see the following guide.
[memfabric-hybrid - Wiki - AtomGit](https://gitcode.com/Ascend/memfabric_hybrid/wiki/FAQ.md#2-%E8%B0%83%E7%94%A8halmemcreate%E8%BF%94%E5%9B%9E%E9%94%99%E8%AF%AF%E7%A0%81-6)

### Start Main Process

Note: This operation will only be performed at the MetaService start-up node to start a MetaService service without specifying a specific directory to execute. The following is saved as start_meta_memcache.sh script:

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

Activate the following order to initiate metaservice:

```bash
bash start_meta_memcache.sh
```

## Deployment of DSV41-Flash services

See DeepSeek-V4.1-FlashThe following scripts are placed in the same work catalogue at each node. `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible` Next:

- `launch_online_dp.py`: DP Launcher, one copy each of the P/D nodes, with the same content;
- `run_dp_template.sh`: vLLM instance template, one copy each of the P/D nodes, with different content;
- `start_prefill.sh` (P node) and `start_decode.sh` (D node): Start entry.

`launch_online_dp.py` Through Relative Paths `./run_dp_template.sh` Raise the child process, and `start_*.sh` Yes, first. `cd` Go to your own directory, so the three must be in the same directory, or the subprocess will report `bash: ./run_dp_template.sh: No such file or directory`(exit code 127) All operations are performed under the above-mentioned directory.

### Preparation of scripts in this node container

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

### Prepare to deploy scripts run_dp_template.sh

> `nic_name`, `local_ip`, `MODEL_PATH` of two scripts need to be changed to the actual environment: `nic_name` uses `ifconfig` to query the actual NIC name, `local_ip` to fill in the actual IP (P node for example `100.100.135.84`, D for example for `100.100.135.85`), `MODEL_PATH` for the actual weighting directory. These values directly affect the initialization of HCCL/Gloo, and the copying of the illustrative values will result in failure to start or connection overtime.
>
> <span style="color:red">**High-speed NICs must be used: `nic_name` must fill high-speed NICs (such as Bond0, Data0 etc.) that carry data surface communications between nodes, `local_ip` must fill the IPs on the high-speed NIC; access to IPs for management cards (BMCs/outputs, management floors) is strictly prohibited. P/D nodes need to be selected in a consistent manner, otherwise they will lead to bandwidth deficiencies, reduced performance and even failure of communication.**</span>

Creates an example of the P-node vllm deployment script to save as `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/run_dp_template.sh` (in a directory with `launch_online_dp.py`).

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

# Replace these example values with the actual NIC name and local IP address.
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

Creates an example of D-node vllm deployment script to save as `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/run_dp_template.sh` (a directory with `launch_online_dp.py`).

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

# Replace these example values with the actual NIC name and local IP address.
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

### Ready to start scripts start_prefil.sh and start_decode.sh

> `--dp-address` in scripts needs to be replaced with the actual IP of this node (same as `local_ip` in deployed scripts), otherwise DP rank in this node cannot be connected. Both boot scripts are saved below `/data/32.0rc1-dsv41-1p1d-deploy/mmc-rt-visible/` and are of the same level as `run_dp_template.sh`.

P nodestart_prefill.sh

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

Node Dstart_decode.sh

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

### Commencing reasoning services in turn

Activate the P instance with the following command at the main node (IP address: P0_node_ip):

```bash
bash start_prefill.sh
```

Execute the following order to initiate instance D at another node:

```bash
bash start_decode.sh
```

### External service ip and port through proxy

Scripts are obtained from the version files in the container under the /vllm-workspace path:

```shell
root@localhost:/vllm-workspace# find -name load_balance_proxy_server_example.py
./vllm-ascend/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py
```

Create a script for proxy_1p1d.sh, pull up the proxy forwarding service, which reads as follows:

> `--prefiller-hosts` (8 P examples) and `--decoder-hosts` (8 D examples) in scripts are examples of IPs that need to be replaced with actual IPs for two nodes; `--host 0.0.0.0` listens to all NICs and can be changed to a specific address as needed.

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

P/ D's launcher is activated by `nohup ... &` backstage and the model is still loaded. Proxy only rounds `--max-waiting-retries` (default 3 times) and `--waiting-retry-interval` (default 10s) on the backend `/models`, and unprepared backends are discarded and not retrying again, so it is necessary to wait until P, D and each of the eight examples are ready and then pull up proxy. The following commands can be executed in the container:

```bash
prefiller_ip=100.100.135.84   # Change to P Node Actual IP
decoder_ip=100.100.135.85     # Change to D Node Actual IP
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

After creating the script, perform the following orders to pull up the agency service:

```bash
bash proxy_1p1d.sh
```

## Performance test

The benchmark uses DeepSeek-V4.1-Flash-1017 on two Atlas 650E servers, with eight prefill cards and eight decode cards. Half as many prefix types as concurrent requests and 90% prefix repetition simulate multiple AI coding users. Prefixes were warmed with `--dp 1`.

| Scenario | Input length | Actual concurrency | Cache | TTFT(ms) | TPOT(ms) | Output throughput (token/s) |
| --- | --- | --- | --- | --- | --- | --- |
| 64K × 64CC | 65536 | 57.78 | **Cache enabled** | 3065 | 8.2 | 5156.5 |
| 64K × 96CC | 65536 | 87.1 | **Cache enabled** | 3776 | 9.6 | 6574.7 |
| 64K × 128CC | 65536 | 115.34 | **Cache enabled** | 4682 | 10.3 | 7742.7 |
| 64K × 256CC | 65536 | 226.87 | **Cache enabled** | 15859 | 10.9 | 8617.5 |
| 128K × 64CC | 131072 | 58 | **Cache enabled** | 6565.8 | 7.8 | 4072.4 |
| 128K × 96CC | 131072 | 85.8 | **Cache enabled** | 12296.0 | 8.1 | 4265.5 |
| 128K × 128CC | 131072 | 113.89 | **Cache enabled** | 18193.4 | 8.2 | 4392.5 |
| 128K × 256CC | 131072 | 224.87 | **Cache enabled** | 42112.1 | 8.5 | 4534.7 |

Author: Zhang Guinan, Cosine
