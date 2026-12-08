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

#include "gtest/gtest.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

#include <mockcpp/mockcpp.hpp>

#include "mmc_configuration.h"
#include "common/mmc_functions.h"
#include "common/mmc_ip_validator.h"

using namespace testing;
using namespace std;
using namespace ock::mmc;

namespace {
constexpr const char *LOCAL_META_URL = "tcp://localhost:5000";
constexpr const char *LOCAL_CFG_URL = "tcp://localhost:6000";
constexpr const char *LOCAL_HCOM_URL = "tcp://localhost:7000";
constexpr const char *INVALID_META_URL = "tcp://not-exist-domain-for-mmc-test.invalid:5000";
constexpr const char *INVALID_CFG_URL = "tcp://not-exist-domain-for-mmc-test.invalid:6000";
constexpr const char *INVALID_HCOM_URL = "tcp://not-exist-domain-for-mmc-test.invalid:7000";

local_config CreateLocalConfigForUrlResolveTest()
{
    local_config config{};
    SafeCopy(LOCAL_META_URL, config.meta_service_url, sizeof(config.meta_service_url));
    SafeCopy(LOCAL_CFG_URL, config.config_store_url, sizeof(config.config_store_url));
    SafeCopy("info", config.log_level, sizeof(config.log_level));
    config.world_size = 1UL;
    SafeCopy("host_rdma", config.protocol, sizeof(config.protocol));
    SafeCopy(LOCAL_HCOM_URL, config.hcom_url, sizeof(config.hcom_url));
    SafeCopy("1GB", config.dram_size, sizeof(config.dram_size));
    SafeCopy("0", config.hbm_size, sizeof(config.hbm_size));
    SafeCopy("64GB", config.max_dram_size, sizeof(config.max_dram_size));
    SafeCopy("0", config.max_hbm_size, sizeof(config.max_hbm_size));
    config.client_retry_milliseconds = 0;
    config.client_timeout_seconds = 60UL;
    config.read_thread_pool_size = 4UL;
    config.write_thread_pool_size = 4UL;
    config.aggregate_io = false;
    config.aggregate_num = 1UL;
    config.tls_enable = false;
    config.config_store_tls_enable = false;
    config.hcom_tls_enable = false;
    return config;
}

void ExpectResolvedUrl(const std::string &url, const std::string &scheme, uint16_t expectedPort)
{
    ASSERT_FALSE(url.empty());
    ASSERT_TRUE(url.rfind(scheme, 0) == 0);

    UrlParser parser;
    ASSERT_TRUE(parser.Initialize(url));
    EXPECT_EQ(parser.GetPort(), expectedPort);
    EXPECT_FALSE(parser.GetIp().empty());
}

std::string WriteTempConfigFile()
{
    char fileNameTemplate[] = "/tmp/mmc_config_test_url_resolve_XXXXXX";
    int fd = mkstemp(fileNameTemplate);
    if (fd == -1) {
        return {};
    }
    close(fd);

    const std::string filePath = std::string(fileNameTemplate) + ".conf";
    std::ofstream ofs(filePath, std::ios::trunc);
    if (!ofs.is_open()) {
        return {};
    }
    ofs << "ock.mmc.meta_service_url=tcp://localhost:5000\n";
    ofs << "ock.mmc.meta_service.config_store_url=tcp://localhost:6000\n";
    ofs << "ock.mmc.local_service.config_store_url=tcp://localhost:6000\n";
    ofs << "ock.mmc.local_service.hcom_url=tcp://localhost:7000\n";
    ofs << "ock.mmc.local_service.protocol=host_rdma\n";
    ofs << "ock.mmc.local_service.dram.size=1GB\n";
    ofs.close();

    // 删除 mkstemp 创建的临时文件
    std::remove(fileNameTemplate);

    return filePath;
}

constexpr const char *META_STORE_URL = "tcp://127.0.0.1:6100";
constexpr const char *LOCAL_STORE_URL = "tcp://127.0.0.1:6200";
constexpr const char *SETUP_STORE_URL = "tcp://localhost:7200";
constexpr uint16_t META_STORE_PORT = 6100;
constexpr uint16_t LOCAL_STORE_PORT = 6200;
constexpr uint16_t SETUP_STORE_PORT = 7200;

std::string CreateTempConfigPath()
{
    char fileNameTemplate[] = "/tmp/mmc_config_test_normalize_XXXXXX";
    int fd = mkstemp(fileNameTemplate);
    if (fd == -1) {
        return {};
    }
    close(fd);

    const std::string filePath = std::string(fileNameTemplate) + ".conf";
    std::remove(fileNameTemplate);
    return filePath;
}

bool WriteConfigFile(const std::string &filePath, const std::string &content)
{
    std::ofstream ofs(filePath, std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    ofs << content;
    ofs.close();
    return true;
}

// Generates a minimum loadable configuration:storeUrlLines for aggregating meta/ local two config_store_url keys
std::string BuildMinimalConfig(const std::string &storeUrlLines)
{
    std::string content = "ock.mmc.meta_service_url=tcp://127.0.0.1:5000\n";
    content += storeUrlLines;
    content += "ock.mmc.local_service.protocol=host_rdma\n";
    content += "ock.mmc.local_service.dram.size=1GB\n";
    return content;
}
} // namespace

class TestMmcConfigurationUrlResolve : public testing::Test {
public:
    void SetUp() override {}
    void TearDown() override
    {
        GlobalMockObject::reset();
    }
};

TEST_F(TestMmcConfigurationUrlResolve, ResolveUrlField_Success)
{
    const std::string resolvedUrl = Configuration::ResolveUrlField(LOCAL_META_URL);
    ASSERT_FALSE(resolvedUrl.empty());

    EXPECT_TRUE(resolvedUrl.rfind("tcp://", 0) == 0);
    EXPECT_NE(resolvedUrl, LOCAL_META_URL);

    UrlParser parser;
    ASSERT_TRUE(parser.Initialize(resolvedUrl));
    EXPECT_EQ(parser.GetPort(), 5000U);
    EXPECT_FALSE(parser.GetIp().empty());
}

TEST_F(TestMmcConfigurationUrlResolve, ResolveUrlField_EmptyUrl_ReturnsEmpty)
{
    const std::string resolvedUrl = Configuration::ResolveUrlField("");
    EXPECT_TRUE(resolvedUrl.empty());
}

TEST_F(TestMmcConfigurationUrlResolve, ResolveUrlField_InvalidDomain_KeepsOriginalValue)
{
    MOCKER(getaddrinfo).stubs().will(returnValue(EAI_NONAME));
    const std::string resolvedUrl = Configuration::ResolveUrlField(INVALID_META_URL);
    EXPECT_EQ(resolvedUrl, INVALID_META_URL);
}

TEST_F(TestMmcConfigurationUrlResolve, Setup_ResolvesConfiguredUrls)
{
    ClientConfig clientConfig;
    auto config = CreateLocalConfigForUrlResolveTest();

    const bool ret = clientConfig.Setup(&config);
    ASSERT_TRUE(ret);

    const std::string metaUrl = clientConfig.GetString(ConfConstant::OCK_MMC_META_SERVICE_URL);
    const std::string configStoreUrl = clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT);
    const std::string hcomUrl = clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_HCOM_URL);

    // meta_service_url is preserved as the original domain to support DNS-based
    // failover; other local URLs are still resolved to IP at setup time.
    EXPECT_EQ(metaUrl, std::string(LOCAL_META_URL));
    ExpectResolvedUrl(configStoreUrl, "tcp://", 6000U);
    ExpectResolvedUrl(hcomUrl, "tcp://", 7000U);
}

TEST_F(TestMmcConfigurationUrlResolve, Setup_InvalidUrlKeepsOriginalValue)
{
    ClientConfig clientConfig;
    auto config = CreateLocalConfigForUrlResolveTest();
    SafeCopy(INVALID_META_URL, config.meta_service_url, sizeof(config.meta_service_url));
    SafeCopy(INVALID_CFG_URL, config.config_store_url, sizeof(config.config_store_url));
    SafeCopy(INVALID_HCOM_URL, config.hcom_url, sizeof(config.hcom_url));

    MOCKER(getaddrinfo).stubs().will(returnValue(EAI_NONAME));
    const bool ret = clientConfig.Setup(&config);
    ASSERT_TRUE(ret);

    EXPECT_EQ(clientConfig.GetString(ConfConstant::OCK_MMC_META_SERVICE_URL), std::string(INVALID_META_URL));
    EXPECT_EQ(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT), std::string(INVALID_CFG_URL));
    EXPECT_EQ(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_HCOM_URL), std::string(INVALID_HCOM_URL));
}

TEST_F(TestMmcConfigurationUrlResolve, Setup_LoadFromFile_ResolvesConfiguredUrls)
{
    ClientConfig clientConfig;
    local_config config{};
    const std::string filePath = WriteTempConfigFile();
    if (filePath.empty()) {
        GTEST_SKIP() << "Failed to create temp config file";
    }
    SafeCopy(filePath, config.config_path, sizeof(config.config_path));

    const bool ret = clientConfig.Setup(&config);
    ASSERT_TRUE(ret);

    // meta_service_url is preserved (domain) for DNS failover; the rest are resolved.
    EXPECT_EQ(clientConfig.GetString(ConfConstant::OCK_MMC_META_SERVICE_URL), std::string(LOCAL_META_URL));
    ExpectResolvedUrl(clientConfig.GetString(ConfConstant::OCK_MMC_META_SERVICE_CONFIG_STORE_URL), "tcp://", 6000U);
    ExpectResolvedUrl(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT), "tcp://", 6000U);
    ExpectResolvedUrl(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_HCOM_URL), "tcp://", 7000U);

    std::remove(filePath.c_str());
}

// scene: The configuration file only writes ock.mmc.meta_service.config_store_url and does not write config_store_url for local_service.
// Expected: the address used by LocalService inherits the value of the meta key, and bmIpPortDomain retains the original value of the meta key.
TEST_F(TestMmcConfigurationUrlResolve, LoadFromFile_OnlyMetaStoreUrl_LocalInheritsMetaValue)
{
    const std::string filePath = CreateTempConfigPath();
    ASSERT_FALSE(filePath.empty()) << "Failed to create temp config file";
    const std::string storeUrlLines = std::string("ock.mmc.meta_service.config_store_url=") + META_STORE_URL + "\n";
    ASSERT_TRUE(WriteConfigFile(filePath, BuildMinimalConfig(storeUrlLines)));

    ClientConfig clientConfig;
    ASSERT_TRUE(clientConfig.LoadFromFile(filePath)) << "failed to load " << filePath;

    EXPECT_EQ(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT_DOMAIN),
              std::string(META_STORE_URL));
    mmc_local_service_config_t serviceConfig{};
    clientConfig.GetLocalServiceConfig(serviceConfig);
    ExpectResolvedUrl(serviceConfig.bmIpPort, "tcp://", META_STORE_PORT);

    std::remove(filePath.c_str());
}

// scene: The profile contains both the meta key and the local key, and the values of both are not consistent.
// Expected: The LocalService address and the bmIpPortDomain take the value of the meta key, as measured by the meta key.
TEST_F(TestMmcConfigurationUrlResolve, LoadFromFile_BothStoreUrlKeysDiffer_UsesMetaValue)
{
    const std::string filePath = CreateTempConfigPath();
    ASSERT_FALSE(filePath.empty()) << "Failed to create temp config file";
    std::string storeUrlLines = std::string("ock.mmc.meta_service.config_store_url=") + META_STORE_URL + "\n";
    storeUrlLines += std::string("ock.mmc.local_service.config_store_url=") + LOCAL_STORE_URL + "\n";
    ASSERT_TRUE(WriteConfigFile(filePath, BuildMinimalConfig(storeUrlLines)));

    ClientConfig clientConfig;
    ASSERT_TRUE(clientConfig.LoadFromFile(filePath)) << "failed to load " << filePath;

    EXPECT_EQ(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT_DOMAIN),
              std::string(META_STORE_URL));
    mmc_local_service_config_t serviceConfig{};
    clientConfig.GetLocalServiceConfig(serviceConfig);
    ExpectResolvedUrl(serviceConfig.bmIpPort, "tcp://", META_STORE_PORT);

    std::remove(filePath.c_str());
}

// scene: The configuration file will only write local_service.config_store_url (old template inventory configuration) and will not write meta keys.
// Expected: the original value of the local key is retained and is not covered by the default value of the meta key.
TEST_F(TestMmcConfigurationUrlResolve, LoadFromFile_OnlyLocalStoreUrl_KeepsConfiguredValue)
{
    const std::string filePath = CreateTempConfigPath();
    ASSERT_FALSE(filePath.empty()) << "Failed to create temp config file";
    const std::string storeUrlLines = std::string("ock.mmc.local_service.config_store_url=") + LOCAL_STORE_URL + "\n";
    ASSERT_TRUE(WriteConfigFile(filePath, BuildMinimalConfig(storeUrlLines)));

    ClientConfig clientConfig;
    ASSERT_TRUE(clientConfig.LoadFromFile(filePath)) << "failed to load " << filePath;

    EXPECT_EQ(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT_DOMAIN),
              std::string(LOCAL_STORE_URL));
    mmc_local_service_config_t serviceConfig{};
    clientConfig.GetLocalServiceConfig(serviceConfig);
    ExpectResolvedUrl(serviceConfig.bmIpPort, "tcp://", LOCAL_STORE_PORT);

    std::remove(filePath.c_str());
}

// Scenario: The C/Python Setup path only sets the default value for local_config.config_store_url, meta.
// Expected: To follow the address provided by local_config and not be covered by the meta-key default.
TEST_F(TestMmcConfigurationUrlResolve, Setup_OnlyLocalConfigStoreUrl_KeepsConfiguredValue)
{
    ClientConfig clientConfig;
    auto config = CreateLocalConfigForUrlResolveTest();
    SafeCopy(SETUP_STORE_URL, config.config_store_url, sizeof(config.config_store_url));

    ASSERT_TRUE(clientConfig.Setup(&config));

    EXPECT_EQ(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT_DOMAIN),
              std::string(SETUP_STORE_URL));
    ExpectResolvedUrl(clientConfig.GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT), "tcp://",
                      SETUP_STORE_PORT);
}

TEST_F(TestMmcConfigurationUrlResolve, LoadFromFile_ReloadsLogLevel)
{
    char fileNameTemplate[] = "/tmp/mmc_config_test_log_level_reload_XXXXXX";
    int fd = mkstemp(fileNameTemplate);
    if (fd == -1) {
        GTEST_SKIP() << "Failed to create temp config file";
    }
    close(fd);
    const std::string filePath = std::string(fileNameTemplate) + ".conf";
    std::remove(fileNameTemplate);

    auto writeConfig = [&filePath](const std::string &logLevel) {
        std::ofstream ofs(filePath, std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << "ock.mmc.meta_service_url=tcp://127.0.0.1:5000\n";
        ofs << "ock.mmc.local_service.config_store_url=tcp://127.0.0.1:6000\n";
        ofs << "ock.mmc.local_service.protocol=host_rdma\n";
        ofs << "ock.mmc.local_service.dram.size=1GB\n";
        ofs << "ock.mmc.log_level=" << logLevel << "\n";
        ofs.close();
        return true;
    };

    ASSERT_TRUE(writeConfig("info"));
    ClientConfig clientConfig1;
    ASSERT_TRUE(clientConfig1.LoadFromFile(filePath)) << "failed to load " << filePath;
    mmc_local_service_config_t serviceConfig1{};
    clientConfig1.GetLocalServiceConfig(serviceConfig1);
    EXPECT_EQ(serviceConfig1.logLevel, INFO_LEVEL);

    ASSERT_TRUE(writeConfig("warn"));
    ClientConfig clientConfig2;
    ASSERT_TRUE(clientConfig2.LoadFromFile(filePath)) << "failed to reload " << filePath;
    mmc_local_service_config_t serviceConfig2{};
    clientConfig2.GetLocalServiceConfig(serviceConfig2);
    EXPECT_EQ(serviceConfig2.logLevel, WARN_LEVEL);

    std::remove(filePath.c_str());
}
