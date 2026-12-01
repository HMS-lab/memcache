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

// Reuse the benchmark state machine with a deterministic in-process transport.
#define main BenchmarkMain
#include "bench_meta_service.cpp"
#undef main
#include <memory>
#include <stdexcept>

namespace bench {
struct AsyncTransportTest {
    static void SetSend(AsyncTransport &transport,
        std::function<int(uint32_t, int16_t, const std::string &)> send)
    {
        transport.testSend_ = std::move(send);
    }
    static void Break(AsyncTransport &transport)
    {
        AsyncTransport::Broken(&transport, nullptr);
    }
    static void Reply(AsyncTransport &transport, uint32_t sequence, const std::string &bytes)
    {
        smem_acc_message_v2_t message{};
        message.seq_no = sequence;
        AsyncTransport::Receive(&transport, &message, bytes.data(), bytes.size(), nullptr);
    }
};
}
void Check(bool condition)
{
    if (!condition) throw std::runtime_error("async benchmark assertion failed");
}

void RunChildReapingTest()
{
    pid_t child = fork();
    Check(child >= 0);
    if (child == 0) {
        _exit(EXIT_SUCCESS);
    }
    Check(ReapChildren({child}));
    Check(waitpid(child, nullptr, WNOHANG) == -1 && errno == ECHILD);

    int channel[bench::kBarrierSocketCount];
    Check(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) == 0);
    child = fork();
    Check(child >= 0);
    if (child == 0) {
        close(channel[bench::kBarrierParentEnd]);
        signal(SIGTERM, SIG_IGN);
        Check(bench::SendBarrierMessage(channel[bench::kBarrierClientEnd], bench::BarrierMessage::READY));
        while (true) {
            pause();
        }
    }
    close(channel[bench::kBarrierClientEnd]);
    Check(bench::ReceiveBarrierMessage(channel[bench::kBarrierParentEnd], bench::BarrierMessage::READY));
    close(channel[bench::kBarrierParentEnd]);
    constexpr int immediateTimeoutSec = 0;
    Check(!ReapChildren({child}, SIGTERM, immediateTimeoutSec));
    Check(waitpid(child, nullptr, WNOHANG) == -1 && errno == ECHILD);
}

// Sample every key exactly once in full batches and verify Zipf weights and rotation boundaries.
void RunRandomKeySamplerTest()
{
    constexpr uint32_t keyCount = 128;
    constexpr unsigned int seed = 1729;
    constexpr int batchTrials = 4;
    constexpr double testThetas[] = {0.0, 0.9, 1.0, 1.2, 1000.0};
    std::mt19937 rng(seed);
    for (double theta : testThetas) {
        bench::RandomKeySampler sampler(keyCount, theta);
        for (int trial = 0; trial < batchTrials; ++trial) {
            const auto &keys = sampler.Sample(keyCount, rng);
            Check(keys.size() == keyCount);
            std::set<uint32_t> unique(keys.begin(), keys.end());
            Check(unique.size() == keyCount && *unique.rbegin() < keyCount);
        }
    }
    constexpr uint32_t smallKeyspace = 3;
    constexpr uint32_t trials = 12000;
    bench::RandomKeySampler sampler(smallKeyspace, 1.0);
    uint32_t firstRank = 0;
    for (uint32_t trial = 0; trial < trials; ++trial) {
        firstRank += sampler.Sample(1, rng).front() == 0;
    }
    // The first rank has probability 1 / (1 + 1/2 + 1/3).
    constexpr double expected = 6.0 / 11;
    constexpr double tolerance = 0.02;
    Check(std::abs(static_cast<double>(firstRank) / trials - expected) < tolerance);

    constexpr uint32_t intervalMs = 2000;
    constexpr uint32_t step = 32;
    constexpr uint64_t skippedPhases = 5;
    Check(bench::RotateKey(0, keyCount, intervalMs - 1, intervalMs, step) == 0);
    Check(bench::RotateKey(0, keyCount, intervalMs, intervalMs, step) == step);
    Check(bench::RotateKey(0, keyCount, intervalMs * skippedPhases, intervalMs, step) == step);
}

// Cold reads send no acknowledgements, and full or partial hits acknowledge exactly the returned leases.
void RunRandomWorkloadTest()
{
    BenchConfig config;
    constexpr int keyCount = 8;
    config.keySpaceSize = keyCount;
    config.minBatch = config.maxBatch = keyCount;
    config.opsPerThread = 1;
    config.warmupKeyCount = 0;
    bench::AsyncTransport transport;
    bool readable = false;
    bool partialHit = false;
    std::set<std::string> allocated;
    std::vector<std::string> leasedKeys;
    uint64_t readOperateId = 0;
    constexpr uint32_t blobRank = 2;
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t sequence, int16_t opcode, const std::string &bytes) {
        NetMsgPacker reply;
        if (opcode == ML_BATCH_ALLOC_REQ) {
            BatchAllocRequest request;
            Check(DecodeResponse(bytes, request));
            Check(request.keys_.size() == keyCount && request.options_.size() == keyCount);
            allocated.insert(request.keys_.begin(), request.keys_.end());
            Check(allocated.size() == keyCount);
            Check(std::all_of(request.options_.begin(), request.options_.end(),
                [](const AllocOptions &option) { return option.flags_ == ALLOC_FLAGS_GVA_MALLOC_MASK; }));
            BatchAllocResponse response;
            response.results_.assign(keyCount, MMC_OK);
            response.blobs_.assign(keyCount, std::vector<MmcMemBlobDesc>(1));
            response.Serialize(reply);
        } else if (opcode == ML_BATCH_UPDATE_REQ) {
            BatchUpdateRequest request;
            Check(DecodeResponse(bytes, request));
            if (readable) {
                Check(!leasedKeys.empty() && request.keys_ == leasedKeys);
                Check(request.ranks_ == std::vector<uint32_t>(leasedKeys.size(), blobRank));
                Check(request.mediaTypes_ == decltype(request.mediaTypes_)(leasedKeys.size(), MEDIA_HBM));
                Check(request.operateIds_ == std::vector<uint64_t>(leasedKeys.size(), readOperateId));
                Check(request.actionResults_ == std::vector<BlobActionResult>(leasedKeys.size(), MMC_READ_FINISH));
                leasedKeys.clear();
            } else {
                const std::set<std::string> keys(request.keys_.begin(), request.keys_.end());
                Check(request.keys_.size() == keyCount && keys == allocated);
                Check(request.actionResults_ == std::vector<BlobActionResult>(keyCount, MMC_WRITE_OK));
                readable = true;
            }
            BatchUpdateResponse response;
            response.results_.assign(request.keys_.size(), MMC_OK);
            response.Serialize(reply);
        } else {
            Check(opcode == ML_BATCH_GET_REQ);
            BatchGetRequest request;
            Check(DecodeResponse(bytes, request));
            Check(request.keys_.size() == keyCount);
            const std::set<std::string> keys(request.keys_.begin(), request.keys_.end());
            Check(keys.size() == keyCount && (!readable || keys == allocated));
            BatchAllocResponse response;
            response.results_.assign(keyCount, MMC_UNMATCHED_KEY);
            response.blobs_.resize(keyCount);
            if (readable) {
                readOperateId = request.operateId_;
                const size_t hitCount = partialHit ? keyCount - 1 : keyCount;
                for (size_t i = 0; i < hitCount; ++i) {
                    response.results_[i] = MMC_OK;
                    response.blobs_[i].emplace_back();
                    response.blobs_[i].back().rank_ = blobRank;
                    response.blobs_[i].back().mediaType_ = MEDIA_HBM;
                    leasedKeys.push_back(request.keys_[i]);
                }
            }
            response.Serialize(reply);
        }
        bench::AsyncTransportTest::Reply(transport, sequence, reply.String());
        return MMC_OK;
    });
    auto run = [&](const std::string &mode) {
        config.workloadGenerator = mode;
        auto stats = std::make_unique<ThreadStats>();
        RandomWorkloadGenerator generator(config, 0);
        RunWorkload(transport, config, generator, *stats, 0, 0, std::chrono::steady_clock::now());
        return stats;
    };
    const auto cold = run(kRandomRead);
    Check(cold->readKeys.requested == keyCount && cold->readKeys.misses == keyCount && cold->readKeys.hits == 0);
    Check(cold->submission[kOpReadFinish].count == 0);
    const auto written = run(kRandomWrite);
    Check(written->successCount[kOpPut] == 1 && written->readKeys.requested == 0);
    const auto warm = run(kRandomRead);
    Check(warm->readKeys.hits == keyCount && warm->readKeys.misses == 0);
    Check(warm->successCount[kOpReadFinish] == 1 && leasedKeys.empty());
    partialHit = true;
    const auto partial = run(kRandomRead);
    Check(partial->readKeys.hits == keyCount - 1 && partial->readKeys.misses == 1);
    Check(partial->failureCount[kOpGet] == 1 && partial->successCount[kOpReadFinish] == 1 && leasedKeys.empty());
}

// Exercise asynchronous completion and failure scenarios; counters and latency samples must match each outcome.
int main()
{
    RunChildReapingTest();
    RunRandomKeySamplerTest();
    RunRandomWorkloadTest();
    constexpr int testOperations = 8;
    constexpr int testDepth = 4;
    constexpr int allPut = 100;
    for (bool wait : {false, true}) {
        bench::AsyncTransport transport;
        BenchConfig config;
        config.opsPerThread = testOperations;
        config.queueDepth = testDepth;
        config.putPercent = allPut;
        config.minBatch = config.maxBatch = 1;
        config.waitCompletions = wait;
        auto stats = std::make_unique<ThreadStats>();
        int allocations = 0;
        int updates = 0;
        bench::AsyncTransportTest::SetSend(transport, [&](uint32_t sequence, int16_t opcode, const std::string &) {
            NetMsgPacker packer;
            if (opcode == ML_ALLOC_REQ) {
                ++allocations;
                AllocResponse response;
                response.result_ = MMC_OK;
                response.blobs_.resize(1);
                response.Serialize(packer);
            } else {
                Check(opcode == ML_UPDATE_REQ && allocations > updates);
                ++updates;
                Response response(MMC_OK);
                response.Serialize(packer);
            }
            // Completion before Send returns, followed by a duplicate.
            bench::AsyncTransportTest::Reply(transport, sequence, packer.String());
            bench::AsyncTransportTest::Reply(transport, sequence, packer.String());
            return MMC_OK;
        });
        Worker(transport, config, *stats, 0, 0);
        Check(allocations == testOperations && updates == testOperations);
        Check(stats->successCount[kOpPut] == testOperations && stats->histogram[kOpPut].count == 0);
        Check(stats->histogram[kOpAlloc].count == testOperations && stats->submission[kOpUpdate].count == testOperations);
        Check(stats->failureCount[kOpPut] == 0);
    }
    // A rejected send must release each logical slot without producing RTT samples.
    bench::AsyncTransport transport;
    bench::AsyncTransportTest::SetSend(transport, [](uint32_t, int16_t, const std::string &) { return MMC_ERROR; });
    BenchConfig config;
    config.opsPerThread = testOperations;
    config.putPercent = allPut;
    auto stats = std::make_unique<ThreadStats>();
    Worker(transport, config, *stats, 0, 0);
    Check(stats->failureCount[kOpPut] == testOperations && stats->histogram[kOpAlloc].count == 0);
    Check(stats->submission[kOpAlloc].count == testOperations && stats->submission[kOpUpdate].count == 0);
    // Hold replies until the full window has been submitted, then complete in reverse order.
    for (bool wait : {false, true}) {
        bench::AsyncTransport unorderedTransport;
        std::vector<uint32_t> held;
        std::unordered_map<uint64_t, std::string> leaseKeys;
        BenchConfig reads;
        reads.opsPerThread = testOperations;
        reads.queueDepth = testDepth;
        reads.putPercent = 0;
        reads.minBatch = reads.maxBatch = 1;
        reads.waitCompletions = wait;
        auto readStats = std::make_unique<ThreadStats>();
        bench::AsyncTransportTest::SetSend(unorderedTransport,
            [&](uint32_t sequence, int16_t opcode, const std::string &bytes) {
                if (opcode == ML_BATCH_UPDATE_REQ) {
                    BatchUpdateRequest request;
                    Check(DecodeResponse(bytes, request) && request.operateIds_.size() == 1);
                    auto lease = leaseKeys.find(request.operateIds_[0]);
                    Check(lease != leaseKeys.end());
                    Check(request.keys_ == std::vector<std::string>{lease->second});
                    Check(request.actionResults_ == std::vector<BlobActionResult>{MMC_READ_FINISH});
                    leaseKeys.erase(lease);
                    BatchUpdateResponse response;
                    response.results_ = {MMC_OK};
                    NetMsgPacker packer;
                    response.Serialize(packer);
                    bench::AsyncTransportTest::Reply(unorderedTransport, sequence, packer.String());
                    return MMC_OK;
                }
                Check(opcode == ML_GET_REQ);
                GetRequest request;
                Check(DecodeResponse(bytes, request));
                Check(leaseKeys.emplace(request.operateId_, request.key_).second);
                held.push_back(sequence);
                Check(held.size() <= testDepth);
                if (held.size() == testDepth) {
                    AllocResponse response;
                    response.blobs_.resize(1);
                    NetMsgPacker packer;
                    response.Serialize(packer);
                    for (auto it = held.rbegin(); it != held.rend(); ++it) {
                        bench::AsyncTransportTest::Reply(unorderedTransport, *it, packer.String());
                    }
                    held.clear();
                }
                return MMC_OK;
            });
        Worker(unorderedTransport, reads, *readStats, 0, 0);
        Check(readStats->successCount[kOpGet] == testOperations);
        Check(readStats->histogram[kOpGet].count == testOperations);
        Check(readStats->successCount[kOpReadFinish] == testOperations && leaseKeys.empty());
    }
    // No response: release slots as timeouts, without manufacturing RTT samples.
    bench::AsyncTransport silent;
    bench::AsyncTransportTest::SetSend(silent, [](uint32_t, int16_t, const std::string &) { return MMC_OK; });
    config.rpcTimeoutMs = 0;
    auto timeoutStats = std::make_unique<ThreadStats>();
    Worker(silent, config, *timeoutStats, 0, 0);
    Check(timeoutStats->timeouts[kOpAlloc] == testOperations);
    Check(timeoutStats->failureCount[kOpPut] == testOperations);
    Check(timeoutStats->histogram[kOpAlloc].count == 0);
    // Partial batch allocation updates its successful entries but fails the logical Put.
    bench::AsyncTransport partial;
    constexpr int testBatchSize = 2;
    int batchUpdates = 0;
    bench::AsyncTransportTest::SetSend(partial, [&](uint32_t sequence, int16_t opcode, const std::string &bytes) {
        NetMsgPacker packer;
        if (opcode == ML_BATCH_ALLOC_REQ) {
            BatchAllocResponse response;
            response.results_ = {MMC_OK, MMC_ERROR};
            response.blobs_.resize(testBatchSize);
            response.blobs_[0].resize(1);
            response.Serialize(packer);
        } else {
            Check(opcode == ML_BATCH_UPDATE_REQ);
            BatchUpdateRequest request;
            Check(DecodeResponse(bytes, request) && request.keys_.size() == 1);
            ++batchUpdates;
            BatchUpdateResponse response;
            response.results_ = {MMC_OK};
            response.Serialize(packer);
        }
        bench::AsyncTransportTest::Reply(partial, sequence, packer.String());
        return MMC_OK;
    });
    BenchConfig batches;
    batches.opsPerThread = testOperations;
    batches.queueDepth = testDepth;
    batches.putPercent = allPut;
    batches.minBatch = batches.maxBatch = testBatchSize;
    auto batchStats = std::make_unique<ThreadStats>();
    Worker(partial, batches, *batchStats, 0, 0);
    Check(batchUpdates == testOperations && batchStats->failureCount[kOpPut] == testOperations);
    Check(batchStats->failureCount[kOpAlloc] == testOperations && batchStats->successCount[kOpUpdate] == testOperations);

    // A disconnect aborts issuance and fails the in-flight logical operation once.
    bench::AsyncTransport disconnected;
    bench::AsyncTransportTest::SetSend(disconnected, [&](uint32_t, int16_t, const std::string &) {
        bench::AsyncTransportTest::Break(disconnected);
        return MMC_OK;
    });
    auto disconnectedStats = std::make_unique<ThreadStats>();
    Worker(disconnected, config, *disconnectedStats, 0, 0);
    Check(disconnected.Failed() && disconnectedStats->failureCount[kOpPut] == 1);

    // Response arrival and submission return can overlap: never subtract the intervals.
    bench::AsyncTransport delayedReturn;
    constexpr int submissionDelayMs = 2;
    bench::AsyncTransportTest::SetSend(delayedReturn, [&](uint32_t sequence, int16_t opcode, const std::string &) {
        if (opcode == ML_BATCH_UPDATE_REQ) {
            return MMC_ERROR;
        }
        Check(opcode == ML_GET_REQ);
        AllocResponse response;
        response.blobs_.resize(1);
        NetMsgPacker packer;
        response.Serialize(packer);
        bench::AsyncTransportTest::Reply(delayedReturn, sequence, packer.String());
        std::this_thread::sleep_for(std::chrono::milliseconds(submissionDelayMs));
        return MMC_OK;
    });
    BenchConfig reads;
    reads.opsPerThread = testOperations;
    reads.putPercent = 0;
    reads.minBatch = reads.maxBatch = 1;
    auto timingStats = std::make_unique<ThreadStats>();
    Worker(delayedReturn, reads, *timingStats, 0, 0);
    Check(timingStats->submission[kOpGet].totalUs > timingStats->histogram[kOpGet].totalUs);
    Check(timingStats->histogram[kOpGet].count == testOperations);
    Check(timingStats->failureCount[kOpReadFinish] == testOperations);
    AllocResponse malformed;
    Check(!DecodeResponse(std::string(), malformed));
    std::cout << "Async benchmark tests passed\n";
}
