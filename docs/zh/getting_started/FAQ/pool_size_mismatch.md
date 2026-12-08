# Startup Fails Because Pool Sizes Differ Across Nodes

## Symptoms

There is no consistency between the different nodes of the pool Size, multiple local processes failed to start, and Mmap failed, with the following printing in the initialization log:

```ini
AddVaInfo failed: address overlap
```

## Root Causes

1. The configuration parameters for each local process `ock.mmc.local_service.max.dram.size` and `ock.mmc.local_service.max.hbm.size` are not consistent, e.g. `ock.mmc.local_service.max.dram.size` for A Process 1GB and `ock.mmc.local_service.max.dram.size` for B Process 2GB.

When `ock.mmc.local_service.max.hbm.size` is omitted from the configuration file, each local process uses its own `ock.mmc.local_service.hbm.size` as the HBM pool ceiling, so different `hbm.size` may result in a lack of consistency with the pool Size. When `ock.mmc.local_service.max.dram.size` is omitted, the DRAM pool ceiling is defaulted on 3TB, with different `dram.size` configurations, provided they do not exceed 3TB.

## Solutions

1. Explicitly set `ock.mmc.local_service.max.dram.size` and `ock.mmc.local_service.max.hbm.size` consistently across all LocalService processes.

If each local process `ock.mmc.local_service.dram.size` does not exceed 3TB, it is possible to omit `ock.mmc.local_service.max.dram.size`. If any process requires more than 3TB, the same `max.dram.size` should be configured on all processes, not less than the largest `dram.size`. If `ock.mmc.local_service.max.hbm.size` is omitted, make sure that the processes `ock.mmc.local_service.hbm.size` are consistent.
