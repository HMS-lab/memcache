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

#ifndef MF_HYBRID_MMC_META_BACKUP_MGR_H
#define MF_HYBRID_MMC_META_BACKUP_MGR_H

#include <map>
#include "mmc_ref.h"
#include "mmc_types.h"
#include "mmc_blob_common.h"

namespace ock {
namespace mmc {

struct MMCMetaBackUpConf : public MmcReferable {};
using MMCMetaBackUpConfPtr = MmcRef<MMCMetaBackUpConf>;

class MMCMetaBackUpMgr : public MmcReferable {
public:
    virtual Result Start(MMCMetaBackUpConfPtr &confPtr) = 0;

    virtual void Stop() = 0;

    virtual Result Add(const std::string &key, MmcMemBlobDesc &blobDesc, uint32_t op) = 0;

    virtual Result Remove(const std::string &key, MmcMemBlobDesc &blobDesc) = 0;

    virtual bool DrainRank(uint32_t rank) = 0;

    virtual void ActivateRank(uint32_t rank) = 0;

    virtual Result Load(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList) = 0;

    // 批量标记 draining 并清空待发送队列，不等待在途备份完成（O(ranks)，无阻塞等待）。
    // 降备整库重置专用：状态随后整体作废，等待在途完成没有意义，标记即可挡住新备份入队。
    // 声明为纯虚：强制各实现自行给出非阻塞语义。基类不提供默认实现——逐 rank
    // DrainRank 会阻塞等待在途备份，与本接口"无阻塞等待"的契约矛盾。
    virtual void MarkRanksDraining(const std::vector<uint32_t> &ranks) = 0;
};
using MMCMetaBackUpMgrPtr = MmcRef<MMCMetaBackUpMgr>;
} // namespace mmc
} // namespace ock
#endif // MF_HYBRID_MMC_META_BACKUP_MGR_H
