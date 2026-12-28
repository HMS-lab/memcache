# Build, Install, and Use the Run Package

This guide explains how to install and use the run package. It is intended for users of the C++ API.

No prebuilt run package is published; users must build it themselves.

## Build the Run Package

### Prerequisites

Recommended tool versions:

- OS: Ubuntu 22.04 LTS+
- cmake: 3.20.x
- gcc: 11.4+
- python: 3.11.10
- pybind11: 2.10.3
- make: 4.3 or ninja: 1.10.1

### Build

**1. Clone the source code**

```bash
git clone https://gitcode.com/Ascend/memcache
cd memcache
git clean -xdf
git reset --hard
```

**2. Fetch third-party libraries**

```bash
# Initialize and update only the required submodules (excluding test dependencies)
git submodule update --init 3rdparty/
```

- `--init 3rdparty/` initializes and updates all submodules under `3rdparty/` including spdlog, nlohmann, msgpack-c, libzmq and xxHash, avoiding unnecessary test dependencies.
- To fetch all submodules, including test dependencies, run `git submodule update --recursive --init`.

**3. Build**

Run the following command:

```bash
bash script/build_and_pack_run.sh --build_mode RELEASE --build_test OFF
```

- `build_and_pack_run.sh` accepts `--build_mode`, `--build_test`, `--incremental`, `--build_ubsio`, `--build_cpp_example`, `--build_python_whl_type`, `--build_date`, and `--python`. See `--help` for details.
- `build_mode` accepts `RELEASE` (default), `DEBUG`, `ASAN`, and `PROFILING`. Use `--build_mode PROFILING --build_cpp_example ON` for an optimized MetaService benchmark with debug symbols, frame pointers, and unwind tables. The profiling build retains release hardening and enables inlining.
- `build_test`: Whether to package test tools. Options are `ON` or `OFF`; the default is `OFF`.
- `build_date` sets the `.devYYYYMMDD` suffix for daily wheels. It accepts a valid `YYYYMMDD` date and defaults to the current date. The build uses the same source revision and run package version.

To choose Python explicitly, add `--python /absolute/path/to/python3.11`. Otherwise, selection uses `PYTHON_EXECUTABLE`, an active `VIRTUAL_ENV`, `PYTHON_HOME`, `/usr/local/python3.11/bin/python3`, then `python3` on PATH, in that order. An explicit `--python` overrides these defaults. Interpreter selection also applies to wheel packaging and all in-tree C++ examples. The selected Python must have pybind11, development headers, and a shared library installed; a venv uses its base installation's development files.

```bash
python3.11 -m venv .venv311
source .venv311/bin/activate
python -m pip install pybind11
bash script/build_and_pack_run.sh --build_mode DEBUG --incremental --build_cpp_example ON
```

Incremental builds refresh the interpreter, headers, and library together. Other installed Python versions are unaffected.

After a successful build, the run package is placed in `output/`, and the wheel package is placed in `output/memcache/wheel/`.

## Install the Run Package

### Install MemFabric

MemCache depends on MemFabric, which must be installed first. See the [MemFabric installation guide](https://memfabric-hybrid.readthedocs.io/zh-cn/latest/wiki/quick_start/installation/).

### Install MemCache

All MemCache features are included in the run package, named `memcache_hybrid-${version}_${os}_${arch}.run`.

Here, `version` is the MemCache version, `os` is the operating system (for example, Linux), and `arch` is the architecture (for example, `x86_64` or `aarch64`).

The default installation root is `/usr/local/`.

For example:

```bash
cd output
bash memcache_hybrid-*_linux_aarch64.run # Replace with the actual path and filename
```

To choose a custom installation path, use the `--install-path` parameter:

```bash
bash memcache_hybrid-*_linux_aarch64.run --install-path=${your path} # Replace with the actual path and filename
```

To check the installed version (using the default installation path):

```bash
cat /usr/local/memcache_hybrid/latest/version.info
```

## Use the Software

### Set Environment Variables

```bash
# This uses the default installation paths; change them to the actual paths
source /usr/local/memcache_hybrid/set_env.sh
source /usr/local/memfabric_hybrid/set_env.sh
```

### Start MetaService

> Profile description: `mmc.conf` is provided under the installation directory `config/`, a document that covers all scenes of MetaService, LocalService and SSD (recommended). Still supports the configuration of MetaService and LocalService, respectively, but independent templates are no longer available with packages and need to be created to remove the required configurations from `mmc.conf`.

MetaService runs as a standalone process. Start it after configuring its settings.

**1. Edit the configuration file**

The `memcache_hybrid/latest/config/` directory where the configuration file is located after installation is complete, using `mmc.conf`.

**Copy the configuration file elsewhere before editing it to prevent it from being overwritten during reinstallation.**

Need to be based before running [MetaService Configuration](./memcache_config.md) Configure the profile mmc.conf.

**2. Set the configuration file path**

```bash
# This uses the default installation path; change it to the actual path
export MMC_META_CONFIG_PATH=/usr/local/memcache_hybrid/latest/config/mmc.conf
# For separate configuration files, use the path to your own mmc-meta.conf.
```

**3. Start MetaService**

```bash
/usr/local/memcache_hybrid/latest/aarch64-linux/bin/mmc_meta_service
```

### Start LocalService

LocalService acts as a client and provides APIs to application processes through a shared library.

**1. Edit the configuration file**

`memcache_hybrid/latest/config/` directory with `mmc.conf`

**Copy the configuration file elsewhere before editing it to prevent it from being overwritten during reinstallation.**

Need to be based before running [LocalService Configuration](./memcache_config.md) Configure profile mmc.conf

**2. Set the configuration file path**

```bash
# This uses the default installation path; change it to the actual path
export MMC_LOCAL_CONFIG_PATH=/usr/local/memcache_hybrid/latest/config/mmc.conf
# For separate configuration files, use the path to your own mmc-local.conf.
```

**3. Include the header**

```cpp
#include "mmcache.h"
```

**4. Call the APIs**

Use the MemCache [APIs](./memcache_c++_api.md) to initialize the client and perform data writes, queries, reads, and removals.

See the example source file [memcache_cpp_test.cpp](https://gitcode.com/Ascend/memcache/blob/master/example/cpp/memcache_cpp_test.cpp).

## Uninstall the Software

Run the uninstall script at `memcache_hybrid/latest/uninstall.sh` under the installation directory:

```bash
# This uses the default installation path; change it to the actual path
bash /usr/local/memcache_hybrid/latest/uninstall.sh
```
