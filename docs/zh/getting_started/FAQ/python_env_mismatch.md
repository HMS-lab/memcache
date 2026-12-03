# Mixing MemCache and MemFabric Across Python Environments

## Symptoms

The combination of memcache and memfabric in several Python environments in the environment makes the reason framework service impossible to pull up or fail to access.

```output
unpack response body failed, result: -1
```

Or the so-library version printed does not match the installation of memcache and memfabric:

```output
hybm init successfully,  library version: xxx
```

## Root Cause

This issue arises from the fact that the Python version used in the reasoning framework and the lack of consistency between the path of memcache and memfabric, as specified by the Export_LIBRARY_PATH, make it impossible to pick up or access to it.

## Solution

Checks whether the installed memcache and memfabric versions and the export LD_LIBRARY_PATH specified the same path for memcache and memfabric, as well as the reasoning framework script and memcache metaservice start scripts.
Inconsistencies were changed to the same version.
