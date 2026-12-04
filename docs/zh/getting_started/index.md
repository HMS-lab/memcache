# 快速开始

欢迎使用 MemCache！本节将引导您从环境准备到部署第一个 KVCache 分级缓存服务。

## 环境要求

硬件型号与软件配套版本（OS、HDK、Docker、Python 等）请参阅 [版本说明](../community/release_notes.md)。

## 快速导航

* [快速开始](基于ascend%20vllm拓展Prefill%20Cache能力[v1.1版本].md)：基于 vLLM 端到端部署 MemCache 分级缓存，运行首个推理服务。
* [vLLM+A3 分离部署](MemCache+vLLM+A3分离部署案例.md)：A3 机型在融合部署内存受限时的分离部署模式。

## 部署形态总览

各模型教程的部署视图使用统一的颜色标识：橙色为 vLLM 推理进程（内置 LocalService，贡献内存），黄色为 vLLM 推理进程（内置 LocalService Client，`dram.size = 0`），绿色为独立 LocalService 进程，蓝色为 MetaService，红色为请求转发代理。

按 LocalService 的部署方式，模型教程分为两类：

- **融合部署**：LocalService 随 vLLM 推理进程加载，每个推理进程贡献一部分 DRAM（`dram.size > 0`），无需单独运维 LocalService 进程。
- **分离部署**：每个节点由独立 LocalService 进程贡献内存，vLLM 进程内置的 LocalService Client 只读写数据（`dram.size = 0`），内存容量与推理进程解耦，适合内存受限或需要灵活规划池化容量的场景。

下面用对照图和参数对比表说明两种部署方式的核心差异，重点是 `dram.size` 在两种方式下表示的含义不同（均为“每进程贡献量”，但进程与卡的对应关系不同）：

```mermaid
flowchart LR
    classDef vllm fill:#ffe0b2,stroke:#ef6c00,stroke-width:2px
    classDef client fill:#fff59d,stroke:#f9a825,stroke-width:2px
    classDef ls fill:#e8f5e9,stroke:#388e3c,stroke-width:2px
    classDef meta fill:#e3f2fd,stroke:#1976d2,stroke-width:2px

    subgraph F["融合部署（每卡一进程）"]
        direction TB
        MV["vLLM 推理进程（每卡）<br/>内置 LocalService，贡献内存<br/>dram.size = 每进程贡献量（每卡）"]:::vllm
        MM["MetaService"]:::meta
        MV -- "meta_service_url" --> MM
    end

    subgraph S["分离部署（每节点一独立进程）"]
        direction TB
        LS["独立 LocalService 进程（每节点）<br/>贡献内存<br/>dram.size = 每进程贡献量（每节点）"]:::ls
        CL["vLLM 推理进程（每卡）<br/>内置 LocalService Client，只读写<br/>dram.size = 0"]:::client
        MS["MetaService"]:::meta
        CL -- "KV Cache 读写" --> LS
        LS -- "meta_service_url" --> MS
        CL -- "meta_service_url" --> MS
    end
```

| 维度 | 融合部署 | 分离部署 |
| --- | --- | --- |
| LocalService 归属 | 随 vLLM 推理进程加载 | 每个节点独立一个 LocalService 进程 |
| 进程与卡的对应 | 每卡一进程 | 推理侧每卡一进程 + 每节点一个独立进程 |
| `dram.size` 含义 | 每个推理进程（每卡）贡献量，`dram.size > 0` | 推理进程内置 Client 固定 `dram.size = 0`；独立进程为每节点贡献量，`dram.size > 0` |
| 内存归属 | 推理进程贡献 DRAM | 独立进程贡献 DRAM，与推理进程解耦 |
| 适用场景 | 内存充足、运维简单 | 内存受限或需灵活规划池化容量 |

按池化范围，又可分为多节点池化（所有节点共享一个内存池和同一个 MetaService，协议用 `device_rdma`/`device_sdma`）与单节点池化（每节点独立池、各自拉起 MetaService，协议用 `host_shm`）。

### 融合部署

| 教程 | PD 形态 | 池化范围 | 协议 | MetaService |
| --- | --- | --- | --- | --- |
| [DSV4-Flash+A2单机](tutorials/models/DSV4-Flash+A2单机.md) | 单机 | 单节点 | host_shm | 本节点 |
| [GLM-4.7+A2双机混部](tutorials/models/GLM-4.7+A2双机混部.md) | PD 混部 | 多节点共享池 | device_rdma | 全局一个 |
| [DSV4-Flash+A2-PD分离](tutorials/models/DSV4-Flash+A2-PD分离.md) | 2P2D | 多节点共享池 | device_rdma | 全局一个 |
| [DSV4-Flash+A3-PD分离（备选方案）](tutorials/models/DSV4-Flash+A3-PD分离（备选方案）.md) | 1P1D | 每节点独立池 | host_shm | 每节点各一个 |
| [DSV4-Flash+A5单机PD分离](tutorials/models/DSV4-Flash+A5单机PD分离.md) | 单机 PD 分离 | 单节点 | device_urma | 本节点 |
| [DSV4.1-Flash+A5-650E双机1P1D](tutorials/models/DSV4.1-Flash+A5-650E双机1P1D.md) | 1P1D | 多节点共享池 | device_urma | 全局一个 |
| [GLM-5.1+A2-8机PD分离-PCIE单节点池化](tutorials/models/GLM-5.1+A2-8机PD分离-PCIE单节点池化.md) | 4P4D | 每节点独立池 | host_shm | 每节点各一个 |
| [GLM-5.1+A2-8机PD分离-ROCE多节点池化](tutorials/models/GLM-5.1+A2-8机PD分离-ROCE多节点池化.md) | 4P4D | 多节点共享池 | device_rdma | 全局一个 |

### 分离部署

| 教程 | PD 形态 | 池化范围 | 协议 | MetaService |
| --- | --- | --- | --- | --- |
| [DSV4-Flash+A3-PD分离（优选方案）](tutorials/models/DSV4-Flash+A3-PD分离（优选方案）.md) | 1P1D | 多节点共享池 | device_sdma | 全局一个 |
| [GLM-5.1+A3-4机PD分离](tutorials/models/GLM-5.1+A3-4机PD分离.md) | 2P2D | 多节点共享池 | device_sdma | 全局一个 |
| [GLM-5.2+A3-4机PD分离](tutorials/models/GLM-5.2+A3-4机PD分离.md) | 2P2D | 多节点共享池 | device_sdma | 部署在 P0 节点 |

> 注：[GLM-5.1+A3-4机PD分离（最佳性能版）](tutorials/models/GLM-5.1+A3-4机PD分离（最佳性能版）.md) 为已过期的融合部署文档，请参考 [GLM-5.1+A3-4机PD分离](tutorials/models/GLM-5.1+A3-4机PD分离.md)。

## 下一步

* [特性指南](../user_guide/feature_guide/DRAM+SSD多级池化/特性介绍.md)：多级池化、异步刷盘、集群扩缩容等特性说明。
* [部署指南](../user_guide/deployment_guide/怎么部署一个memcache的HA集群-etcd方案.md)：HA 主备高可用、UBSIO-CSI、集群扩缩容等部署方案。
* [模型教程](tutorials/models/DSV4-Flash+A2单机.md)：DSV4-Flash、GLM 系列等端到端部署案例。
* [常见问题](FAQ/index.md)：部署与运行时问题排查。
