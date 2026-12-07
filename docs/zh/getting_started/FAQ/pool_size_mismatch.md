# 不同节点池化 Size 不一致导致启动失败

## 问题现象

不同节点池化Size不一致，多个local进程启动失败，Mmap失败，初始化时日志中有如下打印：

```ini
AddVaInfo failed: address overlap
```

## 问题根因

1、每个local进程的配置参数 `ock.mmc.local_service.max.dram.size` 和 `ock.mmc.local_service.max.hbm.size` 不一致，比如A进程的 `ock.mmc.local_service.max.dram.size` 设置 1GB，B进程的 `ock.mmc.local_service.max.dram.size` 设置为 2GB，则不一致。

2、配置文件中省略 `ock.mmc.local_service.max.hbm.size` 时，各 local 进程使用自己的 `ock.mmc.local_service.hbm.size` 作为 HBM 池化上限，因此不同的 `hbm.size` 可能导致池化 Size 不一致。省略 `ock.mmc.local_service.max.dram.size` 时，DRAM 池化上限统一默认为 3TB，各进程可以配置不同的 `dram.size`，只要均不超过 3TB。显式设置为 0 时，按配置值 0 校验。

## 解决方案

1、手动设置 `ock.mmc.local_service.max.dram.size`和 `ock.mmc.local_service.max.hbm.size`，让每个local进程一致。

2、各 local 进程的 `ock.mmc.local_service.dram.size` 均不超过 3TB 时，可以统一省略 `ock.mmc.local_service.max.dram.size`。若任一进程需要超过 3TB，须在所有进程上显式配置相同的 `max.dram.size`，且不小于最大的 `dram.size`。如果统一省略 `ock.mmc.local_service.max.hbm.size`，请确保各进程的 `ock.mmc.local_service.hbm.size` 一致。
