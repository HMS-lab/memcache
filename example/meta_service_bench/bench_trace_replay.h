/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemCache_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef MEMCACHE_BENCH_TRACE_REPLAY_H
#define MEMCACHE_BENCH_TRACE_REPLAY_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace bench {
constexpr char kTraceReplayMode[] = "reply-traces";
constexpr uint64_t kTracePageTokens = 64;
constexpr size_t kTraceKeysPerPage = 2;  // GQA stores K and V separately.
constexpr size_t kDefaultTraceBatchPages = 128;
constexpr int kDefaultTraceTransferMs = 500;
constexpr int kDefaultTraceIdleCapMs = 5000;
constexpr size_t kDefaultActiveTraces = 8;
constexpr size_t kMaxActiveTraces = 64;

struct TraceReplayConfig {
    std::string path;
    std::map<std::string, uint64_t> modelPageBytes;
    std::vector<std::streamoff> offsets;
    size_t batchPages = kDefaultTraceBatchPages;
    int readDelayMs = kDefaultTraceTransferMs;
    int writeDelayMs = kDefaultTraceTransferMs;
    std::optional<int> maxIdleGapMs = kDefaultTraceIdleCapMs;
    size_t maxActiveTraces = kDefaultActiveTraces;
    size_t warmupTraces = 0;
    uint32_t shuffleSeed = 0;
    bool sharePrefixes = true;
};

struct TraceRequest {
    std::vector<uint64_t> promptPages;
    uint64_t pageBytes;
    double timestamp;
    double prefillSec;
    double decodeSec;
    double idleBeforeSec = 0;
};

inline std::vector<size_t> TraceOrder(size_t count, uint32_t shuffleSeed, uint32_t rank)
{
    std::vector<size_t> order(count);
    std::iota(order.begin(), order.end(), 0);
    std::seed_seq seed{shuffleSeed, rank};
    std::mt19937_64 random(seed);
    std::shuffle(order.begin(), order.end(), random);
    return order;
}

inline uint64_t TraceUnsigned(const nlohmann::json &value, const char *field)
{
    if (!value.is_number_unsigned()) {
        throw std::runtime_error(std::string(field) + " must be a nonnegative integer");
    }
    return value.get<uint64_t>();
}

inline double TraceSeconds(const nlohmann::json &request, const char *field)
{
    const auto &value = request.at(field);
    if (!value.is_number()) {
        throw std::runtime_error(std::string(field) + " must be a nonnegative number of seconds");
    }
    const auto seconds = value.get<double>();
    if (!std::isfinite(seconds) || seconds < 0 || seconds > std::numeric_limits<int>::max()) {
        throw std::runtime_error(std::string(field) + " must be a nonnegative number of seconds within timer limits");
    }
    return seconds;
}

inline void ConfigureTraceOptions(TraceReplayConfig &cfg, const std::string &options, size_t maxBatchKeys)
{
    const auto values = nlohmann::json::parse(options);
    if (!values.is_object()) {
        throw std::runtime_error("trace options must be a JSON object");
    }
    for (auto item = values.begin(); item != values.end(); ++item) {
        const auto &key = item.key();
        if (key != "batch_size" && key != "read_delay_ms" && key != "write_delay_ms" && key != "models" &&
            key != "max_idle_gap_ms" && key != "max_active_traces" && key != "shuffle_seed" &&
            key != "share_prefixes" && key != "warmup_traces") {
            throw std::runtime_error("unknown trace option " + key);
        }
    }
    const auto maxPages = maxBatchKeys / kTraceKeysPerPage;
    const auto pages = values.contains("batch_size") ? TraceUnsigned(values.at("batch_size"), "batch_size") :
                                                       kDefaultTraceBatchPages;
    if (pages == 0 || pages > maxPages) {
        throw std::runtime_error("batch_size must be between 1 and " + std::to_string(maxPages) +
                                 " pages (two MMC keys per GQA page)");
    }
    cfg.batchPages = pages;
    if (values.contains("share_prefixes") && !values.at("share_prefixes").is_boolean()) {
        throw std::runtime_error("share_prefixes must be true or false");
    }
    cfg.sharePrefixes = values.value("share_prefixes", true);
    const auto nonnegativeInt = [&](const char *name) {
        const auto value = TraceUnsigned(values.at(name), name);
        if (value > std::numeric_limits<int>::max()) {
            throw std::runtime_error(std::string(name) + " is too large");
        }
        return static_cast<int>(value);
    };
    if (values.contains("warmup_traces")) {
        cfg.warmupTraces = nonnegativeInt("warmup_traces");
    }
    if (values.contains("read_delay_ms")) {
        cfg.readDelayMs = nonnegativeInt("read_delay_ms");
    }
    if (values.contains("write_delay_ms")) {
        cfg.writeDelayMs = nonnegativeInt("write_delay_ms");
    }
    if (values.contains("max_idle_gap_ms")) {
        if (values.at("max_idle_gap_ms").is_null()) {
            cfg.maxIdleGapMs.reset();
        } else {
            cfg.maxIdleGapMs = nonnegativeInt("max_idle_gap_ms");
        }
    }
    if (values.contains("max_active_traces")) {
        const auto count = TraceUnsigned(values.at("max_active_traces"), "max_active_traces");
        if (count == 0 || count > kMaxActiveTraces) {
            throw std::runtime_error("max_active_traces must be between 1 and " + std::to_string(kMaxActiveTraces));
        }
        cfg.maxActiveTraces = count;
    }
    if (values.contains("shuffle_seed")) {
        const auto seed = TraceUnsigned(values.at("shuffle_seed"), "shuffle_seed");
        if (seed > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("shuffle_seed must fit an unsigned 32-bit integer");
        }
        cfg.shuffleSeed = static_cast<uint32_t>(seed);
    }
    if (!values.contains("models") || !values.at("models").is_object() || values.at("models").empty()) {
        throw std::runtime_error("models must map each trace model to its GQA KV bytes per token");
    }
    const auto &models = values.at("models");
    for (auto model = models.begin(); model != models.end(); ++model) {
        const auto &name = model.key();
        if (name.empty() || !model->is_object() || model->size() != 2 || !model->contains("model_type") ||
            model->at("model_type") != "GQA" || !model->contains("kv_bytes_per_token")) {
            throw std::runtime_error("models[" + name + "] requires model_type GQA and kv_bytes_per_token");
        }
        const auto bytes = TraceUnsigned(model->at("kv_bytes_per_token"), "kv_bytes_per_token");
        if (bytes == 0 || bytes > std::numeric_limits<uint64_t>::max() / kTracePageTokens) {
            throw std::runtime_error("invalid kv_bytes_per_token for model " + name);
        }
        cfg.modelPageBytes.emplace(name, bytes * kTracePageTokens);
    }
}

inline std::string TraceLocation(const TraceReplayConfig &cfg, size_t index)
{
    return cfg.path + ":" + std::to_string(index + 1);
}

inline void IndexTraces(TraceReplayConfig &cfg, uint64_t storageBytes)
{
    std::ifstream file(cfg.path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("cannot open traces file " + cfg.path);
    }
    std::string line;
    std::streamoff offset = 0;
    while (std::getline(file, line)) {
        const auto location = TraceLocation(cfg, cfg.offsets.size());
        try {
            // Validate every line's metadata before launching clients. Skip the request DOM on this pass.
            const auto trace = nlohmann::json::parse(line, [](int depth, auto event, const auto &value) {
                return !(depth == 1 && event == nlohmann::json::parse_event_t::key && value == "requests");
            });
            if (trace.at("block_size") != kTracePageTokens || trace.at("hash_id_scope") != "local") {
                throw std::runtime_error("expected block_size 64 and hash_id_scope local");
            }
            const auto &models = trace.at("models");
            if (!models.is_array() || models.empty()) {
                throw std::runtime_error("models must be a nonempty array");
            }
            for (const auto &model : models) {
                const auto name = model.get<std::string>();
                const auto found = cfg.modelPageBytes.find(name);
                if (found == cfg.modelPageBytes.end()) {
                    throw std::runtime_error("missing workload.models[" + name +
                                             "].kv_bytes_per_token for trace model");
                }
                if (found->second / kTraceKeysPerPage > storageBytes) {
                    throw std::runtime_error("a K or V object for " + name + " exceeds capacity_mb per storage rank");
                }
            }
        } catch (const std::exception &error) {
            throw std::runtime_error(location + ": " + error.what());
        }
        cfg.offsets.push_back(offset);
        offset = file.tellg();
    }
    if (file.bad() || cfg.offsets.empty()) {
        throw std::runtime_error("no readable JSONL traces in " + cfg.path);
    }
    if (cfg.warmupTraces > cfg.offsets.size()) {
        throw std::runtime_error("workload.warmup_traces (" + std::to_string(cfg.warmupTraces) +
                                 ") exceeds the number of traces in " + cfg.path + " (" +
                                 std::to_string(cfg.offsets.size()) + ")");
    }
}

inline std::vector<TraceRequest> ReadTrace(std::ifstream &file, const TraceReplayConfig &cfg, size_t index)
{
    try {
        file.clear();
        file.seekg(cfg.offsets.at(index));
        std::string line;
        if (!std::getline(file, line)) {
            throw std::runtime_error("cannot read indexed trace");
        }
        const auto trace = nlohmann::json::parse(line);
        std::map<std::string, uint64_t> modelRoots;
        for (const auto &model : trace.at("models")) {
            modelRoots.emplace(model.get<std::string>(), modelRoots.size());
        }
        // Intern whole prefixes. Equal isolated block IDs following divergent histories need separate KV objects.
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> prefixes;
        std::vector<TraceRequest> requests;
        const auto append = [&](const auto &self, const nlohmann::json &entries) -> void {
            if (!entries.is_array()) {
                throw std::runtime_error("requests must be an array");
            }
            for (const auto &entry : entries) {
                if (entry.contains("requests")) {
                    self(self, entry.at("requests"));
                    continue;
                }
                try {
                    const auto model = entry.at("model").get<std::string>();
                    const auto root = modelRoots.find(model);
                    if (root == modelRoots.end()) {
                        throw std::runtime_error("request model " + model + " is absent from trace models");
                    }
                    const auto input = TraceUnsigned(entry.at("in"), "in");
                    const auto output = TraceUnsigned(entry.at("out"), "out");
                    const auto completePages = input / kTracePageTokens;
                    const auto &ids = entry.at("hash_ids");
                    if (!ids.is_array() || ids.size() < completePages ||
                        ids.size() > completePages + (input % kTracePageTokens != 0)) {
                        throw std::runtime_error("hash_ids must cover all full prompt pages and at most one partial");
                    }
                    if (output > std::numeric_limits<uint64_t>::max() - input) {
                        throw std::runtime_error("in + out exceeds token count limits");
                    }
                    const auto api = TraceSeconds(entry, "api_time");
                    const auto total = input + output;
                    const auto prefill = entry.contains("ttft") ? TraceSeconds(entry, "ttft") :
                        api * (total == 0 ? 1.0 : static_cast<double>(input) / total);
                    if (prefill > api) {
                        throw std::runtime_error("ttft exceeds api_time");
                    }
                    TraceRequest request{{}, cfg.modelPageBytes.at(model), TraceSeconds(entry, "t"),
                                         prefill, api - prefill};
                    request.promptPages.reserve(completePages);
                    auto parent = root->second;
                    for (size_t page = 0; page < completePages; ++page) {
                        const auto block = TraceUnsigned(ids[page], "hash_ids entry");
                        const auto prefix = prefixes.emplace(std::make_pair(parent, block),
                                                             modelRoots.size() + prefixes.size());
                        parent = prefix.first->second;
                        request.promptPages.push_back(parent);
                    }
                    requests.push_back(std::move(request));
                } catch (const std::exception &error) {
                    throw std::runtime_error("model request " + std::to_string(requests.size() + 1) + ": " +
                                             error.what());
                }
            }
        };
        append(append, trace.at("requests"));
        if (requests.empty()) {
            throw std::runtime_error("trace contains no model requests");
        }
        std::stable_sort(requests.begin(), requests.end(), [](const auto &left, const auto &right) {
            return left.timestamp < right.timestamp;
        });
        double lastRecordedFinish = requests.front().timestamp;
        for (auto &request : requests) {
            request.idleBeforeSec = std::max(0.0, request.timestamp - lastRecordedFinish);
            const auto finish = request.timestamp + request.prefillSec + request.decodeSec;
            lastRecordedFinish = std::max(lastRecordedFinish, finish);
        }
        return requests;
    } catch (const std::exception &error) {
        throw std::runtime_error(TraceLocation(cfg, index) + ": " + error.what());
    }
}
} // namespace bench
#endif
