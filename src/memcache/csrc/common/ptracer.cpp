/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "ptracer.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>
#include "mmc_configuration.h"
#include "mmc_logger.h"
#include "mmc_periodic_task.h"

#include "mmc_types.h"
#include "smem_ptracer_api.h"

#define PTRACER_API __attribute__((visibility("default")))

ptracer g_tracer = {};

namespace {
constexpr char ROTATE_TASK[] = "ptracer_rotate";
constexpr uint32_t ROTATE_INTERVAL_SECONDS = 5;
// Leave headroom before MemFabric overwrites its 10 MiB dump.
constexpr int32_t MAX_TRACE_BYTES = 8 * ock::mmc::MB_NUM;
} // namespace

PTRACER_API int32_t ptracer_init(ptracer_config_t *config)
{
#ifdef ENABLE_PTRACER
    return ock::mmc::MFPtracerApi::Init(config, g_tracer);
#else
    (void)config;
    g_tracer.enabled = false;
    return ock::mmc::MMC_OK;
#endif
}

PTRACER_API void ptracer_uninit(void)
{
#ifdef ENABLE_PTRACER
    if (g_tracer.enabled) {
        ock::mmc::UnregisterPeriodicTask(ROTATE_TASK);
    }
    g_tracer = {};
    ock::mmc::MFPtracerApi::Uninit();
#endif
}

PTRACER_API const char *ptracer_get_last_err_msg(void)
{
#ifdef ENABLE_PTRACER
    return ock::mmc::MFPtracerApi::GetLastError();
#else
    return "";
#endif
}

PTRACER_API const char *ptracer_get_all_tp_string(void)
{
#ifdef ENABLE_PTRACER
    return ock::mmc::MFPtracerApi::GetAllTracepoints();
#else
    return "";
#endif
}

namespace ock::mmc {
static void RotateTrace(const std::string &base, int32_t size, int32_t count)
{
    const auto active = base + ".dat";
    struct stat info {};
    if (lstat(active.c_str(), &info) != 0) {
        if (errno != ENOENT) {
            MMC_LOG_WARN("Cannot stat " << active << ", errno=" << errno);
        }
        return;
    }
    if (!S_ISREG(info.st_mode) || info.st_size < size) {
        return;
    }
    for (int32_t i = count; i > 0; --i) {
        const auto source = i == 1 ? active : base + "." + std::to_string(i - 1) + ".dat";
        const auto target = base + "." + std::to_string(i) + ".dat";
        if (std::rename(source.c_str(), target.c_str()) != 0 && errno != ENOENT) {
            MMC_LOG_WARN("Cannot rotate " << source << " to " << target << ", errno=" << errno);
            return;
        }
    }
}

void InitProcessPtracer(const char *logPath, int32_t rotationSize, int32_t rotationCount)
{
    const auto root = Configuration::GetLogPath(*logPath ? logPath : ConfConstant::OCK_MMC_LOG_PATH.second);
    const std::string dumpPath = root + "/ptrace";
    ptracer_config_t config{.tracerType = 1, .dumpFilePath = dumpPath.c_str()};
    const auto ret = ptracer_init(&config);
    if (ret != MMC_OK) {
        MMC_LOG_WARN("Failed to initialize ptracer at " << dumpPath << ", ret: " << ret
                                                        << ", error: " << ptracer_get_last_err_msg());
        return;
    }
    if (!g_tracer.enabled || rotationSize <= 0 || rotationCount <= 0 || rotationCount > MAX_LOG_ROTATION_FILE_COUNT) {
        return;
    }
    const auto base = dumpPath + "/ptracer_" + std::to_string(getpid());
    const auto size = std::min(rotationSize, MAX_TRACE_BYTES);
    if (RegisterPeriodicTask(ROTATE_TASK, ROTATE_INTERVAL_SECONDS,
                             [base, size, rotationCount]() { RotateTrace(base, size, rotationCount); }) != MMC_OK) {
        MMC_LOG_WARN("Failed to schedule ptracer rotation for " << base);
    }
}
} // namespace ock::mmc
