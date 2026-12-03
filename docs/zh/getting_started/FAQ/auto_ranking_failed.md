# Memory Pool Initialization Reports AutoRanking failed

## Symptoms

During the roll-out of the reasoned framework service, the following errors were reported:

```output
2026-07-08 16:20:08.129923 ERROR [1757-1757][SMEM smem_bm_entry_manager.cpp:152 AutoRanking] AutoRanking failed, deviceId: 0, ret: -1, dataSize: 0
2026-07-08 16:20:08.129934 ERROR [1757-1757][SMEM smem_bm_entry_manager.cpp:78 Initialize] [RECOVER] Initialize attempt 5/5 failed, ret=-1 deviceId=0
2026-07-08 16:20:08.129939 ERROR [1757-1757][SMEM smem_bm_entry_manager.cpp:86 Initialize] initialize failed: -1
2026-07-08 16:20:08.130005 ERROR [1757-1757][SMEM smem_bm.cpp:86 smem_bm_init] init bm entry manager failed, result: -1
2026-07-08 16:20:08.130018 ERROR [1757-1757][MMC mmc_bm_proxy.cpp:55

```

## Root Cause

This problem is due to the fact that the total number of clusters is greater than the `ock.mmc.local_service.world_size` values set out in mmc-local.conf (default 256), and the rank numbers are calculated on the basis of the total number of cards used + the number of separate deployment processes.

## Solution

By modifying the configuration item `ock.mmc.local_service.world_size` in mmc-local.conf, greater than or equal to the total rank number is required.
