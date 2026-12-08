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

#pragma once

#include <algorithm>
#include <map>
#include <utility>
#include <vector>
#include <cctype>
#include <cstdint>

#include "mmc_lock.h"
#include "mmc_ref.h"
#include "mmc_config_validator.h"
#include "mmc_config_convertor.h"
#include "mmc_config_const.h"
#include "mmc_def.h"
#include "mmc_logger.h"
#include "mmc_types.h"
#include "mmc_last_error.h"
#include "common/mmc_smem_bm_helper.h"
#include "smem_bm_def.h"

#ifndef SMEM_BM_FLAG_DRAM_BEST_EFFORT
#define SMEM_BM_FLAG_DRAM_BEST_EFFORT (1U << 10)
#endif

#include "mmc.h"
#include "common/mmc_functions.h"
#include "common/mmc_ip_validator.h"

namespace ock {
namespace mmc {
constexpr uint32_t CONF_MUST = 1;
constexpr uint32_t CONF_SENSITIVE = (1U << 1);
constexpr uint64_t DRAM_SIZE_ALIGNMENT = 2097152; // 2MB
constexpr uint64_t HBM_SIZE_ALIGNMENT = 2097152;  // 2MB

const std::string BOOL_ENUM_STR = "false||true";
const std::string LOG_LEVEL_ENUM_STR = "debug||info||warn||error";
const std::string META_LRU_TYPE_ENUM_STR = "lru||sharded_lru";
const std::string LOG_OUTPUT_TARGET_ENUM_STR = "screen||file||both";
constexpr int32_t LOG_OUTPUT_TARGET_SCREEN = 0;
constexpr int32_t LOG_OUTPUT_TARGET_FILE = 1;
constexpr int32_t LOG_OUTPUT_TARGET_BOTH = 2;
const std::string LOCAL_SERVER_PROTOCAL_ENUM_STR =
    "host_rdma||host_urma||host_tcp||device_rdma||device_urma||device_sdma||host_shm";
const std::string LOCAL_SERVER_ROLE_ENUM_STR = "writer||memory";
const std::string LOCAL_DEPLOYMENT_MODE_ENUM_STR = "in_process||standalone";
const std::string ALLOC_STRATEGY_ENUM_STR = "random||arrange||local_first";

// 定义单位与字节的转换关系
enum class MemUnit { B, KB, MB, GB, TB, UNKNOWN };

enum class ConfValueType {
    VINT = 0,
    VFLOAT = 1,
    VSTRING = 2,
    VBOOL = 3,
    VUINT64 = 4,
};

void StringToUpper(std::string &str);

class Configuration;
using ConfigurationPtr = MmcRef<Configuration>;

class Configuration : public MmcReferable {
public:
    Configuration() = default;
    ~Configuration() override;

    // forbid copy operation
    Configuration(const Configuration &) = delete;
    Configuration &operator=(const Configuration &) = delete;

    // forbid move operation
    Configuration(const Configuration &&) = delete;
    Configuration &operator=(const Configuration &&) = delete;

    bool Setup(const local_config *config);
    bool LoadFromFile(const std::string &filePath);

    static uint64_t ParseMemSize(const std::string &memStr);
    static MemUnit ParseMemUnit(const std::string &unit);

    int32_t GetInt(const std::pair<const char *, int32_t> &item);
    float GetFloat(const std::pair<const char *, float> &item);
    std::string GetString(const std::pair<const char *, const char *> &item);
    bool GetBool(const std::pair<const char *, bool> &item);
    uint64_t GetUInt64(const std::pair<const char *, uint64_t> &item);
    uint64_t GetUInt64(const char *key, uint64_t defaultValue);

    void Set(const std::string &key, int32_t value);
    void Set(const std::string &key, float value);
    void Set(const std::string &key, const std::string &value);
    void Set(const std::string &key, bool value);
    void Set(const std::string &key, uint64_t value);

    bool SetWithTypeAutoConvert(const std::string &key, const std::string &value);

    template<typename T>
    bool SetWithTypeAutoConvert(const std::string &key, const T &value);

    void AddIntConf(const std::pair<std::string, int> &pair, const ValidatorPtr &validator = nullptr,
                    uint32_t flag = CONF_MUST);
    void AddStrConf(const std::pair<std::string, std::string> &pair, const ValidatorPtr &validator = nullptr,
                    uint32_t flag = CONF_MUST);
    void AddBoolConf(const std::pair<std::string, bool> &pair, const ValidatorPtr &validator = nullptr,
                     uint32_t flag = CONF_MUST);
    void AddUInt64Conf(const std::pair<std::string, uint64_t> &pair, const ValidatorPtr &validator = nullptr,
                       uint32_t flag = CONF_MUST);
    void AddConverter(const std::string &key, const ConverterPtr &converter);
    void AddPathConf(const std::pair<std::string, std::string> &pair, const ValidatorPtr &validator = nullptr,
                     uint32_t flag = CONF_MUST);
    // Registers a prefix to a configuration that is not used by this process. MetaService shares a profile with LocalService when integrating deployment.
    // This prefix is used only for heat loading and skipping the peer key to avoid mischaracterizing it as "not heat loading".
    void AddIgnoredConfPrefix(const std::string &prefix);
    std::vector<std::string> ValidateConf();

    // Whether this key was explicitly set (configuration files and Python setup write mAllItems; defaults do not).
    bool IsConfigured(const std::string &key) const
    {
        return mAllItems.find(key) != mAllItems.end();
    }
    void GetAccTlsConfig(mmc_tls_config &tlsConfig);
    void GetHcomTlsConfig(mmc_tls_config &tlsConfig);
    void GetConfigStoreTlsConfig(mmc_tls_config &tlsConfig);
    void GetMetricsTlsConfig(mmc_tls_config &tlsConfig);

    static int ValidateTLSConfig(const mmc_tls_config &tlsConfig);

    const std::string GetBinDir();
    const std::string GetLogPath(const std::string &logPath);
    static int ValidateLogPathConfig(const std::string &logPath);

    bool Initialized() const
    {
        return mInitialized;
    }
    const std::map<std::string, std::string> &GetAllItems() const
    {
        return mAllItems;
    }
    static std::string ResolveUrlField(const std::string &field, const std::string &fieldName = "");

    bool IsSensitiveConf(const std::string &key) const;

    // When you share a profile, the configuration item is registered and verified by both processes; the prefix list is used only for thermal loading process.
    // Skips the keys that belong to the peer component and avoids misstating them as " no heat loading ".
    const std::vector<std::string> &GetIgnoredConfPrefixes() const
    {
        return mIgnoredConfPrefixes;
    }

protected:
    // A single profile contains both MetaService and LocalService configuration items. Both processes register two configurations.
    // So, regardless of which side the wrong key name, type or value is written, it is found at the loading/checking stage; the owner only determines the component's size.
    // To fill in an item to avoid an error in the self-configuration file with the required entry on the opposite side.
    void RegisterCommonConfs();
    void RegisterMetaServiceConfs(bool owner);
    void RegisterLocalServiceConfs(bool owner);

    static uint32_t MustFlag(bool owner)
    {
        return owner ? CONF_MUST : 0U;
    }

    // The prefix of the configuration item, which is fully deciphered by a third-party component (e.g. ubsio), is released when loaded, but not registered or verified.
    void AddExternalConfPrefix(const std::string &prefix);

private:
    bool SetWithStrAutoConvert(const std::string &key, const std::string &value);

    bool IsExternalConf(const std::string &key) const;

    // The default return ring address will be used silently when multi-machine deployment default meta_service_url is deployed to load a successful print alert alert visible configuration
    void WarnIfMetaServiceUrlLoopback();

    void SetValidator(const std::string &key, const ValidatorPtr &validator, uint32_t flag);

    template<class T>
    static void AddValidateError(const ValidatorPtr &validator, std::vector<std::string> &errors, const T &iter)
    {
        if (validator == nullptr) {
            errors.push_back("Failed to validate <" + iter->first + ">, validator is NULL");
            return;
        }
        if (!(validator->Validate(iter->second))) {
            errors.push_back(validator->ErrorMessage());
        }
    }
    void ValidateOneType(const std::string &key, const ValidatorPtr &validator, std::vector<std::string> &errors,
                         ConfValueType &vType);

    void ValidateItem(const std::string &itemKey, std::vector<std::string> &errors);

    void LoadConfigurations();

    void ResolveAllUrlDomains();

    virtual void LoadDefault() {}

    // Reunification hooks before loading completes, URL resolves: used to compress an alias configuration key to a unified source.
    virtual void NormalizeConfs() {}

    // Cannot initialise Evolution's mail component.
    // MetaService is based on meta_service.config_store_url; LocalService/Clint is based on the unified local key.
    virtual std::string GetEffectiveConfigStoreUrl()
    {
        return GetString(ConfConstant::OCK_MMC_META_SERVICE_CONFIG_STORE_URL);
    }

    std::string mConfigPath;

    std::map<std::string, int32_t> mIntItems;
    std::map<std::string, float> mFloatItems;
    std::map<std::string, std::string> mStrItems;
    std::map<std::string, bool> mBoolItems;
    std::map<std::string, uint64_t> mUInt64Items;
    std::map<std::string, std::string> mAllItems;

    std::map<std::string, ConfValueType> mValueTypes;
    std::map<std::string, ValidatorPtr> mValueValidator;
    std::map<std::string, ConverterPtr> mValueConverter;

    std::vector<std::pair<std::string, std::string>> mServiceList;
    std::vector<std::string> mMustKeys;
    std::vector<std::string> mSensitiveConfs;
    std::vector<std::string> mLoadDefaultErrors;

    std::vector<std::string> mPathConfs;
    std::vector<std::string> mExceptPrintConfs;
    std::vector<std::string> mInvalidSetConfs;
    std::vector<std::string> mIgnoredConfPrefixes;
    std::vector<std::string> mExternalConfPrefixes;

    bool mInitialized = false;
    Lock mLock;
};

class MetaServiceConfig final : public Configuration {
public:
    void LoadDefault() override
    {
        // The single profile contains the configuration items of MetaService and LocalService: both sets are registered and verified.
        // Only the MetaService configurations are required to be filled (there are currently no mandatory entries).
        RegisterCommonConfs();
        RegisterMetaServiceConfs(true);
        RegisterLocalServiceConfs(false);

        // Still have to skip configurations belonging to the peer component while heat loading to avoid misstating 'not heat loading '
        AddIgnoredConfPrefix("ock.mmc.local_service.");
        AddIgnoredConfPrefix("ock.mmc.client.");
        AddIgnoredConfPrefix("ubsio.");
    }

    void GetMetaServiceConfig(mmc_meta_service_config_t &config)
    {
        SafeCopy(GetString(ConfConstant::OCK_MMC_META_SERVICE_URL), config.discoveryURL, DISCOVERY_URL_SIZE);
        SafeCopy(GetString(ConfConstant::OCK_MMC_META_SERVICE_CONFIG_STORE_URL), config.configStoreURL,
                 DISCOVERY_URL_SIZE);
        SafeCopy(GetString(ConfConstant::OCK_MMC_META_SERVICE_HTTP_URL), config.httpURL, DISCOVERY_URL_SIZE);

        config.haEnable = GetBool(ConfConstant::OCK_MMC_META_HA_ENABLE);
        std::string logLevelStr = GetString(ConfConstant::OCK_MMC_LOG_LEVEL);
        StringToUpper(logLevelStr);
        config.logLevel = MmcOutLogger::Instance().GetLogLevel(logLevelStr);

        SafeCopy(GetLogPath(GetString(ConfConstant::OCK_MMC_LOG_PATH)), config.logPath, PATH_MAX_SIZE);

        config.evictThresholdHigh = GetInt(ConfConstant::OKC_MMC_EVICT_THRESHOLD_HIGH);
        config.evictThresholdLow = GetInt(ConfConstant::OKC_MMC_EVICT_THRESHOLD_LOW);
        config.defragEvictThreshold = static_cast<uint16_t>(GetInt(ConfConstant::OKC_MMC_DEFRAG_EVICT_THRESHOLD));
        config.prefetchEnabled = GetBool(ConfConstant::OCK_MMC_PREFETCH_ENABLED);
        config.enableMaxValueMode = GetBool(ConfConstant::OCK_MMC_META_SERVICE_ENABLE_MAX_VALUE_MODE);
        // MetaService manages the global allocation strategy: only arrange/local_first override the request strategy.
        // Otherwise (unset/random), 0 means no override; honor the request strategy (default flags=0 uses arrange with
        // random spreading).
        std::string allocStrategyStr = GetString(ConfConstant::OCK_MMC_ALLOC_STRATEGY);
        StringToUpper(allocStrategyStr);
        if (allocStrategyStr == "LOCAL_FIRST") {
            config.allocStrategy = ALLOC_LOCAL_FIRST;
        } else if (allocStrategyStr == "ARRANGE") {
            config.allocStrategy = ALLOC_ARRANGE;
        } else {
            config.allocStrategy = 0; // Unset (random/default): no override.
        }
        config.asyncFlushIntervalMs = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_ASYNC_FLUSH_INTERVAL_MS));
        config.asyncFlushBatchLimit = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_ASYNC_FLUSH_BATCH_LIMIT));
        config.pendingWaitTimeoutMs = static_cast<uint64_t>(GetInt(ConfConstant::OCK_MMC_PENDING_WAIT_TIMEOUT_MS));
        config.leaseTtlMs = static_cast<uint64_t>(GetInt(ConfConstant::OCK_MMC_META_LEASE_TTL_MS));
        config.lruShardCount = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_META_LRU_SHARD_COUNT));
        config.lruType = GetString(ConfConstant::OCK_MMC_META_LRU_TYPE) == "sharded_lru" ? MMC_META_LRU_TYPE_SHARDED_LRU
                                                                                         : MMC_META_LRU_TYPE_LRU;
        config.netPoolBase = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_META_NET_POOL_BASE));
        config.worldSize = static_cast<uint32_t>(GetInt(ConfConstant::OKC_MMC_LOCAL_SERVICE_WORLD_SIZE));
        config.evictYieldInterval = static_cast<uint32_t>(GetInt(ConfConstant::OKC_MMC_EVICT_YIELD_INTERVAL));
        config.evictYieldDurationUs = static_cast<uint32_t>(GetInt(ConfConstant::OKC_MMC_EVICT_YIELD_DURATION_US));
        config.logRotationFileSize = GetInt(ConfConstant::OCK_MMC_LOG_ROTATION_FILE_SIZE) * MB_NUM;
        config.logRotationFileCount = GetInt(ConfConstant::OCK_MMC_LOG_ROTATION_FILE_COUNT);
        std::string logOutputTargetStr = GetString(ConfConstant::OCK_MMC_LOG_OUTPUT_TARGET);
        StringToUpper(logOutputTargetStr);
        if (logOutputTargetStr == "SCREEN") {
            config.logOutputTarget = LOG_OUTPUT_TARGET_SCREEN;
        } else if (logOutputTargetStr == "BOTH") {
            config.logOutputTarget = LOG_OUTPUT_TARGET_BOTH;
        } else {
            config.logOutputTarget = LOG_OUTPUT_TARGET_FILE;
        }
        config.metricsReportIntervalSeconds = GetUInt64(ConfConstant::OCK_MMC_METRICS_REPORT_INTERVAL_SECONDS);
        config.evictCheckIntervalSeconds = GetUInt64(ConfConstant::OCK_MMC_EVICT_CHECK_INTERVAL_SECONDS);
        GetAccTlsConfig(config.accTlsConfig);
        GetConfigStoreTlsConfig(config.configStoreTlsConfig);
        config.kvEvents.enable = GetBool(ConfConstant::OCK_MMC_KV_EVENTS_ENABLE);
        config.kvEvents.transportType = static_cast<int32_t>(GetInt(ConfConstant::OCK_MMC_KV_EVENTS_TRANSPORT));
        SafeCopy(GetString(ConfConstant::OCK_MMC_KV_EVENTS_ENDPOINT), config.kvEvents.endpoint, DISCOVERY_URL_SIZE);
        SafeCopy(GetString(ConfConstant::OCK_MMC_KV_EVENTS_MODEL_NAME), config.kvEvents.modelName, KV_EVENT_FIELD_SIZE);
        SafeCopy(GetString(ConfConstant::OCK_MMC_KV_EVENTS_TENANT_ID), config.kvEvents.tenantId, KV_EVENT_FIELD_SIZE);
        config.kvEvents.blockSize = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_KV_EVENTS_BLOCK_SIZE));
        config.kvEvents.queueCapacity = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_KV_EVENTS_QUEUE_CAPACITY));
        config.kvEvents.hashAsInt = GetBool(ConfConstant::OCK_MMC_KV_EVENTS_HASH_AS_INT);
        config.zmq.enableCurve = GetBool(ConfConstant::OCK_MMC_ZMQ_ENABLE_CURVE);
        SafeCopy(GetString(ConfConstant::OCK_MMC_ZMQ_PUBLIC_KEY), config.zmq.publicKey, KV_EVENT_FIELD_SIZE);
        SafeCopy(GetString(ConfConstant::OCK_MMC_ZMQ_SECRET_KEY), config.zmq.secretKey, KV_EVENT_FIELD_SIZE);
        GetMetricsTlsConfig(config.metricsTlsConfig);
    }
};

class ClientConfig final : public Configuration {
public:
    void LoadDefault() override
    {
        // The single profile contains the configuration items of MetaService and LocalService: both sets are registered and verified.
        // Only LocalService/Clent's own configuration is required to fill in.
        RegisterCommonConfs();
        RegisterMetaServiceConfs(false);
        RegisterLocalServiceConfs(true);

        // Still have to skip configurations belonging to the peer component while heat loading to avoid misstating 'not heat loading '
        AddIgnoredConfPrefix("ock.mmc.meta.");
        AddIgnoredConfPrefix("ock.mmc.meta_service.metrics");
        AddIgnoredConfPrefix("ock.mmc.meta_service.lru_");
        AddIgnoredConfPrefix("ock.mmc.meta_service.alloc.");
        AddIgnoredConfPrefix("ock.mmc.meta_service.net_pool_base");
        AddIgnoredConfPrefix("ock.mmc.evict");
        AddIgnoredConfPrefix("ock.mmc.defrag_");
        AddIgnoredConfPrefix("ock.mmc.log_path");
        AddIgnoredConfPrefix("ock.mmc.log_rotation_");
        AddIgnoredConfPrefix("ock.mmc.log_output_target");
        AddIgnoredConfPrefix("ock.mmc.metrics.");
        AddIgnoredConfPrefix("ock.mmc.kv_events.");
        AddIgnoredConfPrefix("ock.mmc.zmq.");
        AddIgnoredConfPrefix("ock.mmc.storage.");
        AddIgnoredConfPrefix("ock.mmc.alloc_strategy");
        AddIgnoredConfPrefix("ubsio.");
    }

    // Two config_store_url keys point to the same configuration storage: visible configuration of meta_service.config_store_url is based on it.
    // Sync local_service.config_store_url read to local service; when not configured (old template or C/Python Setup path)
    // Retains the original local_service.config_store_url value to ensure that the stock caller's behaviour remains unchanged.
    void NormalizeConfs() override
    {
        if (!IsConfigured(ConfConstant::OCK_MMC_META_SERVICE_CONFIG_STORE_URL.first)) {
            return;
        }
        const std::string metaStoreUrl = GetString(ConfConstant::OCK_MMC_META_SERVICE_CONFIG_STORE_URL);
        if (IsConfigured(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT.first) &&
            GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT) != metaStoreUrl) {
            MMC_LOG_WARN("both config_store_url keys are set but differ, use "
                         << ConfConstant::OCK_MMC_META_SERVICE_CONFIG_STORE_URL.first << "=" << metaStoreUrl
                         << ", ignore " << ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT.first);
        }
        Set(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT.first, metaStoreUrl);
    }

    // The local key is already the actual active value (maintains the original value of the file when the meta key is not configured).
    std::string GetEffectiveConfigStoreUrl() override
    {
        return GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT);
    }

    void GetLocalServiceConfig(mmc_local_service_config_t &config)
    {
        SafeCopy(GetString(ConfConstant::OCK_MMC_META_SERVICE_URL), config.discoveryURL, DISCOVERY_URL_SIZE);

        config.worldSize = static_cast<uint32_t>(GetInt(ConfConstant::OKC_MMC_LOCAL_SERVICE_WORLD_SIZE));
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT), config.bmIpPort, DISCOVERY_URL_SIZE);
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT_DOMAIN), config.bmIpPortDomain,
                 DISCOVERY_URL_SIZE);
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_HCOM_URL), config.bmHcomUrl, DISCOVERY_URL_SIZE);
        // backend_id has the same precedence as role: explicit configuration > environment variable > empty default.
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BACKEND_ID), config.backendId, DISCOVERY_URL_SIZE);
        // node_label is constructed with backend_id: only configuration values (default empty string) are taken here, and environment variables are derived from
        // MmcLocalServiceDefault::ResolveNodeLabel() takes the bottom and ensures default of config > env >.
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_NODE_LABEL), config.nodeLabel, PROTOCOL_SIZE);
        if (!IsConfigured(ConfConstant::OKC_MMC_LOCAL_SERVICE_BACKEND_ID.first)) {
            const std::string envBackendId = SafeGetEnv("MMC_LOCAL_SERVICE_BACKEND_ID");
            if (!envBackendId.empty()) {
                SafeCopy(envBackendId, config.backendId, DISCOVERY_URL_SIZE);
            }
        }
        config.createId = 0;
        // Auto-assembly host_shm prefix for stand-alone deployment mode: The user needs only a second layer of protocol (e. g. device_rdma) and the visible format (host_shm:xx) remains unchanged.
        std::string deploymentMode = GetString(ConfConstant::OCK_MMC_LOCAL_SERVICE_DEPLOYMENT_MODE);
        std::string protocol = GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_PROTOCOL);
        if (deploymentMode == "standalone" && protocol.find("host_shm") != 0) {
            protocol = "host_shm:" + protocol;
            MMC_LOG_INFO("standalone deployment_mode detected, auto-prefix host_shm, resolved protocol: " << protocol);
        }
        SafeCopy(protocol, config.dataOpType, PROTOCOL_SIZE);
        config.localDRAMSize = GetUInt64(ConfConstant::OKC_MMC_LOCAL_SERVICE_DRAM_SIZE.first, GB_MEM_BYTES);
        // A configuration document when separated from deployment simultaneously serves the "contribution memory independence" LocalService"and "non-contribution to memory embedded in the reasoning process"
        // LocalService, only dram.size needs to be distinguished by process: the true size of the writing node in the document, and the reasoning process is covered by this environment variable to 0.
        // So here the environment variable has priority over the configuration file, contrary to the order of config > env for backend_id / roll.
        // The configuration value is maintained when this variable is not set, and the multi-file deployment mode is not the same.
        const std::string envDramSize = SafeGetEnv("MMC_LOCAL_SERVICE_DRAM_SIZE");
        if (!envDramSize.empty()) {
            const uint64_t envDramSizeBytes = Configuration::ParseMemSize(envDramSize);
            if (envDramSizeBytes == UINT64_MAX) {
                MMC_LOG_ERROR("invalid MMC_LOCAL_SERVICE_DRAM_SIZE <"
                              << envDramSize << ">, keep " << ConfConstant::OKC_MMC_LOCAL_SERVICE_DRAM_SIZE.first
                              << " from config file");
            } else {
                MMC_LOG_INFO(ConfConstant::OKC_MMC_LOCAL_SERVICE_DRAM_SIZE.first
                             << " is overridden by MMC_LOCAL_SERVICE_DRAM_SIZE, " << config.localDRAMSize << " -> "
                             << envDramSizeBytes);
                config.localDRAMSize = envDramSizeBytes;
            }
        }
        config.localMaxDRAMSize =
            GetUInt64(ConfConstant::OKC_MMC_LOCAL_SERVICE_MAX_DRAM_SIZE.first, DEFAULT_MAX_DRAM_SIZE);
        config.localHBMSize = GetUInt64(ConfConstant::OKC_MMC_LOCAL_SERVICE_HBM_SIZE.first, 0);
        config.localMaxHBMSize = GetUInt64(ConfConstant::OKC_MMC_LOCAL_SERVICE_MAX_HBM_SIZE.first, config.localHBMSize);
        config.storageEnabled = GetBool(ConfConstant::OCK_MMC_LOCAL_SERVICE_STORAGE_ENABLED);
        // When sharing a configuration file, the reasoning process uses MMC_LOCAL_SERVICE_DRAM_SIZE =0 to declare that the process does not contribute memory, SSD disk by
        // Independent LocalService, the process should no longer be initiated by UBSIO, so the switch is closed down directly here.
        // Only effective for " Environment variable visible overlay to 0 ": dram.size = 0 in the configuration file and SSD is still reporting an error on an illegal configuration.
        if (!envDramSize.empty() && config.localDRAMSize == 0) {
            if (config.storageEnabled) {
                MMC_LOG_WARN("MMC_LOCAL_SERVICE_DRAM_SIZE=0 disables SSD pooling for this process, ignoring "
                             << ConfConstant::OCK_MMC_LOCAL_SERVICE_STORAGE_ENABLED.first << "=true");
            }
            config.storageEnabled = false;
        }
        // role has the same precedence as backend_id: explicit configuration > environment variable > built-in writer
        // default.
        SafeCopy(GetString(ConfConstant::OCK_MMC_LOCAL_SERVICE_ROLE), config.role, PROTOCOL_SIZE);
        if (!IsConfigured(ConfConstant::OCK_MMC_LOCAL_SERVICE_ROLE.first)) {
            const std::string envNodeRole = SafeGetEnv("MMC_LOCAL_SERVICE_ROLE");
            if (!envNodeRole.empty()) {
                SafeCopy(envNodeRole, config.role, PROTOCOL_SIZE);
            }
        }
        config.reserved = false;
        if (GetBool(ConfConstant::OCK_MMC_LOCAL_SERVICE_DRAM_BEST_EFFORT)) {
            config.flags |= SMEM_BM_FLAG_DRAM_BEST_EFFORT;
        }
        std::string logLevelStr = GetString(ConfConstant::OCK_MMC_LOG_LEVEL);
        StringToUpper(logLevelStr);
        config.logLevel = MmcOutLogger::Instance().GetLogLevel(logLevelStr);
        GetAccTlsConfig(config.accTlsConfig);
        GetHcomTlsConfig(config.hcomTlsConfig);
        GetConfigStoreTlsConfig(config.configStoreTlsConfig);
        config.dynamicConfigEnable = GetBool(ConfConstant::OCK_MMC_DYNAMIC_CONFIG_ENABLE);
        config.dynamicConfigInterval = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_DYNAMIC_CONFIG_INTERVAL));
    }

    void GetClientConfig(mmc_client_config_t &config)
    {
        SafeCopy(GetString(ConfConstant::OCK_MMC_META_SERVICE_URL), config.discoveryURL, DISCOVERY_URL_SIZE);

        config.rpcRetryTimeOut = static_cast<uint32_t>(GetInt(ConfConstant::OKC_MMC_CLIENT_RETRY_MILLISECONDS));
        config.timeOut = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_CLIENT_TIMEOUT_SECONDS));
        config.readThreadPoolNum = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_CLIENT_READ_THREAD_POOL_SIZE));
        config.aggregateIO = GetBool(ConfConstant::OCK_MMC_CLIENT_AGGREGATE_IO);
        config.aggregateNum = GetInt(ConfConstant::OCK_MMC_CLIENT_AGGREGATE_NUM);
        config.writeThreadPoolNum = static_cast<uint32_t>(GetInt(ConfConstant::OCK_MMC_CLIENT_WRITE_THREAD_POOL_SIZE));
        config.batchChunkSize =
            GetUInt64(ConfConstant::OCK_MMC_CLIENT_BATCH_CHUNK_SIZE.first, DEFAULT_BATCH_CHUNK_SIZE);
        config.batchChunkCount = GetInt(ConfConstant::OCK_MMC_CLIENT_BATCH_CHUNK_COUNT);
        std::string logLevelStr = GetString(ConfConstant::OCK_MMC_LOG_LEVEL);
        StringToUpper(logLevelStr);
        config.logLevel = MmcOutLogger::Instance().GetLogLevel(logLevelStr);
        GetAccTlsConfig(config.tlsConfig);
        std::string deploymentMode = GetString(ConfConstant::OCK_MMC_LOCAL_SERVICE_DEPLOYMENT_MODE);
        std::string protocol = GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_PROTOCOL);
        if (deploymentMode == "standalone" && protocol.find("host_shm") != 0) {
            protocol = "host_shm:" + protocol;
        }
        SafeCopy(protocol, config.dataOpType, PROTOCOL_SIZE);
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_BM_IP_PORT), config.configStoreURL, DISCOVERY_URL_SIZE);
        GetConfigStoreTlsConfig(config.configStoreTlsConfig);
        config.worldSize = static_cast<uint32_t>(GetInt(ConfConstant::OKC_MMC_LOCAL_SERVICE_WORLD_SIZE));
        // 格式校验：非空且 scheme 既非 etcd:// 也非 tcp:// 时显式告警，避免静默落入非 etcd
        // 分支直连静态地址（那会把“连不上 etcd”伪装成“连不上 MetaService”，难以区分）。
        const std::string storeUrl(config.configStoreURL);
        if (!storeUrl.empty() && storeUrl.find("etcd://") != 0 && storeUrl.find("tcp://") != 0) {
            MMC_LOG_WARN("unexpected config_store_url scheme, value: " << storeUrl
                                                                       << "; expected etcd:// or tcp://, the etcd HA "
                                                                          "client-only discovery will be skipped");
        }
    }

    // MemFabric derives the actual HCOM listening port from the port in ock.mmc.local_service.hcom_url
    // plus local_rank (in [0, world_size - 1]). Reject excessive base ports during configuration loading
    // to prevent errors at runtime.
    static Result ValidateHcomDerivedPort(const mmc_local_service_config_t &config)
    {
        constexpr const char *kScheme = "tcp://";
        constexpr size_t kSchemeLen = 6;
        constexpr uint32_t kMinPort = 1024;
        constexpr uint32_t kMaxPort = 65535;

        const std::string url(config.bmHcomUrl);
        if (url.empty() || url.compare(0, kSchemeLen, kScheme) != 0) {
            // MemFabric parses and validates non-tcp:// URLs (such as ubc://); no additional constraints here.
            return MMC_OK;
        }

        const std::string hostPort = url.substr(kSchemeLen);
        const size_t colonPos = hostPort.rfind(':');
        if (colonPos == std::string::npos || colonPos + 1 >= hostPort.size()) {
            MMC_LOG_ERROR("Invalid ock.mmc.local_service.hcom_url: " << url << ", host or port is missing");
            return MMC_INVALID_PARAM;
        }

        uint32_t port = 0;
        for (size_t i = colonPos + 1; i < hostPort.size(); ++i) {
            const char c = hostPort[i];
            if (c < '0' || c > '9') {
                MMC_LOG_ERROR("Invalid ock.mmc.local_service.hcom_url: " << url << ", port must be numeric");
                return MMC_INVALID_PARAM;
            }
            port = port * 10U + static_cast<uint32_t>(c - '0');
            if (port > kMaxPort) {
                break;
            }
        }
        if (port < kMinPort || port > kMaxPort) {
            MMC_LOG_ERROR("Invalid ock.mmc.local_service.hcom_url: " << url << ", port must be in [" << kMinPort << ", "
                                                                     << kMaxPort << "]");
            return MMC_INVALID_PARAM;
        }

        const uint32_t rankCount = (config.worldSize == 0U) ? 1U : config.worldSize;
        if (rankCount - 1U > kMaxPort - port) {
            MMC_LOG_ERROR("Invalid ock.mmc.local_service.hcom_url: base port "
                          << port << " leaves no room for " << rankCount << " ranks; the maximum allowed base port is "
                          << (kMaxPort - (rankCount - 1U)) << " (65535 - (world_size - 1))");
            return MMC_INVALID_PARAM;
        }
        return MMC_OK;
    }

    static Result ValidateLocalServiceConfig(mmc_local_service_config_t &config)
    {
        MMC_RETURN_ERROR(ValidateHcomDerivedPort(config), "invalid hcom_url port configuration");

        MMC_VALIDATE_RETURN(!config.storageEnabled || config.localDRAMSize > 0,
                            "Conflicting configuration: ock.mmc.local_service.dram.size = 0 and "
                            "ock.mmc.local_service.storage.enabled = true",
                            MMC_INVALID_PARAM);
        constexpr uint64_t GB_SIZE_ALIGNMENT = 1073741824; // 1GB
        uint64_t alignment = DRAM_SIZE_ALIGNMENT;          // 默认 2MB 对齐
        std::string protocol(config.dataOpType);

        if (protocol == "device_rdma" || protocol == "device_urma" || protocol == "device_sdma") {
            alignment = GB_SIZE_ALIGNMENT;
        }

        MMC_LOG_DEBUG("Before alignment " << (alignment == GB_SIZE_ALIGNMENT ? "1GB" : "2MB")
                                          << ", ock.mmc.local_service.dram.size is " << config.localDRAMSize
                                          << ", ock.mmc.local_service.max.dram.size is " << config.localMaxDRAMSize
                                          << ", ock.mmc.local_service.hbm.size is " << config.localHBMSize
                                          << ", ock.mmc.local_service.max.hbm.size is " << config.localMaxHBMSize);

        auto align_up = [](uint64_t size, uint64_t align) {
            if (size == 0)
                return size;
            return (size + align - 1) / align * align;
        };

        config.localDRAMSize = align_up(config.localDRAMSize, alignment);
        config.localMaxDRAMSize = align_up(config.localMaxDRAMSize, alignment);
        config.localHBMSize = align_up(config.localHBMSize, alignment);
        config.localMaxHBMSize = align_up(config.localMaxHBMSize, alignment);
        if (config.localMaxDRAMSize > MAX_DRAM_SIZE) {
            MMC_LOG_ERROR("After alignment " << (alignment == GB_SIZE_ALIGNMENT ? "1GB" : "2MB")
                                             << ", ock.mmc.local_service.max.dram.size(" << config.localMaxDRAMSize
                                             << ") exceeds (" << MAX_DRAM_SIZE << ")");
            return MMC_INVALID_PARAM;
        }

        if (config.localMaxDRAMSize < config.localDRAMSize) {
            MMC_LOG_ERROR("ock.mmc.local_service.max.dram.size(" << config.localMaxDRAMSize
                                                                 << ") is smaller than ock.mmc.local_service.dram.size("
                                                                 << config.localDRAMSize << ")");
            return MMC_INVALID_PARAM;
        }

        if (config.localHBMSize > MAX_HBM_SIZE) {
            MMC_LOG_ERROR("After alignment " << (alignment == GB_SIZE_ALIGNMENT ? "1GB" : "2MB")
                                             << ", ock.mmc.local_service.hbm.size(" << config.localHBMSize
                                             << ") exceeds (" << MAX_HBM_SIZE << ")");
            return MMC_INVALID_PARAM;
        }
        if (config.localMaxHBMSize > MAX_HBM_SIZE) {
            MMC_LOG_ERROR("After alignment " << (alignment == GB_SIZE_ALIGNMENT ? "1GB" : "2MB")
                                             << ", ock.mmc.local_service.max.hbm.size(" << config.localMaxHBMSize
                                             << ") exceeds (" << MAX_HBM_SIZE << ")");
            return MMC_INVALID_PARAM;
        }
        if (config.localMaxHBMSize < config.localHBMSize) {
            MMC_LOG_ERROR("ock.mmc.local_service.max.hbm.size(" << config.localMaxHBMSize
                                                                << ") is smaller than ock.mmc.local_service.hbm.size("
                                                                << config.localHBMSize << ");");
            return MMC_INVALID_PARAM;
        }

        MMC_LOG_INFO("After alignment " << (alignment == GB_SIZE_ALIGNMENT ? "1GB" : "2MB")
                                        << ", ock.mmc.local_service.dram.size is " << config.localDRAMSize
                                        << ", ock.mmc.local_service.max.dram.size is " << config.localMaxDRAMSize);
        MMC_LOG_INFO("After alignment " << (alignment == GB_SIZE_ALIGNMENT ? "1GB" : "2MB")
                                        << ", ock.mmc.local_service.hbm.size is " << config.localHBMSize
                                        << ", ock.mmc.local_service.max.hbm.size is " << config.localMaxHBMSize);

        if (MmcSmemBmHelper::ResolveSmemBmFlags(protocol, config.localDRAMSize, config.localHBMSize, config.flags) !=
            MMC_OK) {
            MMC_LOG_ERROR("Invalid protocol and memory config, protocol is " << protocol << ", dramSize is "
                                                                             << config.localDRAMSize << ", hbmSize is "
                                                                             << config.localHBMSize);
            return MMC_INVALID_PARAM;
        }

        MMC_VALIDATE_RETURN(ValidateTLSConfig(config.accTlsConfig) == MMC_OK, "Invalid acc_link TLS config",
                            MMC_INVALID_PARAM);
        MMC_VALIDATE_RETURN(ValidateTLSConfig(config.hcomTlsConfig) == MMC_OK, "Invalid hcom TLS config",
                            MMC_INVALID_PARAM);
        MMC_VALIDATE_RETURN(ValidateTLSConfig(config.configStoreTlsConfig) == MMC_OK, "Invalid config store TLS config",
                            MMC_INVALID_PARAM);

        return MMC_OK;
    }
};

} // namespace mmc
} // namespace ock
