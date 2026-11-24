/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 */
#include <map>

#include <gtest/gtest.h>

#include "mmc_net_engine.h"

#define private public
#include "mmc_meta_net_server.h"
#undef private

#include "mmc_meta_service.h"

using namespace ock::mmc;

namespace {
class PeerAddressNetEngine final : public NetEngine {
public:
    Result Start(const NetEngineOptions &) override
    {
        return MMC_OK;
    }

    void Stop() override {}

    Result ConnectToPeer(uint32_t, const std::string &, uint16_t, NetLinkPtr &, bool, bool) override
    {
        return MMC_ERROR;
    }

    Result Call(uint32_t, int16_t, const char *, uint32_t, char **, uint32_t &, int32_t) override
    {
        return MMC_ERROR;
    }

    Result Send(uint32_t, const char *, uint32_t, int32_t) override
    {
        return MMC_ERROR;
    }

    Result GetPeerIpPort(uint32_t rank, std::string &endpoint) override
    {
        const auto it = addresses.find(rank);
        if (it == addresses.end()) {
            return MMC_LINK_NOT_FOUND;
        }
        endpoint = it->second;
        return MMC_OK;
    }

    std::map<uint32_t, std::string> addresses;
};
} // namespace

TEST(NdsNodeIdentityTest, ComparesPeerIpWithoutPort)
{
    constexpr uint32_t firstRank = 1;
    constexpr uint32_t secondRank = 2;
    MetaNetServer server(nullptr);
    auto engine = MmcMakeRef<PeerAddressNetEngine>();
    server.engine_ = engine.Get();
    EXPECT_TRUE(server.IsSameNode(firstRank, firstRank));
    EXPECT_FALSE(server.IsSameNode(firstRank, secondRank));

    engine->addresses[firstRank] = "192.0.2.1:12345";
    engine->addresses[secondRank] = "192.0.2.2:12345";
    EXPECT_FALSE(server.IsSameNode(firstRank, secondRank));
    engine->addresses[secondRank] = "192.0.2.1:12346";
    EXPECT_TRUE(server.IsSameNode(firstRank, secondRank));

    engine->addresses[firstRank] = "[2001:db8::1]:12345";
    engine->addresses[secondRank] = "[2001:db8::1]:12346";
    EXPECT_TRUE(server.IsSameNode(firstRank, secondRank));
    engine->addresses[secondRank] = ":12345";
    EXPECT_FALSE(server.IsSameNode(firstRank, secondRank));
}
