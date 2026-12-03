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

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <ctime>

#include "nlohmann/json.hpp"

#include "mmc_logger.h"
#include "mmc_tls_util.h"
#include "common/mmc_functions.h"

#include "mmc_http_server.h"

// RST management sideways: drain is synchronized handler, will monopolize a worker, press 16 to relax,
// Avoid 2 long, time-consuming migrations blocking /health, /Metrics
constexpr uint32_t kHttpWorkerCount = 16;
constexpr uint32_t kDefaultDrainConcurrency = 8;
constexpr char kContentTypeJsonUtf8[] = "application/json; charset=utf-8";
constexpr char kContentTypeTextUtf8[] = "text/plain; charset=utf-8";
constexpr char kContentTypePrometheus[] = "text/plain; version=0.0.4";
constexpr char kMetadataUpdatedText[] = "metadata updated";
constexpr char kMetadataDeletedText[] = "metadata deleted";
constexpr char K_KEY_DELETED_TEXT[] = "key deleted";
constexpr char K_ALL_KEYS_DELETED_TEXT[] = "all keys deleted";
constexpr char kErrorInternalServer[] = "Internal server error";
constexpr char kErrorKeyNotFound[] = "Key not found";
constexpr char kErrorSegmentNotFound[] = "Segment not found";
constexpr char kErrorMetadataNotFound[] = "Metadata key not found";
constexpr char kErrorInvalidRemoveFlags[] = "Invalid 'flags' parameter";

namespace {

uint64_t CurrentTimestamp()
{
    return static_cast<uint64_t>(std::time(nullptr));
}

std::string BuildMissingParameterMessage(const std::string &paramName)
{
    return "Missing '" + paramName + "' parameter";
}

std::string BodyToString(ock::acc::AccHttpRequestContext &ctx)
{
    if (ctx.BodyPtr() != nullptr && ctx.BodyLen() > 0) {
        return std::string(static_cast<const char *>(ctx.BodyPtr()), ctx.BodyLen());
    }
    return {};
}

int ReplyTextOk(ock::acc::AccHttpRequestContext &ctx, const std::string &body,
                const char *contentType = kContentTypeTextUtf8)
{
    return ctx.Reply(ock::acc::AccHttpStatusCode::OK, contentType, body);
}

int ReplyJsonOk(ock::acc::AccHttpRequestContext &ctx, const nlohmann::json &body)
{
    return ctx.Reply(ock::acc::AccHttpStatusCode::OK, kContentTypeJsonUtf8, body.dump());
}

int ReplyJsonError200(ock::acc::AccHttpRequestContext &ctx, const std::string &message)
{
    nlohmann::json errorBody;
    errorBody["success"] = false;
    errorBody["error_message"] = message;
    errorBody["timestamp"] = CurrentTimestamp();
    return ReplyJsonOk(ctx, errorBody);
}

/**
 * @brief Unified Error Response: body structure corresponds to 200 errors (access=false + error_message + timestamp).
 *        Only the HTTP status code differs, which allows the caller to use the same type of resolution logic.
 */
int ReplyJsonError(ock::acc::AccHttpRequestContext &ctx, ock::acc::AccHttpStatusCode statusCode,
                   const std::string &message)
{
    nlohmann::json errorBody;
    errorBody["success"] = false;
    errorBody["error_message"] = message;
    errorBody["timestamp"] = CurrentTimestamp();
    return ctx.Reply(statusCode, kContentTypeJsonUtf8, errorBody.dump());
}

/*:: @brief client error (requester/parameter illegal) returns 400 */
int ReplyJsonError400(ock::acc::AccHttpRequestContext &ctx, const std::string &message)
{
    return ReplyJsonError(ctx, ock::acc::AccHttpStatusCode::BAD_REQUEST, message);
}

bool GetRequiredParam(ock::acc::AccHttpRequestContext &ctx, const std::string &paramName, std::string &value)
{
    const auto params = ctx.Params();
    const auto paramIt = params.find(paramName);
    if (paramIt == params.end()) {
        ReplyJsonError200(ctx, BuildMissingParameterMessage(paramName));
        return false;
    }
    value = paramIt->second;
    return true;
}

bool GetOptionalUint32Param(ock::acc::AccHttpRequestContext &ctx, const std::string &paramName, uint32_t &value)
{
    const auto params = ctx.Params();
    const auto paramIt = params.find(paramName);
    if (paramIt == params.end()) {
        return true; // Preserve the caller's default when the parameter is absent.
    }
    constexpr int decimalBase = 10;
    const std::string &raw = paramIt->second;
    char *end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(raw.c_str(), &end, decimalBase);
    if (raw.empty() || !std::isdigit(static_cast<unsigned char>(raw[0])) || errno != 0 || end == raw.c_str() ||
        *end != '\0' || parsed > UINT32_MAX) {
        ReplyJsonError200(ctx, "Invalid '" + paramName + "' parameter");
        return false;
    }
    value = static_cast<uint32_t>(parsed);
    return true;
}

bool GetStringArray(const nlohmann::json &array, std::vector<std::string> &items)
{
    items.clear();
    for (const auto &element : array) {
        if (!element.is_string()) {
            return false;
        }
        items.push_back(element.get<std::string>());
    }
    return true;
}

void SplitCommaSeparated(const std::string &source, std::vector<std::string> &items)
{
    items.clear();
    size_t start = 0;
    while (start <= source.size()) {
        const size_t end = source.find(',', start);
        if (end == std::string::npos) {
            std::string item = source.substr(start);
            if (!item.empty()) {
                items.push_back(std::move(item));
            }
            return;
        }
        std::string item = source.substr(start, end - start);
        if (!item.empty()) {
            items.push_back(std::move(item));
        }
        start = end + 1;
    }
}

} // namespace

namespace ock {
namespace mmc {

MmcHttpServer::~MmcHttpServer()
{
    Stop();
}

void MmcHttpServer::RegisterUrls()
{
    RegisterHealthCheckEndpoint();
    RegisterDataManagementEndpoints();
    RegisterSegmentManagementEndpoints();
    RegisterDrainJobEndpoints();
    RegisterMetricsEndpoint();
    RegisterMfClusterStatusEndpoint();
}

void MmcHttpServer::RegisterHealthCheckEndpoint()
{
    auto healthHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, restApiFacade_->BuildHealth(IsRunning()));
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/health", healthHandler);

    auto livezHandler = [](acc::AccHttpRequestContext &ctx) -> int32_t {
        return ctx.Reply(acc::AccHttpStatusCode::OK, kContentTypeTextUtf8, "ok");
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/livez", livezHandler);

    auto roleHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, restApiFacade_->GetRole());
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/role", roleHandler);

    auto haStatusHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, restApiFacade_->GetHaStatus());
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/ha_status", haStatusHandler);

    auto leaderHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, restApiFacade_->BuildLeader());
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/leader", leaderHandler);

    auto kvEventsHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, restApiFacade_->BuildKvEventsStatus());
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/kv_events/status", kvEventsHandler);
}

void MmcHttpServer::RegisterDataManagementEndpoints()
{
    server_->RegisterHttpHandler(
        acc::AccHttpMethod::GET, "/metadata", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }

            std::string key;
            if (!GetRequiredParam(ctx, "key", key)) {
                return acc::ACC_OK;
            }

            std::string value;
            const Result ret = restApiFacade_->GetMetadata(key, value);
            if (ret != MMC_OK) {
                const std::string message =
                    ret == ock::smem::StoreErrorCode::NOT_EXIST ? kErrorMetadataNotFound : kErrorInternalServer;
                return ReplyJsonError200(ctx, message);
            }
            return ReplyTextOk(ctx, value);
        });

    auto putMetadataHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string key;
        if (!GetRequiredParam(ctx, "key", key)) {
            return acc::ACC_OK;
        }

        const std::string body = BodyToString(ctx);
        const Result ret = restApiFacade_->PutMetadata(key, body);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, kMetadataUpdatedText);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::PUT, "/metadata", putMetadataHandler);

    server_->RegisterHttpHandler(
        acc::AccHttpMethod::DELETE, "/metadata", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }

            std::string key;
            if (!GetRequiredParam(ctx, "key", key)) {
                return acc::ACC_OK;
            }

            const Result ret = restApiFacade_->DeleteMetadata(key);
            if (ret != MMC_OK) {
                const std::string message =
                    ret == ock::smem::StoreErrorCode::NOT_EXIST ? kErrorMetadataNotFound : kErrorInternalServer;
                return ReplyJsonError200(ctx, message);
            }
            return ReplyTextOk(ctx, kMetadataDeletedText);
        });

    server_->RegisterHttpHandler(
        acc::AccHttpMethod::DELETE, "/key", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }

            std::string key;
            if (!GetRequiredParam(ctx, "key", key)) {
                return acc::ACC_OK;
            }

            uint32_t flags = 0;
            if (!GetOptionalUint32Param(ctx, "flags", flags)) {
                return acc::ACC_OK;
            }

            const Result ret = restApiFacade_->RemoveKey(key, flags);
            if (ret != MMC_OK) {
                if (ret == MMC_INVALID_PARAM) {
                    return ReplyJsonError200(ctx, kErrorInvalidRemoveFlags);
                }
                const std::string message = ret == MMC_UNMATCHED_KEY ? kErrorKeyNotFound : kErrorInternalServer;
                return ReplyJsonError200(ctx, message);
            }
            nlohmann::json body;
            body["success"] = true;
            body["message"] = K_KEY_DELETED_TEXT;
            return ReplyJsonOk(ctx, body);
        });

    auto removeAllKeysHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        const Result ret = restApiFacade_->RemoveAllKeys();
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        nlohmann::json body;
        body["success"] = true;
        body["message"] = K_ALL_KEYS_DELETED_TEXT;
        return ReplyJsonOk(ctx, body);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::DELETE, "/all_keys", removeAllKeysHandler);

    auto getAllKeysHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string result;
        const Result ret = restApiFacade_->GetAllKeysText(result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/get_all_keys", getAllKeysHandler);

    server_->RegisterHttpHandler(
        acc::AccHttpMethod::GET, "/query_key", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }

            std::string key;
            if (!GetRequiredParam(ctx, "key", key)) {
                return acc::ACC_OK;
            }

            nlohmann::json result;
            const Result ret = restApiFacade_->QueryKey(key, result);
            if (ret != MMC_OK) {
                const std::string message = ret == MMC_UNMATCHED_KEY ? kErrorKeyNotFound : kErrorInternalServer;
                return ReplyJsonError200(ctx, message);
            }
            return ReplyJsonOk(ctx, result);
        });

    auto batchQueryKeysHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string keyString;
        if (!GetRequiredParam(ctx, "keys", keyString)) {
            return acc::ACC_OK;
        }

        std::vector<std::string> keys;
        SplitCommaSeparated(keyString, keys);
        nlohmann::json result;
        const Result ret = restApiFacade_->BatchQueryKeys(keys, result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/batch_query_keys", batchQueryKeysHandler);

    // /memory/evict — JSON body: {"chunk_hashes": [...], "locations": [...]}
    // locations absent/null → RemoveKey (global delete); otherwise → EvictKeys (move down one tier)
    server_->RegisterHttpHandler(
        acc::AccHttpMethod::POST, "/memory/evict", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }
            nlohmann::json body;
            try {
                body = nlohmann::json::parse(BodyToString(ctx));
            } catch (const nlohmann::json::parse_error &) {
                return ReplyJsonError200(ctx, "Invalid JSON body");
            }
            if (!body.contains("chunk_hashes") || !body["chunk_hashes"].is_array()) {
                return ReplyJsonError200(ctx, "Missing 'chunk_hashes' in request body");
            }
            std::vector<std::string> keys;
            if (!GetStringArray(body["chunk_hashes"], keys)) {
                return ReplyJsonError200(ctx, "'chunk_hashes' must be an array of strings");
            }

            const bool hasLocations = body.contains("locations") && !body["locations"].is_null();
            uint32_t flags = 0;
            if (body.contains("flags") && !body["flags"].is_null()) {
                if (!body["flags"].is_number_unsigned() || body["flags"].get<uint64_t>() > UINT32_MAX) {
                    return ReplyJsonError200(ctx, kErrorInvalidRemoveFlags);
                }
                flags = static_cast<uint32_t>(body["flags"].get<uint64_t>());
                if (hasLocations && flags != 0) {
                    // flags apply only to deletion without locations; silently ignoring them with locations would hide
                    // caller errors.
                    // Explicit flags=0 is equivalent to omission for compatibility.
                    return ReplyJsonError200(ctx, "'flags' is only supported when 'locations' is absent");
                }
            }
            // Count actual results: lazy deletion only marks priority eviction without freeing memory, so increment
            // num_marked.
            // Other actual releases (including SSD-only lazy deletion becoming full deletion) increment num_evicted.
            size_t numEvicted = 0;
            size_t numMarked = 0;
            Result ret = MMC_OK;
            if (!hasLocations) {
                for (const auto &k : keys) {
                    MmcMetaManager::RemoveOutcome outcome = MmcMetaManager::RemoveOutcome::kRemoved;
                    ret = restApiFacade_->RemoveKey(k, flags, &outcome);
                    if (ret == MMC_OK) {
                        if (outcome == MmcMetaManager::RemoveOutcome::kMarkedLazy) {
                            ++numMarked;
                        } else if (outcome == MmcMetaManager::RemoveOutcome::kRemoved) {
                            ++numEvicted;
                        }
                        // kNoop: the key is already in the target tier (for example, repeated KEEP_SSD on SSD-only);
                        // nothing is freed.
                        continue;
                    }
                    // MMC_UNMATCHED_KEY 说明 key 已被上层（如 LRU 淘汰）清除，属预期结果，
                    // Continue with subsequent keys as for MMC_OK; other errors stop processing.
                    if (ret != MMC_UNMATCHED_KEY) {
                        break;
                    }
                }
            } else {
                ret = restApiFacade_->EvictKeys(keys);
                if (ret == MMC_OK) {
                    numEvicted = keys.size();
                }
            }
            // MMC_UNMATCHED_KEY 视为成功（key 已被清除），静默通过；仅真实失败才返回错误
            if (ret != MMC_OK && ret != MMC_UNMATCHED_KEY) {
                if (ret == MMC_INVALID_PARAM) {
                    return ReplyJsonError200(ctx, kErrorInvalidRemoveFlags);
                }
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }
            return ReplyJsonOk(ctx, {{"status", "success"}, {"num_evicted", numEvicted}, {"num_marked", numMarked}});
        });

    // /memory/prefetch — JSON body: {"chunk_hashes": [...], "lookup_id": "..."}
    server_->RegisterHttpHandler(
        acc::AccHttpMethod::POST, "/memory/prefetch", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }
            nlohmann::json body;
            try {
                body = nlohmann::json::parse(BodyToString(ctx));
            } catch (const nlohmann::json::parse_error &) {
                return ReplyJsonError200(ctx, "Invalid JSON body");
            }
            if (!body.contains("chunk_hashes") || !body["chunk_hashes"].is_array()) {
                return ReplyJsonError200(ctx, "Missing 'chunk_hashes' in request body");
            }
            std::vector<std::string> keys;
            if (!GetStringArray(body["chunk_hashes"], keys)) {
                return ReplyJsonError200(ctx, "'chunk_hashes' must be an array of strings");
            }
            std::string lookupId = body.value("lookup_id", "");
            const Result ret = restApiFacade_->PrefetchKeys(keys);
            if (ret != MMC_OK) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }
            return ReplyJsonOk(ctx,
                               {{"status", "prefetch_started"}, {"lookup_id", lookupId}, {"num_chunks", keys.size()}});
        });
}

void MmcHttpServer::RegisterSegmentManagementEndpoints()
{
    auto getAllSegmentsHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string result;
        const Result ret = restApiFacade_->GetAllSegmentsText(result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/get_all_segments", getAllSegmentsHandler);

    auto querySegmentHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string segmentId;
        if (!GetRequiredParam(ctx, "segment", segmentId)) {
            return acc::ACC_OK;
        }

        RestSegmentSnapshot segment;
        const Result ret = restApiFacade_->QuerySegment(segmentId, segment);
        if (ret != MMC_OK) {
            const std::string message = ret == MMC_UNMATCHED_KEY ? kErrorSegmentNotFound : kErrorInternalServer;
            return ReplyJsonError200(ctx, message);
        }
        return ReplyJsonOk(ctx, restApiFacade_->BuildSegment(segment));
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/query_segment", querySegmentHandler);

    auto segmentStatusHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string segmentId;
        if (!GetRequiredParam(ctx, "segment", segmentId)) {
            return acc::ACC_OK;
        }

        nlohmann::json result;
        const Result ret = restApiFacade_->BuildSegmentStatus(segmentId, result);
        if (ret != MMC_OK) {
            const std::string message = ret == MMC_UNMATCHED_KEY ? kErrorSegmentNotFound : kErrorInternalServer;
            return ReplyJsonError200(ctx, message);
        }
        return ReplyJsonOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/api/v1/segments/status", segmentStatusHandler);

    auto capacityUsageHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        nlohmann::json result;
        const Result ret = restApiFacade_->BuildCapacityUsage(result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/api/v1/capacity/usage", capacityUsageHandler);

    auto segmentRemainingHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        nlohmann::json result;
        const Result ret = restApiFacade_->BuildSegmentRemaining(result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/api/v1/capacity/segment_remaining",
                                 segmentRemainingHandler);
}

void MmcHttpServer::RegisterDrainJobEndpoints()
{
    // POST / api/ v1/ drain_jobs step forward to Drain, return drain_id.
    // Automatically selects the target when target_node_labels is omitted. The migration progress and results are obtained through query.
    server_->RegisterHttpHandler(
        acc::AccHttpMethod::POST, "/api/v1/drain_jobs", [this](acc::AccHttpRequestContext &ctx) -> int32_t {
            if (restApiFacade_ == nullptr) {
                return ReplyJsonError200(ctx, kErrorInternalServer);
            }
            nlohmann::json body;
            try {
                body = nlohmann::json::parse(BodyToString(ctx));
            } catch (const nlohmann::json::parse_error &) {
                return ReplyJsonError400(ctx, "Invalid JSON body");
            }
            if (!body.contains("node_label") || !body["node_label"].is_string() ||
                body["node_label"].get<std::string>().empty()) {
                return ReplyJsonError400(ctx, "Missing or invalid 'node_label' in request body");
            }
            const std::string nodeLabel = body["node_label"].get<std::string>();

            std::vector<std::string> targetNodeLabels;
            if (body.contains("target_node_labels") && !body["target_node_labels"].is_null()) {
                if (!body["target_node_labels"].is_array() ||
                    !GetStringArray(body["target_node_labels"], targetNodeLabels)) {
                    return ReplyJsonError400(ctx, "'target_node_labels' must be an array of strings");
                }
            }

            if (!IsValidNodeLabel(nodeLabel) ||
                !std::all_of(targetNodeLabels.begin(), targetNodeLabels.end(), IsValidNodeLabel)) {
                return ReplyJsonError400(ctx, NODE_LABEL_REQUIREMENT);
            }

            uint32_t maxConcurrency = kDefaultDrainConcurrency;
            if (body.contains("max_concurrency") && !body["max_concurrency"].is_null()) {
                const auto &value = body["max_concurrency"];
                if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<uint64_t>() > UINT32_MAX)) {
                    return ReplyJsonError400(ctx, "'max_concurrency' must be an integer no greater than UINT32_MAX");
                }
                maxConcurrency =
                    !value.is_number_unsigned() && value.get<int64_t>() < 1 ? 1U : std::max(1U, value.get<uint32_t>());
            }

            nlohmann::json result;
            const Result ret = restApiFacade_->DrainJob(nodeLabel, targetNodeLabels, maxConcurrency, result);
            if (ret != MMC_OK) {
                // The request itself is invalid (label cannot resolve the / invalid) 400; the rest is considered to have failed during the run-off period and returns 200 + access = false
                const bool clientError =
                    ret == MMC_INVALID_PARAM || ret == MMC_UNMATCHED_KEY || ret == MMC_OBJECT_NOT_EXISTS;
                if (clientError) {
                    return ReplyJsonError400(ctx, result.value("message", "drain failed, ret=" + std::to_string(ret)));
                }
                return ReplyJsonError200(ctx, result.value("message", "drain failed, ret=" + std::to_string(ret)));
            }
            return ReplyJsonOk(ctx, result);
        });

    // GET / api/ v1/ drain_jobs / query - returns the currently running rank list (no job manager, Query Design to Reconstruct)
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/api/v1/drain_jobs/query",
                                 [this](acc::AccHttpRequestContext &ctx) -> int32_t {
                                     if (restApiFacade_ == nullptr) {
                                         return ReplyJsonError200(ctx, kErrorInternalServer);
                                     }
                                     std::string drainId;
                                     (void)ctx.Param("drain_id", drainId);
                                     nlohmann::json result;
                                     const Result ret = restApiFacade_->QueryDrainJob(drainId, result);
                                     if (ret == MMC_UNMATCHED_KEY) {
                                         return ReplyJsonError(ctx, acc::AccHttpStatusCode::NOT_FOUND,
                                                               result.value("message", "drain job not found"));
                                     }
                                     if (ret != MMC_OK) {
                                         return ReplyJsonError200(ctx, result.value("message", kErrorInternalServer));
                                     }
                                     return ReplyJsonOk(ctx, result);
                                 });

    // POST /api/v1/ drain_jobs /cancel - Cancel an ongoing drink (collaboration: mark only, step effective)
    //   body: {"drain_id": "<uuid>"}
    //   Response: 200 { "status": "cancelling"} / 400 missing drain_id / 404 not found / 409
    server_->RegisterHttpHandler(acc::AccHttpMethod::POST, "/api/v1/drain_jobs/cancel",
                                 [this](acc::AccHttpRequestContext &ctx) -> int32_t {
                                     if (restApiFacade_ == nullptr) {
                                         return ReplyJsonError200(ctx, kErrorInternalServer);
                                     }
                                     nlohmann::json body;
                                     try {
                                         body = nlohmann::json::parse(BodyToString(ctx));
                                     } catch (const nlohmann::json::parse_error &) {
                                         return ReplyJsonError400(ctx, "Invalid JSON body");
                                     }
                                     if (!body.contains("drain_id") || !body["drain_id"].is_string() ||
                                         body["drain_id"].get<std::string>().empty()) {
                                         return ReplyJsonError400(ctx, "Missing or invalid 'drain_id' in request body");
                                     }
                                     const std::string drainId = body["drain_id"].get<std::string>();

                                     nlohmann::json result;
                                     const Result ret = restApiFacade_->CancelDrainJob(drainId, result);
                                     if (ret == MMC_INVALID_PARAM) {
                                         return ReplyJsonError400(ctx, result.value("message", "invalid drain_id"));
                                     }
                                     if (ret == MMC_UNMATCHED_KEY) {
                                         return ReplyJsonError(ctx, acc::AccHttpStatusCode::NOT_FOUND,
                                                               result.value("message", "drain job not found"));
                                     }
                                     if (ret != MMC_OK) {
                                         return ReplyJsonError(ctx, acc::AccHttpStatusCode::CONFLICT,
                                                               result.value("message", "drain job already finished"));
                                     }
                                     return ReplyJsonOk(ctx, result);
                                 });
}

void MmcHttpServer::RegisterMfClusterStatusEndpoint()
{
    auto mfClusterStatusHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        bool includeUnstable = false;
        const auto params = ctx.Params();
        const auto paramIt = params.find("unstable");
        if (paramIt != params.end() && paramIt->second == "true") {
            includeUnstable = true;
        }
        nlohmann::json result;
        const Result ret = restApiFacade_->BuildMfClusterStatus(result, includeUnstable);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyJsonOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/api/v1/mf/cluster_status", mfClusterStatusHandler);
}

void MmcHttpServer::RegisterMetricsEndpoint()
{
    auto metricsHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string result;
        const Result ret = restApiFacade_->BuildPrometheusMetrics(IsRunning(), result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, result, kContentTypePrometheus);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/metrics", metricsHandler);

    auto metricsSummaryHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string result;
        const Result ret = restApiFacade_->BuildMetricsSummary(IsRunning(), result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/metrics/summary", metricsSummaryHandler);

    auto ptracerHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string result;
        const Result ret = restApiFacade_->GetPtracerText(result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/metrics/ptracer", ptracerHandler);

    auto allocFreeLatencyHandler = [this](acc::AccHttpRequestContext &ctx) -> int32_t {
        if (restApiFacade_ == nullptr) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }

        std::string result;
        const Result ret = restApiFacade_->GetAllocFreeLatencyText(result);
        if (ret != MMC_OK) {
            return ReplyJsonError200(ctx, kErrorInternalServer);
        }
        return ReplyTextOk(ctx, result);
    };
    server_->RegisterHttpHandler(acc::AccHttpMethod::GET, "/api/v1/analysis/alloc_free_latency",
                                 allocFreeLatencyHandler);
}

bool MmcHttpServer::Start()
{
    if (running_.load()) {
        return true;
    }

    if (server_ == nullptr) {
        MMC_LOG_ERROR("HTTP server is null");
        return false;
    }

    server_->RegisterLinkBrokenHandler([](const acc::AccTcpLinkComplexPtr &) -> int32_t { return acc::ACC_OK; });

    if (!SetupTls()) {
        return false;
    }

    acc::AccHttpServerOptions opts;
    opts.enableListener = true;
    opts.listenIp = host_;
    opts.listenPort = port_;
    opts.workerCount = kHttpWorkerCount;

    const auto ret = server_->Start(opts, tlsOption_);
    if (ret != acc::ACC_OK) {
        MMC_LOG_ERROR("Failed to start HTTP server on " << host_ << ":" << port_);
        return false;
    }

    running_ = true;
    MMC_LOG_TRACE("HTTP server started on " << host_ << ":" << port_);
    return true;
}

bool MmcHttpServer::SetupTls()
{
    if (!tlsOption_.enableTls) {
        return true;
    }
    if (sslLibPath_.empty()) {
        MMC_LOG_ERROR("sslLibPath is empty when TLS is enabled");
        return false;
    }
    const auto loadRet = server_->LoadDynamicLib(sslLibPath_);
    if (loadRet != acc::ACC_OK) {
        MMC_LOG_ERROR("Failed to load openssl dynamic library from " << sslLibPath_);
        return false;
    }
    if (!tlsOption_.tlsPkPwd.empty()) {
        if (decrypterLibPath_.empty()) {
            MMC_LOG_WARN("No decrypter provided, using default decrypter handler");
            server_->RegisterDecryptHandler(MmcTlsUtil::DefaultDecrypter);
        } else {
            const auto decrypter = MmcTlsUtil::LoadDecryptFunction(decrypterLibPath_.c_str());
            if (decrypter == nullptr) {
                MMC_LOG_ERROR("Failed to load customized decrypt function from " << decrypterLibPath_);
                return false;
            }
            server_->RegisterDecryptHandler(decrypter);
        }
    }
    return true;
}

void MmcHttpServer::Stop()
{
    server_->Stop();
    running_ = false;
    MMC_LOG_TRACE("HTTP server stopped");
}

} // namespace mmc
} // namespace ock
