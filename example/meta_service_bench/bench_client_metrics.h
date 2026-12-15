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

#ifndef MEMCACHE_BENCH_CLIENT_METRICS_H
#define MEMCACHE_BENCH_CLIENT_METRICS_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "bench_latency.h"

namespace bench {
static_assert(std::atomic<uint64_t>::is_always_lock_free, "Shared client metrics must be lock-free");

enum OpType : int { kOpPut = 0, kOpGet, kOpAlloc, kOpUpdate, kOpReadFinish, kOpExists, kOpTypeCount };
inline constexpr std::array kTimedOperations{kOpAlloc, kOpUpdate, kOpGet, kOpReadFinish, kOpExists};
inline constexpr std::array<const char *, kOpTypeCount> kOperationNames{
    "put", "get", "put-alloc", "put-update", "get-finish", "exists"};
constexpr size_t kRecentRequests = 16;
constexpr uint64_t kNanosPerMicro = 1000;

enum class RequestKind : uint64_t { PUT = 1, GET, MODEL };

struct Submission {
    uint64_t timeUs;
    uint64_t bytes;
    RequestKind kind;
    uint64_t conversation;
    uint64_t request;
};

// One writer per worker. Invalidate before overwriting and check the generation after reading.
// A scrape can skip a racing slot, but cannot pair the old timestamp with the new size.
class SubmissionSlot {
public:
    void Publish(uint64_t generation, const Submission &item)
    {
        generation_.store(0, std::memory_order_relaxed);
        timeUs_.store(item.timeUs, std::memory_order_release);
        bytes_.store(item.bytes, std::memory_order_release);
        kind_.store(static_cast<uint64_t>(item.kind), std::memory_order_release);
        conversation_.store(item.conversation, std::memory_order_release);
        request_.store(item.request, std::memory_order_release);
        generation_.store(generation, std::memory_order_release);
    }

    void Collect(std::vector<Submission> &items) const
    {
        const auto generation = generation_.load(std::memory_order_acquire);
        if (generation == 0) {
            return;
        }
        Submission item{timeUs_.load(std::memory_order_acquire), bytes_.load(std::memory_order_acquire),
                        static_cast<RequestKind>(kind_.load(std::memory_order_acquire)),
                        conversation_.load(std::memory_order_acquire), request_.load(std::memory_order_acquire)};
        if (generation_.load(std::memory_order_acquire) == generation) {
            items.push_back(item);
        }
    }

private:
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> timeUs_{0};
    std::atomic<uint64_t> bytes_{0};
    std::atomic<uint64_t> kind_{0};
    std::atomic<uint64_t> conversation_{0};
    std::atomic<uint64_t> request_{0};
};

struct RpcTiming {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> totalNs{0};
    std::atomic<uint64_t> maxNs{0};

    void Publish(const LatencyHistogram &samples)
    {
        totalNs.store(static_cast<uint64_t>(samples.totalUs * kNanosPerMicro), std::memory_order_relaxed);
        maxNs.store(static_cast<uint64_t>(samples.maxUs * kNanosPerMicro), std::memory_order_relaxed);
        count.store(samples.count, std::memory_order_release);
    }
};

struct WorkerMetrics {
    std::atomic<uint64_t> submitted{0};
    std::atomic<uint64_t> submittedBytes{0};
    std::atomic<uint64_t> writtenBytes{0};
    std::array<RpcTiming, kOpTypeCount> timing;
    std::array<SubmissionSlot, kRecentRequests> recent;

    void Submit(RequestKind kind, uint64_t bytes, uint64_t conversation = 0, uint64_t request = 0)
    {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
        const auto index = submitted.load(std::memory_order_relaxed);
        const Submission item{static_cast<uint64_t>(us), bytes, kind, conversation, request};
        recent[index % recent.size()].Publish(index + 1, item);
        submittedBytes.store(submittedBytes.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
        submitted.store(index + 1, std::memory_order_release);
    }

    void Commit(uint64_t bytes)
    {
        writtenBytes.store(writtenBytes.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
    }
};

// Trace indices are unique within one replay. Zero marks a free slot.
struct ConversationSlot {
    std::atomic<uint64_t> number{0};
    std::atomic<uint64_t> completed{0};
    std::atomic<uint64_t> total{0};

    void Admit(size_t traceIndex, size_t count)
    {
        completed.store(0, std::memory_order_release);
        total.store(count, std::memory_order_release);
        number.store(traceIndex + 1, std::memory_order_release);
    }
};

// Read all active flags with one load, even when two clients drain during a scrape.
class ActiveClient {
public:
    ActiveClient(std::atomic<uint32_t> &mask, uint32_t rank) : mask_(mask), bit_(uint32_t{1} << rank)
    {
        mask_.fetch_or(bit_);
    }

    ~ActiveClient()
    {
        mask_.fetch_and(~bit_);
    }

    ActiveClient(const ActiveClient &) = delete;
    ActiveClient &operator=(const ActiveClient &) = delete;

private:
    std::atomic<uint32_t> &mask_;
    uint32_t bit_;
};
} // namespace bench

#endif
