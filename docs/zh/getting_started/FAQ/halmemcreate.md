# HalMemCreate Fails (ret: 6)

## Symptoms

Calling HalMemCreate in vmm_segment produces the following log:

```output
Try HalMemCreate ret: 6
```

## Root Causes

1. Insufficient memory (with a 5.10 kernel).

   If NUMA is designated, the current NUMA is deficient, and if no NUMA is specified, the current environment has insufficient memory.
   Because the DRAM address range on the HCCS bus is fixed, and not all DRAMs are on the HCCS bus in part.
   Only those parts that intersect with the HCCS address can be applied for.

2. A 6.6 kernel is in use.

   The newer 6.6 kernel's `alloc_contig_range` function does not accept `__GFP_NORETRY` and `__GFP_ACCOUNT`; HDK has not yet adapted to this kernel version.
   See the [Linux kernel commit](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/commit/?id=f6037a4a686523dee1967ef7620349822e019ff8).
   OpenEuler combines the change with 6.6.0-114.0.0 to download the current OS kernel-source package and to see if the MM/page_alloc.c file contains the PR change.

## Solutions

Use `lsmem` to find the machine's physical address ranges. Intersect them with the following four ranges to determine available capacity:

```text
0x29580000000-0x34000000000
0xa9580000000-0xb4000000000
0x129580000000-0x134000000000
0x1a9580000000-0x1b4000000000
```

Other processes compete for memory, so actual allocatable capacity is lower. Restart the machine or reduce the configured memory size.

## Check Available System Memory

Use `mfcli` to scan available physical memory:

`mfcli mem scan`

![image.png](https://raw.gitcode.com/user-images/assets/7672916/348c0854-4efb-4803-8222-f6bf19589fa1/image.png)

MemFabric uses 2 MB and 1 GB huge pages. The default scan uses 1 GB pages. To scan available memory for 2 MB pages, run:

`mfcli mem scan -m 2`

## Further Solutions

1. If more memory is available with 2 MB pages than with 1 GB pages, memory is heavily fragmented. The ZonePageSize mechanism further reduces available memory. Restarting the machine is recommended.

2. Stop the process holding the memory and run `echo 3 > /proc/sys/vm/drop_caches` to drop the page cache. Follow the [disaggregated deployment guide](https://ascend-memcache.readthedocs.io/zh-cn/latest/getting_started/MemCache%2BvLLM%2BA3%E5%88%86%E7%A6%BB%E9%83%A8%E7%BD%B2%E6%A1%88%E4%BE%8B/) and start the memory pool process first.

3. Upgrade the BIOS according to the [guide to increasing available memory in A3 HCCS deployments](https://ascend-memcache.readthedocs.io/zh-cn/latest/user_guide/deployment_guide/MemCache%E6%89%A9%E5%A4%A7A3%E5%8F%AF%E7%94%A8%E5%86%85%E5%AD%98%E7%A9%BA%E9%97%B4/) for a permanent fix.
