# High available validation process for MetaService in K8s environment

This document describes how to validate MetaService’s main available process in the Kubernetes cluster. In the production environment, users can refer to the configuration of MetaService’s main available.

**Rationale mechanisms**: Service (type= ClusterIP) based on K8s and Leease resources to achieve MetaService 's main function:

* Service (type = ClusterIP): a unified access capability for all LocalService clients, which provides the services of MetaService, is responsible for forwarding client requests for access to the main MetaService (pod of lole = master) node.
* Lease：提供分布式锁功能，记录主服务Pod名称和租约过期时间。
每个MetaService定时检查Lease资源，判断租约是否过期，如果过期，则尝试更新租约进行选主；
The main service is renewed periodically. When the main node fails and the lease expires, the other MetaService nodes compete as the new main node (Leader) and update their own label role= master.

![metaservice-ha.png](../../source/memcache_metaservice_ha.png)

## 1. 环境准备

测试验证推荐用2个节点，本文档基于2个节点，要求910b或最新的芯片，2个节点能互相访问。

> [! NOTE] Description
> Modifys the directory or IP of this document command as its own directory or the correct IP address.

### 1.1 确保2台机器时间一致

At the same time, the following orders are carried out:

```shell
sudo timedatectl set-time "2025-10-17 17:30:00"
```

### 1.2 安装k8s

Please install the environment according to the K8s installation guide.[K8s Official Document](https://kubernetes.io/zh-cn/docs/tasks/tools/install-kubectl-linux/).

```shell
# 启动k8s命令补全
sudo apt install -y bash-completion
echo "source <(kubectl completion bash)" >> ~/.bashrc
echo "alias k=kubectl" >> ~/.bashrc
echo "complete -F __start_kubectl k" >> ~/.bashrc
source ~/.bashrc
```

Replaces the master1 as your control node name (e. g. k8s-master) so that the main node can also be scheduled.

```shell
kubectl taint node master1 node-role.kubernetes.io/control-plane:NoSchedule-
```

```text
k8s_deploy# k describe node | grep Taints
Taints:             <none>
Taints:             <none>
```

Query k8s service normal:

```output
k8s_deploy# k get all -A -o wide
NAMESPACE     NAME                                          READY   STATUS    RESTARTS       AGE     IP              NODE      NOMINATED NODE   READINESS GATES
kube-system   pod/calico-kube-controllers-d864bb84b-jsq5n   1/1     Running   0              29h     127.0.0.1   master1   <none>           <none>
kube-system   pod/calico-node-4k7t6                         0/1     Running   29 (27h ago)   29h     127.0.0.1     work1     <none>           <none>
kube-system   pod/calico-node-gqtb6                         0/1     Running   0              29h     127.0.0.1     master1   <none>           <none>
kube-system   pod/coredns-88f77f6b5-g2qhc                   1/1     Running   0              29h     127.0.0.1   master1   <none>           <none>
kube-system   pod/coredns-88f77f6b5-q76xv                   1/1     Running   0              29h     127.0.0.1   master1   <none>           <none>
kube-system   pod/etcd-master1                              1/1     Running   1              29h     127.0.0.1     master1   <none>           <none>
kube-system   pod/kube-apiserver-master1                    1/1     Running   1              29h     127.0.0.1     master1   <none>           <none>
kube-system   pod/kube-controller-manager-master1           1/1     Running   1              29h     127.0.0.1     master1   <none>           <none>
kube-system   pod/kube-proxy-b855z                          1/1     Running   0              29h     127.0.0.1     master1   <none>           <none>
kube-system   pod/kube-proxy-fr29g                          1/1     Running   0              29h     127.0.0.1     work1     <none>           <none>
kube-system   pod/kube-scheduler-master1                    1/1     Running   1              29h     127.0.0.1     master1   <none>           <none>

NAMESPACE     NAME                                  TYPE        CLUSTER-IP     EXTERNAL-IP   PORT(S)                  AGE     SELECTOR
default       service/kubernetes                    ClusterIP   127.0.0.1      <none>        443/TCP                  29h     <none>
kube-system   service/kube-dns                      ClusterIP   127.0.0.1     <none>        53/UDP,53/TCP,9153/TCP   29h     k8s-app=kube-dns

NAMESPACE     NAME                         DESIRED   CURRENT   READY   UP-TO-DATE   AVAILABLE   NODE SELECTOR            AGE   CONTAINERS    IMAGES                                 SELECTOR
kube-system   daemonset.apps/calico-node   2         2         0       2            0           kubernetes.io/os=linux   29h   calico-node   127.0.0.1:5000/calico/node:v3.28.0   k8s-app=calico-node
kube-system   daemonset.apps/kube-proxy    2         2         2       2            2           kubernetes.io/os=linux   29h   kube-proxy    127.0.0.1:5000/kube-proxy:v1.30.3    k8s-app=kube-proxy

NAMESPACE     NAME                                      READY   UP-TO-DATE   AVAILABLE   AGE   CONTAINERS                IMAGES                                             SELECTOR
kube-system   deployment.apps/calico-kube-controllers   1/1     1            1           29h   calico-kube-controllers   127.0.0.1:5000/calico/kube-controllers:v3.28.0   k8s-app=calico-kube-controllers
kube-system   deployment.apps/coredns                   2/2     2            2           29h   coredns                   127.0.0.1:5000/coredns:v1.11.1                   k8s-app=kube-dns

NAMESPACE     NAME                                                DESIRED   CURRENT   READY   AGE   CONTAINERS                IMAGES                                             SELECTOR
kube-system   replicaset.apps/calico-kube-controllers-d864bb84b   1         1         1       29h   calico-kube-controllers   127.0.0.1:5000/calico/kube-controllers:v3.28.0   k8s-app=calico-kube-controllers,pod-template-hash=d864bb84b
kube-system   replicaset.apps/coredns-88f77f6b5                   2         2         2       29h   coredns                   127.0.0.1:5000/coredns:v1.11.1                   k8s-app=kube-dns,pod-template-hash=88f77f6b5
```

### 1.3 启动一个镜像仓服务

查看本地是否具有镜像仓服务：

```shell
nerdctl ps -a | grep registry
nerdctl start <实例id>
nerdctl ps
```

If there is a container similar to registry: 2, this means that a mirror warehouse service (default port 5000) is operated locally or, if not, a mirror warehouse service (using nerdctl).

```shell
nerdctl run -d --name registry -p 5000:5000 -v /tmp/registry:/var/lib/registry registry:2
nerdctl start registry
```

Query mirror silo service is normal:

```text
k8s_deploy# nerdctl ps -a
CONTAINER ID    IMAGE                           COMMAND                   CREATED        STATUS    PORTS    NAMES
98e7e3607d31    docker.io/library/registry:2    "/entrypoint.sh /etc…"    13 days ago    Up                 registry
```

## 2. 配置文件、日志目录、软件包、镜像准备

On two nodes, the following cataloguing structure is established:

```text
/home/meta/
├── bin
├── config
│   ├── mmc-local.conf
│   └── mmc-meta.conf
├── lib
│   └── libhcom.so
├── logs
│   └── logs
└── memfabric_hybrid-1.3.1_linux_aarch64.run  # Replace with the actual path and filename
└── memcache_hybrid-1.3.1_linux_aarch64.run   # Replace with the actual path and filename
```

### 2.1 配置文件

Copy a profile template to the config directory (the profile can be obtained by installing a run-off package). The installation package provides only a single `mmc.conf` template.**This programme cannot share a single configuration and must be broken down into two by role**: Copy one copy each from the template and the unused configuration item is ignored by the corresponding component:

```shell
bash memcache_hybrid-1.3.1_linux_aarch64.run  # Replace with the actual path and filename
cp -rf /usr/local/memcache_hybrid/latest/config/* /home/meta/config
cp /home/meta/config/mmc.conf /home/meta/config/mmc-meta.conf
cp /home/meta/config/mmc.conf /home/meta/config/mmc-local.conf
```

Amend the configuration as follows:

1. Turns on the high-available configuration switch.

    mmc-meta.conf

    ```ini
    ock.mmc.meta.ha.enable = true
    ```

2. Sets the configuration associated with the TLS certificate, and if TLS is not used, the switch can be turned off (Closing TLS may pose a safety risk and is not recommended for use in the production environment).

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

3. Sets the data transfer protocol. Take the example of a host_rdma and you need to modify the IP in hcom_url via show_gids.

    mmc-local.conf

    ```ini
    ock.mmc.local_service.hcom_url = tcp://X.X.X.X:7000
    ```

4. Sets the number of local-service settings.

    mmc-local.conf

    ```ini
    ock.mmc.local_service.world_size = 16
    ```

5. Metaservice log path recommends a directory mounted on disk to facilitate direct viewing of the log service in the container.

    mmc-meta.conf

    ```ini
    ock.mmc.log_path = /home/meta/logs
    ```

### 2.2 依赖库

使用host_rdma数据传输协议时，需要将libhcom.so拷贝至/home/meta/lib下，
请参考[hcom项目](https://atomgit.com/openeuler/ubs-comm/tree/br_dev_container_20260228)获取最新的so文件。

### 2.3 软件包

 Deployment programme dependent[memcache](https://gitcode.com/Ascend/memcache)、[memfabric](https://gitcode.com/Ascend/memfabric_hybrid),
Please compile and build the installation package according to official guidance and place it under the /home/meta directory (a package under this directory will be automatically installed when Pod starts).

### 2.4 镜像准备

1. Prepares a mirror to run MemCache (recommended that mirror system environment and compile installation environment is consistent) and maps `/home/meta` directories.

    Recommended vllm_ascend[Official Dockerfile](https://github.com/vllm-project/vllm-ascend/blob/main/Dockerfile) to build the image.

2. Import Docker mirrors into nerdctl.

    ```shell
    # 查询已有镜像
    nerdctl images

    # Convert Docker format to nerdctl
    docker save my-image:latest -o my-image.tar
    nerdctl load -i my-image.tar
    ```

3. Send ready mirrors to the mirror warehouse that was created before.

    ```shell
    # 推送
    nerdctl push my-image:latest
    # 查询镜像仓已有镜像列表
    curl http://127.0.0.1:5000/v2/_catalog
    # 查询镜像仓镜像tag列表
    curl http://127.0.0.1:5000/v2/<image-name>/tags/list
    ```

## 3. 启动高可用服务集群

Before testing, delete all resources prior to testing.

```shell
kubectl delete ns ns-memcache
```

代码仓`/test/k8s_deploy`目录存放了相关的测试验证主备高可用的样例yaml文件，
Need to modify the contents of the meta-pods-demo.yaml and local-pods-demo.yaml files, to **containers:image** and **initContainers:image** Change to the image of the second push.

> [! TIP] Attention.
> All the files in the `./test` directory, for example, present safety risks and cannot be used directly in the production environment.
Users can modify custom by reference to sample examples.

```shell
# 1.创建命名空间、服务账号、角色，并将服务账号和角色进行绑定授权
kubectl apply -f account-role-demo.yaml

# 2.创建租约Lease
kubectl apply -f meta-lease-lock-demo.yaml

# 3.创建Cluster IP，ClusterIP#targetPort为MetaService的访问端口
kubectl apply -f meta-cluster-ip-demo.yaml

# 4.创建MetaService服务
kubectl apply -f meta-pods-demo.yaml
```

Query the external IP address of the cluster, for example x. x.x.x.

```shell
k8s_deploy# k get service -n ns-memcache
NAME                          TYPE        CLUSTER-IP    EXTERNAL-IP   PORT(S)               AGE
service-cluster-ip-memcache   ClusterIP   x.x.x.x   <none>        18080/TCP,18090/TCP   24s
```

Then modify / home/ Meta/config/ mmc-local.conf.

```ini
ock.mmc.meta_service_url = tcp://x.x.x.x:18080
ock.mmc.local_service.config_store_url = tcp://x.x.x.x:18090
```

Creates the Local client.

```shell
kubectl apply -f local-pods-demo.yaml
```

Final confirmation of all normal start-up.

```shell
k8s_deploy# kubectl get pod -n ns-memcache
NAME                  READY   STATUS    RESTARTS   AGE
local-service-pod-0   1/1     Running   0          13s
local-service-pod-1   1/1     Running   0          11s
meta-service-pod-0    1/1     Running   0          164m
meta-service-pod-1    1/1     Running   0          164m
```

> [!NOTE] 注意
>
> * mmc-meta.conf medium_service_url is \<Q2QX:targetPort\>.
> * mmc-local.conf medium_service_url is \<Q2QX: Port\>.
> * 为了方便测试，在样例yaml文件中，均采用了host网络启动Pod；在生产环境中需要修改，但是要保证客户端的PodIP可以互相访问。
> * All K8s resources need to be placed in the same naming space.

## 4. 查询服务运行状态，并验证选主流程

### 4.1 query service running status

View Pods in a cluster after creating successfully.

```bash
# 查询所有的Pods
kubectl get pods -A -o wide

# 查询指定命名空间的Pods
kubectl get pods -n ns-memcache -o wide
```

When you pull up Pod, you look at the details of the meta-pods and see the current main node through the label `role=master`.

```bash
# Show details for meta-service-pod-0
kubectl describe pod meta-service-pod-0 -n ns-memcache

# Show details for meta-service-pod-1
kubectl describe pod meta-service-pod-1 -n ns-memcache
```

Query for ClusterIP details, Endpoints for the current main service PodIP and port number.

```bash
kubectl describe service service-cluster-ip-memcache -n ns-memcache
```

Ask for Lease details of the lease (Holder is the current main node). In addition, you can modify the expiry time of the lease in real time by modifying the LeaseDurationSeconds).

```bash
kubectl describe lease lease-memcache -n ns-memcache
```

### 4.2 测试MemCache功能正常

```shell
# 其中，local-service-pod-0为pod名称，local-service为容器名称
# 进入启动一个local 容器
kubectl exec -it local-service-pod-0 -n ns-memcache -c local-service -- bash

source /usr/local/Ascend/ascend-toolkit/set_env.sh;
source /usr/local/memfabric_hybrid/set_env.sh;
source /usr/local/memcache_hybrid/set_env.sh;
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/home/meta/lib
cd /usr/local/memcache_hybrid/latest/aarch64-linux/script/k8s_deploy;
# 交互式测试，输入put/get/remove 等命令验证功能正常
python interactive_app.py
```

### 4.3 validates primary HA functionality

```shell
# 获取主节点pod
kubectl get leases -n ns-memcache
# 主节点执行，查询日志
cat /home/meta/logs/logs/mmc-meta.log
# 杀掉主节点 观察kubectl get leases -n ns-memcache  是否变化，功能是否正常
kubectl delete pod meta-service-pod-0 -n ns-memcache
```

Based on the K8s mechanism, with the deletion of a Pod, the K8s automatically pull up a new Pod to maintain the stability of the number of Pods.
So when we delete the main node Pod, K8s will reboot the main node; if the main node cannot be restored during the term of the lease, competition from the node becomes the new main node.

假设当前主节点为meta-service-pod-0，删除主Pod 0
`kubectl delete pod meta-service-pod-0 -n ns-memcache`。

By `kubectl describe pod meta-service-pod-1 -n ns-memcache`, ask whether Pod 1 becomes the Leader main node, while observing the details of ClusterIP and Lease, and whether it changes together.

## 5. FAQ

### 5.1 常见问题排查方法

View the local-pod-0 log directly: `kubectl logs local-service-pod-0 -n ns-memcache`.

```shell
 kubectl get events -n default --sort-by=.metadata.creationTimestamp
 kubectl -n ns-memcache logs local-service-pod-0 -c change-pod-ip --previous
```

How to get inside the Pod container.

```bash
kubectl exec -it local-service-pod-0 -n ns-memcache -c local-service -- bash
kubectl exec -it local-service-pod-1 -n ns-memcache -c local-service -- bash
kubectl exec -it meta-service-pod-0 -n ns-memcache -c meta-service -- bash
```

of which local-service-pod-0 is the name of pod and local-service is the name of the container.

**Recommendations**

- When a container service is activated, the service log is written into the host or shared directory to facilitate the observation of operational status or positioning problems.
- In the sample Yaml file, the home directory has been mounted inside the container so that it can:
  - Configure the meta log path to `/home/memcache`, and the corresponding business log will write to the `/home/memcache/logs/mmc-meta.log` file.
  - Redirects the local test output to the `/home/memcache/logs/mmc-local.log` file.

> [! NOTE] Description
> Business start-up command in local-pods-demo.yaml:
>
> ```bash
> exec python3 /usr/local/memfabric_hybrid/latest/aarch64-linux/script/ha/test-mmc-meta-ha.py > /home/memcache/logs/mmc-local.log 2>&1
> ```

## 6. 注意事项

It is recommended that the K8s cluster be secured by reference to official documents of K8s.
