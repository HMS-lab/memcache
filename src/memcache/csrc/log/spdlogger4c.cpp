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

#include "spdlogger.h"
#include "spdlogger4c.h"
#include "mmc_logger.h"
#include "mmc_configuration.h"
#include "mmc_ptracer.h"
#include "smem_logger_api.h"

namespace ock {
namespace mmc {
// MemFabric retains this callback across BM restarts. Always use the current destination.
void ForwardMemFabricLog(int level, const char *msg)
{
    MmcOutLogger::Instance().LogNoCheckLevel(level, msg);
}

int InitMetaLogger(const mmc_meta_service_config_t &options)
{
    const auto root = Configuration::GetLogPath(options.logPath);
    if (Configuration::ValidateLogPathConfig(root) != MMC_OK) {
        return -1;
    }
    const std::string logPath = root + "/logs/mmc-meta.log";
    const std::string logAuditPath = root + "/logs/mmc-meta-audit.log";

    std::cout << "Meta service log level " << options.logLevel << ", log path: " << logPath
              << ", audit log path: " << logAuditPath << ", log rotation file size: " << options.logRotationFileSize
              << ", log rotation file count: " << options.logRotationFileCount
              << ", log output target: " << options.logOutputTarget << std::endl;

    auto &logger = MmcOutLogger::Instance();
    MMC_RETURN_ERROR(logger.SetLogLevel(static_cast<LogLevel>(options.logLevel)),
                     "Invalid log level " << options.logLevel);
    MMC_RETURN_ERROR(MFLoggerApi::LoadLibrary(), "Failed to load MemFabric logger API");
    MMC_RETURN_ERROR(MFLoggerApi::SetLogLevel(options.logLevel), "Failed to set MemFabric log level");

    MMC_RETURN_ERROR(SPDLOG_Init(logPath.c_str(), options.logLevel, options.logRotationFileSize,
                                 options.logRotationFileCount, options.logOutputTarget),
                     "Failed to initialize MetaService log: " << SPDLOG_GetLastErrorMessage());
    logger.SetExternalLogFunction(SPDLOG_LogMessage);
    MMC_RETURN_ERROR(MFLoggerApi::SetExternLogger(ForwardMemFabricLog), "Failed to set MemFabric logger");
    MMC_RETURN_ERROR(SPDLOG_AuditInit(logAuditPath.c_str(), options.logRotationFileSize, options.logRotationFileCount,
                                      options.logOutputTarget),
                     "Failed to initialize audit log: " << SPDLOG_GetLastErrorMessage());
    logger.SetExternalAuditLogFunction(SPDLOG_AuditLogMessage);
    InitProcessPtracer(root.c_str(), options.logRotationFileSize, options.logRotationFileCount);

    return 0;
}

namespace {
std::shared_ptr<log::SpdLogger> gLocalLogger;

void LocalLogMessage(int level, const char *msg)
{
    if (auto logger = std::atomic_load(&gLocalLogger)) {
        logger->LogMessage((level + 1) % BUTT_LEVEL, msg);
    }
}
} // namespace

void CloseLocalLogger()
{
    MmcOutLogger::Instance().ClearExternalLogFunction(LocalLogMessage);
    auto previous = std::atomic_exchange(&gLocalLogger, std::shared_ptr<log::SpdLogger>{});
    if (previous != nullptr) {
        previous->Flush();
        previous->Unregister();
    }
}

int InitLocalLogger(const mmc_local_service_config_t &options)
{
    auto &logger = MmcOutLogger::Instance();
    MMC_RETURN_ERROR(logger.SetLogLevel(static_cast<LogLevel>(options.logLevel)),
                     "Invalid log level " << options.logLevel);
    const auto root =
        Configuration::GetLogPath(options.logPath[0] ? options.logPath : ConfConstant::OCK_MMC_LOG_PATH.second);
    if (Configuration::ValidateLogPathConfig(root) != MMC_OK) {
        return -1;
    }
    if (options.logFunc != nullptr) {
        logger.SetExternalLogFunction(options.logFunc);
    }
    if (logger.GetLogExtraFunc() != nullptr || options.logOutputTarget == LOG_OUTPUT_TARGET_SCREEN) {
        return 0;
    }
    const std::string path = root + "/logs/mmc_" + std::to_string(getpid()) + ".log";
    auto destination = std::make_shared<log::SpdLogger>();
    MMC_RETURN_ERROR(destination->Initialize(path, options.logLevel + 1, options.logRotationFileSize,
                                             options.logRotationFileCount, options.logOutputTarget),
                     "Failed to initialize local log " << path << ": " << SPDLOG_GetLastErrorMessage());
    std::atomic_store(&gLocalLogger, destination);
    logger.SetExternalLogFunction(LocalLogMessage);
    return 0;
}

int InitClientLogger(const mmc_local_service_config_t &options)
{
    MMC_RETURN_ERROR(InitLocalLogger(options), "Failed to initialize local logging");
    // A standalone client can run without MemFabric.
    if (MFLoggerApi::LoadLibrary() != MMC_OK) {
        return MMC_OK;
    }
    if (MFLoggerApi::SetLogLevel(options.logLevel) != MMC_OK ||
        MFLoggerApi::SetExternLogger(ForwardMemFabricLog) != MMC_OK) {
        CloseLocalLogger();
        return MMC_ERROR;
    }
    return MMC_OK;
}

int SPDLOG_Init(const char *path, int minLogLevel, int rotationFileSize, int rotationFileCount, int32_t outputTarget)
{
    return ock::mmc::log::SpdLogger::GetInstance().Initialize(path, minLogLevel + 1, rotationFileSize,
                                                              rotationFileCount, outputTarget);
}

int SPDLOG_AuditInit(const char *path, int rotationFileSize, int rotationFileCount, int32_t outputTarget)
{
    const int minLogLevel = 3;
    return ock::mmc::log::SpdLogger::GetAuditInstance().Initialize(path, minLogLevel, rotationFileSize,
                                                                   rotationFileCount, outputTarget);
}

void SPDLOG_LogMessage(int32_t level, const char *msg)
{
    ock::mmc::log::SpdLogger::GetInstance().LogMessage((level + 1) % BUTT_LEVEL, msg);
}

void SPDLOG_AuditLogMessage(const char *msg)
{
    ock::mmc::log::SpdLogger::GetAuditInstance().AuditLogMessage(msg);
}

const char *SPDLOG_GetLastErrorMessage()
{
    return ock::mmc::log::SpdLogger::GetLastErrorMessage();
}

int SPDLOG_ResetLogLevel(int logLevel)
{
    // Mirror SPDLOG_LogMessage: mmc TRACE(4) wraps to spdlog TRACE(0) so the reset threshold
    // stays consistent with the level mapping used when emitting log lines.
    return ock::mmc::log::SpdLogger::GetInstance().SetLogMinLevel((logLevel + 1) % BUTT_LEVEL);
}

void SPDLOG_CheckAndReopen()
{
    ock::mmc::log::SpdLogger::GetInstance().CheckAndReopen();
}

void SPDLOG_AuditCheckAndReopen()
{
    ock::mmc::log::SpdLogger::GetAuditInstance().CheckAndReopen();
}
} // namespace mmc
} // namespace ock
