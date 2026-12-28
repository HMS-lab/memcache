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
const std::string META_LRU_TYPE_ENUM_STR = "lru||sharded_lru||tree";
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

inline void StringToUpper(std::string &str)
{
    for (char &c : str) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
}

inline int32_t ParseLogLevel(std::string level)
{
    StringToUpper(level);
    return MmcOutLogger::Instance().GetLogLevel(level);
}

inline int32_t ParseLogOutputTarget(std::string target)
{
    StringToUpper(target);
    if (target == "SCREEN") {
        return LOG_OUTPUT_TARGET_SCREEN;
    }
    return target == "BOTH" ? LOG_OUTPUT_TARGET_BOTH : LOG_OUTPUT_TARGET_FILE;
}

class KVParser;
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

    static std::string GetLogPath(const std::string &logPath);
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

    template<typename ServiceConfig>
    void ReadLogOptions(ServiceConfig &config);

    static uint32_t MustFlag(bool owner)
    {
        return owner ? CONF_MUST : 0U;
    }

    // The prefix of the configuration item, which is fully deciphered by a third-party component (e.g. ubsio), is released when loaded, but not registered or verified.
    void AddExternalConfPrefix(const std::string &prefix);

private:
    bool ApplyLogSettings(const local_config &config);
    bool ApplyClientSettings(const local_config &config);

    bool ApplyTlsSettings(const local_config &config);
    void LogLoadedSettings(KVParser &kvParser, uint32_t size);
    bool SetNumericValue(ConfValueType valueType, const std::string &key, const std::string &value);
    void RegisterEvictionConfs();
    void RegisterKvEventConfs();
    void RegisterMetricsTlsConfs();
    void RegisterHcomTlsConfs();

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

    void GetMetaServiceConfig(mmc_meta_service_config_t &config);

private:
    void ReadMetaCacheOptions(mmc_meta_service_config_t &config);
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

    void GetLocalServiceConfig(mmc_local_service_config_t &config);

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
        config.logLevel = ParseLogLevel(GetString(ConfConstant::OCK_MMC_LOG_LEVEL));
        GetAccTlsConfig(config.tlsConfig);
        SafeCopy(GetString(ConfConstant::OKC_MMC_LOCAL_SERVICE_PROTOCOL), config.dataOpType, PROTOCOL_SIZE);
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
    static Result ValidateHcomDerivedPort(const mmc_local_service_config_t &config);

    static uint64_t ResolveMemoryAlignment(bool standalone, const std::string &protocol);
    static Result AlignAndValidateMemorySizes(mmc_local_service_config_t &config, uint64_t alignment);
    static Result ValidateLocalServiceConfig(mmc_local_service_config_t &config);

private:
    void ReadLocalMemoryOptions(mmc_local_service_config_t &config);
};

} // namespace mmc
} // namespace ock
