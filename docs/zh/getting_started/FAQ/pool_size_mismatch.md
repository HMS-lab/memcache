# Startup Fails Because Pool Sizes Differ Across Nodes

## Symptoms

Size is not consistent with the different nodes, multiple local processes failed to start, mamap failed, and the initialization logs were printed as follows:

```output
AddVaInfo failed: address overlap
```

## Root Causes

1. The configuration parameters for each local process `ock.mmc.local_service.max.dram.size` and `ock.mmc.local_service.max.hbm.size` are not consistent, e.g. for A process `ock.mmc.local_service.max.dram.size` set to 1GB and B process `ock.mmc.local_service.max.dram.size` set to 2GB.

2, `ock.mmc.local_service.max.dram.size` and `ock.mmc.local_service.max.hbm.size` are not set or set to zero; different local processes `ock.mmc.local_service.dram.size` and `ock.mmc.local_service.hbm.size` configurations are different, such as A Process `ock.mmc.local_service.hbm.size` set to 1GB, B Process `ock.mmc.local_service.hbm.size` set to 2GB or not set.

## Solutions

1. Explicitly set `ock.mmc.local_service.max.dram.size` and `ock.mmc.local_service.max.hbm.size` consistently across all LocalService processes.

2. If maximum sizes are unset, use matching `ock.mmc.local_service.dram.size` and `ock.mmc.local_service.hbm.size` values across all LocalService processes.
