#!/bin/bash
# Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
# MemCache_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

export BUILD_MODE=${1:-RELEASE}
export BUILD_TESTS=${2:-OFF}
export BUILD_OPEN_ABI=${3:-OFF}
export BUILD_PYTHON=${4:-ON}
export ENABLE_PTRACER=${5:-ON}
export INCREMENTAL=${6:-OFF}
export BUILD_UBSIO=${7:-ON}
export BUILD_CPP_EXAMPLE=${8:-OFF}
export BUILD_PYTHON_WHL_TYPE=${9:-release}
BUILD_DATE=${10:-}

if [ -n "${BUILD_DATE}" ]; then
    if [ "${BUILD_PYTHON_WHL_TYPE}" != "daily" ]; then
        echo "Error: --build_date can only be used with --build_python_whl_type daily" >&2
        exit 1
    fi
    if [[ ! "${BUILD_DATE}" =~ ^[0-9]{8}$ ]] ||
        [ "$(date -d "${BUILD_DATE}" +%Y%m%d 2>/dev/null)" != "${BUILD_DATE}" ]; then
        echo "Error: invalid build date '${BUILD_DATE}', expected a valid date in YYYYMMDD format" >&2
        exit 1
    fi
fi

readonly SCRIPT_FULL_PATH=$(dirname "$(readlink -f "$0")")
readonly PROJECT_FULL_PATH=$(dirname "$SCRIPT_FULL_PATH")
readonly MMC_BUILD_JOBS="${MMC_BUILD_JOBS:-32}"

if ! command -v dos2unix &> /dev/null; then
  dos2unix() { sed -i 's/\r$//' "$@"; }
fi

if [ "${BUILD_TESTS}" == "ON" ]; then
  readonly MOCKCPP_PATH="$PROJECT_FULL_PATH/test/3rdparty/mockcpp"
  readonly TEST_3RD_PATCH_PATH="$PROJECT_FULL_PATH/test/3rdparty/patch"
  dos2unix "$MOCKCPP_PATH/include/mockcpp/JmpCode.h"
  dos2unix "$MOCKCPP_PATH/include/mockcpp/mockcpp.h"
  dos2unix "$MOCKCPP_PATH/src/JmpCode.cpp"
  dos2unix "$MOCKCPP_PATH/src/JmpCodeArch.h"
  dos2unix "$MOCKCPP_PATH/src/JmpCodeX64.h"
  dos2unix "$MOCKCPP_PATH/src/JmpCodeX86.h"
  dos2unix "$MOCKCPP_PATH/src/JmpOnlyApiHook.cpp"
  dos2unix "$MOCKCPP_PATH/src/UnixCodeModifier.cpp"
  dos2unix $TEST_3RD_PATCH_PATH/*.patch
fi

set -e
readonly ROOT_PATH=$(dirname "$(readlink -f "$0")")
CURRENT_DIR=$(pwd)

cd "${ROOT_PATH}/.."
PROJ_DIR=$(pwd)

source "${ROOT_PATH}/select_python.sh"

if [ "${INCREMENTAL}" != "ON" ]; then
    rm -rf ./build ./output
fi
mkdir -p "${PROJ_DIR}/output"
mkdir -p "${PROJ_DIR}/build"

if [ "${BUILD_PYTHON}" != "ON" ]; then
    echo "========= [warning] cannot skip build python for meta HA ============"
    BUILD_PYTHON=ON
fi

VERSION="$(cat VERSION | tr -d '[:space:]')"
if [ "${BUILD_PYTHON_WHL_TYPE}" == "daily" ]; then
    BUILD_DATE="${BUILD_DATE:-$(date +%Y%m%d)}"
    export MEMCACHE_VERSION="${VERSION}".dev"${BUILD_DATE}"
elif [ "${BUILD_PYTHON_WHL_TYPE}" == "release" ]; then
    export MEMCACHE_VERSION="${VERSION}"
else
    export MEMCACHE_VERSION="${VERSION}+${BUILD_PYTHON_WHL_TYPE}"
fi
echo "VERSION IS ${VERSION}"
GIT_COMMIT=`git rev-parse HEAD` || true
{
  echo "memcache_hybrid version info:"
  echo "memcache_hybrid version: ${MEMCACHE_VERSION}"
  echo "git: ${GIT_COMMIT}"
} > "${PROJ_DIR}/output/VERSION"

cp -f "${PROJ_DIR}/output/VERSION" "${PROJ_DIR}/src/memcache/python/memcache_hybrid/"
rm -f "${PROJ_DIR}/output/VERSION"

if [ -f "${PROJ_DIR}/build/CMakeCache.txt" ]; then
    GENERATOR=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "${PROJ_DIR}/build/CMakeCache.txt")
    case "$GENERATOR" in
        Ninja|Unix\ Makefiles) ;;
        *)
            echo "Unsupported cached CMake generator: ${GENERATOR}. Use a fresh build directory." >&2
            exit 1
            ;;
    esac
elif command -v ninja &> /dev/null; then
    GENERATOR="Ninja"
else
    GENERATOR="Unix Makefiles"
fi
echo "CMake generator: ${GENERATOR}"

cmake \
    -G "$GENERATOR" \
    -U 'Python3_*' \
    -U '_Python3_*' \
    -DPYTHON_EXECUTABLE="$PYTHON_EXECUTABLE" \
    -DPYTHON_INCLUDE_DIR="$MMC_PYTHON_INCLUDE_DIR" \
    -DPYTHON_LIBRARY="$MMC_PYTHON_LIBRARY" \
    -DPython_EXECUTABLE="$PYTHON_EXECUTABLE" \
    -DPython_INCLUDE_DIR="$MMC_PYTHON_INCLUDE_DIR" \
    -DPython_LIBRARY="$MMC_PYTHON_LIBRARY" \
    -DPython3_EXECUTABLE="$PYTHON_EXECUTABLE" \
    -DPython3_INCLUDE_DIR="$MMC_PYTHON_INCLUDE_DIR" \
    -DPython3_LIBRARY="$MMC_PYTHON_LIBRARY" \
    -DPYBIND11_FINDPYTHON=ON \
    -DCMAKE_BUILD_TYPE="${BUILD_MODE}" \
    -DBUILD_TESTS="${BUILD_TESTS}" \
    -DBUILD_OPEN_ABI="${BUILD_OPEN_ABI}" \
    -DBUILD_PYTHON="${BUILD_PYTHON}" \
    -DENABLE_PTRACER="${ENABLE_PTRACER}" \
    -DBUILD_UBSIO="${BUILD_UBSIO}" \
    -DBUILD_CPP_EXAMPLE="${BUILD_CPP_EXAMPLE}" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -S . -B build/

cmake --build build/ --target install --parallel "${MMC_BUILD_JOBS}"

mkdir -p "${PROJ_DIR}/src/memcache/python/memcache_hybrid/lib"
\cp -v "${PROJ_DIR}/output/memcache/lib64/libmf_memcache.so" "${PROJ_DIR}/src/memcache/python/memcache_hybrid/lib"
if [ "${BUILD_UBSIO:-OFF}" == "ON" ]; then
    \cp -d -v "${PROJ_DIR}/output/3rdparty/ubsio/lib/"*.so* "${PROJ_DIR}/src/memcache/python/memcache_hybrid/lib" 2>/dev/null || true
fi
mkdir -p "${PROJ_DIR}/src/memcache/python/memcache_hybrid/config"
\cp -v "${PROJ_DIR}"/config/* "${PROJ_DIR}/src/memcache/python/memcache_hybrid/config"

cd "${PROJ_DIR}"
rm -f "${PROJ_DIR}"/src/memcache/python/memcache_hybrid/_pymmc.cpython*.so
\cp -v "${PROJ_DIR}"/build/src/memcache/csrc/python_wrapper/_pymmc.cpython*.so "${PROJ_DIR}"/src/memcache/python/memcache_hybrid
cd "${PROJ_DIR}/src/memcache/python"
rm -rf build memcache_hybrid.egg-info
export LD_LIBRARY_PATH="${PROJ_DIR}/src/memcache/python/memcache_hybrid/lib":$LD_LIBRARY_PATH # fix `auditwheel repair` failed
if [ "${BUILD_UBSIO:-OFF}" == "ON" ]; then
    export LD_LIBRARY_PATH="${PROJ_DIR}/output/3rdparty/ubsio/lib":$LD_LIBRARY_PATH # fix `auditwheel repair` failed
fi
"$PYTHON_EXECUTABLE" setup.py bdist_wheel

mkdir -p "${PROJ_DIR}/output/memcache/wheel"
cp "${PROJ_DIR}"/src/memcache/python/dist/*.whl "${PROJ_DIR}/output/memcache/wheel"
rm -rf "${PROJ_DIR}"/src/memcache/python/dist
rm -rf "${PROJ_DIR}/src/memcache/python/memcache_hybrid/VERSION"
rm -rf "${PROJ_DIR}/src/memcache/python/memcache_hybrid/config"

cd "${CURRENT_DIR}"
