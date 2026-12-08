# DeepSeek-V4-Flash on A5 with single-node prefill and decode

## Overview

[MemCache](https://gitcode.com/Ascend/memcache) is a high-performance distributed KV cache for AI inference. It supports pooling across Ascend accelerators and servers, offers high availability, and integrates with inference frameworks such as vLLM Ascend, SGLang, and MindIE.

DeepSeek-V4 supports up to one million tokens of context and is designed for agent tasks and reasoning. DeepSeek-V4-Flash uses fewer model parameters and activations than DeepSeek-V4-Pro while retaining similar reasoning capabilities, making API service faster and more economical. With MemCache as the vLLM KV pool backend, requests can reuse cached prefixes, reducing time to first token and increasing throughput for long, repeated inputs.

## Deployment preparation

### Prerequisites

- Hardware: one Atlas 650E server

- A5 and transfer protocols: see [A5 hardware support in MemFabric Hybrid](https://memfabric-hybrid.readthedocs.io/zh-cn/latest/wiki/user_guide/basic_configuration/hardware_support/#a5).

- Driver and firmware: 25.6.rc3.1 for A5 servers

- OS: openEuler 24.03 LTS SP3

- vLLM Ascend: 0.30.0

### Prepare the environment

DeepSeek-V4-Flash-0731 weight download address:
[*https://www.modelscope.cn/models/deepseek-ai/DeepSeek-V4-Flash-0731*](https://www.modelscope.cn/models/deepseek-ai/DeepSeek-V4-Flash-0731)

Download weights to the host `/data/deepseek-ai/DeepSeek-V4-Flash-0731`. This directory is mounted on the following container `/data`, and the path inside the container is consistent; if you want to place them elsewhere, change the weight path of `vllm serve` in the startup script simultaneously.

```shell
mkdir -p /data/deepseek-ai
modelscope download --model deepseek-ai/DeepSeek-V4-Flash-0731 --local_dir /data/deepseek-ai/DeepSeek-V4-Flash-0731
```

Pull vLLM mirror:

```shell
docker pull quay.io/ascend/vllm-ascend:v0.30.0-a5
```

Save as start_docker.sh script below

```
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
    -w /data/30.0-dsv4-0731-deploy \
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
bash start_docker.sh b2270f65059e dsv4-0731-30
```

Enter the container with the following command.

```bash
docker exec -it dsv4-0731-30 bash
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

```
# Find the Python path.
which python
/usr/local/python3.12.16/bin/python
# The configuration files are at the following paths.
/usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf
/usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf

# Copy the configuration file to the working directory.
mkdir -p /data/30.0-dsv4-0731-deploy
cp /usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-meta.conf /data/30.0-dsv4-0731-deploy/mmc-meta.conf
cp /usr/local/python3.12.16/lib/python3.12/site-packages/memcache_hybrid/config/mmc-local.conf /data/30.0-dsv4-0731-deploy/mmc-local.conf
```

**Step 2. Edit the configuration files**
At this node (IP is)**P0_node_ip**) Pull up MetaService with the following changes to the mmc-meta.conf, mmc-local.conf configuration file.

> <span style="color:red">**• High-speed NIC IP: `P0_node_ip` must be an IP for carrying data-faced communications between nodes (e.g., Bond0, data0 etc.) and the use of management card (BMC/outside door management, floor management) IP should be strictly prohibited, otherwise bandwidth deficiencies, performance declines or even communication failures may result.**</span>

Modify MetaService profile:
`vim /data/30.0-dsv4-0731-deploy/mmc-meta.conf`
Amend to read as follows:

```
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

Note: The three above 127.0.0.1 needs to be replaced with the startup of the meta_service service node IP.
**Modify the LocalService profile:**
`vim /data/30.0-dsv4-0731-deploy/mmc-local.conf`
Amend to read as follows:

```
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

Note: Two of these 127.0.0.1 points need to be replaced with the startup of the meta_service service node IP

### Clear Cachespace for All Nodes

**If reboot has been restarted prior to deployment, you can skip this step.**

The Linux page cache may occupy memory that MemCache needs. Run `free -h` to check cache usage, then use the following commands to free the page cache. The first model start afterward may take longer because the weights must be read from storage again.

```bash
echo 3 > /proc/sys/vm/drop_caches
```

After cleaning, you can execute `free -h` to see if the buff/cache value is reduced.

To estimate available memory with a script, see the following guide.
[memfabric-hybrid - Wiki - AtomGit](https://gitcode.com/Ascend/memfabric_hybrid/wiki/FAQ.md#2-%E8%B0%83%E7%94%A8halmemcreate%E8%BF%94%E5%9B%9E%E9%94%99%E8%AF%AF%E7%A0%81-6)

### Start Main Process

Note: This operation will only be performed at the MetaService start-up node to start a MetaService service, without specifying a specific directory. The following is saved as start_meta_memcache.sh script

```
#!/bin/bash
source /root/.bashrc
unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY
export INSTALL_PATH=/usr/local/python3.12.16/lib/python3.12/site-packages
export LD_LIBRARY_PATH="$INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export MMC_META_CONFIG_PATH=/data/30.0-dsv4-0731-deploy/mmc-meta.conf
export PYTHONHASHSEED=0
nohup python3 -c 'from memcache_hybrid import MetaService; MetaService.main()' > /data/30.0-dsv4-0731-deploy/mmc-meta.log 2>&1 &
```

Start MetaService with the following command:

```bash
bash start_meta_memcache.sh
```

## Deployment of dsv4-flash-0731 services

Deploy the DeepSeek-V4-Flash-0731 vLLM service with separate prefill and decode on one A5 server. Keep the scripts together in a working directory such as `/data/30.0-dsv4-0731-deploy` and run the following commands there.

### Preparation of scripts in this node container

```
import argparse
import multiprocessing
import os
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("--script", required=True, help="Prefill or Decode startup script.")
parser.add_argument("--dp-size", type=int, required=True)
parser.add_argument("--tp-size", type=int, default=1)
parser.add_argument("--pcp-size", type=int, default=1)
parser.add_argument("--dp-size-local", type=int, default=-1)
parser.add_argument("--dp-rank-start", type=int, default=0)
parser.add_argument("--dp-address", required=True)
parser.add_argument("--dp-rpc-port", default="12345")
parser.add_argument("--vllm-start-port", type=int, default=9000)
args = parser.parse_args()

if args.dp_size_local == -1:
    args.dp_size_local = args.dp_size


def run_command(visible_devices, dp_rank, port):
    script_args = [
        visible_devices,
        str(port),
        str(args.dp_size),
        str(dp_rank),
        args.dp_address,
        args.dp_rpc_port,
        str(args.tp_size),
        str(args.pcp_size),
    ]

    if args.dp_size == 1:
        with open(args.script, encoding="utf-8") as f:
            script = f.read()
        script = "\n".join(
            line for line in script.splitlines()
            if "--data-parallel-rank" not in line
            and "--data-parallel-external-lb" not in line
        )
        command = ["bash", "-o", "pipefail", "-c", script, args.script, *script_args]
    else:
        command = ["bash", "-o", "pipefail", args.script, *script_args]

    subprocess.run(command, check=True)


if __name__ == "__main__":
    if not os.path.isfile(args.script):
        sys.exit(f"Cannot find {args.script}")

    processes = []
    devices_per_rank = args.tp_size * args.pcp_size

    for i in range(args.dp_size_local):
        visible_devices = ",".join(
            str(x)
            for x in range(i * devices_per_rank, (i + 1) * devices_per_rank)
        )
        process = multiprocessing.Process(
            target=run_command,
            args=(
                visible_devices,
                args.dp_rank_start + i,
                args.vllm_start_port + i,
            ),
        )
        processes.append(process)
        process.start()

    for process in processes:
        process.join()

    sys.exit(1 if any(p.exitcode != 0 for p in processes) else 0)
```

### Ready to deploy scripts vllm_0731_serv_p1.sh and vllm_0731_serv_d1.sh

> `nic_name` and `local_ip` in scripts need to be modified according to the actual environment: `nic_name` uses `ifconfig` to query the actual NIC name, and `local_ip` to fill in the actual IP at this node (consistent with `P0_node_ip` in the configuration section). `bond0` and `100.100.135.85` in the script below are illustrative values that have a direct impact on the initialization of HCCL/ Gloo, copying leads to failure to start or time-out of connection.
>
> <span style="color:red">**`nic_name` has to fill in high-speed NICs (such as Bond0, data0, etc.) carrying data-faced communications between nodes, `local_ip` has to fill the IP on the high-speed NIC; the IP on the management card (BMC/outdoor management, floor management) is strictly forbidden, otherwise bandwidth is inadequate, performance is reduced, and communications fail.**</span>

Node Pvllm_0731_serv_p1.sh

```
#!/bin/bash
source /root/.bashrc
unset ftp_proxy
unset https_proxy
unset http_proxy
unset HCCL_INTRA_ROCE_ENABLE

# Replace these example values with the actual NIC name and local IP address.
nic_name=bond0
local_ip=100.100.135.85
export VLLM_VERSION=0.30.0
export VLLM_USE_V2_MODEL_RUNNER=1
export VLLM_USE_FASTOKENS=1
export MEMCACHE_CONFIG_DIR=/data/30.0-dsv4-0731-deploy
export INSTALL_PATH=/usr/local/python3.12.16/lib/python3.12/site-packages
export MMC_LOCAL_CONFIG_PATH="$MEMCACHE_CONFIG_DIR/mmc-local.conf"
export LD_LIBRARY_PATH="$INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

export HCCL_IF_IP="$local_ip"
export GLOO_SOCKET_IFNAME="$nic_name"
export TP_SOCKET_IFNAME="$nic_name"
export HCCL_SOCKET_IFNAME="$nic_name"

export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'

export VLLM_EXECUTE_MODEL_TIMEOUT_SECONDS=3000
export HCCL_EXEC_TIMEOUT=204
export HCCL_CONNECT_TIMEOUT=120
export HCCL_BUFFSIZE=1024
export HCCL_OP_EXPANSION_MODE=CCU_SCHED

export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True

export TASK_QUEUE_ENABLE=1

export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
export PYTHONHASHSEED=0


# Replace this example with the actual model weights path.
vllm serve /data/deepseek-ai/DeepSeek-V4-Flash-0731 \
    --host "$local_ip" \
    --port "$2" \
    --device-ids "$1" \
    --data-parallel-size "$3" \
    --data-parallel-rank "$4" \
    --data-parallel-address "$5" \
    --data-parallel-rpc-port "$6" \
    --tensor-parallel-size "$7" \
    --prefill-context-parallel-size "$8" \
    --max-model-len 1048576 \
    --max-num-batched-tokens 8192 \
    --served-model-name dsv4_1P1D \
    --gpu-memory-utilization 0.9 \
    --enable-expert-parallel \
    --max-num-seqs 16 \
    --block-size 32 \
    --kv-cache-dtype fp8 \
    --attention_config.indexer_kv_dtype fp8 \
    --seed 1024 \
    --model-loader-extra-config '{"enable_multithread_load":true,"num_threads":128}' \
    --enable-prefix-caching \
    --tokenizer-mode deepseek_v4 \
    --tool-call-parser deepseek_v4 \
    --enable-auto-tool-choice \
    --reasoning-parser deepseek_v4 \
    --trust-remote-code \
    --enforce-eager \
    --no-disable-hybrid-kv-cache-manager \
    --speculative-config '{"method":"dspark","num_speculative_tokens":5,"enforce_eager":true}' \
    --kv-transfer-config '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_producer",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeConnectorV2",
                    "kv_role": "kv_producer",
                    "kv_port": "30000",
                    "kv_connector_extra_config": {
                        "prefill": {
                            "dp_size": 1,
                            "tp_size": 1
                        },
                        "decode": {
                            "dp_size": 4,
                            "tp_size": 1
                        }
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_producer",
                    "kv_connector_extra_config": {
                        "backend": "memcache",
                        "use_layerwise": true,
                        "layerwise_prefetch_layers": 3
                    }
                }
            ]
        }
    }' \
    --additional-config '{"enable_cpu_binding":true,"enable_fused_mc2":0, "multistream_overlap_shared_expert": true, "enable_shared_expert_dp":true}' \
    2>&1 | tee "/data/30.0-dsv4-0731-deploy/dsv4_1P1D_p_memcache.log"
```

Node Dvllm_0731_serv_d1.sh

```
#!/bin/bash
source /root/.bashrc
unset ftp_proxy
unset https_proxy
unset http_proxy
unset HCCL_INTRA_ROCE_ENABLE


# Replace these example values with the actual NIC name and local IP address.
nic_name=bond0
local_ip=100.100.135.85
export VLLM_VERSION=0.30.0
export VLLM_USE_V2_MODEL_RUNNER=1
export VLLM_USE_FASTOKENS=1
export MEMCACHE_CONFIG_DIR=/data/30.0-dsv4-0731-deploy
export INSTALL_PATH=/usr/local/python3.12.16/lib/python3.12/site-packages
export MMC_LOCAL_CONFIG_PATH="$MEMCACHE_CONFIG_DIR/mmc-local.conf"
export LD_LIBRARY_PATH="$INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

export HCCL_IF_IP="$local_ip"
export GLOO_SOCKET_IFNAME="$nic_name"
export TP_SOCKET_IFNAME="$nic_name"
export HCCL_SOCKET_IFNAME="$nic_name"
export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'

export VLLM_EXECUTE_MODEL_TIMEOUT_SECONDS=3000
export HCCL_EXEC_TIMEOUT=204
export HCCL_CONNECT_TIMEOUT=120
export HCCL_BUFFSIZE=1024
export OMP_PROC_BIND=false
export OMP_NUM_THREADS=10
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:True
export TASK_QUEUE_ENABLE=1

export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7

export PYTHONHASHSEED=0


# Replace this example with the actual model weights path.
vllm serve /data/deepseek-ai/DeepSeek-V4-Flash-0731 \
    --host "$local_ip" \
    --port "$2" \
    --device-ids "$(( $1 + 4 ))" \
    --data-parallel-size "$3" \
    --data-parallel-rank "$4" \
    --data-parallel-address "$5" \
    --data-parallel-rpc-port "$6" \
    --tensor-parallel-size "$7" \
    --prefill-context-parallel-size "$8" \
    --max-model-len 1048576 \
    --max-num-batched-tokens 1024 \
    --served-model-name dsv4_1P1D \
    --gpu-memory-utilization 0.9 \
    --enable-expert-parallel \
    --async-scheduling \
    --max-num-seqs 56 \
    --block-size 32 \
    --kv-cache-dtype fp8 \
    --attention_config.indexer_kv_dtype fp8 \
    --seed 1024 \
    --model-loader-extra-config '{"enable_multithread_load":true,"num_threads":128}' \
    --no-enable-prefix-caching \
    --tokenizer-mode deepseek_v4 \
    --tool-call-parser deepseek_v4 \
    --enable-auto-tool-choice \
    --reasoning-parser deepseek_v4 \
    --trust-remote-code \
    --compilation-config '{"cudagraph_mode":"FULL_DECODE_ONLY"}' \
    --no-disable-hybrid-kv-cache-manager \
    --speculative-config '{"method":"dspark","num_speculative_tokens":5,"enforce_eager":false}' \
    --kv-transfer-config '{
        "kv_connector": "MultiConnector",
        "kv_role": "kv_consumer",
        "kv_connector_extra_config": {
            "connectors": [
                {
                    "kv_connector": "MooncakeConnectorV2",
                    "kv_role": "kv_consumer",
                    "kv_port": "30100",
                    "kv_connector_extra_config": {
                        "prefill": {
                            "dp_size": 1,
                            "tp_size": 1
                        },
                        "decode": {
                            "dp_size": 4,
                            "tp_size": 1
                        }
                    }
                },
                {
                    "kv_connector": "AscendStoreConnector",
                    "kv_role": "kv_consumer",
                    "kv_connector_extra_config": {
                        "backend": "memcache"
                    }
                }
            ]
        }
    }' \
    --additional-config '{
        "ascend_compilation_config": {"enable_npugraph_ex": true,"enable_static_kernel": false},
        "enable_cpu_binding": true,"multistream_overlap_shared_expert": true,"recompute_scheduler_enable": true,"enable_shared_expert_dp": true,"combine_quant_mode": 4
    }' \
    2>&1 | tee "/data/30.0-dsv4-0731-deploy/dsv4_1P1D_d_memcache_dp${4}.log"
```

### Prepare to start scriptsstart_p_memcache_0.30.sh and start_d_mmcache_0.30.sh

> `--dp-address 100.100.135.85` in scripts needs to be replaced with the actual IP of this node (consistent with `local_ip` in deployed scripts), otherwise the P/D process cannot be connected.

Node Pstart_p_memcache_0.30.sh

```
#!/bin/bash
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)" || exit 1
cd "$SCRIPT_DIR" || exit 1
export MEMCACHE_CONFIG_DIR=/data/30.0-dsv4-0731-deploy
export INSTALL_PATH=/usr/local/python3.12.16/lib/python3.12/site-packages
export MMC_LOCAL_CONFIG_PATH="$MEMCACHE_CONFIG_DIR/mmc-local.conf"
export LD_LIBRARY_PATH="$INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export PYTHONHASHSEED=0
nohup python3 "$SCRIPT_DIR/launch_online_dp.py" \
    --script "$SCRIPT_DIR/vllm_0731_serve_p1.sh" \
    --dp-size 1 --tp-size 1 --pcp-size 4 --dp-size-local 1 --dp-rank-start 0 \
    --dp-address 100.100.135.85 --dp-rpc-port 12321 --vllm-start-port 9000 \
    > "$SCRIPT_DIR/dsv4_1P1D_p_memcache.launcher.log" 2>&1 &

```

Node Dstart_d_memcache_0.30.sh

```
#!/bin/bash
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)" || exit 1
cd "$SCRIPT_DIR" || exit 1
export MEMCACHE_CONFIG_DIR=/data/30.0-dsv4-0731-deploy
export INSTALL_PATH=/usr/local/python3.12.16/lib/python3.12/site-packages
export MMC_LOCAL_CONFIG_PATH="$MEMCACHE_CONFIG_DIR/mmc-local.conf"
export LD_LIBRARY_PATH="$INSTALL_PATH/memcache_hybrid/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export PYTHONHASHSEED=0
nohup python3 "$SCRIPT_DIR/launch_online_dp.py" \
    --script "$SCRIPT_DIR/vllm_0731_serve_d1.sh" \
    --dp-size 4 --tp-size 1 --pcp-size 1 --dp-size-local 4 --dp-rank-start 0 \
    --dp-address 100.100.135.85 --dp-rpc-port 12325 --vllm-start-port 9001 \
    > "$SCRIPT_DIR/dsv4_1P1D_d_memcache.launcher.log" 2>&1 &
```

### Commencing reasoning services in turn

Starts the PD separation reasoning service with the following command:

```bash
bash start_p_memcache_0.30.sh
bash start_d_memcache_0.30.sh
```

### External service ip and port through proxy

Scripts are obtained from the version file under the /vllm-workspace path in the container:

```
root@localhost:/vllm-workspace# find -name load_balance_proxy_server_example.py
./vllm-ascend/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py
```

Create script for proxy_0731_1p1d.sh, pull up the proxy forwarding service, which reads as follows:

> `--host`, `--prefiller-hosts`, and `--decoder-hosts` in scripts are all actual IPs for this node and need to be replaced with values consistent with `local_ip` (this is a unit deployment, P/ D shares an IP).

```
#!/bin/bash

nohup python3 /vllm-workspace/vllm-ascend/examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py \
    --port 3999 \
    --host 100.100.135.85 \
    --prefiller-hosts \
        100.100.135.85 \
    --prefiller-ports \
        9000 \
    --decoder-hosts \
        100.100.135.85 100.100.135.85 100.100.135.85 100.100.135.85 \
    --decoder-ports \
        9001 9002 9003 9004 \
    > /data/30.0-dsv4-0731-deploy/proxy_memcache.log 2>&1 &

```

P/ D's launcher is started by `nohup ... &` backstage, and the model is still loaded. Proxy only rotates `--max-waiting-retries` (default 3 times) and `--waiting-retry-interval` (default 10s) to the `/models` backend, and the unready backend is discarded and not retrying, so it is necessary to wait until P 9000 and D's 9001-9004 are all ready and pull up proxy. The following commands can be executed in the container:

```bash
local_ip=100.100.135.85  # Change to Actual Node IP
for port in 9000 9001 9002 9003 9004; do
    until curl -sf "http://$local_ip:$port/models" > /dev/null; do
        echo "waiting for port $port ..."
        sleep 10
    done
done
```

After creating the script, perform the following orders to pull up the agency service:

```bash
bash proxy_0731_1p1d.sh
```

## Performance test

The benchmark uses DeepSeek-V4-Flash-0731 on an Atlas 650E with four prefill cards and four decode cards. Half as many prefix types as concurrent requests and 90% prefix repetition simulate multiple AI coding users. Prefixes were warmed with `--dp 1`.

| Scenario         | Input length | Actual concurrency | Cache   | TTFT(ms) | TTFT reduction | Output throughput (token/s) | Output throughput increase |
| ------------ | --------- | --------- | ---------- | -------- | -------- | ----------------- | ------------ |
| 64K × 20CC   | 65536     | 17.49     | No Cache     | 42,698   | /        | 372.9             | /            |
| 64K × 20CC   | 65536     | 18.19     | **Cache enabled** | 2,983    | 93.0%    | 1647.7            | 341.9%       |
| 64K   × 30CC | 65536     | 26.58     | No Cache     | 61,202   | /        | 410.4             | /            |
| 64K  × 30CC  | 65536     | 26.79     | **Cache enabled** | 4,514    | 92.6%    | 2076.3            | 405.9%       |
| 128K × 20CC  | 131072    | 17.70     | No Cache     | 96,390   | /        | 179.2             | /            |
| 128K × 20CC  | 131072    | 18.21     | **Cache enabled** | 12,419   | 87.1%    | 1035.9            | 478.1%       |
| 128K  × 30CC | 131072    | 26.23     | No Cache     | 135,694  | /        | 191.0             | /            |
| 128K  × 30CC | 131072    | 26.77     | **Cache enabled** | 18,677   | 86.2%    | 1038.9            | 444.0%     |

Author: Zhang Guinan, Cosine
