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
#include "mmc_service.h"
#include "mmc_common_includes.h"
#include "mmc_client_default.h"
#include "mmc_meta_service.h"
#include "spdlogger4c.h"
#include "mmc_ptracer.h"
#include "mmc_local_service_default.h"

using namespace ock::mmc;

MMC_API mmc_meta_service_t mmcs_meta_service_start(mmc_meta_service_config_t *config)
{
    MMC_VALIDATE_RETURN(config != nullptr, "invalid param, config is nullptr", nullptr);
    auto *serviceDefault = new (std::nothrow) MmcMetaService("meta_service");
    if (serviceDefault == nullptr) {
        MMC_LOG_AND_SET_LAST_ERROR("create or start meta service failed");
        return nullptr;
    }
    const bool initDiagnostics = config->logPath[0] != '\0';
    if (initDiagnostics && InitMetaLogger(*config) != MMC_OK) {
        MMC_LOG_AND_SET_LAST_ERROR("Failed to initialize MetaService logging");
        delete serviceDefault;
        return nullptr;
    }
    if (serviceDefault->Start(*config) == MMC_OK) {
        return serviceDefault;
    }
    if (initDiagnostics) {
        ptracer_uninit();
    }
    delete serviceDefault;
    MMC_LOG_AND_SET_LAST_ERROR("create or start meta service failed");
    return nullptr;
}

MMC_API void mmcs_meta_service_stop(mmc_meta_service_t handle)
{
    MMC_VALIDATE_RETURN_VOID(handle != nullptr, "invalid param, handle is nullptr");
    auto *service = static_cast<MmcMetaService *>(handle);
    service->Stop();
    if (service->Options().logPath[0] != '\0') {
        ptracer_uninit();
    }
}

MMC_API mmc_local_service_t mmcs_local_service_start(mmc_local_service_config_t *config)
{
    MMC_VALIDATE_RETURN(config != nullptr, "invalid param, config is nullptr", nullptr);
    auto *serviceDefault = new (std::nothrow) MmcLocalServiceDefault("local_service");
    if (serviceDefault == nullptr) {
        MMC_LOG_AND_SET_LAST_ERROR("create or start local service failed");
        return nullptr;
    }
    if (serviceDefault->Start(*config) == MMC_OK) {
        return serviceDefault;
    }
    delete serviceDefault;
    MMC_LOG_AND_SET_LAST_ERROR("create or start local service failed");
    CloseLocalLogger();
    return nullptr;
}

MMC_API void mmcs_local_service_stop(mmc_local_service_t handle)
{
    MMC_VALIDATE_RETURN_VOID(handle != nullptr, "invalid param, handle is nullptr");
    auto *service = static_cast<MmcLocalServiceDefault *>(handle);
    service->Stop();
    delete service;
    if (MmcClientDefault::GetInstance() == nullptr) {
        CloseLocalLogger();
    }
}
