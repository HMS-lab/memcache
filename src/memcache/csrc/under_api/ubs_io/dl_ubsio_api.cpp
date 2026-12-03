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
#include <dlfcn.h>
#include <cstdint>
#include <string>
#include "mmc_logger.h"
#include "dl_ubsio_api.h"

namespace ock {
namespace mmc {
bool DlUbsioApi::gLoaded = false;
std::mutex DlUbsioApi::gMutex;
void *DlUbsioApi::ubsioHandle = nullptr;
const std::string DlUbsioApi::gUbsioLibName = "libubsio_kvc.so.1";

ubsioClientInitFunc DlUbsioApi::pUbsioClientInit = nullptr;
ubsioPutFunc DlUbsioApi::pUbsioPut = nullptr;
ubsioGetFunc DlUbsioApi::pUbsioGet = nullptr;
ubsioExistFunc DlUbsioApi::pUbsioExist = nullptr;
ubsioDeleteFunc DlUbsioApi::pUbsioDelete = nullptr;
ubsioGetLengthFunc DlUbsioApi::pUbsioGetLength = nullptr;
ubsioBatchPutFunc DlUbsioApi::pUbsioBatchPut = nullptr;
ubsioBatchGetFunc DlUbsioApi::pUbsioBatchGet = nullptr;
ubsioBatchGetWithHbmFunc DlUbsioApi::pUbsioBatchGetWithHBM = nullptr;
ubsioBatchExistFunc DlUbsioApi::pUbsioBatchExist = nullptr;
ubsioBatchDeleteFunc DlUbsioApi::pUbsioBatchDelete = nullptr;
ubsioBatchGetLengthFunc DlUbsioApi::pUbsioBatchGetLength = nullptr;
ubsioBatchStatFunc DlUbsioApi::pUbsioBatchStat = nullptr;
ubsioBatchFreeAddressFunc DlUbsioApi::pUbsioBatchFreeAddress = nullptr;
ubsioRegisterMetaEventCallbackFunc DlUbsioApi::pUbsioRegisterMetaEventCallback = nullptr;
ubsioKvCacheExitFunc DlUbsioApi::pUbsioKvCacheExit = nullptr;
ubsioGetResourceInfoFunc DlUbsioApi::pUbsioGetResourceInfo = nullptr;
ubsioGetInitInfoFunc DlUbsioApi::pUbsioGetInitInfo = nullptr;
ubsioScanKeyFunc DlUbsioApi::pUbsioKvCacheScanKey = nullptr;
ubsioFreeScanKeyResultFunc DlUbsioApi::pUbsioKvCacheFreeScanKeyResult = nullptr;
ubsioRegisterMemFunc DlUbsioApi::pUbsioRegisterMem = nullptr;
ubsioUnregisterMemFunc DlUbsioApi::pUbsioUnregisterMem = nullptr;

Result DlUbsioApi::UbsioClientInit(int32_t deviceId, const std::string &confPath)
{
    if (pUbsioClientInit == nullptr) {
        return MMC_NOT_INITIALIZED;
    }
    if (!confPath.empty()) {
        constexpr int overwrite = 1;
        if (setenv("UBSIO_CONFIG_PATH", confPath.c_str(), overwrite) != 0) {
            MMC_LOG_ERROR("Failed to set UBSIO_CONFIG_PATH=" << confPath);
            return MMC_ERROR;
        }
    }
    return pUbsioClientInit(deviceId);
}

Result DlUbsioApi::LoadLibrary()
{
    std::lock_guard<std::mutex> guard(gMutex);
    if (gLoaded) {
        return MMC_OK;
    }

    /* dlopen library */
    auto *handle = dlopen(gUbsioLibName.c_str(), RTLD_LAZY | RTLD_GLOBAL);
    if (handle == nullptr) {
        MMC_LOG_ERROR("Failed to open library [" << gUbsioLibName << "], error: " << dlerror());
        return MMC_ERROR;
    }

    /* load sym */
    DL_LOAD_SYM(pUbsioClientInit, ubsioClientInitFunc, handle, "UbsioKvCacheInit");
    DL_LOAD_SYM(pUbsioPut, ubsioPutFunc, handle, "UbsioKvCachePut");
    DL_LOAD_SYM(pUbsioGet, ubsioGetFunc, handle, "UbsioKvCacheGet");
    DL_LOAD_SYM(pUbsioExist, ubsioExistFunc, handle, "UbsioKvCacheExist");
    DL_LOAD_SYM(pUbsioDelete, ubsioDeleteFunc, handle, "UbsioKvCacheDelete");
    DL_LOAD_SYM(pUbsioGetLength, ubsioGetLengthFunc, handle, "UbsioKvCacheGetLength");
    DL_LOAD_SYM(pUbsioBatchPut, ubsioBatchPutFunc, handle, "UbsioKvCacheBatchPut");
    DL_LOAD_SYM(pUbsioBatchGet, ubsioBatchGetFunc, handle, "UbsioKvCacheBatchGet");
    DL_LOAD_SYM(pUbsioBatchGetWithHBM, ubsioBatchGetWithHbmFunc, handle, "UbsioKvCacheBatchGetDirect");
    DL_LOAD_SYM(pUbsioBatchExist, ubsioBatchExistFunc, handle, "UbsioKvCacheBatchExist");
    DL_LOAD_SYM(pUbsioBatchDelete, ubsioBatchDeleteFunc, handle, "UbsioKvCacheBatchDelete");
    DL_LOAD_SYM(pUbsioBatchGetLength, ubsioBatchGetLengthFunc, handle, "UbsioKvCacheBatchGetLength");
    DL_LOAD_SYM(pUbsioBatchStat, ubsioBatchStatFunc, handle, "UbsioKvCacheBatchStat");
    DL_LOAD_SYM(pUbsioBatchFreeAddress, ubsioBatchFreeAddressFunc, handle, "UbsioKvCacheBatchFree");
    DL_LOAD_SYM(pUbsioRegisterMetaEventCallback, ubsioRegisterMetaEventCallbackFunc, handle,
                "UbsioKvCacheRegisterMetaEventCallback");
    DL_LOAD_SYM(pUbsioKvCacheExit, ubsioKvCacheExitFunc, handle, "UbsioKvCacheExit");
    DL_LOAD_SYM(pUbsioGetResourceInfo, ubsioGetResourceInfoFunc, handle, "UbsioGetResourceInfo");
    DL_LOAD_SYM(pUbsioKvCacheScanKey, ubsioScanKeyFunc, handle, "UbsioKvCacheScanKey");
    DL_LOAD_SYM(pUbsioKvCacheFreeScanKeyResult, ubsioFreeScanKeyResultFunc, handle, "UbsioKvCacheFreeScanKeyResult");
    DL_LOAD_SYM(pUbsioRegisterMem, ubsioRegisterMemFunc, handle, "UbsioKvCacheRegisterMem");
    DL_LOAD_SYM(pUbsioUnregisterMem, ubsioUnregisterMemFunc, handle, "UbsioKvCacheUnregisterMem");
    DL_LOAD_SYM(pUbsioGetInitInfo, ubsioGetInitInfoFunc, handle, "UbsioGetInitInfo");

    ubsioHandle = handle;
    gLoaded = true;
    return MMC_OK;
}

void DlUbsioApi::CleanupLibrary()
{
    std::lock_guard<std::mutex> guard(gMutex);
    if (!gLoaded) {
        return;
    }

    pUbsioClientInit = nullptr;
    pUbsioGetInitInfo = nullptr;
    pUbsioPut = nullptr;
    pUbsioGet = nullptr;
    pUbsioExist = nullptr;
    pUbsioDelete = nullptr;
    pUbsioGetLength = nullptr;
    pUbsioBatchPut = nullptr;
    pUbsioBatchGet = nullptr;
    pUbsioBatchGetWithHBM = nullptr;
    pUbsioBatchExist = nullptr;
    pUbsioBatchDelete = nullptr;
    pUbsioBatchGetLength = nullptr;
    pUbsioBatchStat = nullptr;
    pUbsioBatchFreeAddress = nullptr;
    pUbsioRegisterMetaEventCallback = nullptr;
    pUbsioGetResourceInfo = nullptr;
    pUbsioKvCacheScanKey = nullptr;
    pUbsioKvCacheFreeScanKeyResult = nullptr;
    pUbsioRegisterMem = nullptr;
    pUbsioUnregisterMem = nullptr;

    if (pUbsioKvCacheExit != nullptr) {
        pUbsioKvCacheExit();
        pUbsioKvCacheExit = nullptr;
    }
    if (ubsioHandle != nullptr) {
        dlclose(ubsioHandle);
        ubsioHandle = nullptr;
    }
    gLoaded = false;
}
} // namespace mmc
} // namespace ock
