# Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
# MemCache_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

# Shared by the in-tree build and the standalone profiling benchmark.
add_compile_options(-fstack-protector-strong -Wstack-usage=16384)
add_compile_options(-Wl,-z,noexecstack -Wl,-z,relro -Wl,-z,now -fPIE -fPIC -ftrapv)
add_compile_options(-D_FORTIFY_SOURCE=2 -O2)
add_link_options(-Wl,-z,noexecstack,-z,relro,-z,now)
set(CMAKE_SKIP_BUILD_RPATH TRUE)

if (CMAKE_BUILD_TYPE STREQUAL "PROFILING")
    # Custom CMake configurations do not inherit Release's NDEBUG definition.
    add_compile_definitions(NDEBUG)
    add_compile_options(-g3 -fno-omit-frame-pointer -fno-optimize-sibling-calls -fasynchronous-unwind-tables)
    add_link_options(-Wl,--build-id=sha1)
else ()
    add_compile_options(-s)
    add_link_options(-s)
endif ()
