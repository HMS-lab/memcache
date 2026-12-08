# 快速开始

欢迎使用 MemCache！本节将引导您从环境准备到部署第一个 KVCache 分级缓存服务。

## 环境要求

硬件型号与软件配套版本（OS、HDK、Docker、Python 等）请参阅 [版本说明](../community/release_notes.md)。

## 快速导航

* [快速开始](基于ascend%20vllm拓展Prefill%20Cache能力[v1.1版本].md)：基于 vLLM 端到端部署 MemCache 分级缓存，运行首个推理服务。
* [Disaggregated vLLM deployment on A3](MemCache+vLLM+A3分离部署案例.md) for systems where integrated deployment has limited memory.

## Deployment modes

Model diagrams use orange for vLLM inference processes that contribute memory through an embedded LocalService, yellow for vLLM inference processes with an embedded LocalService client (`dram.size = 0`), green for standalone LocalService processes, blue for MetaService, and red for the request forwarding proxy.

The model tutorials use two LocalService deployment modes.

- **Integrated deployment** embeds LocalService in each vLLM inference process. Each process contributes DRAM (`dram.size > 0`).
- **Disaggregated deployment** runs one standalone LocalService process per node to contribute memory. Each vLLM process uses an embedded LocalService client for reads and writes (`dram.size = 0`). This mode lets you size the pool independently of the inference processes.

In both modes, `dram.size` configures the contribution per process. The number of processes that contribute memory differs by mode.

```mermaid
flowchart LR
    classDef vllm fill:#ffe0b2,stroke:#ef6c00,stroke-width:2px
    classDef client fill:#fff59d,stroke:#f9a825,stroke-width:2px
    classDef ls fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef meta fill:#e3f2fd,stroke:#1976d2,stroke-width:2px

    subgraph F["Integrated deployment (one process per card)"]
        direction TB
        MV["vLLM inference process (per card)<br/>Embedded LocalService contributes memory<br/>dram.size = contribution per process (per card)"]:::vllm
        MM["MetaService"]:::meta
        MV -- "meta_service_url" --> MM
    end

    subgraph S["Disaggregated deployment (one standalone process per node)"]
        direction TB
        LS["Standalone LocalService (per node)<br/>Contributes memory<br/>dram.size = contribution per process (per node)"]:::ls
        CL["vLLM inference process (per card)<br/>Embedded LocalService client, reads and writes<br/>dram.size = 0"]:::client
        MS["MetaService"]:::meta
        CL -- "KV cache reads and writes" --> LS
        LS -- "meta_service_url" --> MS
        CL -- "meta_service_url" --> MS
    end
```

| Dimension | Integrated deployment | Disaggregated deployment |
| --- | --- | --- |
| LocalService | Embedded in each vLLM inference process | One standalone LocalService process per node |
| Process placement | One inference process per card | One inference process per card and one standalone LocalService process per node |
| `dram.size` | DRAM contributed by each inference process, `dram.size > 0` | Set `dram.size = 0` for each embedded client. The standalone LocalService process contributes DRAM with `dram.size > 0`. |
| DRAM owner | vLLM inference process | Standalone LocalService process |
| When to use | Sufficient memory and a simple deployment | Limited memory or independent pool sizing |

A multi-node pool shares memory and one MetaService across nodes and uses `device_rdma` or `device_sdma`. A single-node pool uses `host_shm` and a separate MetaService on each node.

### Integrated deployment

| Tutorial | Prefill/decode topology | Pool scope | Protocol | MetaService |
| --- | --- | --- | --- | --- |
| [DSV4-Flash +A2 unit](tutorials/models/DSV4-Flash+A2单机.md) | Unit | Single Nodes | host_shm | This node |
| [GLM-4.7 +A2 Double Mixed](tutorials/models/GLM-4.7+A2双机混部.md) | PD Mixed | Shared multi-node pool | device_rdma | One global instance |
| [DSV4-Flash +A2-PD Separation](tutorials/models/DSV4-Flash+A2-PD分离.md) | 2P2D | Shared multi-node pool | device_rdma | One global instance |
| [DSV4-Flash + A3-PD Separation (options)](tutorials/models/DSV4-Flash+A3-PD分离（备选方案）.md) | 1P1D | Independent pool for each node | host_shm | One for each node. |
| [DSV4-Flash + A5 single-node PD](tutorials/models/DSV4-Flash+A5-single-node-PD.md) | Single-node PD | Single node | device_urma | This node |
| [DSV4.1-Flash + A5 650E dual-node 1P1D](tutorials/models/DSV4.1-Flash+A5-650E-dual-node-1P1D.md) | 1P1D | Shared multi-node pool | device_urma | One global instance |
| [GLM-5.1 + A2-8 PD Separation - PCIE Single Node pooling](tutorials/models/GLM-5.1+A2-8机PD分离-PCIE单节点池化.md) | 4P4D | Independent pool for each node | host_shm | One for each node. |
| [GLM-5.1 + A2-8 PD Separation - ROCE Multinodes pooling](tutorials/models/GLM-5.1+A2-8机PD分离-ROCE多节点池化.md) | 4P4D | Shared multi-node pool | device_rdma | One global instance |

### Disaggregated deployment

| Tutorial | Prefill/decode topology | Pool scope | Protocol | MetaService |
| --- | --- | --- | --- | --- |
| [DSV4-Flash +A3-PD Separation (recommended option)](tutorials/models/DSV4-Flash+A3-PD分离（优选方案）.md) | 1P1D | Shared multi-node pool | device_sdma | One global instance |
| [GLM-5.1 + A3-4 PD Separation](tutorials/models/GLM-5.1+A3-4机PD分离.md) | 2P2D | Shared multi-node pool | device_sdma | One global instance |
| [GLM-5.2 + A3-4 PD Separation](tutorials/models/GLM-5.2+A3-4机PD分离.md) | 2P2D | Shared multi-node pool | device_sdma | Deployed at P0 Node |

> Notes:[GLM-5.1 +A3-4 PD separation (best performance version)](tutorials/models/GLM-5.1+A3-4机PD分离（最佳性能版）.md) For expired integration deployment documents, please refer to [Separation of GLM-5.1 +A3-4 PD](tutorials/models/GLM-5.1+A3-4机PD分离.md).

## 下一步

* [特性指南](../user_guide/feature_guide/DRAM+SSD多级池化/特性介绍.md)：多级池化、异步刷盘、集群扩缩容等特性说明。
* [部署指南](../user_guide/deployment_guide/怎么部署一个memcache的HA集群-etcd方案.md)：HA 主备高可用、UBSIO-CSI、集群扩缩容等部署方案。
* [模型教程](tutorials/models/DSV4-Flash+A2单机.md)：DSV4-Flash、GLM 系列等端到端部署案例。
* [Frequently asked questions](FAQ/index.md): Deployment and runtime troubleshooting.
