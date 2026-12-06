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
#include "mmc_blob_state.h"
#include "mmc_mem_blob.h"

namespace ock {
namespace mmc {
/**
* @brief tuple struct of transition table of state machine
*/
struct StateTransitionItem {
    BlobState curState;
    Result retCode;
    BlobState nextState;
    BlobLeaseFunction function;
};

Result LeaseAdd(MmcMetaLeaseManager &leaseMgr, uint32_t rankId, uint32_t requestId)
{
    return leaseMgr.Add(rankId, requestId, leaseMgr.DefaultTtlMs());
}

Result LeaseRemove(MmcMetaLeaseManager &leaseMgr, uint32_t rankId, uint32_t requestId)
{
    return leaseMgr.Remove(rankId, requestId);
}

Result LeaseWait(MmcMetaLeaseManager &leaseMgr, uint32_t rankId, uint32_t requestId)
{
    if (leaseMgr.UseCount() == 0) {
        return MMC_OK;
    }
    return leaseMgr.Wait();
}

Result LeaseExtend(MmcMetaLeaseManager &leaseMgr, uint32_t rankId, uint32_t requestId)
{
    return leaseMgr.Extend(leaseMgr.DefaultTtlMs());
}

StateTransTable BlobStateMachine::GetGlobalTransTable()
{
    StateTransTable table;
    /**
     * @brief State transition table of mem object meta in meta service
    */
    StateTransitionItem g_metaStateTransItemTable[]{
        {ALLOCATED, MMC_ALLOCATED_OK, ALLOCATED, LeaseAdd}, // prepare write，add <client, reqid> --> lease
        {ALLOCATED, MMC_WRITE_OK, READABLE, LeaseRemove},   // write ok,    remove <client, reqid> --> lease
        {ALLOCATED, MMC_WRITE_FAIL, REMOVING, LeaseRemove}, // write fail,  remove <client, reqid> --> lease

        {ALLOCATED, MMC_REMOVE_START, REMOVING, LeaseWait}, // remove blob, wait write lease timeout or no lease

        // layerwise 会重复来申请一个还没有写完的key，需要返回blob，触发加租约
        {ALLOCATED, MMC_REPEAT_ALLOC, ALLOCATED, LeaseAdd},
        // layerwise 会重复来申请一个已经写完的key，需要返回blob，触发加租约
        {READABLE, MMC_REPEAT_ALLOC, READABLE, LeaseAdd},
        // layerwise 会同一个进程并发写，写完可能已经是readable，需要释放租约
        {READABLE, MMC_WRITE_OK, READABLE, LeaseRemove},
        {READABLE, MMC_WRITE_FAIL, READABLE, LeaseRemove},

        {READABLE, MMC_READ_START, READABLE, LeaseAdd},     // prepare read，add <client, reqid> --> lease
        {READABLE, MMC_READ_FINISH, READABLE, LeaseRemove}, // read finish, remove <client, reqid> --> lease
        {READABLE, MMC_REMOVE_START, REMOVING, LeaseWait},  // remove blob, wait all lease timeout or no lease

        // WRITE_FAIL already moved an ALLOCATED blob to REMOVING and released the writer's lease. Finalization still
        // issues REMOVE_START before returning the address to the allocator, so make that cleanup step idempotent.
        {REMOVING, MMC_REMOVE_START, REMOVING, nullptr},
    };
    for (size_t i = 0; i < sizeof(g_metaStateTransItemTable) / sizeof(StateTransitionItem); i++) {
        BlobStateAction action(g_metaStateTransItemTable[i].nextState, g_metaStateTransItemTable[i].function);
        table[g_metaStateTransItemTable[i].curState][g_metaStateTransItemTable[i].retCode] = action;
    }
    return table;
}

} // namespace mmc
} // namespace ock
