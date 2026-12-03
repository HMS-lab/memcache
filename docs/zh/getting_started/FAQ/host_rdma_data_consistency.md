# Data Inconsistency After Cross-node HOST_RDMA Transfers

## Symptoms

Get the data obtained does not match the Put.

- Two clients on one machine work correctly.
- Two clients on different machines show the problem.

## Diagnosis

Check MTU settings for RDMA web cards at two nodes:

```bash
ip link show
```

```output
14: enp67s0f0np0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 4500 qdisc mq state UP mode DEFAULT group default qlen 1000
    link/ether e8:eb:d3:3a:53:cc brd ff:ff:ff:ff:ff:ff
```

HCOM ' s latest version of HOST_RDMA transmission requires RDMA web-based card MTU greater than 4096, modified correctly by the following command:

```bash
ip link set enp67s0f0np0 mtu 4500
```
