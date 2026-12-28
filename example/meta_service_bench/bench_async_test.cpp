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

// Flatten nested requests, split non-streaming time by token count, and distinguish divergent prompt histories.
void RunTraceReaderTest()
{
    const int fd = memfd_create("trace-reader-test", MFD_CLOEXEC);
    Check(fd >= 0);
    const std::string json = R"({"id":"example","models":["test"],"block_size":64,"hash_id_scope":"local",
        "requests":[{"t":7,"model":"test","in":128,"out":64,"hash_ids":[1,4],"api_time":9},
                    {"t":0,"model":"test","in":129,"out":63,"hash_ids":[2,4,5],"api_time":5,"ttft":2},
                    {"t":1,"requests":[{"t":1,"model":"test","in":128,"out":0,"hash_ids":[1,4],
                                        "api_time":1}]}]})";
    auto line = json;
    line.erase(std::remove(line.begin(), line.end(), '\n'), line.end());
    Check(write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()));
    bench::TraceReplayConfig cfg;
    cfg.path = "/proc/self/fd/" + std::to_string(fd);
    constexpr uint64_t pageBytes = 8192;
    cfg.modelPageBytes.emplace("test", pageBytes);
    bench::IndexTraces(cfg, pageBytes);
    std::ifstream file(cfg.path, std::ios::binary);
    const auto requests = bench::ReadTrace(file, cfg, 0);
    close(fd);
    constexpr size_t requestCount = 3;
    constexpr size_t fullPages = 2;
    constexpr double streamingPrefill = 2;
    constexpr double streamingDecode = 3;
    constexpr double estimatedPrefill = 6;
    constexpr double estimatedDecode = 3;
    constexpr double finalIdleGap = 2;
    Check(requests.size() == requestCount && requests.front().promptPages.size() == fullPages);
    Check(requests.front().promptPages.back() != requests.back().promptPages.back());
    Check(requests[1].promptPages == requests.back().promptPages);
    Check(requests.front().prefillSec == streamingPrefill && requests.front().decodeSec == streamingDecode);
    Check(requests.back().prefillSec == estimatedPrefill && requests.back().decodeSec == estimatedDecode);
    Check(requests.front().idleBeforeSec == 0 && requests[1].idleBeforeSec == 0);
    Check(requests.back().idleBeforeSec == finalIdleGap);
}

// Keep the shuffled session order reproducible by seed and rank while visiting every trace exactly once.
void RunTraceOrderTest()
{
    constexpr size_t traceCount = 32;
    constexpr uint32_t seed = 42;
    constexpr uint32_t rank = 3;
    auto order = bench::TraceOrder(traceCount, seed, rank);
    Check(order == bench::TraceOrder(traceCount, seed, rank));
    std::sort(order.begin(), order.end());
    for (size_t i = 0; i < order.size(); ++i) {
        Check(order[i] == i);
    }
}

// The default splits 129 pages into 128 and one. A concurrent fill before backup skips ALLOC for both batches.
void RunTraceBatchBoundaryTest()
{
    BenchConfig config;
    bench::ConfigureTraceOptions(config.trace,
        R"({"models":{"test":{"model_type":"GQA","kv_bytes_per_token":262144}}})", MAX_BATCH_OP_COUNT);
    constexpr size_t batchPages = 128;
    constexpr uint64_t pageBytes = 16 * 1024 * 1024;
    Check(config.trace.batchPages == batchPages && config.trace.modelPageBytes.at("test") == pageBytes);
    bench::AsyncTransport transport;
    auto stats = std::make_unique<ThreadStats>();
    constexpr uint32_t clientRank = 0;
    TraceCacheClient client(transport, config, *stats, clientRank, nullptr);
    std::vector<std::string> probes;
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t seq, int16_t opcode, const std::string &bytes) {
        BatchIsExistRequest request;
        Check(opcode == ML_BATCH_IS_EXIST_REQ && DecodeResponse(bytes, request));
        Check(!request.keys_.empty() && request.keys_.size() <= batchPages * bench::kTraceKeysPerPage);
        std::vector<Result> results(request.keys_.size(), MMC_OK);
        if (probes.empty()) {
            results[1] = MMC_UNMATCHED_KEY;  // A lone K must never trigger GET.
        }
        probes.insert(probes.end(), request.keys_.begin(), request.keys_.end());
        NetMsgPacker reply;
        BatchIsExistResponse(results).Serialize(reply);
        bench::AsyncTransportTest::Reply(transport, seq, reply.String());
        return MMC_OK;
    });
    for (const auto count : {batchPages - 1, batchPages, batchPages + 1}) {
        TracePages pages{"", {}, pageBytes};
        std::vector<std::string> expected;
        for (size_t i = 0; i < count; ++i) {
            pages.ids.push_back(i);
            expected.push_back(std::to_string(i) + "_k");
            expected.push_back(std::to_string(i) + "_v");
        }
        probes.clear();
        const auto read = client.BeginRead(pages, 0);
        Check(read.stop && read.pages == 0 && client.FinishRead(read));
        Check(probes.size() == std::min(count, batchPages) * bench::kTraceKeysPerPage);
        const auto readKeys = probes.size();
        size_t offset = 0;
        while (offset < count) {
            auto write = client.BeginWrite(pages, offset);
            Check(write.ok && write.update.keys_.empty() && write.pages == std::min(count - offset, batchPages));
            client.FinishWrite(write, true);
            offset += write.pages;
        }
        Check(std::equal(probes.begin() + readKeys, probes.end(), expected.begin(), expected.end()));
    }
}

// Both components carry the mock hash on reads and writes, with a rank suffix only in isolated mode.
void RunTracePrefixSharingTest()
{
    constexpr uint64_t pageBytes = 8192;
    constexpr uint32_t firstRank = 0;
    constexpr uint32_t secondRank = 15;
    const TracePages pages{TraceKeyPrefix(0), {1}, pageBytes};
    bench::AsyncTransport transport;
    auto stats = std::make_unique<ThreadStats>();
    std::vector<std::string> probe;
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t seq, int16_t opcode, const std::string &bytes) {
        BatchIsExistRequest request;
        Check(opcode == ML_BATCH_IS_EXIST_REQ && DecodeResponse(bytes, request));
        const bool reading = probe.empty();
        if (reading) {
            probe = request.keys_;
        } else {
            Check(request.keys_ == probe);
        }
        NetMsgPacker reply;
        const auto result = reading ? MMC_UNMATCHED_KEY : MMC_OK;
        BatchIsExistResponse(std::vector<Result>(request.keys_.size(), result)).Serialize(reply);
        bench::AsyncTransportTest::Reply(transport, seq, reply.String());
        return MMC_OK;
    });
    for (bool shared : {true, false}) {
        BenchConfig config;
        nlohmann::json options;
        options["models"]["test"] = {
            {"model_type", "GQA"}, {"kv_bytes_per_token", pageBytes / bench::kTracePageTokens}};
        if (!shared) {
            options["share_prefixes"] = false;
        }
        bench::ConfigureTraceOptions(config.trace, options.dump(), MAX_BATCH_OP_COUNT);
        Check(config.trace.sharePrefixes == shared);
        for (auto rank : {firstRank, secondRank}) {
            TraceCacheClient client(transport, config, *stats, rank, nullptr);
            probe.clear();
            const auto read = client.BeginRead(pages, 0);
            Check(read.stop && read.pages == 0 && client.FinishRead(read));
            const auto base = std::string("trace:0:") + kKeyHexSegment + ":1" +
                              (shared ? "" : ":client:" + std::to_string(rank));
            Check(probe == std::vector<std::string>{base + "_k", base + "_v"});
            auto write = client.BeginWrite(pages, 0);
            Check(write.ok && write.update.keys_.empty());
            client.FinishWrite(write, true);
        }
    }
}

// The Grafana range spans the earliest start and latest finish across clients in Unix milliseconds.
void RunWorkloadWindowTest()
{
    constexpr int64_t firstStartUs = 1700000000123456;
    constexpr int64_t lastStartUs = 1700000000234567;
    constexpr int64_t firstEndUs = 1700000000567890;
    constexpr int64_t lastEndUs = 1700000000789999;
    ProcessResult early{};
    early.workloadStartUs = firstStartUs;
    early.workloadEndUs = firstEndUs;
    ProcessResult late{};
    late.workloadStartUs = lastStartUs;
    late.workloadEndUs = lastEndUs;
    std::ostringstream report;
    PrintWorkloadWindow(report, {late, early});
    Check(report.str() == "Workload window (Unix ms): start=1700000000123 end=1700000000789\n");
}

// A drained client keeps its totals but leaves the active count. Each worker contributes once to the snapshot.
void RunClientSnapshotTest()
{
    constexpr int clients = 2;
    constexpr int workers = 2;
    constexpr uint64_t objectBytes = 4096;
    constexpr double fastUs = 10;
    constexpr double slowUs = 30;
    BenchConfig cfg;
    cfg.processCount = clients;
    cfg.threadCount = workers;
    auto shared = std::make_unique<SharedResults>();
    bench::QueueDepthMonitor monitor(clients, workers);
    Check(monitor.Valid());
    auto &first = monitor.Slot(0, 0).metrics;
    auto &second = monitor.Slot(0, 1).metrics;
    auto stats = std::make_unique<ThreadStats>();
    stats->metrics = &first;
    stats->RecordResponse(kOpGet, fastUs);
    Check(!stats->CheckUpdates({MMC_OK, MMC_ERROR}, objectBytes));
    second.Commit(objectBytes);
    bench::LatencyHistogram slow;
    slow.Record(slowUs);
    second.timing[kOpGet].Publish(slow);
    for (size_t i = 0; i <= bench::kRecentRequests; ++i) {
        first.Submit(bench::RequestKind::GET, objectBytes);
    }
    second.Submit(bench::RequestKind::PUT, objectBytes);
    {
        bench::ActiveClient running(shared->activeClients, 0);
        {
            bench::ActiveClient other(shared->activeClients, 1);
            Check(BuildClientMetrics(cfg, *shared, monitor).find("memcache_bench_active_clients 2\n") == 0);
        }
        const auto text = BuildClientMetrics(cfg, *shared, monitor);
        const auto has = [&](const std::string &line) { return text.find(line + "\n") != std::string::npos; };
        Check(has("memcache_bench_active_clients 1"));
        Check(has("memcache_bench_client_active{client=\"1\"} 0"));
        Check(has("memcache_bench_written_bytes_total{client=\"0\"} " + std::to_string(workers * objectBytes)));
        Check(has("memcache_bench_requests_total{client=\"0\"} " + std::to_string(bench::kRecentRequests + workers)));
        Check(has("memcache_bench_rpc_count{client=\"0\",operation=\"get\"} 2"));
        Check(has("memcache_bench_rpc_duration_nanoseconds_sum{client=\"0\",operation=\"get\"} 40000"));
        Check(has("memcache_bench_rpc_duration_nanoseconds_max{client=\"0\",operation=\"get\"} 30000"));
        Check(text.find("memcache_bench_conversation") == std::string::npos);
        size_t rows = 0;
        std::istringstream input(text);
        for (std::string line; std::getline(input, line);) {
            rows += line.find("field=\"time_us\"") != std::string::npos;
        }
        Check(rows == bench::kRecentRequests);
    }
    Check(BuildClientMetrics(cfg, *shared, monitor).find("memcache_bench_active_clients 0\n") == 0);
}

// Credit the committed K despite a failed V allocation. An aborted K and queued suffix must add no bytes.
void RunTracePartialAllocTest()
{
    BenchConfig config;
    bench::AsyncTransport transport;
    auto stats = std::make_unique<ThreadStats>();
    constexpr uint32_t clientRank = 0;
    constexpr uint64_t pageBytes = 8192;
    TraceCacheClient client(transport, config, *stats, clientRank, nullptr);
    std::vector<BlobActionResult> actions;
    const auto prefix = TraceKeyPrefix(0);
    const std::vector<std::string> keys{prefix + "1_k", prefix + "1_v"};
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t seq, int16_t opcode, const std::string &bytes) {
        NetMsgPacker reply;
        if (opcode == ML_BATCH_IS_EXIST_REQ) {
            BatchIsExistResponse({MMC_UNMATCHED_KEY, MMC_UNMATCHED_KEY}).Serialize(reply);
        } else if (opcode == ML_BATCH_ALLOC_REQ) {
            BatchAllocRequest request;
            Check(DecodeResponse(bytes, request) && request.keys_ == keys);
            BatchAllocResponse response;
            response.results_ = {MMC_OK, MMC_ERROR};
            response.numBlobs_ = {1, 0};
            response.blobs_.resize(bench::kTraceKeysPerPage);
            response.blobs_.front().emplace_back();
            response.Serialize(reply);
        } else {
            BatchUpdateRequest update;
            Check(opcode == ML_BATCH_UPDATE_REQ && DecodeResponse(bytes, update));
            Check(update.keys_ == std::vector<std::string>{keys.front()} && update.actionResults_.size() == 1);
            actions.push_back(update.actionResults_.front());
            BatchUpdateResponse response;
            response.results_ = {MMC_OK};
            response.Serialize(reply);
        }
        bench::AsyncTransportTest::Reply(transport, seq, reply.String());
        return MMC_OK;
    });
    bench::WorkerMetrics metrics;
    stats->metrics = &metrics;
    TraceWriteQueue writes;
    writes.Enqueue({prefix, {1}, pageBytes}, 0);
    writes.Advance(client, 0);
    Check(writes.HoldsLeases());
    writes.Advance(client, 0);
    Check(writes.NextEvent() == TraceClock::time_point::max());
    const bench::TraceRequest request{{1}, pageBytes, 0, 0, 0};
    ReplayProgress progress;
    TraceSession session(0, {request, request}, &progress);
    const auto advance = [&] { return session.Advance(client, writes, config.trace, *stats); };
    Check(advance().has_value());  // First request probes L3.
    Check(advance().has_value());  // Miss starts prefill.
    Check(advance().has_value());  // Enqueue the suffix and start decode.
    writes.Advance(client, config.trace.writeDelayMs);
    const auto deadline = writes.NextEvent();
    Check(writes.HoldsLeases());
    Check(advance().has_value());  // Finish decode.
    Check(progress.slots.front().completed.load() == 1 && progress.completed.load() == 0);
    Check(advance().has_value());  // Second request probes L3.
    Check(advance().has_value());
    Check(advance().has_value());  // Its suffix joins the same queue.
    Check(!advance().has_value());
    constexpr size_t requestCount = 2;
    Check(stats->replayedRequests == requestCount && stats->readKeys.misses == requestCount);
    Check(writes.HoldsLeases() && writes.NextEvent() == deadline);
    writes.Abort(client);
    Check(actions == std::vector<BlobActionResult>{MMC_WRITE_OK, MMC_WRITE_FAIL});
    Check(stats->failureCount[kOpPut] == actions.size());
    Check(progress.slots.front().number.load() == 0 && progress.completed.load() == 1);
    Check(metrics.submitted.load() == requestCount && metrics.submittedBytes.load() == requestCount * pageBytes);
    Check(metrics.writtenBytes.load() == pageBytes / bench::kTraceKeysPerPage);
    std::vector<bench::Submission> items;
    metrics.recent[1].Collect(items);
    Check(items.size() == 1 && items.front().timeUs > 0 && items.front().bytes == pageBytes);
    Check(items.front().conversation == 1 && items.front().request == requestCount);
}

// Losing V during GET stops reuse before its page. Release every lease and write only the missing components.
void RunTracePrefixRaceTest()
{
    BenchConfig config;
    config.trace.readDelayMs = 0;
    config.trace.writeDelayMs = 0;
    constexpr uint32_t clientRank = 0;
    constexpr uint32_t storageRank = 7;
    constexpr uint64_t pageBytes = 8192;
    constexpr uint64_t suffixId = 2;
    const TracePages pages{"", {0, 1, suffixId}, pageBytes};
    config.trace.batchPages = pages.ids.size();
    const std::vector<std::string> keys{"0_k", "0_v", "1_k", "1_v", "2_k", "2_v"};
    const std::vector<std::string> finishedKeys{"0_k", "0_v", "1_k", "2_k", "2_v"};
    const std::vector<std::string> writeCandidates{"1_k", "1_v", "2_k", "2_v"};
    const std::vector<std::string> writeKeys{"1_v", "2_k"};
    bench::AsyncTransport transport;
    auto stats = std::make_unique<ThreadStats>();
    std::vector<int16_t> opcodes;
    uint64_t readOperateId = 0;
    uint64_t writeOperateId = 0;
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t seq, int16_t opcode, const std::string &bytes) {
        opcodes.push_back(opcode);
        NetMsgPacker reply;
        if (opcode == ML_BATCH_IS_EXIST_REQ) {
            BatchIsExistRequest request;
            Check(DecodeResponse(bytes, request));
            if (opcodes.size() == 1) {
                Check(request.keys_ == keys);
                BatchIsExistResponse(std::vector<Result>(keys.size(), MMC_OK)).Serialize(reply);
            } else {
                Check(request.keys_ == writeCandidates);
                BatchIsExistResponse({MMC_OK, MMC_UNMATCHED_KEY, MMC_UNMATCHED_KEY, MMC_OK}).Serialize(reply);
            }
        } else if (opcode == ML_BATCH_GET_REQ || opcode == ML_BATCH_ALLOC_REQ) {
            const bool read = opcode == ML_BATCH_GET_REQ;
            const auto &batch = read ? keys : writeKeys;
            if (read) {
                BatchGetRequest request;
                Check(DecodeResponse(bytes, request) && request.keys_ == batch);
                readOperateId = request.operateId_;
            } else {
                BatchAllocRequest request;
                Check(DecodeResponse(bytes, request) && request.keys_ == batch);
                constexpr uint64_t objectBytes = pageBytes / bench::kTraceKeysPerPage;
                Check(request.options_.size() == batch.size());
                Check(std::all_of(request.options_.begin(), request.options_.end(),
                                  [](const auto &option) { return option.blobSize_ == objectBytes; }));
                writeOperateId = request.operateId_;
            }
            BatchAllocResponse response;
            response.results_.resize(batch.size(), MMC_OK);
            response.numBlobs_.resize(batch.size(), 1);
            response.blobs_.resize(batch.size());
            for (auto &blobs : response.blobs_) {
                auto &blob = blobs.emplace_back();
                blob.rank_ = storageRank;
                blob.mediaType_ = MEDIA_DRAM;
            }
            if (read) {
                constexpr size_t gap = 3;  // 1_v
                response.results_[gap] = MMC_UNMATCHED_KEY;
                response.numBlobs_[gap] = 0;
                response.blobs_[gap].clear();
            }
            response.Serialize(reply);
        } else {
            Check(opcode == ML_BATCH_UPDATE_REQ);
            BatchUpdateRequest request;
            Check(DecodeResponse(bytes, request));
            const bool read = request.actionResults_.front() == MMC_READ_FINISH;
            Check(request.keys_ == (read ? finishedKeys : writeKeys));
            Check(request.operateIds_ == std::vector<uint64_t>(request.keys_.size(), read ? readOperateId : writeOperateId));
            Check(request.ranks_ == std::vector<uint32_t>(request.keys_.size(), storageRank));
            BatchUpdateResponse response;
            response.results_.assign(request.keys_.size(), MMC_OK);
            response.Serialize(reply);
        }
        bench::AsyncTransportTest::Reply(transport, seq, reply.String());
        return MMC_OK;
    });
    TraceCacheClient client(transport, config, *stats, clientRank, nullptr);
    const auto read = client.BeginRead(pages, 0);
    Check(read.pages == 1 && read.stop && client.FinishRead(read));
    TraceWriteQueue writes;
    writes.Enqueue(pages, read.pages);
    writes.Advance(client, 0);
    writes.Advance(client, 0);
    Check(writes.NextEvent() == TraceClock::time_point::max());
    const std::vector<int16_t> expected{
        ML_BATCH_IS_EXIST_REQ, ML_BATCH_GET_REQ, ML_BATCH_UPDATE_REQ,
        ML_BATCH_IS_EXIST_REQ, ML_BATCH_ALLOC_REQ, ML_BATCH_UPDATE_REQ};
    Check(opcodes == expected && stats->successCount[kOpPut] == 1);
}

// Validate the trace count before launch and reject warmup RPC errors even when the transport stays connected.
void RunTraceWarmupValidationTest()
{
    const int fd = memfd_create("trace-warmup-test", MFD_CLOEXEC);
    Check(fd >= 0);
    const std::string row = R"({"models":["test"],"block_size":64,"hash_id_scope":"local",)"
        R"("requests":[{"t":0,"model":"test","in":64,"out":0,"hash_ids":[1],"api_time":0}]})";
    Check(write(fd, row.data(), row.size()) == static_cast<ssize_t>(row.size()));

    BenchConfig config;
    bench::AsyncTransport transport;
    constexpr uint32_t clientRank = 0;
    constexpr uint64_t pageBytes = 8192;
    constexpr size_t traceCount = 1;
    Check(config.trace.warmupTraces == 0 && RunTraceWarmup(transport, config, clientRank));
    config.trace.path = "/proc/self/fd/" + std::to_string(fd);
    bench::ConfigureTraceOptions(config.trace,
        R"({"warmup_traces":1,"models":{"test":{"model_type":"GQA","kv_bytes_per_token":128}}})",
        MAX_BATCH_OP_COUNT);
    Check(config.trace.warmupTraces == traceCount);
    auto invalid = config.trace;
    invalid.warmupTraces = traceCount + 1;
    bool rejected = false;
    try {
        bench::IndexTraces(invalid, pageBytes);
    } catch (const std::runtime_error &error) {
        rejected = std::string(error.what()).find("warmup_traces") != std::string::npos;
    }
    Check(rejected);
    bench::IndexTraces(config.trace, pageBytes);
    bool attempted = false;
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t, int16_t opcode, const std::string &) {
        Check(opcode == ML_BATCH_IS_EXIST_REQ);
        attempted = true;
        return MMC_ERROR;
    });
    Check(!RunTraceWarmup(transport, config, clientRank) && attempted);
    close(fd);
}

// Drain one warmup session under separate keys, then measure both concurrent sessions and their four FIFO writes.
void RunConcurrentTraceReplayTest()
{
    const int fd = memfd_create("trace-replay-test", MFD_CLOEXEC);
    Check(fd >= 0);
    const std::string row = R"({"models":["test"],"block_size":64,"hash_id_scope":"local",)"
        R"("requests":[{"t":0,"model":"test","in":128,"out":0,"hash_ids":[1,2],"api_time":0}]})";
    const auto jsonl = row + "\n" + row + "\n";
    Check(write(fd, jsonl.data(), jsonl.size()) == static_cast<ssize_t>(jsonl.size()));

    BenchConfig config;
    constexpr size_t traceCount = 2;
    constexpr size_t warmupCount = 1;
    constexpr size_t pagesPerTrace = 2;
    constexpr uint32_t clientRank = 0;
    constexpr uint64_t pageBytes = 8192;
    config.trace.path = "/proc/self/fd/" + std::to_string(fd);
    config.trace.batchPages = 1;
    config.trace.maxActiveTraces = traceCount;
    config.trace.warmupTraces = warmupCount;
    config.trace.writeDelayMs = 0;
    config.trace.modelPageBytes.emplace("test", pageBytes);
    bench::IndexTraces(config.trace, pageBytes);

    ReplayProgress progress;
    bench::WorkerMetrics metrics;
    std::vector<std::string> started;
    std::vector<std::string> writeProbes;
    std::vector<std::string> leased;
    bool warming = true;
    auto stats = std::make_unique<ThreadStats>();
    bench::AsyncTransport transport;
    bench::AsyncTransportTest::SetSend(transport, [&](uint32_t seq, int16_t opcode, const std::string &bytes) {
        NetMsgPacker reply;
        if (opcode == ML_BATCH_IS_EXIST_REQ) {
            BatchIsExistRequest request;
            Check(leased.empty());
            Check(DecodeResponse(bytes, request) && request.keys_.size() == bench::kTraceKeysPerPage);
            if (!warming && started.empty()) {
                std::ostringstream snapshot;
                AppendReplayMetrics(snapshot, "client=\"0\"", progress, traceCount);
                const auto text = snapshot.str();
                Check(text.find("memcache_bench_conversations_active{client=\"0\"} 2\n") != std::string::npos);
                Check(text.find("field=\"requests\"} 1\n") != std::string::npos);
            }
            auto &probes = started.size() < (warming ? warmupCount : traceCount) ? started : writeProbes;
            probes.push_back(request.keys_.front());
            BatchIsExistResponse({MMC_UNMATCHED_KEY, MMC_UNMATCHED_KEY}).Serialize(reply);
        } else if (opcode == ML_BATCH_ALLOC_REQ) {
            BatchAllocRequest request;
            Check(DecodeResponse(bytes, request) && request.keys_.size() == bench::kTraceKeysPerPage);
            Check(leased.empty() && !writeProbes.empty() && writeProbes.back() == request.keys_.front());
            leased = request.keys_;
            BatchAllocResponse response;
            response.results_ = {MMC_OK, MMC_OK};
            response.numBlobs_ = {1, 1};
            response.blobs_.assign(bench::kTraceKeysPerPage, std::vector<MmcMemBlobDesc>(1));
            response.Serialize(reply);
        } else {
            Check(opcode == ML_BATCH_UPDATE_REQ);
            BatchUpdateRequest update;
            Check(DecodeResponse(bytes, update) && update.actionResults_ == std::vector{MMC_WRITE_OK, MMC_WRITE_OK});
            Check(!leased.empty() && update.keys_ == leased);
            leased.clear();
            BatchUpdateResponse response;
            response.results_ = {MMC_OK, MMC_OK};
            response.Serialize(reply);
        }
        bench::AsyncTransportTest::Reply(transport, seq, reply.String());
        return MMC_OK;
    });
    stats->metrics = &metrics;
    const auto order = bench::TraceOrder(traceCount, config.trace.shuffleSeed, clientRank);
    Check(RunTraceWarmup(transport, config, clientRank));
    const auto warmupPrefix = "warmup:" + TraceKeyPrefix(order.front());
    Check(started == std::vector<std::string>{warmupPrefix + "1_k"});
    Check(writeProbes == std::vector<std::string>{warmupPrefix + "1_k", warmupPrefix + "2_k"});
    Check(leased.empty() && progress.completed.load() == 0 && metrics.writtenBytes.load() == 0);
    warming = false;
    started.clear();
    writeProbes.clear();
    Check(RunTraceReplay(transport, config, *stats, clientRank, nullptr, &progress));
    Check(progress.completed.load() == traceCount && metrics.submitted.load() == traceCount);
    Check(metrics.writtenBytes.load() == traceCount * pagesPerTrace * pageBytes);
    close(fd);
    Check(started.size() == traceCount && stats->replayedRequests == traceCount);
    Check(leased.empty() && writeProbes.size() == traceCount * pagesPerTrace);
    Check(stats->readKeys.misses == traceCount * pagesPerTrace);
    Check(stats->successCount[kOpPut] == traceCount * pagesPerTrace);
    for (size_t i = 0; i < order.size(); ++i) {
        const auto prefix = TraceKeyPrefix(order[i]);
        Check(started[i] == prefix + "1_k");
        Check(writeProbes[i * pagesPerTrace] == prefix + "1_k");
        Check(writeProbes[i * pagesPerTrace + 1] == prefix + "2_k");
    }
}

// Exercise asynchronous completion and failure scenarios; counters and latency samples must match each outcome.
int main()
{
    RunChildReapingTest();
    RunRandomKeySamplerTest();
    RunRandomWorkloadTest();
    RunTraceReaderTest();
    RunTraceOrderTest();
    RunTraceBatchBoundaryTest();
    RunTracePrefixSharingTest();
    RunWorkloadWindowTest();
    RunClientSnapshotTest();
    RunTracePartialAllocTest();
    RunTracePrefixRaceTest();
    RunTraceWarmupValidationTest();
    RunConcurrentTraceReplayTest();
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
    bench::WorkerMetrics batchMetrics;
    batchStats->metrics = &batchMetrics;
    Worker(partial, batches, *batchStats, 0, 0);
    Check(batchMetrics.submitted.load() == testOperations);
    Check(batchMetrics.submittedBytes.load() == testBatchSize * testOperations * batches.blobSize);
    Check(batchMetrics.writtenBytes.load() == testOperations * batches.blobSize);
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
