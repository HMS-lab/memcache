# etcd后端MetaService主备高可用验证流程

This document describes how to validate MetaService ' s master-ready process at the back end of etcd, support the deployment of bare-metal hosts and support the deployment of MetaService on a Pod basis in the K8s cluster (see also[Chapter 4](#4-在kubernetes集群中以pod方式部署可选)) In the production environment, the user can refer to the main availability of the configuration MetaService.

**原理机制**：基于etcd的租约（Lease）和分布式锁，实现MetaService的选主功能。

* 租约（Lease）：每个MetaService以服务端模式接入etcd后端，Leader节点将自身地址注册到etcd（key带TTL约5秒，Leader自动续约）。Leader故障后租约过期，地址key自动删除，集群感知主节点失效。
* 分布式锁：租约过期后，其余MetaService节点竞争分布式选举锁，抢到锁的节点二次确认无Leader后，将自己注册为新Leader（绑定新端口并写入地址key）。
* 动态发现：LocalService客户端不再使用固定地址连接MetaService，而是周期性（2秒）从etcd读取当前Leader地址并重连，Leader切换后自动跟随新主。

选主与切换由MemFabric的HaConfigStore统一实现，MemCache侧只需将config_store_url改为etcd前缀即可启用，无需修改其他代码。

```text
            ┌──────────────┐   租约注册/续约(TTL 5s)   ┌──────────────┐
            │ MetaService  │ ───────────────────────▶ │              │
            │  (Leader)    │ ◀─────────────────────── │     etcd     │
            └──────────────┘     读取Leader地址(2s)    │   (后端)     │
            ┌──────────────┐                          │              │
            │ MetaService  │ ──── 竞争选举锁(待命) ───▶ │              │
            │  (Standby)   │                          └──────────────┘
            └──────────────┘                                  ▲
            ┌──────────────┐                                  │
            │LocalService ×N│ ──── 读取Leader地址，动态重连 ────┘
            └──────────────┘
```

## 1. 环境准备

测试验证推荐用2个节点，本文档基于2个节点，要求910b或最新的芯片，2个节点能互相访问。另需准备一个etcd服务（可部署在其中一个节点上，测试验证用单实例即可）。

> [! NOTE] Description
> Modifys the directory or IP of this document command as its own directory or the correct IP address.

### 1.1 确保2台机器时间一致

At the same time, the following orders are carried out:

```shell
sudo timedatectl set-time "2025-10-17 17:30:00"
```

### 1.2 部署etcd服务

测试验证可使用单实例etcd，生产环境必须部署3节点及以上etcd集群（避免协调中心自身单点）。

```shell
# 安装etcd（版本要求3.5及以上）
yum install -y etcd

# Start a single etcd instance, listening on 10.0.0.1:12335 in this example.
nohup etcd --listen-client-urls http://10.0.0.1:12335 \
  --advertise-client-urls http://10.0.0.1:12335 \
  --listen-peer-urls http://10.0.0.1:12380 \
  --initial-advertise-peer-urls http://10.0.0.1:12380 \
  --initial-cluster default=http://10.0.0.1:12380 &
```

Query etcd service is normal.

```text
# etcdctl --endpoints=http://10.0.0.1:12335 endpoint health
10.0.0.1:12335 is healthy: successfully committed proposal: took = 2ms
```

Reference is made to the establishment of the 3 nodes etcd cluster in the production environment.[etcd official document](https://etcd.io/docs/v3.5/op-guide/clustering/).

### 1.3 确认etcd客户端动态库

本方案依赖动态库`libetcd_client_v3.so`（MemFabric编译产物，构建时需开启`--build_etcd_backend ON`）。安装MemFabric run包后确认库存在：

```shell
source /usr/local/memfabric_hybrid/set_env.sh
ls /usr/local/memfabric_hybrid/latest/etcd/lib64/libetcd_client_v3.so
```

如果缺失该库，请参考[MemFabric的etcd后端使用与部署指导](https://gitee.com/ascend/memfabric_hybrid)重新构建安装。

## 2. 配置文件、日志目录、软件包准备

On two nodes, the following cataloguing structure is established:

```text
/home/meta/
├── bin
├── config
│   ├── mmc.conf
│   ├── mmc-local.conf
│   └── mmc-meta.conf
├── lib
│   └── libhcom.so
├── logs
│   └── logs
├── memfabric_hybrid-1.3.1_linux_aarch64.run # Please change to actual path and filename
└── memcache_hybrid-1.3.1_linux_aarch64.run   # Replace with the actual path and filename
```

### 2.1 配置文件

Copy a profile template to the config directory (the configuration file can be obtained through the installation of a run-off package). The installation package provides only a single `mmc.conf`, and if you want to follow a separate configuration file, a copy can be made from it, and the unused configuration will be ignored by the corresponding component.

```shell
bash memfabric_hybrid-1.3.1_linux_aarch64.run  # Replace with the actual path and filename
bash memcache_hybrid-1.3.1_linux_aarch64.run   # Replace with the actual path and filename
cp -rf /usr/local/memcache_hybrid/latest/config/* /home/meta/config
cp /home/meta/config/mmc.conf /home/meta/config/mmc-meta.conf
cp /home/meta/config/mmc.conf /home/meta/config/mmc-local.conf
```

Amend the configuration as follows:

1. **Set up an offcd backend address (core configuration of this programme)**. Change config_store_url from tcp://toetcd://prefix to an etcd service deployed in 1.2. Mainly, two MetaService nodes, and config_store_url of all LocalService nodes, must point to the same tcd backend.`mmc.conf`Configure both keys by`ock.mmc.meta_service.config_store_url`Whichever (the inconsistent value will print WARN) and the LocalService will automatically inherit; only the separate local key is required in the separate LocalService configuration file.

    mmc-meta.conf（MetaService节点上修改）

    ```ini
    ock.mmc.meta_service.config_store_url = etcd://10.0.0.1:12335
    ```

    mmc-local.conf（LocalService节点上修改）

    ```ini
    ock.mmc.local_service.config_store_url = etcd://10.0.0.1:12335
    ```

    > [! NOTE] Description
    > The URL format is `etcd://<ip>:<port>`, the IP is the eavesdropped address, and the port must be written in full. When multiple clusters are shared at the end of the URL, `#instance-id` should be isolated, e. g. `etcd://10.0.0.1:12335#prod` and `etcd://10.0.0.1:12335#test`.

2. **Meta_service_url no longer needs to configure the actual address**. LocalService finds the Leader address from etcd dynamic, so that the default value is retained.

    mmc-meta.conf / mmc-local.conf

    ```ini
    ock.mmc.meta_service_url = tcp://127.0.0.1:5000
    ```

3. Sets the configuration associated with the TLS certificate, and if TLS is not used, the switch can be turned off (Closing TLS may pose a safety risk and is not recommended for use in the production environment).

    mmc-meta.conf

    ```ini
    ock.mmc.tls.enable = false
    ock.mmc.config_store.tls.enable = false
    ```

    mmc-local.conf

    ```ini
    ock.mmc.tls.enable = false
    ock.mmc.config_store.tls.enable = false
    ock.mmc.local_service.hcom.tls.enable = false
    ```

4. Sets the data transfer protocol. Take the example of a host_rdma and you need to modify the IP in hcom_url by asking RDMA webcard IP through show_gids.

    mmc-local.conf

    ```ini
    ock.mmc.local_service.hcom_url = tcp://X.X.X.X:7000
    ```

5. Sets the number of local-service settings.

    mmc-local.conf

    ```ini
    ock.mmc.local_service.world_size = 16
    ```

6. Metaservice log path recommends settings to a directory mounted on disk to facilitate direct viewing of the service log.

    mmc-meta.conf

    ```ini
    ock.mmc.log_path = /home/meta/logs
    ```

### 2.2 依赖库

使用host_rdma数据传输协议时，需要将libhcom.so拷贝至/home/meta/lib下，
请参考[hcom项目](https://atomgit.com/openeuler/ubs-comm/tree/br_dev_container_20260228)获取最新的so文件。

### 2.3 软件包

Deployment programme dependent[MemCache](https://gitcode.com/Ascend/memcache)、[MemFabric](https://gitcode.com/Ascend/memfabric_hybrid),
请按照官方指导编译构建安装包（MemFabric构建时需开启etcd后端：`--build_etcd_backend ON`），并安装到全部节点。

## 3. 启动高可用服务集群

### 3.1 启动MetaService（主备2个进程）

在2个节点上分别启动MetaService进程，两份配置文件的config_store_url完全相同：

```shell
source /usr/local/Ascend/ascend-toolkit/set_env.sh
source /usr/local/memfabric_hybrid/set_env.sh
source /usr/local/memcache_hybrid/set_env.sh
export MMC_META_CONFIG_PATH=/home/meta/config/mmc-meta.conf
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/home/meta/lib
mmc_meta_service &
```

启动后观察日志，其中一个节点成为Leader，另一个成为Standby：

```text
# Leader节点日志 (/home/meta/logs/logs/mmc-meta.log)
Attempting to become leader
Became leader after 1 attempts
Registered MetaService address in backend: 10.0.0.1:32145
MetaNetServer binding on 10.0.0.1:32145

# Standby节点日志
became follower of 10.0.0.1:32145
```

> [! NOTE] Information
> The Leader port is automatically selected by the process within the port range (default 9,000-65535), without manual configuration, and can narrow the port range with the environment variable `MF_CONFIG_STORE_PORT_START`/ `MF_CONFIG_STORE_PORT_END`. Ensure that the firewall is released.

### 3.2 确认选主结果

通过etcd查询当前Leader（值为Leader节点ip:port，无协议前缀）：

```shell
# 查询当前Leader的config store地址
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/meta/leader

# 查询LocalService实际连接的MetaService地址
etcdctl --endpoints=http://10.0.0.1:12335 get /memcache/meta/service_addr

# 一次性列出全部相关键
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid --prefix
etcdctl --endpoints=http://10.0.0.1:12335 get /memcache --prefix
```

### 3.3 启动LocalService客户端

Start the LocalService at the operational node (example pulled up by Python):

```shell
source /usr/local/Ascend/ascend-toolkit/set_env.sh
source /usr/local/memfabric_hybrid/set_env.sh
source /usr/local/memcache_hybrid/set_env.sh
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/home/meta/lib
export MMC_LOCAL_CONFIG_PATH=/home/meta/config/mmc-local.conf
python3 /usr/local/memcache_hybrid/latest/aarch64-linux/script/ha/test-mmc-meta-ha.py > /home/meta/logs/mmc-local.log 2>&1 &
```

Finally, it was confirmed that all normal start-ups (local logs without errors and connections to MetaService were successful).

```shell
tail -f /home/meta/logs/mmc-local.log
```

> [!TIP] 注意
>
> * The address and port of MetaService in the etcd mode are dynamic and no longer require a fixed port or a Service/ ClusterIP/Lase resource for K8s.
> * If the operation is still in K8s, MetaService can be deployed on a Pod basis, see[Chapter 4](#4-在kubernetes集群中以pod方式部署可选).
> * When multiple clusters share the same etcd, it is important to use different `#instance-id`s, otherwise the data is collusive.

## 4. 在Kubernetes集群中以Pod方式部署（可选）

This chapter describes how operations operate in the K8s cluster using the Pod approach to deploy metaService, which is a highly available option. The owner of the utcd model is completed entirely by HaConfigStore within the MetaService process (Lease + Distribution Lock), and K8s is responsible only for starting up and maintaining the process.**Do not participate in the selection of masters**Therefore, there is no need to create any additional K8s resources (e.g. Service, RBAC authorization, role labels, etc.) for the selection of the master.

**前置条件**：

* All MetaService Pod and LocalService Pod have access to the etcd service endpoint.
* Client can connect directly to Leader's dynamic port (port range default 9,000-65535, see[4.3 Port Release and Network Policy](#43-端口放行与网络策略)）。
* Prepare the configuration files as described in [section 2](#2-配置文件日志目录软件包准备), using an `etcd://` address for `config_store_url`, and push the images to your registry.

### 4.1 etcd服务部署位置

etcd是本方案的选主依据，其可用性直接决定高可用能力，可选以下两种方式：

* Independent out-of-cluster deployment (recommended in the production environment): interfacing between etcd and MemCache cluster failure field, with 3 nodes and above attcd at 1.2, accessible by the K8s node network.
* Deployment within clusters: pull up the etcd cluster in K8s (reference etcd official helm/manifests programme) by StatefulSet, note that copies of tcd and MetaService Pod do not co-locate in the same trouble zone.

In either way, the etcd address is written in the configuration file for each node, config_store_url (chapter 2 has been configured), and the K8s side does not need to create Service for etcd for MetaService (Pod Straight Lineetcd End).

### 4.2 创建MetaService主备Pod

样例yaml提供MetaService主备Pod的完整定义，使用时需将镜像、安装包等占位内容替换为实际值。**样例仅作参考，存在安全风险，不能直接用于生产环境，用户可以参考样例进行修改定制**

```yaml
# meta-pods-etcd-demo.yaml：etcd方案MetaService主备Pod定义
apiVersion: apps/v1
kind: StatefulSet
metadata:
  name: meta-service-pod
  namespace: ns-memcache
spec:
  serviceName: meta-service
  replicas: 2
  selector:
    matchLabels:
      app: meta-service
  template:
    metadata:
      labels:
        app: meta-service   # 主备状态在etcd中，与Pod标签无关
    spec:
      # Process does not operate K8s resources without serviceAcountName
      terminationGracePeriodSeconds: 10
      hostNetwork: true     # 注册进etcd的是Pod IP，hostNetwork下即宿主机IP，客户端直连更简单
      dnsPolicy: ClusterFirstWithHostNet
      topologySpreadConstraints:   # 保证主备两个Pod不落在同一节点
        - maxSkew: 1
          topologyKey: kubernetes.io/hostname
          whenUnsatisfiable: DoNotSchedule
          labelSelector:
            matchLabels:
              app: meta-service
      containers:
        - name: meta-service
          image: 127.0.0.1:5000/memcache:1028   # 修改为实际镜像
          command: [ "/bin/bash", "-c" ]
          args:
            - |
              source /usr/local/Ascend/ascend-toolkit/set_env.sh && \
              bash /home/meta/memfabric_hybrid-1.3.1_linux_aarch64.run && \
              bash /home/meta/memcache_hybrid-1.3.1_linux_aarch64.run && \
              echo "install end." && \
              sleep 20 && \
              exec /usr/local/memcache_hybrid/latest/aarch64-linux/bin/mmc_meta_service
          startupProbe:
            exec:
              command: ["sh", "-c", "curl -fsS --max-time 2 http://${META_POD_IP}:8000/livez"]
            failureThreshold: 30
            periodSeconds: 10
            timeoutSeconds: 3
          livenessProbe:
            exec:
              command: ["sh", "-c", "curl -fsS --max-time 2 http://${META_POD_IP}:8000/livez"]
            periodSeconds: 10
            timeoutSeconds: 3
            failureThreshold: 3
          readinessProbe:
            exec:
              command: ["sh", "-c", "curl -fsS --max-time 2 http://${META_POD_IP}:8000/livez"]
            periodSeconds: 10
            timeoutSeconds: 3
            failureThreshold: 3
          env:
            - name: LD_LIBRARY_PATH
              value: "/usr/local/python3.11/lib:/usr/local/memfabric_hybrid/latest/aarch64-linux/lib64:/usr/local/memcache_hybrid/latest/aarch64-linux/lib64"
            - name: MMC_META_CONFIG_PATH
              value: /home/meta/config/mmc-meta.conf   # 已含etcd://地址，无需改写
            - name: META_POD_IP
              valueFrom:
                fieldRef:
                  fieldPath: status.podIP
          volumeMounts:
            - name: host-home
              mountPath: /home
            - name: ascend-dir
              mountPath: /usr/local/Ascend
            - name: host-ping
              mountPath: /usr/local/bin/ping
            - name: smi
              mountPath: /usr/local/bin/npu-smi
            - name: drive
              mountPath: /usr/local/Ascend/driver
            - name: firmware
              mountPath: /usr/local/Ascend/firmware
            # NPU设备挂载：请根据节点实际NPU数量补全（davinci0~N、davinci_manager等设备文件，type: CharDevice）
      initContainers:
        - name: change-pod-ip
          image: 127.0.0.1:5000/memcache:1028
          command: ["/bin/sh", "-c"]
          args:
            - |
              # etcd方案下config_store_url保持etcd://静态地址不改写，
              # 仅metrics_url需按PodIP改写供探针访问
              sed -i '/^ock.mmc.meta_service.metrics_url/c ock.mmc.meta_service.metrics_url = http://metaServiceUrl:8000' /home/meta/config/mmc-meta.conf && \
              sed -i s/metaServiceUrl/$META_POD_IP/ /home/meta/config/mmc-meta.conf
          env:
            - name: META_POD_IP
              valueFrom:
                fieldRef:
                  fieldPath: status.podIP
          volumeMounts:
            - name: host-home
              mountPath: /home
      volumes:
        - name: host-home
          hostPath:
            path: /home
            type: Directory
        # 其余volumes：请根据节点实际环境补全NPU设备等hostPath挂载
```

When the LocalService client is deployed on a Pod basis, refer to test/ k8s_deploy 's local-pods-demo.yaml. The mc.conf is first copied as mmc-local.conf (sample is mounted) in section 2.1, and ensure that config_store_url is changed to etcd:// address in accordance with chapter 2.

创建并确认：

```shell
kubectl apply -f meta-pods-etcd-demo.yaml
kubectl get pod -n ns-memcache -o wide
```

确认选主结果（与裸机方式一致，以etcd为权威）：

```shell
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/meta/leader
etcdctl --endpoints=http://10.0.0.1:12335 get /memcache/meta/service_addr
```

### 4.3 端口放行与网络策略

The Leader process automatically selects two available ports within the port range (default 9,000-65535) to register etcd (config store port and MetaServic port).

**K8s environment needs attention.**If the cluster enables NetworkPolicy, the port range will not be released by default and needs to be visible for meta-service and local-service; or, if you narrow the port range with an environmental variable, release by segment:

```yaml
# 在meta-pods-etcd-demo.yaml的env中增加（两个MetaService Pod配置相同范围）
- name: MF_CONFIG_STORE_PORT_START
  value: "9000"
- name: MF_CONFIG_STORE_PORT_END
  value: "9100"
```

* It is suggested that the port range is no less than dozens of ports: Leader needs to get two available ports at a time, and too narrow or the port is being occupied by residual processes leading to election failure.
* The same port number can be used for multiple deployments at different nodes (separate binder IP); the sample is based on a hostNetwork, with two Pods distributed at different nodes (assured by topology SpreadConstraints), and the port does not conflict.

### 4.4 Verify Master Switch at K8s Environment

先确认当前Leader所在的Pod（etcd中的ip:port对应某节点的Pod）：

```shell
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/meta/leader
kubectl get pod -n ns-memcache -o wide
```

假设Leader为meta-service-pod-0，删除该Pod观察切换：

```shell
kubectl delete pod meta-service-pod-0 -n ns-memcache
```

Based on the K8s mechanism, the removal of a Pod will automatically bring up a new Pod in order to maintain the stability of the Pod volume. The main switch itself does not depend on K8s: its ocd lease expired for five seconds after the original Leader was killed, and Pod is aware of and campaigned for a new Leader within about four seconds (toggle the time line with the nudity view of 5.3 sections of the airport and restore the whole body in less than one minute).

```shell
# etcd中Leader已切换为另一节点
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/meta/leader

# 新Leader所在Pod的日志出现升主记录
kubectl logs meta-service-pod-1 -n ns-memcache -c meta-service | grep -E "Became leader|MetaNetServer binding"

# 业务自动恢复，put/get功能正常
```

> [!NOTE] 注意
>
> * The probe (/livez) reflects only the survival of the process and does not reflect the lead role, and Standby Pod is also normal; the lead judgement is based on the results of the etcd query and the log.
> * When the K8s node itself failed (power out/wire out), the effect was the same as killing the Leader process and rebuilding the Pod, with the same switching mechanism.

## 5. 查询服务运行状态，并验证选主流程

### 5.1 query service running status

Query for current Leader (value in etcd, authoritative result):

```shell
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/meta/leader
etcdctl --endpoints=http://10.0.0.1:12335 get /memcache/meta/service_addr
```

Query cluster size and survival nodes:

```shell
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/data/world_size
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/data/alive_rank_list
```

> [! NOTE] Description
> The main role fields in the MetaService HTTP interface (/health, /rule, etc.) in the etcd mode may show unknown.**I can't.**As the basis for the primary judgement, please refer to the results and logs of the etcd query.

### 5.2 测试MemCache功能正常

```shell
# 交互式测试，输入put/get/remove 等命令验证功能正常
python interactive_app.py
```

#### 5.3 validates primary HA functionality

假设当前Leader为节点1（10.0.0.1），杀掉Leader进程，观察切换：

```shell
# 在Leader节点上执行
kill -9 <mmc_meta_service进程号>
```

切换时间线（整体恢复一般在1分钟以内，实测约10~35秒）：

* After Leader was killed, his edict expired within five seconds, and the address was automatically deleted.
* The Standby node is about four seconds away from the perception that Leader is no longer valid and that the competitive election lock has become the new Leader and registered a new address.
* New Leader waited about five seconds to resume the window and accepted LocalService for re-registration.
* LocalService以2秒周期重新发现Leader地址并自动重连，期间put/get请求会失败重试，重连成功后业务恢复。

Validation transition result:

```shell
# 确认Leader已切换为节点2（10.0.0.2）
etcdctl --endpoints=http://10.0.0.1:12335 get /memfabric_hybrid/config_store/meta/leader

# 节点2日志出现升主记录
Attempting to become leader
Became leader after N attempts
MetaNetServer binding on 10.0.0.2:xxxxx

# 业务自动恢复，put/get功能正常
```

> [!TIP] 注意
> 本方案同时覆盖Leader假死场景（进程被SIGSTOP、死锁但TCP未断开）：备节点周期性比对etcd中的Leader记录，不一致时触发Leader降级和重新选举，无需人工干预。

## 6. FAQ

### 6.1 MetaService启动失败，报Failed to open library [libetcd_client_v3.so]

etcd客户端动态库未找到。请确认MemFabric构建时开启了etcd后端（`--build_etcd_backend ON`），并已source环境变量或手动将库路径加入LD_LIBRARY_PATH。

### 6.2 MetaService反复竞选但不成功

Check the adequacy of the available ports within the port range (default 9,000-65535). Leader needs to bind two available ports (config store port and MetaService port), which are too narrowly configured or occupied by residual processes and can be adjusted by environmental variables:

```shell
export MF_CONFIG_STORE_PORT_START=9000
export MF_CONFIG_STORE_PORT_END=10000
```

### 6.3 常见问题排查方法

View the MetaService log.

```shell
tail -f /home/meta/logs/logs/mmc-meta.log
```

View the LocalService log.

```shell
tail -f /home/meta/logs/mmc-local.log
```

> [! NOTE] Keyword Reference
>
> - `[ETCD] Connection initialized successfully` (connected etcd)
> - `Became leader` (up to main)
> - `became follower` (Reduction)
> - `MetaNetServer binding on` (service port)

### 6.4 LocalService连接不上MetaService

依次确认：

* I'm not sure if I'm going to be able to do this.
* Both sides are identical (including #examplesID).
* The LocalService node network can reach the Leader Dynamic Port (etcd query service_addr posttelnet validation).
* world_size与实际LocalService数量一致。

> [! TIP] Recommendation
> When the service is launched, the service log is written into a disk mounted directory to facilitate observation of operational status or positioning problems.

## 7. 注意事项

1. The interface between the process and etcd does not currently support user password authentication and TLS (config store, MetaNet, HCOM, other links, etc., are not affected and are still valid).
2. The button/get request within the main readiness window (usually within 1 minute) fails to try again, and the client ' s retry budget must cover the window; the custom client should check the upper limit.
3. Standby's promotion primary aftercare metadata are restored from backup records and LocalService re-registration, and asyncFlushIntervalMs configuration is assessed based on the sensitivity of the operation, as if the walk-in backup data that Leader had not landed at the time of Leader's murder were lost.
4. When multiple clusters share the same ocd, they must be isolated through the #example ID in the URL.
5. It is suggested that the etcd cluster be secured by reference to official documents.
