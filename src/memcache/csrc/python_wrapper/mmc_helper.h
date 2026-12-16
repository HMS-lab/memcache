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
#ifndef MMC_HELPER_H
#define MMC_HELPER_H

#include "mmc_configuration.h"
#include "mmc_logger.h"

namespace ock {
namespace mmc {

inline std::string MetaLogLevelToString(const int32_t logLevel)
{
    switch (logLevel) {
        case DEBUG_LEVEL:
            return "debug";
        case INFO_LEVEL:
            return "info";
        case WARN_LEVEL:
            return "warn";
        case ERROR_LEVEL:
            return "error";
        case FATAL_LEVEL:
            return "fatal";
        case TRACE_LEVEL:
            return "trace";
        default:
            return "info";
    }
}

inline std::string MetaLogOutputTargetToString(const int32_t logOutputTarget)
{
    switch (logOutputTarget) {
        case LOG_OUTPUT_TARGET_SCREEN:
            return "screen";
        case LOG_OUTPUT_TARGET_BOTH:
            return "both";
        case LOG_OUTPUT_TARGET_FILE:
        default:
            return "file";
    }
}

} // namespace mmc
} // namespace ock

#endif
