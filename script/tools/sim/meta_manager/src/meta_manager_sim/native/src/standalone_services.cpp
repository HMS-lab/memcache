/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
  Licensed under Mulan PSL v2. See the repository LICENSE file. */

#include "standalone_services.h"

#include <atomic>

#include "kv_event/mmc_kv_event_runtime.h"
#include "mmc_meta_net_server.h"

namespace ock::mmc {
namespace {

// Note: The worker owns one manager and removal jobs can run on different threads
std::atomic<uint64_t> completedRemovals{0};

} // namespace

uint64_t CompletedRemovalCount() noexcept
{
    return completedRemovals.load();
}

// KV event runtime without publishing

struct MmcKvEventRuntime::Impl {};

MmcKvEventRuntime::MmcKvEventRuntime() = default;
MmcKvEventRuntime::~MmcKvEventRuntime() = default;

void MmcKvEventRuntime::Start(const kv_event::KvEventConfig &, bool, std::function<std::string(uint32_t)>) {}

void MmcKvEventRuntime::Shutdown() {}

void MmcKvEventRuntime::PublishCleared(uint32_t) {}

void MmcKvEventRuntime::SetPublishActive(bool) {}

void MmcKvEventRuntime::OnMetaStored(const std::string &, uint32_t, uint16_t) {}

void MmcKvEventRuntime::OnMetaRemoved(const std::string &, uint32_t, uint16_t)
{
    ++completedRemovals;
}

void MmcKvEventRuntime::OnMetaCleared(uint32_t, uint16_t) {}

bool MmcKvEventRuntime::Enabled() const
{
    return false;
}

kv_event::KvEventStats MmcKvEventRuntime::GetStats() const
{
    return {};
}

// Note: The standalone manager has no attached network server
bool MetaNetServer::IsSameNode(uint32_t, uint32_t) const
{
    return false;
}

} // namespace ock::mmc
