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

// Benchmark: meta_service metadata processing performance under multi-process
// concurrent Put/Get pressure.
//
// Put = Alloc + Update (simulating MmcClientDefault::Put, BM data copy stubbed)
// Get = metadata lookup + read-finish update for hits (BM data copy stubbed)
// Both support single and batch variants. Batch size is randomly picked from
// a configurable [min, max] range per operation.
//
// MMC library logs are redirected to a file; only benchmark messages appear
// on screen.
//
// Usage:
//   bench_meta_service [options]
// Options:
//   --workload-generator <name>  Workload generator (default: legacy)
//   -p <processes>    Client process count                    (default: 4)
//   -t <threads>      Threads per process                     (default: 4)
//   -n <ops>          Operations per thread                    (default: 5000)
//   -k <keyspace>     Key space size                          (default: 20000)
//   -w <warmup>       Warmup key count (Put pre-fill)         (default: 5000)
//   -s <blobsize>     Blob size in bytes                      (default: 32768)
//   -r <putPercent>   Put percentage (1-99)                    (default: 50)
//   -b <min,max>      Batch size range (comma-separated)      (default: 1,32)
//   -c <capacityMB>   Mock HBM capacity per rank in MB        (default: 16384)
//   -l <logFile>      Log file for MMC library output          (default: bench_meta_service.log)
//   --perf             Enable perf profiling of meta_service     (default: off)
//   --perf-freq <hz>   perf record sample frequency                (default: 99)
//   --perf-target <who>  Which processes perf records: meta|clients|client0 (default: meta)
//   --metrics-interval-ms <ms>  Sample /metrics every ms; 0 disables  (default: 1000)
//   -q, --queue-depth <q>  Logical operations in flight per thread    (default: 1)
//   --meta-numa <nodes>   NUMA nodes for meta_service: 5, 4,6, 4-7 or !5 (default: unbound)
//   --worker-numa <nodes> NUMA nodes for coordinator + clients, same format (default: unbound)
//   --numa-mem <policy>   Memory policy of NUMA binding: bind|preferred|none (default: bind)

#include <algorithm>
#include <array>
#include <atomic>
#include <arpa/inet.h>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <new>
#include <optional>
#include <random>
#include <sched.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "bench_async_transport.h"
#include "bench_client_metrics.h"
#include "bench_latency.h"
#include "bench_net_worker_stats.h"
#include "bench_process_barrier.h"
#include "bench_queue_depth.h"
#include "bench_random_keys.h"
#include "bench_trace_replay.h"
#include "mmc_blob_allocator.h"
#include "mmc_blob_state.h"
#include "mmc_def.h"
#include "mmc_http_runtime.h"
#include "mmc_logger.h"
#include "mmc_meta_metric_manager.h"
#include "mmc_meta_net_client.h"
#include "mmc_meta_service.h"
#include "mmc_msg_client_meta.h"
#include "mmc_net_common.h"
#include "mmc_ptracer.h"
#include "mmc_ref.h"
#include "mmc_rest_api_facade.h"
#include "mmc_types.h"
#include "prefix_workload.h"

using namespace std;
using namespace ock::mmc;

namespace {
// The benchmark helpers use the global namespace; prefix simulation is in ock::mmc::bench.
namespace bench = ::bench;

constexpr int kDefaultProcessCount = 4;
constexpr int kDefaultThreadCount = 4;
constexpr int kDefaultOpsPerThread = 5000;
constexpr int kDefaultKeySpaceSize = 20000;
constexpr int kDefaultWarmupKeyCount = 5000;
constexpr auto kProgressReportInterval = std::chrono::seconds(5);
constexpr uint64_t kDefaultBlobSize = SIZE_32K;
constexpr int kDefaultPutPercent = 50;
constexpr int kDefaultMinBatch = 1;
constexpr int kDefaultMaxBatch = 32;
constexpr uint64_t kDefaultCapacityMB = 16384;
constexpr const char *kDefaultLogFile = "bench_meta_service.log";

constexpr int kMetaServicePort = 16078;
constexpr int kConfigStorePort = 16081;
constexpr int kMetricsPort = 16180;
constexpr char kMetricsListenIp[] = "0.0.0.0";
constexpr uint64_t kMockHbmGvaBase = 0x200000000ULL;
constexpr uint64_t kMockHbmGvaStride = 0x100000000ULL;
constexpr uint16_t kEvictThresholdHigh = 95;
constexpr uint16_t kEvictThresholdLow = 90;
constexpr int kLogRotationFileSize = 2 * 1024 * 1024;
constexpr int kLogRotationFileCount = 20;
constexpr const char *kPtracerDumpPath = "/var/log/memfabric_hybrid";
constexpr int kPtracerType = 1;
constexpr int kRpcTimeoutMs = 30000;
constexpr int kNetClientThreadCount = 2;
constexpr int kMetaServiceRankId = 0;
constexpr int kMicroSecPerSec = 1000000;
constexpr int kPercentileDivisor = 100;
constexpr char kLegacyWorkloadGenerator[] = "legacy";
constexpr char kRandomRead[] = "randread";
constexpr char kRandomWrite[] = "randwrite";
constexpr char kRandomMixed[] = "randrw";
constexpr char kUniformDistribution[] = "uniform";
constexpr char kZipfDistribution[] = "zipf";
constexpr int kTableWidth = 100;
constexpr int kMaxProcessCount = 32;
constexpr int kPerfReadyWaitSec = 1;
constexpr int kPerfStopTimeoutSec = 10;
constexpr int kPerfExecFailCode = 127;
constexpr int kDefaultPerfFreq = 99;
constexpr const char *kDefaultPerfDataFile = "perf.data";
constexpr int kDefaultMetricsIntervalMs = 1000;
constexpr int kMetricsConnectTimeoutMs = 500;
constexpr int kMetricsReceiveBufferSize = 16 * 1024;
constexpr uint32_t kDefaultPrefixRootCount = 4;
constexpr uint32_t kDefaultPrefixDepth = 8;
constexpr uint32_t kDefaultPrefixFanout = 8;
constexpr uint32_t kDefaultSharedPrefixPercent = 80;
constexpr uint32_t kDefaultSharedPrefixPages = 3;
constexpr uint32_t kDefaultPrefixRequestPages = 6;
constexpr uint32_t kDefaultPrefixComponentCount = 2;
constexpr uint64_t kDefaultPrefixSeed = 42;
constexpr size_t kMaxPrefixDepthMetrics = 64U;

constexpr uint64_t kBytesPerMB = 1024 * 1024;
constexpr int kIecUnitScale = 1024;
constexpr int kScaledMemoryPrecision = 2;

constexpr int kMaxNumaNodeCount = 1024;
constexpr int kDecimalBase = 10;
constexpr const char *kNumaSysfsNodePrefix = "/sys/devices/system/node/node";
constexpr const char *kNumaSysfsOnline = "/sys/devices/system/node/online";
// Linux mempolicy modes from <linux/mempolicy.h>, defined here so libnuma headers are not required.
constexpr int kMpolPreferred = 1;
constexpr int kMpolBind = 2;
constexpr const char *kMetaServiceProcName = "meta_service";
constexpr const char *kClientProcNamePrefix = "bench_client_";
constexpr const char *kCoordinatorProcName = "bench_coord";
constexpr int kChildStopTimeoutSec = 5;
constexpr int kChildPollIntervalMs = 50;
constexpr int kSignalExitCodeBase = 128;


int gTermFd = STDERR_FILENO;
volatile sig_atomic_t gStopSignal = 0;

void HandleStopSignal(int signalNumber)
{
    gStopSignal = signalNumber;
}

bool InstallStopHandlers()
{
    struct sigaction action{};
    action.sa_handler = HandleStopSignal;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGINT, &action, nullptr) == 0 && sigaction(SIGTERM, &action, nullptr) == 0;
}

enum class NumaMemPolicy : int { kNone = 0, kPreferred, kBind };

enum class PerfTarget : int { kMeta = 0, kClients, kClient0 };

inline const char *PerfTargetName(PerfTarget target)
{
    switch (target) {
        case PerfTarget::kMeta:
            return "meta_service";
        case PerfTarget::kClients:
            return "all clients";
        case PerfTarget::kClient0:
            return "client 0";
        default:
            return "unknown";
    }
}

inline const char *NumaMemPolicyName(NumaMemPolicy policy)
{
    switch (policy) {
        case NumaMemPolicy::kNone:
            return "none";
        case NumaMemPolicy::kPreferred:
            return "preferred";
        case NumaMemPolicy::kBind:
            return "bind";
        default:
            return "unknown";
    }
}

using bench::OpType;
using bench::kOpPut;
using bench::kOpGet;
using bench::kOpAlloc;
using bench::kOpUpdate;
using bench::kOpReadFinish;
using bench::kOpExists;
using bench::kOpTypeCount;
using bench::kTimedOperations;

enum class WorkloadMode : uint8_t { RANDOM, PREFIX_TREE };
enum class PrefixAllocationMode : uint8_t { LEGACY, PARENT_AWARE };

inline const char *OpTypeName(OpType t)
{
    switch (t) {
        case kOpPut:
            return "Put";
        case kOpGet:
            return "Get";
        case kOpAlloc: return "  Alloc";
        case kOpUpdate: return "  Update";
        case kOpReadFinish: return "  Read finish";
        case kOpExists: return "  Exists";
        default:
            return "Unknown";
    }
}

const char *WorkloadModeName(WorkloadMode mode)
{
    return mode == WorkloadMode::PREFIX_TREE ? "prefix_tree" : "random";
}

const char *PrefixAllocationModeName(PrefixAllocationMode mode)
{
    return mode == PrefixAllocationMode::LEGACY ? "legacy" : "parent-aware";
}

struct BenchConfig {
    int rpcTimeoutMs = kRpcTimeoutMs;
    int queueDepth = 1;
    bool waitCompletions = false;
    std::string workloadGenerator = kLegacyWorkloadGenerator;
    bench::TraceReplayConfig trace;
    std::string distribution;
    double zipfTheta = 0;
    int hotShiftMs = 0;
    int hotShiftKeys = 0;
    int processCount = kDefaultProcessCount;
    int threadCount = kDefaultThreadCount;
    int opsPerThread = kDefaultOpsPerThread;
    int keySpaceSize = kDefaultKeySpaceSize;
    int warmupKeyCount = kDefaultWarmupKeyCount;
    uint64_t blobSize = kDefaultBlobSize;
    int putPercent = kDefaultPutPercent;
    int minBatch = kDefaultMinBatch;
    int maxBatch = kDefaultMaxBatch;
    uint64_t capacityMB = kDefaultCapacityMB;
    std::string logFile = kDefaultLogFile;
    bool perfEnable = false;
    int profileControlFd = -1; // Internal runner handshake; not used for standalone runs.
    int perfFreq = kDefaultPerfFreq;
    int metricsIntervalMs = kDefaultMetricsIntervalMs;
    PerfTarget perfTarget = PerfTarget::kMeta;
    std::string metaNumaNodes;   // empty = unbound
    std::string workerNumaNodes; // empty = unbound
    NumaMemPolicy numaMemPolicy = NumaMemPolicy::kBind;
    WorkloadMode workloadMode = WorkloadMode::RANDOM;
    uint32_t prefixRootCount = kDefaultPrefixRootCount;
    uint32_t prefixDepth = kDefaultPrefixDepth;
    uint32_t prefixFanout = kDefaultPrefixFanout;
    uint32_t sharedPrefixPercent = kDefaultSharedPrefixPercent;
    uint32_t sharedPrefixPages = kDefaultSharedPrefixPages;
    uint32_t prefixRequestPages = kDefaultPrefixRequestPages;
    uint32_t prefixComponentCount = kDefaultPrefixComponentCount;
    uint64_t prefixSeed = kDefaultPrefixSeed;
    bool prefixEvictionEnabled = false;
    bool fifoEvictionEnabled = false;
    bool treeEvictionEnabled = false;
    PrefixAllocationMode prefixAllocationMode = PrefixAllocationMode::PARENT_AWARE;
    bool requireEviction = false;
    bool validatePrefixWorkload = false;
};

ock::mmc::bench::PrefixWorkloadConfig ToPrefixWorkloadConfig(const BenchConfig &cfg)
{
    ock::mmc::bench::PrefixWorkloadConfig config;
    config.rootCount = cfg.prefixRootCount;
    config.maxDepth = cfg.prefixDepth;
    config.fanout = cfg.prefixFanout;
    config.sharedPrefixPercent = cfg.sharedPrefixPercent;
    config.sharedPrefixPages = cfg.sharedPrefixPages;
    config.requestPages = cfg.prefixRequestPages;
    config.componentCount = cfg.prefixComponentCount;
    config.seed = cfg.prefixSeed;
    return config;
}

void TermLog(const char *fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (len > 0) {
        if (write(gTermFd, buf, static_cast<size_t>(len)) < 0) {
            return;
        }
    }
}

void PrepareChildProcess(pid_t parentPid)
{
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    // Children must not inherit the coordinator's cancellation-only handlers.
    if (sigaction(SIGINT, &action, nullptr) < 0 || sigaction(SIGTERM, &action, nullptr) < 0 ||
        prctl(PR_SET_PDEATHSIG, SIGKILL) < 0) {
        TermLog("Failed to configure child process cleanup: %s\n", strerror(errno));
        _exit(EXIT_FAILURE);
    }
    // The parent may have exited between fork() and prctl().
    if (getppid() != parentPid) {
        _exit(EXIT_FAILURE);
    }
}

bool ReapChildren(const std::vector<pid_t> &pids, int terminationSignal = 0,
                  int timeoutSeconds = kChildStopTimeoutSec)
{
    std::vector<pid_t> remaining = pids;
    bool success = true;
    bool stopping = terminationSignal != 0;
    if (stopping) {
        for (pid_t pid : remaining) {
            kill(pid, terminationSignal);
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    while (!remaining.empty()) {
        if (gStopSignal != 0 && !stopping) {
            for (pid_t pid : remaining) {
                kill(pid, SIGTERM);
            }
            stopping = true;
        }
        for (auto it = remaining.begin(); it != remaining.end();) {
            int status = 0;
            pid_t result = waitpid(*it, &status, WNOHANG);
            if (result == *it || (result < 0 && errno != EINTR)) {
                success = success && result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
                it = remaining.erase(it);
            } else {
                ++it;
            }
        }
        if (remaining.empty()) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TermLog("Child shutdown timed out; killing %zu remaining processes\n", remaining.size());
            for (pid_t pid : remaining) {
                kill(pid, SIGKILL);
            }
            for (pid_t pid : remaining) {
                while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kChildPollIntervalMs));
    }
    return success;
}

void RedirectLogsToFile(const std::string &logFile)
{
    if (freopen(logFile.c_str(), "a", stdout) == nullptr) {
        TermLog("Failed to redirect stdout to %s\\n", logFile.c_str());
    }
    if (freopen(logFile.c_str(), "a", stderr) == nullptr) {
        TermLog("Failed to redirect stderr to %s\\n", logFile.c_str());
    }
    setbuf(stdout, nullptr);
    setbuf(stderr, nullptr);
}

struct NumaBinding {
    std::string spec;
    std::vector<int> nodes;
    std::string cpuList;
    cpu_set_t cpuSet{};
};

// Parses the kernel cpulist format, e.g. "0-23,48-71".
bool ParseCpuList(const std::string &cpuList, cpu_set_t &cpuSet)
{
    CPU_ZERO(&cpuSet);
    std::istringstream stream(cpuList);
    std::string range;
    int cpuCount = 0;
    while (std::getline(stream, range, ',')) {
        if (range.empty()) {
            continue;
        }
        char *end = nullptr;
        const long first = std::strtol(range.c_str(), &end, kDecimalBase);
        if (end == range.c_str()) {
            return false;
        }
        long last = first;
        if (*end == '-') {
            const char *lastStart = end + 1;
            last = std::strtol(lastStart, &end, kDecimalBase);
            if (end == lastStart) {
                return false;
            }
        }
        if (*end != '\0' || first < 0 || last < first || last >= CPU_SETSIZE) {
            return false;
        }
        for (long cpu = first; cpu <= last; ++cpu) {
            CPU_SET(static_cast<int>(cpu), &cpuSet);
            ++cpuCount;
        }
    }
    return cpuCount > 0;
}

// Parses a node list such as "4", "4,6" or "4-7" (same format as the kernel cpulist).
bool ParseNodeList(const std::string &list, std::set<int> &nodes)
{
    std::istringstream stream(list);
    std::string range;
    while (std::getline(stream, range, ',')) {
        if (range.empty()) {
            continue;
        }
        char *end = nullptr;
        const long first = std::strtol(range.c_str(), &end, kDecimalBase);
        if (end == range.c_str()) {
            return false;
        }
        long last = first;
        if (*end == '-') {
            const char *lastStart = end + 1;
            last = std::strtol(lastStart, &end, kDecimalBase);
            if (end == lastStart) {
                return false;
            }
        }
        if (*end != '\0' || first < 0 || last < first || last >= kMaxNumaNodeCount) {
            return false;
        }
        for (long node = first; node <= last; ++node) {
            nodes.insert(static_cast<int>(node));
        }
    }
    return !nodes.empty();
}

bool ReadNodeCpuList(int node, std::string &cpuList, cpu_set_t &cpuSet)
{
    std::ifstream file(kNumaSysfsNodePrefix + std::to_string(node) + "/cpulist");
    if (!file.is_open() || !std::getline(file, cpuList)) {
        return false;
    }
    return ParseCpuList(cpuList, cpuSet);
}

// Online nodes with at least one CPU this process may run on (respects the container cpuset).
bool UsableNumaNodes(std::set<int> &nodes)
{
    std::ifstream onlineFile(kNumaSysfsOnline);
    std::string onlineList;
    std::set<int> onlineNodes;
    if (!onlineFile.is_open() || !std::getline(onlineFile, onlineList) || !ParseNodeList(onlineList, onlineNodes)) {
        return false;
    }
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        return false;
    }
    for (int node : onlineNodes) {
        std::string cpuList;
        cpu_set_t cpus;
        if (!ReadNodeCpuList(node, cpuList, cpus)) {
            continue;
        }
        cpu_set_t common;
        CPU_AND(&common, &cpus, &allowed);
        if (CPU_COUNT(&common) > 0) {
            nodes.insert(node);
        }
    }
    return !nodes.empty();
}

std::string JoinNodes(const std::vector<int> &nodes)
{
    std::string text;
    for (int node : nodes) {
        text += (text.empty() ? "" : ",") + std::to_string(node);
    }
    return text;
}

// Validates the nodes in the coordinator so a bad --*-numa value fails before any process is forked.
// Accepts "4", "4,6", "4-7" or "!5" (all usable nodes except 5).
bool ResolveNumaBinding(const std::string &spec, NumaBinding &binding)
{
    binding.spec = spec;
    binding.nodes.clear();
    binding.cpuList.clear();
    CPU_ZERO(&binding.cpuSet);
    if (spec.empty() || spec == "-1") {
        return true;
    }
    std::set<int> nodes;
    if (spec[0] == '!') {
        std::set<int> excluded;
        if (!ParseNodeList(spec.substr(1), excluded)) {
            std::cerr << "Invalid NUMA node list: " << spec << "\n";
            return false;
        }
        if (!UsableNumaNodes(nodes)) {
            std::cerr << "Cannot determine usable NUMA nodes for " << spec << "\n";
            return false;
        }
        for (int node : excluded) {
            nodes.erase(node);
        }
    } else if (!ParseNodeList(spec, nodes)) {
        std::cerr << "Invalid NUMA node list: " << spec << "\n";
        return false;
    }
    if (nodes.empty()) {
        std::cerr << "No NUMA nodes left for " << spec << "\n";
        return false;
    }
    for (int node : nodes) {
        std::string cpuList;
        cpu_set_t cpus;
        if (!ReadNodeCpuList(node, cpuList, cpus)) {
            std::cerr << "NUMA node " << node << " does not exist or has no CPUs\n";
            return false;
        }
        CPU_OR(&binding.cpuSet, &binding.cpuSet, &cpus);
        binding.cpuList += (binding.cpuList.empty() ? "" : ",") + cpuList;
        binding.nodes.push_back(node);
    }
    return true;
}

// Binds the calling process (before it spawns threads) to the nodes' CPUs and memory. Threads and
// processes created afterwards inherit both the CPU affinity and the memory policy.
bool ApplyNumaBinding(const NumaBinding &binding, NumaMemPolicy memPolicy, const char *owner)
{
    if (binding.nodes.empty()) {
        return true;
    }
    const std::string nodes = JoinNodes(binding.nodes);
    if (sched_setaffinity(0, sizeof(binding.cpuSet), &binding.cpuSet) != 0) {
        TermLog("[%s] Failed to set CPU affinity to NUMA nodes %s: %s\n", owner, nodes.c_str(), strerror(errno));
        return false;
    }
    if (memPolicy != NumaMemPolicy::kNone) {
        constexpr size_t kBitsPerMaskWord = sizeof(unsigned long) * CHAR_BIT;
        std::array<unsigned long, kMaxNumaNodeCount / kBitsPerMaskWord> nodeMask{};
        for (int node : binding.nodes) {
            const auto bit = static_cast<size_t>(node);
            nodeMask[bit / kBitsPerMaskWord] |= 1UL << (bit % kBitsPerMaskWord);
        }
        const int mode = memPolicy == NumaMemPolicy::kBind ? kMpolBind : kMpolPreferred;
        // The kernel reads maxnode - 1 bits of the mask (same convention as libnuma).
        if (syscall(SYS_set_mempolicy, mode, nodeMask.data(), kMaxNumaNodeCount + 1) != 0) {
            TermLog("[%s] Failed to set memory policy %s to NUMA nodes %s: %s\n", owner, NumaMemPolicyName(memPolicy),
                    nodes.c_str(), strerror(errno));
            return false;
        }
    }
    TermLog("[%s] pid=%d bound to NUMA nodes %s (cpus %s, mem %s)\n", owner, getpid(), nodes.c_str(),
            binding.cpuList.c_str(), NumaMemPolicyName(memPolicy));
    return true;
}

std::string DescribeNumaBinding(const NumaBinding &binding)
{
    if (binding.nodes.empty()) {
        return "unbound";
    }
    return "nodes " + JoinNodes(binding.nodes) + " (cpus " + binding.cpuList + ")";
}

void SetProcessName(const std::string &name, char *processTitle, size_t processTitleSize)
{
    // Set both comm (top's default) and argv (top -c / ps args).
    if (prctl(PR_SET_NAME, name.c_str(), 0, 0, 0) != 0) {
        TermLog("[%s] Failed to set process name: %s\n", name.c_str(), strerror(errno));
    }
    std::memset(processTitle, 0, processTitleSize);
    std::memcpy(processTitle, name.c_str(), std::min(name.size(), processTitleSize - 1));
}


using bench::LatencyHistogram;

using SampleFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

struct ReadKeyCounts {
    uint64_t requested = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;

    void Add(const ReadKeyCounts &counts)
    {
        requested += counts.requested;
        hits += counts.hits;
        misses += counts.misses;
    }
};

struct ThreadStats {
    bench::WorkerMetrics *metrics = nullptr;

    void RecordResponse(OpType type, double us)
    {
        histogram[type].Record(us);
        if (metrics != nullptr) {
            metrics->timing[type].Publish(histogram[type]);
        }
    }

    bool CheckUpdates(const std::vector<Result> &results, uint64_t objectBytes)
    {
        const auto successful = static_cast<size_t>(std::count(results.begin(), results.end(), MMC_OK));
        if (metrics != nullptr && objectBytes != 0) {
            metrics->Commit(successful * objectBytes);
        }
        return successful == results.size();
    }

    ReadKeyCounts readKeys;
    uint64_t replayedRequests = 0;
    ThreadStats()
    {
        for (auto type : kTimedOperations) {
            histogram[type].ReserveBuckets();
            submission[type].ReserveBuckets();
        }
    }

    uint64_t successCount[kOpTypeCount] = {0};
    uint64_t failureCount[kOpTypeCount] = {0};
    LatencyHistogram histogram[kOpTypeCount];
    LatencyHistogram submission[kOpTypeCount];
    uint64_t transportFailures[kOpTypeCount]{};
    uint64_t timeouts[kOpTypeCount]{};
    struct PrefixStats {
        uint64_t requestCount{0};
        uint64_t fullHitCount{0};
        uint64_t pageHitCount{0};
        uint64_t pageMissCount{0};
        uint64_t pageWriteCount{0};
        uint64_t componentWriteCount{0};
        uint64_t partialPageCount{0};
        uint64_t lookupFailureCount{0};
        uint64_t writeFailureCount{0};
        int32_t lastWriteFailureResult{MMC_OK};
        std::array<uint64_t, kMaxPrefixDepthMetrics> fullHitsByDepth{};
        std::array<uint64_t, kMaxPrefixDepthMetrics> missesByDepth{};
        std::array<uint64_t, kMaxPrefixDepthMetrics> partialPagesByDepth{};
        std::array<uint64_t, kMaxPrefixDepthMetrics + 1U> contiguousPrefixLengthCount{};
    } prefix;
};

struct PerOpResult {
    uint64_t successCount;
    uint64_t failureCount;
    uint64_t transportFailures{};
    uint64_t timeouts{};
};

struct ProcessResult {
    int valid;
    ReadKeyCounts readKeys;
    uint64_t replayedRequests;
    uint64_t writtenBytes;
    PerOpResult ops[kOpTypeCount];
    ThreadStats::PrefixStats prefix;
    double durationSec;
    int64_t workloadStartUs;
    int64_t workloadEndUs;
    int padding[8];
};

struct MetaServiceReport {
    uint32_t lruType;
    uint32_t lruShardCount;
    uint32_t asyncWorkerCount;
    uint16_t tcpWorkerCount;
};

struct MetaServiceMetricsResult {
    int valid{0};
    uint64_t evictCount{0};
    uint64_t leaseWaitTimeoutCount{0};
    uint64_t prefixTreeNodeCount{0};
    uint64_t prefixTreeOrphanCount{0};
    uint64_t prefixTreeStaleHeapPopCount{0};
    uint64_t prefixTreeStaleHeapInvalidationCount{0};
    uint64_t prefixTreeHeapAccessRefreshCount{0};
    uint64_t prefixTreeHeapPushCount{0};
    uint64_t prefixTreeHeapPopCount{0};
    uint64_t prefixTreeTouchUpdateCount{0};
    uint64_t prefixTreeCandidateValidationCount{0};
    uint64_t prefixTreeLeafCandidateCount{0};
    uint64_t prefixEvictionAttemptCount{0};
    uint64_t prefixEvictionSuccessCount{0};
    uint64_t prefixEvictionLruFallbackCount{0};
    PrefixTreeIndexStats prefixTreeDiagnostics{};
    CapacityEvictionStats capacityEviction{};
};

struct ReplayProgress {
    std::atomic<uint64_t> completed{0};
    std::array<bench::ConversationSlot, bench::kMaxActiveTraces> slots;

    bench::ConversationSlot &Admit(size_t index, size_t requests)
    {
        // The replay scheduler admits a session only when a slot is free.
        auto slot = std::find_if(slots.begin(), slots.end(), [](const auto &item) { return item.number.load() == 0; });
        slot->Admit(index, requests);
        return *slot;
    }
};

struct SharedResults {
    static_assert(kMaxProcessCount <= std::numeric_limits<uint32_t>::digits);
    std::atomic<uint32_t> activeClients{0};
    ReplayProgress replay[kMaxProcessCount];
    MetaServiceReport metaService;
    MetaServiceMetricsResult metrics;
    ProcessResult clients[kMaxProcessCount];
};

struct ProcessLatencies {
    LatencyHistogram histogram[kOpTypeCount];
    LatencyHistogram submission[kOpTypeCount];

    bool MergeSamples(std::FILE *file)
    {
        if (std::fseek(file, 0, SEEK_SET) != 0) {
            return false;
        }
        for (auto type : kTimedOperations) {
            if (!histogram[type].MergeSamples(file) || !submission[type].MergeSamples(file)) {
                return false;
            }
        }
        return true;
    }
};

inline int64_t NowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

struct MetricsSample {
    double timestampSec;
    std::map<std::string, double> values;
};

class MetricsSampler {
public:
    explicit MetricsSampler(int intervalMs) : intervalMs_(intervalMs) {}

    void Start(bool sampleBeforeRelease = false)
    {
        if (intervalMs_ <= 0) {
            return;
        }
        if (sampleBeforeRelease) {
            SampleOnce();
        }
        running_.store(true, std::memory_order_relaxed);
        worker_ = std::thread([this, sampleBeforeRelease]() { Run(sampleBeforeRelease); });
    }

    void Stop()
    {
        SampleOnce();
        running_.store(false, std::memory_order_relaxed);
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void PrintReport() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sampleCount_ < 2) {
            std::cout << "Metrics samples: " << sampleCount_ << " (need at least 2 for delta report)\n";
            return;
        }
        const auto &first = firstSample_;
        const auto &last = lastSample_;
        const auto Delta = [&first, &last](const char *name) {
            const auto firstIter = first.values.find(name);
            const auto lastIter = last.values.find(name);
            if (firstIter == first.values.end() || lastIter == last.values.end()) {
                return 0.0;
            }
            return lastIter->second - firstIter->second;
        };
        const auto ValueOrZero = [](const MetricsSample &sample, const char *name) {
            const auto iter = sample.values.find(name);
            return iter == sample.values.end() ? 0.0 : iter->second;
        };
        std::cout << "\n========== MetaService Metrics (sampled every " << intervalMs_ << " ms) ==========\n"
                  << "Samples: " << sampleCount_ << ", duration: " << std::fixed << std::setprecision(2)
                  << (last.timestampSec - first.timestampSec) << " sec\n"
                  << "Eviction: attempts=" << Delta("memcache_evict_operations_total")
                  << ", failures=" << Delta("memcache_evict_failures_total")
                  << ", released_bytes=" << Delta("memcache_evict_bytes_total") << ", running_peak=" << evictRunningPeak_
                  << "\n"
                  << "Requests: alloc=" << Delta("memcache_alloc_requests_total")
                  << ", get=" << Delta("memcache_get_requests_total")
                  << ", batch_alloc=" << Delta("memcache_batch_alloc_requests_total")
                  << ", batch_get=" << Delta("memcache_batch_get_requests_total") << "\n"
                  << "Stored keys: first=" << ValueOrZero(first, "memcache_stored_keys")
                  << ", last=" << ValueOrZero(last, "memcache_stored_keys") << "\n"
                  << "Prefix tree: nodes=" << ValueOrZero(last, "memcache_prefix_tree_nodes")
                  << ", orphans=" << ValueOrZero(last, "memcache_prefix_tree_orphans")
                  << ", parent_conflicts=" << ValueOrZero(last, "memcache_prefix_tree_parent_conflicts")
                  << ", stale_heap_pops=" << ValueOrZero(last, "memcache_prefix_tree_stale_heap_pops") << "\n"
                  << "Prefix eviction: attempts=" << Delta("memcache_prefix_eviction_attempts_total")
                  << ", successes=" << Delta("memcache_prefix_eviction_success_total")
                  << ", lru_fallbacks=" << Delta("memcache_prefix_eviction_lru_fallback_total") << "\n";
    }

private:
    static bool Fetch(std::map<std::string, double> &values)
    {
        constexpr const char *kRequest = "GET /metrics HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return false;
        }
        timeval timeout{};
        timeout.tv_sec = kMetricsConnectTimeoutMs / 1000;
        timeout.tv_usec = (kMetricsConnectTimeoutMs % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kMetricsPort);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
            send(fd, kRequest, std::strlen(kRequest), 0) < 0) {
            close(fd);
            return false;
        }
        std::string response;
        std::vector<char> buffer(kMetricsReceiveBufferSize);
        ssize_t bytes = 0;
        while ((bytes = recv(fd, buffer.data(), buffer.size(), 0)) > 0) {
            response.append(buffer.data(), static_cast<size_t>(bytes));
        }
        close(fd);
        const size_t bodyPos = response.find("\r\n\r\n");
        if (bodyPos == std::string::npos) {
            return false;
        }
        std::istringstream stream(response.substr(bodyPos + 4));
        std::string line;
        while (std::getline(stream, line)) {
            if (line.empty() || line[0] == '#') {
                continue;
            }
            const size_t separator = line.find(' ');
            if (separator == std::string::npos) {
                continue;
            }
            std::string name = line.substr(0, separator);
            const size_t labelPos = name.find('{');
            if (labelPos != std::string::npos) {
                continue;
            }
            const std::string value = line.substr(separator + 1);
            char *end = nullptr;
            const double parsed = std::strtod(value.c_str(), &end);
            if (end != value.c_str()) {
                values[name] = parsed;
            }
        }
        return !values.empty();
    }

    void Run(bool alreadySampled)
    {
        while (running_.load(std::memory_order_relaxed)) {
            if (!alreadySampled) {
                SampleOnce();
            }
            alreadySampled = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs_));
        }
    }

    void SampleOnce()
    {
        if (intervalMs_ <= 0) {
            return;
        }
        std::map<std::string, double> values;
        if (Fetch(values)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto running = values.find("memcache_evict_running"); running != values.end()) {
                evictRunningPeak_ = std::max(evictRunningPeak_, running->second);
            }
            lastSample_ = {static_cast<double>(NowUs()) / kMicroSecPerSec, std::move(values)};
            if (sampleCount_++ == 0) {
                firstSample_ = lastSample_;
            }
        }
    }

    int intervalMs_;
    std::atomic<bool> running_{false};
    std::thread worker_;
    mutable std::mutex mutex_;
    MetricsSample firstSample_{};
    MetricsSample lastSample_{};
    uint64_t sampleCount_ = 0;
    double evictRunningPeak_ = 0;
};

void CopyStr(const std::string &src, char *dst, size_t sz)
{
    size_t n = std::min(src.length(), sz - 1);
    std::memcpy(dst, src.c_str(), n);
    dst[n] = '\0';
}

void PrintSep()
{
    std::cout << "+" << std::string(kTableWidth - 2, '-') << "+\n";
}

void PrintWorkloadWindow(std::ostream &out, const std::vector<ProcessResult> &results)
{
    // The first client to start may finish before the last one drains.
    int64_t startUs = results.front().workloadStartUs;
    int64_t endUs = results.front().workloadEndUs;
    for (const auto &process : results) {
        startUs = std::min(startUs, process.workloadStartUs);
        endUs = std::max(endUs, process.workloadEndUs);
    }
    constexpr int64_t microsPerMillis = 1000;
    out << "Workload window (Unix ms): start=" << startUs / microsPerMillis
        << " end=" << endUs / microsPerMillis << "\n";
}

void PrintAggReport(const std::vector<ProcessResult> &results, ProcessLatencies &latencies, const BenchConfig &cfg)
{
    std::array<PerOpResult, kOpTypeCount> total{};
    double duration = 0;
    ReadKeyCounts readKeys;
    uint64_t replayedRequests = 0;
    uint64_t writtenBytes = 0;
    ThreadStats::PrefixStats prefix;
    for (const auto &process : results) {
        writtenBytes += process.writtenBytes;
        readKeys.Add(process.readKeys);
        replayedRequests += process.replayedRequests;
        prefix.requestCount += process.prefix.requestCount;
        prefix.fullHitCount += process.prefix.fullHitCount;
        prefix.pageHitCount += process.prefix.pageHitCount;
        prefix.pageMissCount += process.prefix.pageMissCount;
        prefix.pageWriteCount += process.prefix.pageWriteCount;
        prefix.componentWriteCount += process.prefix.componentWriteCount;
        prefix.partialPageCount += process.prefix.partialPageCount;
        prefix.lookupFailureCount += process.prefix.lookupFailureCount;
        prefix.writeFailureCount += process.prefix.writeFailureCount;
        if (process.prefix.lastWriteFailureResult != MMC_OK) {
            prefix.lastWriteFailureResult = process.prefix.lastWriteFailureResult;
        }
        for (size_t depth = 0; depth < kMaxPrefixDepthMetrics; ++depth) {
            prefix.fullHitsByDepth[depth] += process.prefix.fullHitsByDepth[depth];
            prefix.missesByDepth[depth] += process.prefix.missesByDepth[depth];
            prefix.partialPagesByDepth[depth] += process.prefix.partialPagesByDepth[depth];
        }
        for (size_t depth = 0; depth <= kMaxPrefixDepthMetrics; ++depth) {
            prefix.contiguousPrefixLengthCount[depth] += process.prefix.contiguousPrefixLengthCount[depth];
        }
        duration = std::max(duration, process.durationSec);
        for (int i = 0; i < kOpTypeCount; ++i) {
            total[i].successCount += process.ops[i].successCount;
            total[i].failureCount += process.ops[i].failureCount;
            total[i].transportFailures += process.ops[i].transportFailures;
            total[i].timeouts += process.ops[i].timeouts;
        }
    }
    std::cout << "\nBenchmark report: queue depth/thread=" << cfg.queueDepth
              << ", completion mode=" << (cfg.waitCompletions ? "wait" : "poll")
              << ", maximum logical concurrency=" << static_cast<uint64_t>(cfg.processCount) * cfg.threadCount * cfg.queueDepth << "\n";
    if (results.size() == static_cast<size_t>(cfg.processCount)) {
        PrintWorkloadWindow(std::cout, results);
    }
    constexpr int operationColumnWidth = 14;
    constexpr int valueColumnWidth = 12;
    constexpr int metricColumnCount = 8;
    constexpr int latencyPrecision = 2;
    auto printTable = [&](LatencyHistogram (&samples)[kOpTypeCount], const char *title) {
        const auto savedFlags = std::cout.flags();
        const auto savedPrecision = std::cout.precision();
        std::cout << "\n" << title << "\n"
                  << std::left << std::setw(operationColumnWidth) << "Operation" << std::right;
        for (const char *heading : {"Samples", "Avg (us)", "P50 (us)", "P95 (us)", "P99 (us)", "P999 (us)",
                                    "Min (us)", "Max (us)"}) {
            std::cout << std::setw(valueColumnWidth) << heading;
        }
        std::cout << "\n" << std::string(operationColumnWidth + metricColumnCount * valueColumnWidth, '-') << "\n";
        std::cout << std::fixed << std::setprecision(latencyPrecision);
        for (auto type : kTimedOperations) {
            if (type == kOpExists && cfg.trace.path.empty()) continue;
            const auto histogram = samples[type].Summarize();
            std::cout << std::left << std::setw(operationColumnWidth) << bench::kOperationNames[type]
                      << std::right << std::setw(valueColumnWidth) << histogram.count
                      << std::setw(valueColumnWidth) << histogram.avgUs
                      << std::setw(valueColumnWidth) << histogram.p50Us
                      << std::setw(valueColumnWidth) << histogram.p95Us
                      << std::setw(valueColumnWidth) << histogram.p99Us
                      << std::setw(valueColumnWidth) << histogram.p999Us
                      << std::setw(valueColumnWidth) << histogram.minUs
                      << std::setw(valueColumnWidth) << histogram.maxUs << "\n";
        }
        std::cout.flags(savedFlags);
        std::cout.precision(savedPrecision);
    };
    printTable(latencies.histogram, "Client-observed RPC round-trip latency (us = microseconds)");
    printTable(latencies.submission, "Submission duration (us = microseconds; overlaps RPC latency)");
    std::cout << "\nLogical Put: success=" << total[kOpPut].successCount << " fail=" << total[kOpPut].failureCount
              << "\nWritten bytes: " << writtenBytes << "\nRPC outcomes:\n";
    for (auto type : kTimedOperations) {
        if (type == kOpExists && cfg.trace.path.empty()) continue;
        std::cout << "  " << bench::kOperationNames[type] << ": success=" << total[type].successCount
                  << " fail=" << total[type].failureCount << " transport failures=" << total[type].transportFailures
                  << " timeouts=" << total[type].timeouts << "\n";
    }
    if (cfg.workloadGenerator != kLegacyWorkloadGenerator) {
        std::cout << (cfg.trace.path.empty() ? "Get keys" : "Get pages")
                  << ": hits=" << readKeys.hits << " misses=" << readKeys.misses
                  << " errors=" << readKeys.requested - readKeys.hits - readKeys.misses << "\n";
    }
    if (cfg.workloadMode == WorkloadMode::PREFIX_TREE) {
        std::cout << "Prefix requests: " << prefix.requestCount << ", full hits=" << prefix.fullHitCount
                  << ", page hits=" << prefix.pageHitCount << ", page misses=" << prefix.pageMissCount
                  << ", page writes=" << prefix.pageWriteCount << ", component writes="
                  << prefix.componentWriteCount << ", partial pages=" << prefix.partialPageCount
                  << ", lookup failures=" << prefix.lookupFailureCount << ", write failures="
                  << prefix.writeFailureCount << "\n";
    }
    if (!cfg.trace.path.empty()) {
        std::cout << "Replayed model requests: " << replayedRequests << "\n"
                  << "Warmup traces per client: " << cfg.trace.warmupTraces << "\n"
                  << "Trace prefixes shared across clients: " << (cfg.trace.sharePrefixes ? "true" : "false") << "\n"
                  << "Trace page size: " << bench::kTracePageTokens << " tokens, " << bench::kTraceKeysPerPage
                  << " MMC keys per page\n"
                  << "Trace page bytes by model: " << nlohmann::json(cfg.trace.modelPageBytes).dump() << "\n"
                  << "Trace batch limit: " << cfg.trace.batchPages << " pages, "
                  << cfg.trace.batchPages * bench::kTraceKeysPerPage << " MMC keys\n";
    }
    const uint64_t count = total[kOpPut].successCount + total[kOpPut].failureCount +
        total[kOpGet].successCount + total[kOpGet].failureCount;
    std::cout << "Total logical ops: " << count << ", achieved logical ops/sec: " << (duration > 0 ? count / duration : 0)
              << "\nRPC timing includes submission, transport, network, server queues and processing; excludes benchmark construction and response handling.\n";
}

Result RegisterMockBm(MetaNetClient &client, uint32_t rank, uint64_t gva, uint64_t capacity, uint16_t media = MEDIA_HBM)
{
    BmRegisterRequest req;
    req.rank_ = rank;
    req.mediaType_ = {media};
    req.addr_ = {gva};
    req.capacity_ = {capacity};
    req.storageEnabled_ = false;
    Response resp;
    Result ret = client.SyncCall(req, resp, kRpcTimeoutMs);
    return ret == MMC_OK ? resp.ret_ : ret;
}

void RegisterMockBackupHandler(MetaNetClient &client)
{
    client.RegisterRetryHandler({},
                                [](const MetaReplicateRequest &request, std::vector<Result> &keyResults) -> int32_t {
                                    if (request.ops_.size() != request.keys_.size() ||
                                        request.keys_.size() != request.blobs_.size()) {
                                        keyResults.assign(request.keys_.size(), MMC_ERROR);
                                        return MMC_INVALID_PARAM;
                                    }
                                    // The benchmark has no local storage service. Acknowledge each metadata backup
                                    // so MetaService can exercise async-flush RPC without requiring a real BM.
                                    keyResults.assign(request.keys_.size(), MMC_OK);
                                    return MMC_OK;
                                },
                                {});
}

Result DoPut(MetaNetClient &client, const std::string &key, uint32_t rank, uint64_t blobSize)
{
    uint64_t operateId = GenerateOperateId(rank);
    AllocRequest allocReq;
    allocReq.key_ = key;
    allocReq.options_ = AllocOptions(blobSize, 1, MEDIA_HBM, {rank}, 0);
    allocReq.operateId_ = operateId;
    allocReq.rankId_ = rank;
    AllocResponse allocResp;
    if (client.SyncCall(allocReq, allocResp, kRpcTimeoutMs) != MMC_OK)
        return MMC_ERROR;
    if (allocResp.result_ != MMC_OK)
        return allocResp.result_;
    if (allocResp.blobs_.empty())
        return MMC_ERROR;
    auto &blob = allocResp.blobs_[0];
    UpdateRequest updateReq(MMC_WRITE_OK, key, blob.rank_, blob.mediaType_, operateId);
    Response updateResp;
    Result ret = client.SyncCall(updateReq, updateResp, kRpcTimeoutMs);
    return ret == MMC_OK ? updateResp.ret_ : ret;
}

template<typename KeyAt>
Result WarmupKeys(MetaNetClient &client, const BenchConfig &cfg, uint32_t rank, KeyAt keyAt)
{
    using Clock = std::chrono::steady_clock;
    const int64_t keyCount = cfg.warmupKeyCount;
    const int64_t start = rank * keyCount / cfg.processCount;
    const int64_t end = (rank + 1) * keyCount / cfg.processCount;
    if (start == end) {
        return MMC_OK;
    }

    const auto total = static_cast<size_t>(end - start);
    TermLog("[client %u] Warmup progress: 0/%zu keys written\n", rank, total);
    auto nextReport = Clock::now() + kProgressReportInterval;
    for (auto index = start; index < end; ++index) {
        const auto &key = keyAt(index);
        const auto result = DoPut(client, key, rank, cfg.blobSize);
        if (result != MMC_OK) {
            TermLog("[client %u] Warmup Put failed for %s: %d\n", rank, key.c_str(), result);
            return result;
        }
        const auto written = static_cast<size_t>(index + 1 - start);
        const auto now = Clock::now();
        if (written < total && now >= nextReport) {
            TermLog("[client %u] Warmup progress: %zu/%zu keys written\n", rank, written, total);
            nextReport = now + kProgressReportInterval;
        }
    }
    TermLog("[client %u] Warmup complete: %zu/%zu keys written\n", rank, total, total);
    return MMC_OK;
}

struct WorkloadOperation {
    bool put;
    std::vector<std::string> keys;
};

class WorkloadStream {
public:
    virtual ~WorkloadStream() = default;
    // An empty optional ends issuance. Each operation must contain at least one key.
    virtual std::optional<WorkloadOperation> Next() = 0;
    // Called once per issued operation, after Update for a successful Put.
    virtual void OnCompletion(const WorkloadOperation &, bool) {}
};

class WorkloadGenerator {
public:
    virtual ~WorkloadGenerator() = default;
    virtual Result Warmup(MetaNetClient &client) = 0;
    // Called by each worker after the startup barrier. Each stream owns its mutable state.
    virtual std::unique_ptr<WorkloadStream>
    CreateStream(int threadIndex, std::chrono::steady_clock::time_point workloadStart) const = 0;
};

// Fixed mock SHA-256 shared by synthetic and replay keys.
constexpr char kKeyHexSegment[] = "2e3f71ee82c2e0f4c0e5dbe107b92d368cc34dc724c15dee5862abec4d25f437";
constexpr size_t kSha256HexLength = 64;
static_assert(sizeof(kKeyHexSegment) - 1 == kSha256HexLength);

class LegacyWorkloadStream final : public WorkloadStream {
public:
    LegacyWorkloadStream(const BenchConfig &cfg, const std::vector<std::string> &readKeys,
                         const std::string &putPrefix)
        : readKeys_(readKeys), putPrefix_(putPrefix), remaining_(cfg.opsPerThread), putPercent_(cfg.putPercent),
          rng_(std::random_device{}()), batchSize_(cfg.minBatch, cfg.maxBatch),
          readIndex_(0, static_cast<int>(readKeys.size()) - 1), ratio_(1, kPercentileDivisor)
    {}

    std::optional<WorkloadOperation> Next() override
    {
        if (remaining_ == 0) {
            return std::nullopt;
        }
        --remaining_;
        WorkloadOperation operation{ratio_(rng_) <= putPercent_, {}};
        const int size = batchSize_(rng_);
        for (int keyIndex = 0; keyIndex < size; ++keyIndex) {
            operation.keys.push_back(operation.put ? MakePutKey() : readKeys_[readIndex_(rng_)]);
        }
        return operation;
    }

private:
    std::string MakePutKey()
    {
        constexpr size_t maxCounterDecimalDigits = 20;
        std::string key;
        key.reserve(putPrefix_.size() + maxCounterDecimalDigits);
        key.append(putPrefix_).append(std::to_string(putCounter_++));
        return key;
    }

    const std::vector<std::string> &readKeys_;
    const std::string &putPrefix_;
    int remaining_;
    const int putPercent_;
    std::mt19937 rng_;
    std::uniform_int_distribution<int> batchSize_;
    std::uniform_int_distribution<int> readIndex_;
    std::uniform_int_distribution<int> ratio_;
    uint64_t putCounter_ = 0;
};

class LegacyWorkloadGenerator final : public WorkloadGenerator {
public:
    LegacyWorkloadGenerator(const BenchConfig &cfg, uint32_t rank) : cfg_(cfg), rank_(rank)
    {
        // With warmup disabled, preserve reads of the missing key at index zero.
        const int readKeyCount = std::max(1, cfg.warmupKeyCount);
        readKeys_.reserve(static_cast<size_t>(readKeyCount));
        for (int index = 0; index < readKeyCount; ++index) {
            readKeys_.push_back(std::string("bench_key_") + kKeyHexSegment + "_" + std::to_string(index));
        }
        putPrefixes_.reserve(static_cast<size_t>(cfg.threadCount));
        for (int threadIndex = 0; threadIndex < cfg.threadCount; ++threadIndex) {
            putPrefixes_.push_back(std::string("bench_") + kKeyHexSegment + "_p" + std::to_string(rank) +
                                   "_t" + std::to_string(threadIndex) + "_");
        }
    }

    Result Warmup(MetaNetClient &client) override
    {
        return WarmupKeys(client, cfg_, rank_, [this](int64_t index) -> const std::string & {
            return readKeys_[static_cast<size_t>(index)];
        });
    }

    std::unique_ptr<WorkloadStream> CreateStream(int threadIndex,
                                                 std::chrono::steady_clock::time_point) const override
    {
        return std::make_unique<LegacyWorkloadStream>(cfg_, readKeys_, putPrefixes_[threadIndex]);
    }

private:
    const BenchConfig &cfg_;
    const uint32_t rank_;
    std::vector<std::string> readKeys_;
    std::vector<std::string> putPrefixes_;
};

std::string MakeRandomKey(uint32_t index)
{
    return std::string("bench_random_") + kKeyHexSegment + "_" + std::to_string(index);
}

class RandomWorkloadStream final : public WorkloadStream {
public:
    RandomWorkloadStream(const BenchConfig &cfg, std::chrono::steady_clock::time_point workloadStart)
        : cfg_(cfg), workloadStart_(workloadStart), remaining_(cfg.opsPerThread),
          sampler_(cfg.keySpaceSize, cfg.zipfTheta), batchSize_(cfg.minBatch, cfg.maxBatch)
    {}

    std::optional<WorkloadOperation> Next() override
    {
        if (remaining_ == 0) {
            return std::nullopt;
        }
        --remaining_;
        WorkloadOperation operation{cfg_.workloadGenerator == kRandomWrite ||
            (cfg_.workloadGenerator == kRandomMixed && ratio_(rng_) <= cfg_.putPercent), {}};
        const auto count = batchSize_(rng_);
        const auto elapsed = cfg_.hotShiftMs == 0 ? 0 : std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - workloadStart_).count();
        operation.keys.reserve(count);
        for (const auto index : sampler_.Sample(count, rng_)) {
            const auto key = cfg_.hotShiftMs == 0 ? index :
                bench::RotateKey(index, cfg_.keySpaceSize, elapsed, cfg_.hotShiftMs, cfg_.hotShiftKeys);
            operation.keys.push_back(MakeRandomKey(key));
        }
        return operation;
    }

private:
    const BenchConfig &cfg_;
    std::chrono::steady_clock::time_point workloadStart_;
    int remaining_;
    bench::RandomKeySampler sampler_;
    std::mt19937 rng_{std::random_device{}()};
    std::uniform_int_distribution<int> batchSize_;
    std::uniform_int_distribution<int> ratio_{1, kPercentileDivisor};
};

class RandomWorkloadGenerator final : public WorkloadGenerator {
public:
    RandomWorkloadGenerator(const BenchConfig &cfg, uint32_t rank) : cfg_(cfg), rank_(rank) {}

    Result Warmup(MetaNetClient &client) override
    {
        return WarmupKeys(client, cfg_, rank_, MakeRandomKey);
    }

    std::unique_ptr<WorkloadStream> CreateStream(int, std::chrono::steady_clock::time_point workloadStart) const override
    {
        return std::make_unique<RandomWorkloadStream>(cfg_, workloadStart);
    }

private:
    const BenchConfig &cfg_;
    uint32_t rank_;
};

std::unique_ptr<WorkloadGenerator> CreateWorkloadGenerator(const BenchConfig &cfg, uint32_t rank)
{
    if (cfg.workloadGenerator == kLegacyWorkloadGenerator) {
        return std::make_unique<LegacyWorkloadGenerator>(cfg, rank);
    }
    return std::make_unique<RandomWorkloadGenerator>(cfg, rank);
}

Result FinishRead(MetaNetClient &client, const std::string &key, const std::vector<MmcMemBlobDesc> &blobs,
                  uint64_t operateId)
{
    if (blobs.empty()) {
        return MMC_OK;
    }
    BatchUpdateRequest updateReq{};
    for (const auto &blob : blobs) {
        updateReq.keys_.push_back(key);
        updateReq.ranks_.push_back(blob.rank_);
        updateReq.mediaTypes_.push_back(blob.mediaType_);
        updateReq.actionResults_.push_back(MMC_READ_FINISH);
        updateReq.operateIds_.push_back(operateId);
    }
    BatchUpdateResponse updateResp;
    return client.SyncCall(updateReq, updateResp, kRpcTimeoutMs);
}

Result FinishBatchRead(MetaNetClient &client, const std::vector<std::string> &keys, const BatchAllocResponse &response,
                       uint64_t operateId)
{
    if (response.blobs_.size() != keys.size()) {
        return MMC_ERROR;
    }
    BatchUpdateRequest updateReq{};
    for (size_t index = 0; index < keys.size(); ++index) {
        for (const auto &blob : response.blobs_[index]) {
            updateReq.keys_.push_back(keys[index]);
            updateReq.ranks_.push_back(blob.rank_);
            updateReq.mediaTypes_.push_back(blob.mediaType_);
            updateReq.actionResults_.push_back(MMC_READ_FINISH);
            updateReq.operateIds_.push_back(operateId);
        }
    }
    if (updateReq.keys_.empty()) {
        return MMC_OK;
    }
    BatchUpdateResponse updateResp;
    return client.SyncCall(updateReq, updateResp, kRpcTimeoutMs);
}

Result DoGet(MetaNetClient &client, const std::string &key, uint32_t rank)
{
    const uint64_t operateId = GenerateOperateId(rank);
    GetRequest req(key, rank, operateId, true);
    AllocResponse resp;
    const Result getRet = client.SyncCall(req, resp, kRpcTimeoutMs);
    if (getRet != MMC_OK) {
        return getRet;
    }
    return FinishRead(client, key, resp.blobs_, operateId);
}

Result DoBatchGet(MetaNetClient &client, const std::vector<std::string> &keys, uint32_t rank)
{
    const uint64_t operateId = GenerateOperateId(rank);
    BatchGetRequest req(keys, rank, operateId);
    BatchAllocResponse resp;
    const Result getRet = client.SyncCall(req, resp, kRpcTimeoutMs);
    if (getRet != MMC_OK) {
        return getRet;
    }
    return FinishBatchRead(client, keys, resp, operateId);
}

Result DoBatchGetResults(MetaNetClient &client, const std::vector<std::string> &keys, uint32_t rank,
                         std::vector<Result> &results)
{
    const uint64_t operateId = GenerateOperateId(rank);
    BatchGetRequest req(keys, rank, operateId);
    BatchAllocResponse resp;
    const Result ret = client.SyncCall(req, resp, kRpcTimeoutMs);
    if (ret != MMC_OK) {
        return ret;
    }
    if (resp.results_.size() != keys.size()) {
        return MMC_ERROR;
    }
    const Result finishRet = FinishBatchRead(client, keys, resp, operateId);
    if (finishRet != MMC_OK) {
        return finishRet;
    }
    results = std::move(resp.results_);
    return MMC_OK;
}

Result DoBatchPutWithParents(MetaNetClient &client, const std::vector<std::string> &keys,
                             const std::vector<std::string> &parents, uint32_t rank, uint64_t blobSize,
                             size_t *writtenComponentCount = nullptr)
{
    if (writtenComponentCount != nullptr) {
        *writtenComponentCount = 0;
    }
    if (keys.empty() || parents.empty() || keys.size() % parents.size() != 0) {
        return MMC_INVALID_PARAM;
    }

    const uint64_t operateId = GenerateOperateId(rank);
    std::vector<AllocOptions> options;
    options.reserve(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        options.emplace_back(blobSize, 1, MEDIA_HBM, std::vector<uint32_t>{rank}, 0);
    }
    BatchAllocWithParentsRequest allocReq(keys, parents, options, 0, operateId, rank);
    BatchAllocResponse allocResp;
    const Result allocRet = client.SyncCall(allocReq, allocResp, kRpcTimeoutMs);
    if (allocRet != MMC_OK || allocResp.results_.size() != keys.size() || allocResp.blobs_.size() != keys.size()) {
        return allocRet == MMC_OK ? MMC_ERROR : allocRet;
    }

    Result allocationFailure = MMC_OK;
    size_t successfulAllocations = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (allocResp.results_[i] == MMC_OK) {
            if (allocResp.blobs_[i].empty()) {
                allocationFailure = MMC_ERROR;
                break;
            }
            continue;
        }
        if (allocResp.results_[i] != MMC_DUPLICATED_OBJECT) {
            allocationFailure = allocResp.results_[i];
            break;
        }
    }

    // Every successful allocation must complete its write lease, including a request that ultimately fails because a
    // later component could not be allocated. This prevents a failed partial request from leaving allocated entries
    // unreadable until lease expiry.
    const BlobActionResult updateAction = allocationFailure == MMC_OK ? MMC_WRITE_OK : MMC_WRITE_FAIL;
    BatchUpdateRequest updateReq{};
    for (size_t i = 0; i < keys.size(); ++i) {
        if (allocResp.results_[i] != MMC_OK) {
            continue;
        }
        for (const auto &blob : allocResp.blobs_[i]) {
            updateReq.keys_.push_back(keys[i]);
            updateReq.ranks_.push_back(blob.rank_);
            updateReq.mediaTypes_.push_back(blob.mediaType_);
            updateReq.actionResults_.push_back(updateAction);
            updateReq.operateIds_.push_back(operateId);
        }
        ++successfulAllocations;
    }
    if (updateReq.keys_.empty()) {
        return allocationFailure;
    }
    BatchUpdateResponse updateResp;
    const Result updateRet = client.SyncCall(updateReq, updateResp, kRpcTimeoutMs);
    if (updateRet != MMC_OK) {
        return updateRet;
    }
    if (updateResp.results_.size() != updateReq.keys_.size()) {
        return MMC_ERROR;
    }
    for (const Result result : updateResp.results_) {
        if (result != MMC_OK) {
            return result;
        }
    }
    if (allocationFailure != MMC_OK) {
        return allocationFailure;
    }
    if (writtenComponentCount != nullptr) {
        *writtenComponentCount = successfulAllocations;
    }
    return MMC_OK;
}

Result DoBatchPutLegacy(MetaNetClient &client, const std::vector<std::string> &keys, uint32_t rank, uint64_t blobSize,
                        size_t *writtenComponentCount = nullptr)
{
    if (writtenComponentCount != nullptr) {
        *writtenComponentCount = 0;
    }
    if (keys.empty()) {
        return MMC_INVALID_PARAM;
    }
    const uint64_t operateId = GenerateOperateId(rank);
    std::vector<AllocOptions> options;
    options.reserve(keys.size());
    for (size_t index = 0; index < keys.size(); ++index) {
        options.emplace_back(blobSize, 1, MEDIA_HBM, std::vector<uint32_t>{rank}, 0);
    }
    BatchAllocRequest allocReq(keys, options, 0, operateId, rank);
    BatchAllocResponse allocResp;
    const Result allocRet = client.SyncCall(allocReq, allocResp, kRpcTimeoutMs);
    if (allocRet != MMC_OK || allocResp.results_.size() != keys.size() || allocResp.blobs_.size() != keys.size()) {
        return allocRet == MMC_OK ? MMC_ERROR : allocRet;
    }

    Result allocationFailure = MMC_OK;
    for (size_t index = 0; index < keys.size(); ++index) {
        if (allocResp.results_[index] == MMC_OK) {
            if (allocResp.blobs_[index].empty()) {
                allocationFailure = MMC_ERROR;
                break;
            }
        } else if (allocResp.results_[index] != MMC_DUPLICATED_OBJECT) {
            allocationFailure = allocResp.results_[index];
            break;
        }
    }

    const BlobActionResult updateAction = allocationFailure == MMC_OK ? MMC_WRITE_OK : MMC_WRITE_FAIL;
    BatchUpdateRequest updateReq{};
    size_t successfulAllocations = 0;
    for (size_t index = 0; index < keys.size(); ++index) {
        if (allocResp.results_[index] != MMC_OK) {
            continue;
        }
        for (const auto &blob : allocResp.blobs_[index]) {
            updateReq.keys_.push_back(keys[index]);
            updateReq.ranks_.push_back(blob.rank_);
            updateReq.mediaTypes_.push_back(blob.mediaType_);
            updateReq.actionResults_.push_back(updateAction);
            updateReq.operateIds_.push_back(operateId);
        }
        ++successfulAllocations;
    }
    if (updateReq.keys_.empty()) {
        return allocationFailure;
    }
    BatchUpdateResponse updateResp;
    const Result updateRet = client.SyncCall(updateReq, updateResp, kRpcTimeoutMs);
    if (updateRet != MMC_OK || updateResp.results_.size() != updateReq.keys_.size()) {
        return updateRet == MMC_OK ? MMC_ERROR : updateRet;
    }
    for (const Result result : updateResp.results_) {
        if (result != MMC_OK) {
            return result;
        }
    }
    if (allocationFailure != MMC_OK) {
        return allocationFailure;
    }
    if (writtenComponentCount != nullptr) {
        *writtenComponentCount = successfulAllocations;
    }
    return MMC_OK;
}

struct PrefixRequestOutcome {
    Result ret{MMC_ERROR};
    uint64_t pageHits{0};
    uint64_t pageMisses{0};
    uint64_t pageWrites{0};
    uint64_t componentWrites{0};
    uint64_t partialPages{0};
    size_t contiguousPrefixLength{0};
    std::array<uint64_t, kMaxPrefixDepthMetrics> fullHitsByDepth{};
    std::array<uint64_t, kMaxPrefixDepthMetrics> missesByDepth{};
    std::array<uint64_t, kMaxPrefixDepthMetrics> partialPagesByDepth{};
};

PrefixRequestOutcome DoPrefixRequest(MetaNetClient &client, const ock::mmc::bench::PrefixWorkload &workload,
                                       const ock::mmc::bench::PrefixRequest &request, uint32_t rank, uint64_t blobSize,
                                      PrefixAllocationMode allocationMode)
{
    PrefixRequestOutcome outcome;
    if (request.pages.empty()) {
        outcome.ret = MMC_INVALID_PARAM;
        return outcome;
    }
    const std::vector<std::string> keys = workload.MakePageMajorPhysicalKeys(request);
    if (keys.empty() || keys.size() % request.pages.size() != 0) {
        outcome.ret = MMC_INVALID_PARAM;
        return outcome;
    }
    std::vector<Result> getResults;
    outcome.ret = DoBatchGetResults(client, keys, rank, getResults);
    if (outcome.ret != MMC_OK) {
        return outcome;
    }

    const size_t componentCount = keys.empty() ? 0 : keys.size() / request.pages.size();
    size_t cachedPageCount = 0;
    bool contiguousPrefix = true;
    for (size_t pageIndex = 0; pageIndex < request.pages.size(); ++pageIndex) {
        size_t readableComponents = 0;
        for (size_t componentIndex = 0; componentIndex < componentCount; ++componentIndex) {
            if (getResults[pageIndex * componentCount + componentIndex] == MMC_OK) {
                ++readableComponents;
            }
        }
        if (readableComponents == componentCount) {
            if (pageIndex < kMaxPrefixDepthMetrics) {
                ++outcome.fullHitsByDepth[pageIndex];
            }
            if (contiguousPrefix) {
                ++cachedPageCount;
                ++outcome.pageHits;
            }
            continue;
        }
        if (pageIndex < kMaxPrefixDepthMetrics) {
            ++outcome.missesByDepth[pageIndex];
            if (readableComponents != 0) {
                ++outcome.partialPagesByDepth[pageIndex];
            }
        }
        if (contiguousPrefix) {
            if (readableComponents != 0) {
                ++outcome.partialPages;
            }
            contiguousPrefix = false;
        }
    }
    outcome.contiguousPrefixLength = cachedPageCount;
    outcome.pageMisses = request.pages.size() - cachedPageCount;
    if (cachedPageCount == request.pages.size()) {
        outcome.ret = MMC_OK;
        return outcome;
    }

    const ock::mmc::bench::PhysicalWritePlan writePlan = workload.MakeWritePlan(request, cachedPageCount);
    size_t writtenComponentCount = 0;
    outcome.ret = allocationMode == PrefixAllocationMode::LEGACY
                      ? DoBatchPutLegacy(client, writePlan.keys, rank, blobSize, &writtenComponentCount)
                      : DoBatchPutWithParents(client, writePlan.keys, writePlan.parents, rank, blobSize,
                                              &writtenComponentCount);
    if (outcome.ret == MMC_OK) {
        outcome.pageWrites = request.pages.size() - cachedPageCount;
        outcome.componentWrites = writtenComponentCount;
    }
    return outcome;
}

void AddPrefixOutcome(ThreadStats::PrefixStats &stats, const PrefixRequestOutcome &outcome)
{
    ++stats.requestCount;
    stats.pageHitCount += outcome.pageHits;
    stats.pageMissCount += outcome.pageMisses;
    stats.pageWriteCount += outcome.pageWrites;
    stats.componentWriteCount += outcome.componentWrites;
    stats.partialPageCount += outcome.partialPages;
    const size_t boundedPrefixLength = std::min(outcome.contiguousPrefixLength, kMaxPrefixDepthMetrics);
    ++stats.contiguousPrefixLengthCount[boundedPrefixLength];
    for (size_t depth = 0; depth < kMaxPrefixDepthMetrics; ++depth) {
        stats.fullHitsByDepth[depth] += outcome.fullHitsByDepth[depth];
        stats.missesByDepth[depth] += outcome.missesByDepth[depth];
        stats.partialPagesByDepth[depth] += outcome.partialPagesByDepth[depth];
    }
    if (outcome.ret != MMC_OK) {
        if (outcome.pageHits == 0 && outcome.pageMisses == 0) {
            ++stats.lookupFailureCount;
        } else {
            ++stats.writeFailureCount;
            stats.lastWriteFailureResult = outcome.ret;
        }
    } else if (outcome.pageMisses == 0) {
        ++stats.fullHitCount;
    }
}


void RunPrefixWorker(MetaNetClient &client, const BenchConfig &cfg, ThreadStats &stats, int threadIndex,
                     uint32_t rank, const ock::mmc::bench::PrefixWorkload &workload)
{
    for (int operation = 0; operation < cfg.opsPerThread; ++operation) {
        const uint64_t requestId =
            (static_cast<uint64_t>(rank) * static_cast<uint64_t>(cfg.threadCount) +
             static_cast<uint64_t>(threadIndex)) *
                static_cast<uint64_t>(cfg.opsPerThread) +
            static_cast<uint64_t>(operation);
        const auto request = workload.MakeRequest(requestId);
        const auto startUs = NowUs();
        const auto outcome =
            DoPrefixRequest(client, workload, request, rank, cfg.blobSize, cfg.prefixAllocationMode);
        const auto endUs = NowUs();
        if (outcome.ret == MMC_OK) {
            ++stats.successCount[kOpGet];
        } else {
            ++stats.failureCount[kOpGet];
        }
        stats.RecordResponse(kOpGet, static_cast<double>(endUs - startUs));
        AddPrefixOutcome(stats.prefix, outcome);
    }
}

template<typename ResponseType>
bool DecodeResponse(const std::string &bytes, ResponseType &response)
{
    try {
        NetMsgUnpacker unpacker(bytes);
        if (response.Deserialize(unpacker) != MMC_OK) return false;
        // Some existing message deserializers do not propagate field read failures.
        // Canonical reserialization detects truncated or otherwise malformed payloads.
        NetMsgPacker verified;
        return response.Serialize(verified) == MMC_OK && verified.String() == bytes;
    } catch (const std::exception &) {
        return false;
    }
}

struct PendingOperation : WorkloadOperation {
    explicit PendingOperation(WorkloadOperation &&operation) : WorkloadOperation(std::move(operation)) {}

    bool batch;
    bool failed{false};
    OpType stage;
    uint64_t operateId;
    size_t updateCount{0};
    double start{0};
};

void RunWorkload(bench::AsyncTransport &transport, const BenchConfig &cfg, const WorkloadGenerator &generator,
                 ThreadStats &stats, int threadIndex, uint32_t rank,
                 std::chrono::steady_clock::time_point workloadStart, std::atomic<uint32_t> *queueDepth = nullptr)
{
    bench::CompletionQueue queue;
    std::unordered_map<uint32_t, PendingOperation> pending;
    const auto publishDepth = [&]() {
        if (queueDepth != nullptr) {
            queueDepth->store(static_cast<uint32_t>(pending.size()), std::memory_order_relaxed);
        }
    };
    auto stream = generator.CreateStream(threadIndex, workloadStart);
    const bool randomWorkload = cfg.workloadGenerator != kLegacyWorkloadGenerator;
    const uint32_t allocFlags = randomWorkload ? ALLOC_FLAGS_GVA_MALLOC_MASK : 0;
    bool exhausted = false;
    auto finish = [&](const PendingOperation &operation, bool ok) {
        if (operation.put) {
            (ok ? stats.successCount[kOpPut] : stats.failureCount[kOpPut])++;
        }
        stream->OnCompletion(operation, ok);
    };
    auto submit = [&](PendingOperation operation, const auto &request) {
        NetMsgPacker packer;
        if (request.Serialize(packer) != MMC_OK) {
            stats.failureCount[operation.stage]++;
            finish(operation, false);
            return;
        }
        const std::string bytes = packer.String();
        uint32_t sequence = transport.Register(queue);
        if (sequence == 0) {
            stats.failureCount[operation.stage]++;
            stats.transportFailures[operation.stage]++;
            finish(operation, false);
            return;
        }
        pending.emplace(sequence, std::move(operation));
        publishDepth();
        auto &entry = pending.at(sequence);
        double end = 0;
        int result = transport.Send(sequence, request.msgId, bytes, entry.start, end);
        stats.submission[entry.stage].Record(end - entry.start);
        if (result == MMC_OK && stats.metrics != nullptr && (entry.stage == kOpAlloc || entry.stage == kOpGet)) {
            stats.metrics->Submit(entry.put ? bench::RequestKind::PUT : bench::RequestKind::GET,
                                  entry.keys.size() * cfg.blobSize);
        }
        if (result != MMC_OK) {
            transport.Cancel(sequence);
            queue.Push({sequence, end, result, {}});
        }
    };
    while (!exhausted || !pending.empty()) {
        if (transport.Failed()) {
            for (const auto &entry : pending) {
                stats.failureCount[entry.second.stage]++;
                stats.transportFailures[entry.second.stage]++;
                finish(entry.second, false);
                transport.Cancel(entry.first);
            }
            pending.clear();
            publishDepth();
            break;
        }
        while (!exhausted && pending.size() < static_cast<size_t>(cfg.queueDepth)) {
            auto next = stream->Next();
            if (!next) {
                exhausted = true;
                break;
            }
            PendingOperation operation(std::move(*next));
            operation.stage = operation.put ? kOpAlloc : kOpGet;
            operation.operateId = GenerateOperateId(rank);
            operation.batch = operation.keys.size() > 1;
            if (randomWorkload && !operation.put) {
                stats.readKeys.requested += operation.keys.size();
            }
            if (operation.put) {
                std::vector<AllocOptions> options(operation.keys.size(),
                    AllocOptions(cfg.blobSize, 1, MEDIA_HBM, {rank}, allocFlags));
                if (operation.batch) {
                    submit(operation, BatchAllocRequest(operation.keys, options, allocFlags, operation.operateId, rank));
                } else {
                    submit(operation, AllocRequest(operation.keys[0], options[0], operation.operateId, rank));
                }
            } else if (operation.batch) {
                submit(operation, BatchGetRequest(operation.keys, rank, operation.operateId));
            } else {
                submit(operation, GetRequest(operation.keys[0], rank, operation.operateId, true));
            }
        }
        double deadline = bench::ClockUs() + cfg.rpcTimeoutMs * 1000.0;
        for (const auto &entry : pending) deadline = std::min(deadline, entry.second.start + cfg.rpcTimeoutMs * 1000.0);
        if (pending.empty()) continue;
        auto completions = queue.Drain(cfg.waitCompletions, deadline);
        for (auto &completion : completions) {
            auto found = pending.find(completion.sequence);
            if (found == pending.end()) continue;
            PendingOperation operation = std::move(found->second);
            pending.erase(found);
            publishDepth();
            bool ok = completion.result == MMC_OK && !completion.bytes.empty();
            BatchUpdateRequest update;
            if (ok) {
                stats.RecordResponse(operation.stage, completion.arrival - operation.start);
                if (operation.stage == kOpUpdate || operation.stage == kOpReadFinish) {
                    if (operation.batch || operation.stage == kOpReadFinish) {
                        BatchUpdateResponse response;
                        ok = DecodeResponse(completion.bytes, response) &&
                             response.results_.size() == operation.updateCount;
                        if (ok) {
                            ok = stats.CheckUpdates(response.results_, operation.stage == kOpUpdate ? cfg.blobSize : 0);
                        }
                    } else {
                        Response response;
                        ok = DecodeResponse(completion.bytes, response) && response.ret_ == MMC_OK;
                        if (ok && stats.metrics != nullptr) {
                            stats.metrics->Commit(cfg.blobSize);
                        }
                    }
                } else {
                    BatchAllocResponse response;
                    if (operation.batch) {
                        ok = DecodeResponse(completion.bytes, response) && response.results_.size() == operation.keys.size() &&
                            response.blobs_.size() == operation.keys.size();
                    } else {
                        AllocResponse single;
                        ok = DecodeResponse(completion.bytes, single);
                        response.results_ = {single.result_};
                        response.blobs_ = {single.blobs_};
                    }
                    if (ok) {
                        for (size_t i = 0; i < operation.keys.size(); ++i) {
                            const auto result = response.results_[i];
                            const bool hasBlob = !response.blobs_[i].empty();
                            if (randomWorkload && !operation.put) {
                                stats.readKeys.hits += result == MMC_OK && hasBlob;
                                stats.readKeys.misses += result == MMC_UNMATCHED_KEY && !hasBlob;
                            }
                            if (result != MMC_OK || !hasBlob) { ok = false; continue; }
                            for (const auto &blob : response.blobs_[i]) {
                                update.keys_.push_back(operation.keys[i]);
                                update.ranks_.push_back(blob.rank_);
                                update.mediaTypes_.push_back(blob.mediaType_);
                                update.operateIds_.push_back(operation.operateId);
                                update.actionResults_.push_back(operation.put ? MMC_WRITE_OK : MMC_READ_FINISH);
                            }
                        }
                    }
                }
            } else stats.transportFailures[operation.stage]++;
            (ok ? stats.successCount[operation.stage] : stats.failureCount[operation.stage])++;
            operation.failed = operation.failed || !ok;
            if (!update.keys_.empty()) {
                operation.updateCount = update.keys_.size();
                operation.stage = operation.put ? kOpUpdate : kOpReadFinish;
                if (operation.batch || !operation.put) submit(operation, update);
                else submit(operation, UpdateRequest(MMC_WRITE_OK, update.keys_[0], update.ranks_[0],
                    update.mediaTypes_[0], operation.operateId));
            } else {
                finish(operation, !operation.failed);
            }
        }
        for (auto it = pending.begin(); it != pending.end();) {
            if (bench::ClockUs() - it->second.start < cfg.rpcTimeoutMs * 1000.0) { ++it; continue; }
            transport.Cancel(it->first);
            stats.timeouts[it->second.stage]++;
            stats.failureCount[it->second.stage]++;
            finish(it->second, false);
            it = pending.erase(it);
            publishDepth();
        }
    }
}

bool WaitTraceDelay(std::chrono::steady_clock::duration delay)
{
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + delay;
    constexpr auto stopPollInterval = std::chrono::milliseconds(100);
    while (gStopSignal == 0) {
        const auto now = Clock::now();
        if (now >= deadline) {
            return true;
        }
        std::this_thread::sleep_until(std::min(deadline, now + stopPollInterval));
    }
    return false;
}

struct TracePages {
    std::string prefix;
    std::vector<uint64_t> ids;
    uint64_t pageBytes;
};

struct TraceBatch {
    BatchUpdateRequest update;
    uint64_t objectBytes = 0;
    size_t pages = 0;
    bool stop = false;
    bool ok = true;
};

class TraceCacheClient {
public:
    TraceCacheClient(bench::AsyncTransport &transport, const BenchConfig &cfg, ThreadStats &stats, uint32_t rank,
                     std::atomic<uint32_t> *depth)
        : transport_(transport), cfg_(cfg), stats_(stats), rank_(rank), depth_(depth),
          rankSuffix_(cfg.trace.sharePrefixes ? "" : ":client:" + std::to_string(rank))
    {}

    TraceBatch BeginRead(const TracePages &pages, size_t offset)
    {
        auto batch = MakeBatch(pages, offset);
        TraceBatch read;
        BatchIsExistResponse exist;
        if (!CheckExists(batch, exist)) {
            read.ok = false;
            return read;
        }
        const auto firstMiss = std::find(exist.results_.begin(), exist.results_.end(), MMC_UNMATCHED_KEY);
        read.stop = firstMiss != exist.results_.end();
        // A missing V also disqualifies the preceding K from the prefix.
        const auto prefixPages = static_cast<size_t>(firstMiss - exist.results_.begin()) / bench::kTraceKeysPerPage;
        batch.resize(prefixPages * bench::kTraceKeysPerPage);
        if (batch.empty()) {
            return read;
        }

        const auto operateId = GenerateOperateId(rank_);
        BatchAllocResponse get;
        if (!Call(kOpGet, BatchGetRequest(batch, rank_, operateId, MEDIA_DRAM), get,
                  [&](const auto &reply) { return HasBatchShape(reply, batch.size()); })) {
            read.ok = false;
            return read;
        }
        size_t prefixKeys = 0;
        for (size_t i = 0; i < batch.size(); ++i) {
            if (get.results_[i] == MMC_OK && !get.blobs_[i].empty()) {
                if (prefixKeys == i) {
                    ++prefixKeys;
                }
                // A race may leave leases beyond the first gap. Finish those as well.
                AppendUpdates(read.update, batch[i], get.blobs_[i], operateId, MMC_READ_FINISH);
            } else if (get.results_[i] != MMC_UNMATCHED_KEY || !get.blobs_[i].empty()) {
                read.ok = false;
            }
        }
        read.pages = prefixKeys / bench::kTraceKeysPerPage;
        read.stop = read.stop || read.pages < prefixPages;
        return read;
    }

    bool FinishRead(const TraceBatch &read)
    {
        return Update(kOpReadFinish, read.update) && read.ok;
    }

    TraceBatch BeginWrite(const TracePages &pages, size_t offset)
    {
        const auto candidates = MakeBatch(pages, offset);
        TraceBatch write;
        // Advance over all candidate pages, including pages with one or both objects already cached.
        write.pages = candidates.size() / bench::kTraceKeysPerPage;
        BatchIsExistResponse exist;
        if (!CheckExists(candidates, exist)) {
            write.ok = false;
            return write;
        }
        std::vector<std::string> batch;
        batch.reserve(candidates.size());
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (exist.results_[i] == MMC_UNMATCHED_KEY) {
                batch.push_back(candidates[i]);
            }
        }
        if (batch.empty()) {
            return write;
        }
        const auto operateId = GenerateOperateId(rank_);
        // The default batch-put flags leave existing objects untouched on a concurrent allocation.
        constexpr uint32_t putFlags = 0;
        constexpr uint32_t copies = 1;
        write.objectBytes = pages.pageBytes / bench::kTraceKeysPerPage;
        const std::vector<AllocOptions> options(batch.size(),
            AllocOptions(write.objectBytes, copies, MEDIA_DRAM, {rank_}, putFlags));
        BatchAllocResponse alloc;
        write.ok = Call(kOpAlloc, BatchAllocRequest(batch, options, putFlags, operateId, rank_),
            alloc, [&](const auto &reply) { return HasBatchShape(reply, batch.size()); });
        if (write.ok) {
            for (size_t i = 0; i < batch.size(); ++i) {
                if (alloc.results_[i] == MMC_OK && !alloc.blobs_[i].empty()) {
                    AppendUpdates(write.update, batch[i], alloc.blobs_[i], operateId, MMC_WRITE_OK);
                } else if (alloc.results_[i] != MMC_DUPLICATED_OBJECT || !alloc.blobs_[i].empty()) {
                    write.ok = false;
                }
            }
        }
        return write;
    }

    void FinishWrite(TraceBatch &write, bool transferred)
    {
        if (!transferred) {
            std::fill(write.update.actionResults_.begin(), write.update.actionResults_.end(), MMC_WRITE_FAIL);
        }
        const bool ok = Update(kOpUpdate, write.update, transferred ? write.objectBytes : 0) && write.ok && transferred;
        (ok ? stats_.successCount[kOpPut] : stats_.failureCount[kOpPut])++;
    }

private:
    template<typename Request, typename Reply, typename Validate>
    bool Call(OpType type, const Request &request, Reply &reply, Validate validate)
    {
        NetMsgPacker packer;
        if (request.Serialize(packer) != MMC_OK) {
            ++stats_.failureCount[type];
            return false;
        }
        const auto sequence = transport_.Register(queue_);
        if (sequence == 0) {
            ++stats_.transportFailures[type];
            ++stats_.failureCount[type];
            return false;
        }
        if (depth_ != nullptr) {
            depth_->store(1, std::memory_order_relaxed);
        }
        double start = 0;
        double end = 0;
        const auto result = transport_.Send(sequence, request.msgId, packer.String(), start, end);
        stats_.submission[type].Record(end - start);
        bool ok = false;
        if (result == MMC_OK) {
            constexpr double microsPerMillis = 1000.0;
            const auto deadline = start + cfg_.rpcTimeoutMs * microsPerMillis;
            bool received = false;
            do {
                const auto completions = queue_.Drain(cfg_.waitCompletions, deadline);
                const auto completion = std::find_if(completions.begin(), completions.end(),
                    [&](const auto &entry) { return entry.sequence == sequence; });
                if (completion == completions.end()) {
                    continue;
                }
                received = true;
                if (completion->result == MMC_OK && !completion->bytes.empty()) {
                    stats_.RecordResponse(type, completion->arrival - start);
                    ok = DecodeResponse(completion->bytes, reply) && validate(reply);
                } else {
                    ++stats_.transportFailures[type];
                }
                break;
            } while (bench::ClockUs() < deadline);
            if (!received) {
                ++stats_.timeouts[type];
            }
        } else {
            ++stats_.transportFailures[type];
        }
        transport_.Cancel(sequence);
        if (depth_ != nullptr) {
            depth_->store(0, std::memory_order_relaxed);
        }
        (ok ? stats_.successCount[type] : stats_.failureCount[type])++;
        return ok;
    }

    std::vector<std::string> MakeBatch(const TracePages &pages, size_t offset) const
    {
        const auto count = std::min(cfg_.trace.batchPages, pages.ids.size() - offset);
        std::vector<std::string> keys;
        keys.reserve(count * bench::kTraceKeysPerPage);
        for (size_t i = offset; i < offset + count; ++i) {
            const auto key = pages.prefix + std::to_string(pages.ids[i]) + rankSuffix_;
            keys.push_back(key + "_k");
            keys.push_back(key + "_v");
        }
        return keys;
    }

    bool CheckExists(const std::vector<std::string> &keys, BatchIsExistResponse &exist)
    {
        return Call(kOpExists, BatchIsExistRequest(keys), exist, [&](const auto &reply) {
            return reply.results_.size() == keys.size() &&
                   std::all_of(reply.results_.begin(), reply.results_.end(),
                       [](Result result) { return result == MMC_OK || result == MMC_UNMATCHED_KEY; });
        });
    }

    static bool HasBatchShape(const BatchAllocResponse &reply, size_t count)
    {
        return reply.results_.size() == count && reply.numBlobs_.size() == count && reply.blobs_.size() == count;
    }

    static void AppendUpdates(BatchUpdateRequest &request, const std::string &key,
                              const std::vector<MmcMemBlobDesc> &blobs, uint64_t operateId, BlobActionResult action)
    {
        for (const auto &blob : blobs) {
            request.keys_.push_back(key);
            request.ranks_.push_back(blob.rank_);
            request.mediaTypes_.push_back(blob.mediaType_);
            request.operateIds_.push_back(operateId);
            request.actionResults_.push_back(action);
        }
    }

    bool Update(OpType type, const BatchUpdateRequest &request, uint64_t objectBytes = 0)
    {
        if (request.keys_.empty()) {
            return true;
        }
        BatchUpdateResponse reply;
        return Call(type, request, reply, [&](const auto &response) {
            if (response.results_.size() != request.keys_.size()) {
                return false;
            }
            return stats_.CheckUpdates(response.results_, objectBytes);
        });
    }

    bench::AsyncTransport &transport_;
    const BenchConfig &cfg_;
    ThreadStats &stats_;
    uint32_t rank_;
    std::atomic<uint32_t> *depth_;
    const std::string rankSuffix_;
    bench::CompletionQueue queue_;
};

using TraceClock = std::chrono::steady_clock;

TraceClock::duration TraceDuration(double seconds)
{
    return std::chrono::duration_cast<TraceClock::duration>(std::chrono::duration<double>(seconds));
}

// One FIFO per client. Keep each suffix as page IDs and expand only the head batch into MMC keys.
class TraceWriteQueue {
public:
    void Enqueue(TracePages pages, size_t firstMissing)
    {
        if (firstMissing == pages.ids.size()) {
            return;
        }
        if (firstMissing != 0) {
            pages.ids = std::vector<uint64_t>(pages.ids.begin() + firstMissing, pages.ids.end());
        }
        if (pending_.empty()) {
            readyAt_ = TraceClock::now();
        }
        pending_.push_back(std::move(pages));
    }

    TraceClock::time_point NextEvent() const
    {
        return readyAt_;
    }

    bool HoldsLeases() const
    {
        return !batch_.update.keys_.empty();
    }

    void Advance(TraceCacheClient &cache, int writeDelayMs)
    {
        if (!HoldsLeases()) {
            batch_ = cache.BeginWrite(pending_.front(), offset_);
            if (HoldsLeases()) {
                readyAt_ = TraceClock::now() + std::chrono::milliseconds(writeDelayMs);
                return;
            }
        }
        cache.FinishWrite(batch_, true);
        offset_ += batch_.pages;
        batch_ = {};
        if (offset_ == pending_.front().ids.size()) {
            pending_.pop_front();
            offset_ = 0;
        }
        readyAt_ = pending_.empty() ? TraceClock::time_point::max() : TraceClock::now();
    }

    void Abort(TraceCacheClient &cache)
    {
        if (HoldsLeases()) {
            cache.FinishWrite(batch_, false);
        }
    }

private:
    std::deque<TracePages> pending_;
    size_t offset_ = 0;
    TraceBatch batch_;
    TraceClock::time_point readyAt_ = TraceClock::time_point::max();
};

enum class TracePhase { WARMUP, MEASURED };

std::string TraceKeyPrefix(size_t traceIndex, TracePhase phase = TracePhase::MEASURED)
{
    const auto prefix = phase == TracePhase::WARMUP ? "warmup:trace:" : "trace:";
    return prefix + std::to_string(traceIndex) + ":" + kKeyHexSegment + ":";
}

class TraceSession {
public:
    TraceSession(size_t traceIndex, std::vector<bench::TraceRequest> requests, ReplayProgress *progress,
                 TracePhase phase = TracePhase::MEASURED)
        : keyPrefix_(TraceKeyPrefix(traceIndex, phase)), requests_(std::move(requests)),
          traceIndex_(traceIndex), progress_(progress)
    {
        if (progress_ != nullptr) {
            slot_ = &progress_->Admit(traceIndex_, requests_.size());
        }
    }

    bool HoldsLeases() const
    {
        return !batch_.update.keys_.empty();
    }

    void Abort(TraceCacheClient &cache)
    {
        if (HoldsLeases()) {
            cache.FinishRead(batch_);
        }
    }

    std::optional<TraceClock::time_point> Advance(TraceCacheClient &cache, TraceWriteQueue &writes,
                                                 const bench::TraceReplayConfig &cfg, ThreadStats &stats)
    {
        auto &request = requests_[requestIndex_];
        switch (stage_) {
            case Stage::START:
                if (stats.metrics != nullptr) {
                    stats.metrics->Submit(bench::RequestKind::MODEL, request.promptPages.size() * request.pageBytes,
                                          traceIndex_ + 1, requestIndex_ + 1);
                }
                pages_ = {keyPrefix_, std::move(request.promptPages), request.pageBytes};
                stats.readKeys.requested += pages_.ids.size();
                cursor_ = 0;
                if (pages_.ids.empty()) {
                    return BeginPrefill(request);
                }
                return BeginRead(cache, cfg);
            case Stage::READ_FINISH: {
                const bool finished = cache.FinishRead(batch_);
                cursor_ += batch_.pages;
                const bool stop = batch_.stop;
                batch_ = {};
                if (finished && !stop && cursor_ < pages_.ids.size()) {
                    return BeginRead(cache, cfg);
                }
                stats.readKeys.hits += cursor_;
                if (finished) {
                    stats.readKeys.misses += pages_.ids.size() - cursor_;
                }
                return BeginPrefill(request);
            }
            case Stage::PREFILL_FINISH:
                writes.Enqueue(std::move(pages_), cursor_);
                stage_ = Stage::REQUEST_FINISH;
                return TraceClock::now() + TraceDuration(request.decodeSec);
            case Stage::REQUEST_FINISH: {
                ++stats.replayedRequests;
                ++requestIndex_;
                if (requestIndex_ == requests_.size()) {
                    if (slot_ != nullptr) {
                        slot_->number.store(0);
                        ++progress_->completed;
                    }
                    return std::nullopt;
                }
                if (slot_ != nullptr) {
                    slot_->completed.store(requestIndex_, std::memory_order_release);
                }
                auto gap = TraceDuration(requests_[requestIndex_].idleBeforeSec);
                if (cfg.maxIdleGapMs) {
                    gap = std::min(gap, TraceClock::duration(std::chrono::milliseconds(*cfg.maxIdleGapMs)));
                }
                stage_ = Stage::START;
                return TraceClock::now() + gap;
            }
        }
        return std::nullopt;
    }

private:
    enum class Stage { START, READ_FINISH, PREFILL_FINISH, REQUEST_FINISH };

    TraceClock::time_point BeginRead(TraceCacheClient &cache, const bench::TraceReplayConfig &cfg)
    {
        batch_ = cache.BeginRead(pages_, cursor_);
        stage_ = Stage::READ_FINISH;
        return TraceClock::now() + std::chrono::milliseconds(HoldsLeases() ? cfg.readDelayMs : 0);
    }

    TraceClock::time_point BeginPrefill(const bench::TraceRequest &request)
    {
        stage_ = Stage::PREFILL_FINISH;
        return TraceClock::now() + TraceDuration(request.prefillSec);
    }

    std::string keyPrefix_;
    std::vector<bench::TraceRequest> requests_;
    size_t traceIndex_;
    ReplayProgress *progress_;
    bench::ConversationSlot *slot_ = nullptr;
    TracePages pages_{};
    TraceBatch batch_;
    size_t requestIndex_ = 0;
    size_t cursor_ = 0;
    Stage stage_ = Stage::START;
};

bool RunTraceReplay(bench::AsyncTransport &transport, const BenchConfig &cfg, ThreadStats &stats, uint32_t rank,
                    std::atomic<uint32_t> *depth, ReplayProgress *progress, TracePhase phase = TracePhase::MEASURED)
{
    std::ifstream file(cfg.trace.path, std::ios::binary);
    if (!file) {
        TermLog("[client %u] Cannot open traces file %s\n", rank, cfg.trace.path.c_str());
        return false;
    }
    const char *phaseName = phase == TracePhase::WARMUP ? "Warmup" : "Replay";
    auto nextReport = TraceClock::now() + kProgressReportInterval;
    auto order = bench::TraceOrder(cfg.trace.offsets.size(), cfg.trace.shuffleSeed, rank);
    if (phase == TracePhase::WARMUP) {
        // IndexTraces validates the limit. The measured pass starts over with the same full shuffle.
        order.resize(cfg.trace.warmupTraces);
    }

    TraceCacheClient cache(transport, cfg, stats, rank, depth);
    TraceWriteQueue writes;
    std::multimap<TraceClock::time_point, TraceSession> active;
    size_t nextTrace = 0;
    while (gStopSignal == 0 && !transport.Failed()) {
        // A long JSONL record can take longer to parse than a transfer. Admit sessions between leases.
        if (nextTrace < order.size() && active.size() < cfg.trace.maxActiveTraces && !writes.HoldsLeases() &&
            std::none_of(active.begin(), active.end(), [](const auto &entry) { return entry.second.HoldsLeases(); })) {
            while (nextTrace < order.size() && active.size() < cfg.trace.maxActiveTraces && gStopSignal == 0) {
                const auto index = order[nextTrace++];
                auto requests = bench::ReadTrace(file, cfg.trace, index);
                active.emplace(TraceClock::now(), TraceSession(index, std::move(requests), progress, phase));
            }
        }
        const auto nextSession = active.empty() ? TraceClock::time_point::max() : active.begin()->first;
        const auto nextEvent = std::min(nextSession, writes.NextEvent());
        if (nextEvent == TraceClock::time_point::max()) {
            return gStopSignal == 0 && !transport.Failed() && nextTrace == order.size();
        }
        const auto wakeAt = std::min(nextEvent, nextReport);
        if (!WaitTraceDelay(wakeAt - TraceClock::now())) {
            break;
        }
        const auto now = TraceClock::now();
        if (now >= nextReport) {
            TermLog("[client %u] %s progress: %zu/%zu traces replayed\n", rank, phaseName,
                    nextTrace - active.size(), order.size());
            nextReport = now + kProgressReportInterval;
        }
        if (wakeAt < nextEvent) {
            continue;
        }
        // Prioritize an overdue lease release even when an earlier session event is also ready.
        if (writes.NextEvent() <= nextSession || (writes.HoldsLeases() && writes.NextEvent() <= TraceClock::now())) {
            writes.Advance(cache, cfg.trace.writeDelayMs);
            continue;
        }
        auto event = active.extract(active.begin());
        if (const auto next = event.mapped().Advance(cache, writes, cfg.trace, stats); next) {
            event.key() = *next;
            active.insert(std::move(event));
        }
    }
    if (!transport.Failed()) {
        writes.Abort(cache);
        for (auto &entry : active) {
            entry.second.Abort(cache);
        }
    }
    return false;
}

bool RunTraceWarmup(bench::AsyncTransport &transport, const BenchConfig &cfg, uint32_t rank)
{
    if (cfg.trace.warmupTraces == 0) {
        return true;
    }
    TermLog("[client %u] Warmup progress: 0/%zu traces replayed\n", rank, cfg.trace.warmupTraces);
    try {
        // Keep warmup metrics separate and their latency histograms off the stack.
        auto warmup = std::make_unique<ThreadStats>();
        if (!RunTraceReplay(transport, cfg, *warmup, rank, nullptr, nullptr, TracePhase::WARMUP)) {
            TermLog("[client %u] Trace warmup interrupted or transport failed\n", rank);
            return false;
        }
        for (int i = 0; i < kOpTypeCount; ++i) {
            if (warmup->failureCount[i] != 0) {
                TermLog("[client %u] Trace warmup failed during %s\n", rank, bench::kOperationNames[i]);
                return false;
            }
        }
        if (warmup->readKeys.requested != warmup->readKeys.hits + warmup->readKeys.misses) {
            TermLog("[client %u] Trace warmup failed to read prompt pages\n", rank);
            return false;
        }
    } catch (const std::exception &error) {
        TermLog("[client %u] Trace warmup failed: %s\n", rank, error.what());
        return false;
    }
    TermLog("[client %u] Warmup complete: %zu/%zu traces replayed, writes drained\n", rank,
            cfg.trace.warmupTraces, cfg.trace.warmupTraces);
    return true;
}

// Preserve the original interface for in-process tests. Production clients prepare keys before START.
[[maybe_unused]] void Worker(bench::AsyncTransport &transport, const BenchConfig &cfg, ThreadStats &stats,
                             int tid, uint32_t rank)
{
    const LegacyWorkloadGenerator generator(cfg, rank);
    RunWorkload(transport, cfg, generator, stats, tid, rank, std::chrono::steady_clock::now());
}

bool WriteResult(ProcessResult &out, const ThreadStats &stats, double durationSec, std::FILE *sampleFile)
{
    for (auto type : kTimedOperations) {
        if (!stats.histogram[type].WriteSamples(sampleFile) || !stats.submission[type].WriteSamples(sampleFile)) {
            return false;
        }
    }
    if (std::fflush(sampleFile) != 0) {
        return false;
    }
    out.durationSec = durationSec;
    out.readKeys = stats.readKeys;
    out.replayedRequests = stats.replayedRequests;
    out.prefix = stats.prefix;
    for (int i = 0; i < kOpTypeCount; ++i) {
        out.ops[i].successCount = stats.successCount[i];
        out.ops[i].failureCount = stats.failureCount[i];
        out.ops[i].transportFailures = stats.transportFailures[i];
        out.ops[i].timeouts = stats.timeouts[i];
    }
    out.valid = 1;
    return true;
}

// perf record takes a comma separated pid list, so one perf can follow every client process.
std::string JoinPids(const std::vector<pid_t> &pids)
{
    std::string text;
    for (pid_t pid : pids) {
        text += (text.empty() ? "" : ",") + std::to_string(pid);
    }
    return text;
}

pid_t StartPerfOnPids(const std::vector<pid_t> &pids, const BenchConfig &cfg)
{
    std::string pidList = JoinPids(pids);
    std::string freqStr = std::to_string(cfg.perfFreq);
    const pid_t parentPid = getpid();
    pid_t pid = fork();
    if (pid != 0) {
        return pid;
    }
    PrepareChildProcess(parentPid);
    execlp("perf", "perf", "record", "-F", freqStr.c_str(), "-g", "-p", pidList.c_str(), "-o", kDefaultPerfDataFile,
           nullptr);
    TermLog("[perf] failed to launch perf: %s\n", strerror(errno));
    _exit(kPerfExecFailCode);
}

// Starts perf and verifies it survived the first second; returns -1 when profiling is unavailable.
pid_t StartPerfChecked(const std::vector<pid_t> &pids, const BenchConfig &cfg)
{
    pid_t perfPid = StartPerfOnPids(pids, cfg);
    if (perfPid <= 0) {
        TermLog("[perf] failed to fork perf process, profiling disabled\n");
        return -1;
    }
    sleep(kPerfReadyWaitSec);
    int perfStatus = 0;
    pid_t reaped;
    do {
        reaped = waitpid(perfPid, &perfStatus, WNOHANG);
    } while (reaped < 0 && errno == EINTR);
    if (reaped == perfPid || reaped == -1) {
        TermLog("[perf] perf exited early (perf installed? permissions? ulimit -n?), profiling disabled\n");
        return -1;
    }
    TermLog("[perf] profiling %s (pid %s) -> %s\n", PerfTargetName(cfg.perfTarget),
            JoinPids(pids).c_str(), kDefaultPerfDataFile);
    return perfPid;
}

std::optional<int64_t> ReadRssKiB(pid_t pid)
{
    constexpr std::string_view field = "VmRSS:";
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.compare(0, field.size(), field) == 0) {
            std::istringstream value(line.substr(field.size()));
            int64_t rss = 0;
            std::string unit;
            // procfs labels its KiB values as kB.
            if ((value >> rss >> unit) && rss >= 0 && unit == "kB") {
                return rss;
            }
            break;
        }
    }
    return std::nullopt;
}

void PrintRssDelta(std::optional<int64_t> startRssKiB, std::optional<int64_t> endRssKiB)
{
    std::ostringstream report;
    report.imbue(std::locale::classic());
    report << "\nMetaService RSS change: ";
    if (!startRssKiB || !endRssKiB) {
        report << "N/A";
    } else {
        constexpr std::array units{"KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
        const int64_t delta = *endRssKiB - *startRssKiB;
        int64_t scale = 1;
        size_t unit = 0;
        while (unit + 1 < units.size() && std::abs(delta) / scale >= kIecUnitScale) {
            scale *= kIecUnitScale;
            ++unit;
        }
        if (delta > 0) {
            report << '+';
        }
        if (unit == 0) {
            report << delta;
        } else {
            report << std::fixed << std::setprecision(kScaledMemoryPrecision) << static_cast<double>(delta) / scale;
        }
        report << ' ' << units[unit];
    }
    std::cout << report.str() << '\n';
}

void StopPerf(pid_t perfPid)
{
    if (perfPid <= 0) {
        return;
    }
    ReapChildren({perfPid}, SIGINT, kPerfStopTimeoutSec);
}

void AppendReplayMetrics(std::ostream &out, const std::string &labels, const ReplayProgress &progress, size_t total)
{
    size_t active = 0;
    for (size_t i = 0; i < progress.slots.size(); ++i) {
        const auto &slot = progress.slots[i];
        const auto number = slot.number.load();
        if (number == 0) {
            continue;
        }
        const auto done = slot.completed.load(std::memory_order_acquire);
        const auto requests = slot.total.load(std::memory_order_acquire);
        if (slot.number.load() != number) {
            continue;
        }
        ++active;
        const auto prefix = "memcache_bench_conversation{" + labels + ",slot=\"" + std::to_string(i) + "\",field=\"";
        out << prefix << "conversation\"} " << number << '\n'
            << prefix << "completed\"} " << done << '\n'
            << prefix << "requests\"} " << requests << '\n';
    }
    out << "memcache_bench_conversations_active{" << labels << "} " << active << '\n'
        << "memcache_bench_conversations_completed_total{" << labels << "} " << progress.completed.load() << '\n'
        << "memcache_bench_conversations_planned{" << labels << "} " << total << '\n';
}

void AppendRecentRequests(std::ostream &out, const std::string &labels, std::vector<bench::Submission> &items)
{
    const auto count = std::min(items.size(), bench::kRecentRequests);
    std::partial_sort(items.begin(), items.begin() + count, items.end(),
                      [](const auto &a, const auto &b) { return a.timeUs > b.timeUs; });
    for (size_t i = 0; i < count; ++i) {
        const auto &item = items[i];
        const auto prefix = "memcache_bench_submission{" + labels + ",slot=\"" + std::to_string(i) + "\",field=\"";
        out << prefix << "time_us\"} " << item.timeUs << '\n'
            << prefix << "bytes\"} " << item.bytes << '\n'
            << prefix << "kind\"} " << static_cast<uint64_t>(item.kind) << '\n';
        if (item.kind == bench::RequestKind::MODEL) {
            out << prefix << "conversation\"} " << item.conversation << '\n'
                << prefix << "request\"} " << item.request << '\n';
        }
    }
}

// Read only the shared counters. The sample vectors used by the final report stay private to their worker.
std::string BuildClientMetrics(const BenchConfig &cfg, const SharedResults &shared, bench::QueueDepthMonitor &monitor)
{
    std::ostringstream out;
    const std::bitset<kMaxProcessCount> active(shared.activeClients.load());
    out << "memcache_bench_active_clients " << active.count() << '\n';
    for (int client = 0; client < cfg.processCount; ++client) {
        const auto labels = "client=\"" + std::to_string(client) + "\"";
        uint64_t submitted = 0;
        uint64_t submittedBytes = 0;
        uint64_t writtenBytes = 0;
        uint64_t pending = 0;
        struct Timing {
            uint64_t count = 0;
            uint64_t totalNs = 0;
            uint64_t maxNs = 0;
        };
        std::array<Timing, kOpTypeCount> timing{};
        std::vector<bench::Submission> items;
        for (int worker = 0; worker < cfg.threadCount; ++worker) {
            const auto &slot = monitor.Slot(client, worker);
            pending += slot.depth.load(std::memory_order_relaxed);
            const auto &metrics = slot.metrics;
            submitted += metrics.submitted.load(std::memory_order_acquire);
            submittedBytes += metrics.submittedBytes.load(std::memory_order_relaxed);
            writtenBytes += metrics.writtenBytes.load(std::memory_order_relaxed);
            for (const auto &item : metrics.recent) {
                item.Collect(items);
            }
            for (auto type : kTimedOperations) {
                const auto &rpc = metrics.timing[type];
                timing[type].count += rpc.count.load(std::memory_order_acquire);
                timing[type].totalNs += rpc.totalNs.load(std::memory_order_relaxed);
                timing[type].maxNs = std::max(timing[type].maxNs, rpc.maxNs.load(std::memory_order_relaxed));
            }
        }
        out << "memcache_bench_client_active{" << labels << "} " << active[client] << '\n'
            << "memcache_bench_pending_rpcs{" << labels << "} " << pending << '\n'
            << "memcache_bench_requests_total{" << labels << "} " << submitted << '\n'
            << "memcache_bench_requested_bytes_total{" << labels << "} " << submittedBytes << '\n'
            << "memcache_bench_written_bytes_total{" << labels << "} " << writtenBytes << '\n';
        for (auto type : kTimedOperations) {
            const auto &rpc = timing[type];
            if (rpc.count == 0) {
                continue;
            }
            const auto op = "{" + labels + ",operation=\"" + bench::kOperationNames[type] + "\"} ";
            out << "memcache_bench_rpc_count" << op << rpc.count << '\n'
                << "memcache_bench_rpc_duration_nanoseconds_sum" << op << rpc.totalNs << '\n'
                << "memcache_bench_rpc_duration_nanoseconds_max" << op << rpc.maxNs << '\n';
        }
        AppendRecentRequests(out, labels, items);
        if (!cfg.trace.path.empty()) {
            AppendReplayMetrics(out, labels, shared.replay[client], cfg.trace.offsets.size());
        }
    }
    return out.str();
}

ock::mmc_acc::AccHttpServerPtr StartMetricsServer(MmcMetaService &service, const BenchConfig &cfg,
                                                 const SharedResults &shared, bench::QueueDepthMonitor &monitor)
{
    using namespace ock::mmc_acc;
    auto facade = MmcMakeRef<MmcRestApiFacade>(&service, service.GetMetaMgrProxy());
    if (facade == nullptr) {
        TermLog("[meta_service] Failed to create the metrics facade\n");
        return nullptr;
    }
    auto server = AccHttpServer::Create();
    if (server == nullptr) {
        TermLog("[meta_service] Failed to create the metrics HTTP server\n");
        return nullptr;
    }

    server->RegisterLinkBrokenHandler([](const AccTcpLinkComplexPtr &) { return ock::mmc_acc::ACC_OK; });
    auto scrape = [facade, &cfg, &shared, &monitor](AccHttpRequestContext &request) {
        constexpr auto unavailable = static_cast<AccHttpStatusCode>(503);
        std::string metrics;
        if (facade->BuildPrometheusMetrics(true, metrics) != MMC_OK) {
            return request.Reply(unavailable, "text/plain", "Metrics unavailable\n");
        }
        metrics += BuildClientMetrics(cfg, shared, monitor);
        return request.Reply(AccHttpStatusCode::OK, "text/plain; version=0.0.4", metrics);
    };
    server->RegisterHttpHandler(AccHttpMethod::GET, "/metrics", scrape);

    AccHttpServerOptions options;
    options.listenIp = kMetricsListenIp;
    options.listenPort = kMetricsPort;
    const auto result = server->Start(options, {});
    if (result != ock::mmc_acc::ACC_OK) {
        TermLog("[meta_service] Metrics HTTP server start returned %d\n", result);
        return nullptr;
    }
    return server;
}

int RunMetaService(const std::string &metaUrl, const std::string &bmUrl, const BenchConfig &config,
                   SharedResults &shared, bench::QueueDepthMonitor &monitor, int readyFd)
{
    // Block before Start() creates threads so every service thread inherits the mask.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    RedirectLogsToFile(config.logFile);

    mmc_meta_service_config_t cfg{};
    CopyStr(metaUrl, cfg.discoveryURL, sizeof(cfg.discoveryURL));
    CopyStr(bmUrl, cfg.configStoreURL, sizeof(cfg.configStoreURL));
    cfg.haEnable = false;
    cfg.lruType = config.treeEvictionEnabled ? MMC_META_LRU_TYPE_TREE : MMC_META_LRU_TYPE_SHARDED_LRU;
    cfg.lruShardCount = MMC_DEFAULT_META_LRU_SHARD_COUNT;
    cfg.prefixEvictionEnabled = config.prefixEvictionEnabled;
    cfg.fifoEvictionEnabled = config.fifoEvictionEnabled;
    cfg.logLevel = WARN_LEVEL;
    cfg.evictThresholdHigh = kEvictThresholdHigh;
    cfg.evictThresholdLow = kEvictThresholdLow;
    // MmcMetaService validates these even when the benchmark does not use SSD
    // async flush. Keep them aligned with the library's default configuration.
    cfg.asyncFlushIntervalMs = 200;
    cfg.asyncFlushBatchLimit = 20;
    cfg.logRotationFileSize = kLogRotationFileSize;
    cfg.logRotationFileCount = kLogRotationFileCount;
    cfg.accTlsConfig.tlsEnable = false;

    ptracer_config_t ptraceConfig{.tracerType = kPtracerType, .dumpFilePath = kPtracerDumpPath};
    const auto ptraceResult = ptracer_init(&ptraceConfig);
    if (ptraceResult != MMC_OK) {
        TermLog("[meta_service] Warning, init ptracer failed, result: %d, msg: %s\n", ptraceResult,
                ptracer_get_last_err_msg());
    }

    auto svc = MmcMakeRef<MmcMetaService>("benchMetaService");
    if (svc->Start(cfg) != MMC_OK) {
        TermLog("[meta_service] Failed to start!\n");
        ptracer_uninit();
        return 1;
    }
    auto metricsServer = StartMetricsServer(*svc.Get(), config, shared, monitor);
    if (metricsServer == nullptr) {
        TermLog("[meta_service] Failed to listen for metrics at %s:%d\n", kMetricsListenIp, kMetricsPort);
        svc->Stop();
        ptracer_uninit();
        return 1;
    }
    TermLog("[meta_service] Metrics listening at http://%s:%d/metrics\n", kMetricsListenIp, kMetricsPort);
    const auto &options = svc->Options();
    shared.metaService = {options.lruType, options.lruShardCount, options.netPoolBase, svc->GetTcpWorkerCount()};
    TermLog("[meta_service] Started at %s\n", metaUrl.c_str());
    const bool ready = bench::SendBarrierMessage(readyFd, bench::BarrierMessage::READY);
    close(readyFd);
    if (!ready) {
        metricsServer->Stop();
        svc->Stop();
        ptracer_uninit();
        return 1;
    }

    int sig = 0;
    sigwait(&mask, &sig);
    metricsServer->Stop();

    // The parent sends SIGTERM after all benchmark clients exit. Take one final
    // snapshot before Stop() clears the meta manager and its container.
    size_t keyCount = 0;
    const auto &metaMgrProxy = svc->GetMetaMgrProxy();
    if (metaMgrProxy != nullptr && metaMgrProxy->GetMetaManager() != nullptr) {
        Result countRet = metaMgrProxy->GetMetaManager()->GetKeyCount(keyCount);
        if (countRet != MMC_OK) {
            TermLog("[meta_service] Failed to print final shard distribution: %d\n", countRet);
        }
        const MmcMetaMetricSnapshot metrics = MmcMetaMetricManager::GetInstance().GetSnapshot();
        const PrefixTreeIndexStats prefixStats = metaMgrProxy->GetMetaManager()->GetPrefixTreeIndexStats();
        auto &result = shared.metrics;
        result.evictCount = metrics.evictCount;
        result.leaseWaitTimeoutCount = metrics.leaseWaitTimeoutCount;
        result.prefixTreeNodeCount = prefixStats.nodeCount;
        result.prefixTreeOrphanCount = prefixStats.orphanCount;
        result.prefixTreeStaleHeapPopCount = prefixStats.staleHeapPopCount;
        result.prefixTreeStaleHeapInvalidationCount = prefixStats.staleHeapInvalidationCount;
        result.prefixTreeHeapAccessRefreshCount = prefixStats.heapAccessRefreshCount;
        result.prefixTreeHeapPushCount = prefixStats.heapPushCount;
        result.prefixTreeHeapPopCount = prefixStats.heapPopCount;
        result.prefixTreeTouchUpdateCount = prefixStats.touchUpdateCount;
        result.prefixTreeCandidateValidationCount = prefixStats.candidateValidationCount;
        result.prefixTreeLeafCandidateCount = prefixStats.leafCandidateCount;
        result.prefixEvictionAttemptCount = metrics.prefixEvictionAttemptCount;
        result.prefixEvictionSuccessCount = metrics.prefixEvictionSuccessCount;
        result.prefixEvictionLruFallbackCount = metrics.prefixEvictionLruFallbackCount;
        result.prefixTreeDiagnostics = prefixStats;
        result.capacityEviction = metaMgrProxy->GetMetaManager()->GetCapacityEvictionStats();
        result.valid = 1;
    }
    svc->Stop();
    ptracer_uninit();
    TermLog("[meta_service] Stopped (signal %d)\n", sig);
    return 0;
}

int RunClient(const BenchConfig &cfg, int clientIndex, SharedResults &shared, const std::string &metaUrl,
              const std::string &logFile, int barrierFd, bench::QueueDepthMonitor &queueDepthMonitor,
              std::FILE *sampleFile)
{
    RedirectLogsToFile(logFile);

    uint32_t rank = static_cast<uint32_t>(clientIndex);
    const bool replay = !cfg.trace.path.empty();
    uint64_t capacity = cfg.capacityMB * kBytesPerMB;
    uint64_t gva = kMockHbmGvaBase + rank * (replay ? capacity : kMockHbmGvaStride);
    std::string clientName = "BenchClient_" + std::to_string(clientIndex);

    auto client = MetaNetClientFactory::GetInstance(metaUrl, clientName);
    if (client.Get() == nullptr) return 1;
    if (!client->Status()) {
        NetEngineOptions opts;
        opts.name = clientName;
        opts.threadCount = kNetClientThreadCount;
        opts.rankId = rank;
        opts.startListener = false;
        opts.tlsOption.tlsEnable = false;
        opts.logLevel = WARN_LEVEL;
        if (client->Start(opts) != MMC_OK || client->Connect(metaUrl) != MMC_OK) {
            TermLog("[client %d] Failed to connect!\n", clientIndex);
            return 1;
        }
    }

    RegisterMockBackupHandler(*client.Get());
    Result bmRet = RegisterMockBm(*client.Get(), rank, gva, capacity, replay ? MEDIA_DRAM : MEDIA_HBM);
    if (bmRet != MMC_OK) {
        TermLog("[client %d] BM register failed: %d\n", clientIndex, bmRet);
        client->Stop();
        return 1;
    }
    TermLog("[client %d] Connected, rank=%u, capacity=%llu MB\n", clientIndex, rank,
            static_cast<unsigned long long>(cfg.capacityMB));

    std::unique_ptr<WorkloadGenerator> generator;
    if (!replay && cfg.workloadMode != WorkloadMode::PREFIX_TREE) {
        generator = CreateWorkloadGenerator(cfg, rank);
        if (generator->Warmup(*client.Get()) != MMC_OK) {
            return 1;
        }
    }

    std::vector<ThreadStats> threadStats(static_cast<size_t>(cfg.threadCount));
    for (int t = 0; t < cfg.threadCount; ++t) {
        threadStats[t].metrics = &queueDepthMonitor.Slot(clientIndex, t).metrics;
    }
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(cfg.threadCount));

    bench::AsyncTransport transport;
    constexpr uint16_t minSendCapacity = 32;
    if (!transport.Start(metaUrl, std::max<uint16_t>(minSendCapacity, cfg.threadCount * cfg.queueDepth))) {
        TermLog("[client %d] Async transport setup failed\n", clientIndex);
        return 1;
    }
    TermLog("[client %d] Queue depth/thread=%d, mode=%s, maximum logical concurrency=%llu\n", clientIndex,
        cfg.queueDepth, cfg.waitCompletions ? "wait" : "poll",
        static_cast<unsigned long long>(cfg.processCount) * cfg.threadCount * cfg.queueDepth);
    if (replay && !RunTraceWarmup(transport, cfg, rank)) {
        return 1;
    }
    // Start the timed workload only after every process has finished warmup.
    if (!bench::WaitForBarrier(barrierFd, bench::BarrierMessage::READY, bench::BarrierMessage::START)) {
        TermLog("[client %d] Startup barrier aborted\n", clientIndex);
        return 1;
    }
    if (replay) {
        TermLog("[client %d] Replay progress: 0/%zu traces replayed\n", clientIndex, cfg.trace.offsets.size());
    }
    auto &result = shared.clients[clientIndex];
    double durationSec;
    {
        bench::ActiveClient active(shared.activeClients, rank);
        const auto workloadStart = std::chrono::steady_clock::now();
        const auto startUs = NowUs();
        if (replay) {
            try {
                auto *depth = queueDepthMonitor.Counter(clientIndex, 0);
                if (!RunTraceReplay(transport, cfg, threadStats.front(), rank, depth, &shared.replay[clientIndex])) {
                    return 1;
                }
            } catch (const std::exception &error) {
                TermLog("[client %d] Trace replay failed: %s\n", clientIndex, error.what());
                return 1;
            }
        } else if (cfg.workloadMode == WorkloadMode::PREFIX_TREE) {
            const ock::mmc::bench::PrefixWorkload prefixWorkload(ToPrefixWorkloadConfig(cfg));
            for (int t = 0; t < cfg.threadCount; ++t) {
                workers.emplace_back(RunPrefixWorker, std::ref(*client.Get()), std::cref(cfg),
                                     std::ref(threadStats[static_cast<size_t>(t)]), t, rank,
                                     std::cref(prefixWorkload));
            }
            for (auto &worker : workers) {
                worker.join();
            }
        } else {
            for (int t = 0; t < cfg.threadCount; ++t) {
                workers.emplace_back(RunWorkload, std::ref(transport), std::ref(cfg), std::cref(*generator),
                                     std::ref(threadStats[static_cast<size_t>(t)]), t, rank, workloadStart,
                                     queueDepthMonitor.Counter(clientIndex, t));
            }
            for (auto &w : workers) {
                w.join();
            }
        }
        const auto endUs = NowUs();
        result.workloadStartUs = startUs;
        result.workloadEndUs = endUs;
        durationSec = (endUs - startUs) / static_cast<double>(kMicroSecPerSec);
    }
    if (replay) {
        TermLog("[client %d] Replay complete: %zu/%zu traces replayed, writes drained\n", clientIndex,
                cfg.trace.offsets.size(), cfg.trace.offsets.size());
    }

    // The duration above excludes this wait. Keep rank resources and callbacks alive for slower clients.
    if (transport.Failed() ||
        !bench::WaitForBarrier(barrierFd, bench::BarrierMessage::DRAINED, bench::BarrierMessage::TEARDOWN)) {
        TermLog("[client %d] Teardown barrier aborted\n", clientIndex);
        return 1;
    }
    auto mergedStats = std::make_unique<ThreadStats>();
    auto &merged = *mergedStats;
    for (auto &ts : threadStats) {
        result.writtenBytes += ts.metrics->writtenBytes.load();
        merged.readKeys.Add(ts.readKeys);
        merged.replayedRequests += ts.replayedRequests;
        for (int i = 0; i < kOpTypeCount; ++i) {
            merged.successCount[i] += ts.successCount[i];
            merged.failureCount[i] += ts.failureCount[i];
            merged.histogram[i].MergeFrom(ts.histogram[i]);
            merged.submission[i].MergeFrom(ts.submission[i]);
            merged.transportFailures[i] += ts.transportFailures[i];
            merged.timeouts[i] += ts.timeouts[i];
        }
        merged.prefix.requestCount += ts.prefix.requestCount;
        merged.prefix.fullHitCount += ts.prefix.fullHitCount;
        merged.prefix.pageHitCount += ts.prefix.pageHitCount;
        merged.prefix.pageMissCount += ts.prefix.pageMissCount;
        merged.prefix.pageWriteCount += ts.prefix.pageWriteCount;
        merged.prefix.componentWriteCount += ts.prefix.componentWriteCount;
        merged.prefix.partialPageCount += ts.prefix.partialPageCount;
        merged.prefix.lookupFailureCount += ts.prefix.lookupFailureCount;
        merged.prefix.writeFailureCount += ts.prefix.writeFailureCount;
        if (ts.prefix.lastWriteFailureResult != MMC_OK) {
            merged.prefix.lastWriteFailureResult = ts.prefix.lastWriteFailureResult;
        }
        for (size_t depth = 0; depth < kMaxPrefixDepthMetrics; ++depth) {
            merged.prefix.fullHitsByDepth[depth] += ts.prefix.fullHitsByDepth[depth];
            merged.prefix.missesByDepth[depth] += ts.prefix.missesByDepth[depth];
            merged.prefix.partialPagesByDepth[depth] += ts.prefix.partialPagesByDepth[depth];
        }
        for (size_t depth = 0; depth <= kMaxPrefixDepthMetrics; ++depth) {
            merged.prefix.contiguousPrefixLengthCount[depth] += ts.prefix.contiguousPrefixLengthCount[depth];
        }
    }

    uint64_t totalSucc = 0, totalFail = 0;
    for (int i = 0; i < kOpAlloc; ++i) {
        totalSucc += merged.successCount[i];
        totalFail += merged.failureCount[i];
    }
    TermLog("[client %d] Done: %llu succ, %llu fail, %.2fs\n", clientIndex, static_cast<unsigned long long>(totalSucc),
            static_cast<unsigned long long>(totalFail), durationSec);

    TermLog("[client %d] Written bytes: %llu\n", clientIndex, static_cast<unsigned long long>(result.writtenBytes));
    if (!WriteResult(result, merged, durationSec, sampleFile)) {
        TermLog("[client %d] Failed to write latency samples\n", clientIndex);
        return 1;
    }
    // Keep all clients alive until every process has published its samples.
    if (!bench::WaitForBarrier(barrierFd, bench::BarrierMessage::READY, bench::BarrierMessage::START)) {
        TermLog("[client %d] Reporting barrier aborted\n", clientIndex);
        return 1;
    }
    client->Stop();
    return transport.Failed() ? 1 : 0;
}

bool ParseWorkloadInteger(const std::string &value, int minimum, int maximum, int &result)
{
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    const long parsed = std::strtol(value.c_str(), nullptr, kDecimalBase);
    if (parsed < minimum || parsed > maximum) {
        return false;
    }
    result = static_cast<int>(parsed);
    return true;
}

bool ConfigureWorkload(const std::map<std::string, std::string> &args, BenchConfig &cfg)
{
    const bool trace = cfg.workloadGenerator == bench::kTraceReplayMode;
    if (trace) {
        for (const auto &arg : args) {
            if (arg.first != "--traces-file" && arg.first != "--trace-options") {
                std::cerr << bench::kTraceReplayMode << " forbids synthetic-only option " << arg.first << "\n";
                return false;
            }
        }
        if (!args.count("--traces-file") || args.at("--traces-file").empty() || !args.count("--trace-options")) {
            std::cerr << bench::kTraceReplayMode << " requires --traces-file and --trace-options\n";
            return false;
        }
        cfg.threadCount = 1;
        cfg.trace.path = args.at("--traces-file");
        try {
            bench::ConfigureTraceOptions(cfg.trace, args.at("--trace-options"), MAX_BATCH_OP_COUNT);
        } catch (const std::exception &error) {
            std::cerr << bench::kTraceReplayMode << ": " << error.what() << "\n";
            return false;
        }
        return true;
    }
    if (args.count("--traces-file") || args.count("--trace-options")) {
        std::cerr << "Trace options require --workload-generator " << bench::kTraceReplayMode << "\n";
        return false;
    }
    const bool legacy = cfg.workloadGenerator == kLegacyWorkloadGenerator;
    const bool mixed = cfg.workloadGenerator == kRandomMixed;
    if (!legacy && !mixed && cfg.workloadGenerator != kRandomRead && cfg.workloadGenerator != kRandomWrite) {
        std::cerr << "Unknown workload generator: " << cfg.workloadGenerator << "\n";
        return false;
    }
    const auto number = [&](const std::string &flag, int min, int max, int &result) {
        const auto found = args.find(flag);
        if (found == args.end()) {
            return true;
        }
        if (legacy) {
            result = std::clamp(std::atoi(found->second.c_str()), min, max);
            return true;
        }
        return ParseWorkloadInteger(found->second, min, max, result);
    };
    constexpr int maxPutPercent = kPercentileDivisor - 1;
    if ((!legacy && (mixed != (args.count("-r") != 0))) ||
        !number("-r", 1, maxPutPercent, cfg.putPercent) ||
        !number("-k", 1, INT_MAX, cfg.keySpaceSize) ||
        !number("-w", 0, INT_MAX, cfg.warmupKeyCount)) {
        std::cerr << "Invalid keyspace, warmup, or Put percentage for " << cfg.workloadGenerator << "\n";
        return false;
    }
    if (const auto batch = args.find("-b"); batch != args.end()) {
        const auto &value = batch->second;
        const auto comma = value.find(',');
        const auto upper = comma == std::string::npos ? value : value.substr(comma + 1);
        if (legacy) {
            cfg.minBatch = comma == std::string::npos ? 1 : std::max(1, std::atoi(value.c_str()));
            cfg.maxBatch = std::max(cfg.minBatch, std::atoi(upper.c_str()));
        } else {
            cfg.minBatch = 1;
            if ((comma != std::string::npos &&
                 !ParseWorkloadInteger(value.substr(0, comma), 1, INT_MAX, cfg.minBatch)) ||
                !ParseWorkloadInteger(upper, cfg.minBatch, INT_MAX, cfg.maxBatch)) {
                std::cerr << "Invalid batch range\n";
                return false;
            }
        }
    }
    const auto distribution = args.find("--distribution");
    const bool zipfOptions = args.count("--zipf-theta") || args.count("--hot-shift-ms") || args.count("--hot-shift-keys");
    if (legacy) {
        if (distribution == args.end() && !zipfOptions) {
            return true;
        }
        std::cerr << "Distribution options require a random workload\n";
        return false;
    }
    if (cfg.warmupKeyCount > cfg.keySpaceSize || cfg.maxBatch > cfg.keySpaceSize) {
        std::cerr << "Warmup and maximum batch size must fit the random workload keyspace\n";
        return false;
    }
    cfg.distribution = distribution == args.end() ? kUniformDistribution : distribution->second;
    if (cfg.distribution == kUniformDistribution && !zipfOptions) {
        return true;
    }
    if (cfg.distribution != kZipfDistribution || cfg.keySpaceSize < 2 ||
        !number("--hot-shift-ms", 1, INT_MAX, cfg.hotShiftMs) || cfg.hotShiftMs == 0 ||
        !number("--hot-shift-keys", 1, cfg.keySpaceSize - 1, cfg.hotShiftKeys)) {
        std::cerr << "Zipf requires a keyspace of at least two keys and a positive hot-shift interval and step\n";
        return false;
    }
    const auto theta = args.find("--zipf-theta");
    if (theta != args.end()) {
        char *end = nullptr;
        cfg.zipfTheta = std::strtod(theta->second.c_str(), &end);
        if (*end != '\0') {
            cfg.zipfTheta = 0;
        }
    }
    if (!std::isfinite(cfg.zipfTheta) || cfg.zipfTheta <= 0) {
        std::cerr << "Zipf requires a finite positive --zipf-theta\n";
        return false;
    }
    constexpr int defaultShiftDivisor = 10;
    if (cfg.hotShiftKeys == 0) {
        cfg.hotShiftKeys = std::max(1, cfg.keySpaceSize / defaultShiftDivisor);
    }
    return true;
}

bool ParseArgs(int argc, char *argv[], BenchConfig &cfg)
{
    std::map<std::string, std::string> workloadArgs;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            std::cout
                << "Usage: bench_meta_service [options]\n"
                << "  -q, --queue-depth <depth>  Logical operations per thread (default: 1)\n"
                << "  --completion-mode poll|wait (default: poll)\n"
                << "  --workload-generator legacy|randread|randwrite|randrw|reply-traces (default: legacy)\n"
                << "  --traces-file <path> --trace-options <JSON> (required for reply-traces, see runner config)\n"
                << "  --distribution uniform|zipf (random modes, default: uniform)\n"
                << "  --zipf-theta <positive number> --hot-shift-ms <positive integer> (required for zipf)\n"
                << "  --hot-shift-keys <positive integer> (default: 10% of keyspace, at least 1)\n"
                << "  -p <processes>    Client process count                    (default: " << kDefaultProcessCount
                << ")\n"
                << "  -t <threads>      Threads per process                     (default: " << kDefaultThreadCount
                << ")\n"
                << "  -n <ops>          Operations per thread                    (default: " << kDefaultOpsPerThread
                << ")\n"
                << "  -k <keyspace>     Key space size                          (default: " << kDefaultKeySpaceSize
                << ")\n"
                << "  -w <warmup>       Warmup key count (Put pre-fill)         (default: " << kDefaultWarmupKeyCount
                << ")\n"
                << "  -s <blobsize>     Blob size in bytes                      (default: " << kDefaultBlobSize << ")\n"
                << "  -r <putPercent>   Put percentage (1-99)                    (default: " << kDefaultPutPercent
                << ")\n"
                << "  -b <min,max>      Batch size range (comma-separated)      (default: " << kDefaultMinBatch << ","
                << kDefaultMaxBatch << ")\n"
                << "  -c <capacityMB>   Mock HBM capacity per rank in MB        (default: " << kDefaultCapacityMB
                << ")\n"
                << "  -l <logFile>      Log file for MMC library output          (default: " << kDefaultLogFile << ")\n"
                << "  --perf             Enable perf profiling of meta_service     (default: off)\n"
                << "  --perf-freq <hz>   perf record sample frequency                (default: " << kDefaultPerfFreq
                << ")\n"
                << "  --metrics-interval-ms <ms>  Sample /metrics every ms; 0 disables (default: "
                << kDefaultMetricsIntervalMs << ")\n"
                << "  --perf-target <who>  Profile meta|clients|client0                 (default: meta)\n"
                << "  --meta-numa <nodes>   NUMA nodes for meta_service, e.g. 5, 4,6, 4-7, !5 (default: unbound)\n"
                << "  --worker-numa <nodes> NUMA nodes for coordinator + clients, same format  (default: unbound)\n"
                << "  --numa-mem <policy>   NUMA memory policy: bind|preferred|none             (default: bind)\n"
                << "  --workload <random|prefix_tree>\n"
                << "  --prefix-roots/--prefix-depth/--prefix-fanout <count>\n"
                << "  --shared-prefix-percent <0-100> --shared-prefix-pages <count>\n"
                << "  --request-pages <count> --components <count> --seed <value>\n"
                << "  --prefix-allocation <legacy|parent-aware>\n"
                << "  --prefix-eviction | --fifo-eviction | --tree-eviction\n"
                << "  --require-eviction | --validate-prefix-workload\n";
            return false;
        }
        if (a == "--perf") {
            cfg.perfEnable = true;
            continue;
        }
        if (a == "--validate-prefix-workload") {
            cfg.validatePrefixWorkload = true;
            continue;
        }
        if (a == "--prefix-eviction") {
            cfg.prefixEvictionEnabled = true;
            continue;
        }
        if (a == "--fifo-eviction") {
            cfg.fifoEvictionEnabled = true;
            continue;
        }
        if (a == "--tree-eviction") {
            cfg.treeEvictionEnabled = true;
            continue;
        }
        if (a == "--require-eviction") {
            cfg.requireEviction = true;
            continue;
        }
        if (i + 1 >= argc) {
            std::cerr << "Missing value for " << a << "\n";
            return false;
        }
        std::string v = argv[++i];
        if (a == "-q" || a == "--queue-depth") {
            char *end = nullptr;
            long depth = std::strtol(v.c_str(), &end, 10);
            if (end == v.c_str() || *end != '\0' || depth <= 0 || depth > UINT16_MAX) {
                std::cerr << "Queue depth must be a positive integer within transport limits\n";
                return false;
            }
            cfg.queueDepth = static_cast<int>(depth);
            workloadArgs[a] = v;
        } else if (a == "--workload-generator") {
            cfg.workloadGenerator = v;
        } else if (a == "--distribution" || a == "--zipf-theta" || a == "--hot-shift-ms" || a == "--hot-shift-keys" ||
                   a == "--traces-file" || a == "--trace-options") {
            workloadArgs[a] = v;
        } else if (a == "--completion-mode") {
            if (v != "poll" && v != "wait") {
                std::cerr << "Completion mode must be poll or wait\n";
                return false;
            }
            cfg.waitCompletions = v == "wait";
        } else if (a == "-p")
            cfg.processCount = std::max(1, std::min(kMaxProcessCount, std::atoi(v.c_str())));
        else if (a == "-t") {
            cfg.threadCount = std::max(1, std::atoi(v.c_str()));
            workloadArgs[a] = v;
        } else if (a == "-n") {
            cfg.opsPerThread = std::max(1, std::atoi(v.c_str()));
            workloadArgs[a] = v;
        } else if (a == "-k" || a == "-w" || a == "-r" || a == "-b") {
            workloadArgs[a] = v;
        } else if (a == "-s") {
            cfg.blobSize = static_cast<uint64_t>(std::max(1, std::atoi(v.c_str())));
            workloadArgs[a] = v;
        } else if (a == "-c")
            cfg.capacityMB = static_cast<uint64_t>(std::max(1, std::atoi(v.c_str())));
        else if (a == "-l")
            cfg.logFile = v;
        else if (a == "--perf-freq")
            cfg.perfFreq = std::max(1, std::atoi(v.c_str()));
        else if (a == "--metrics-interval-ms")
            cfg.metricsIntervalMs = std::max(0, std::atoi(v.c_str()));
        else if (a == "--workload") {
            if (v == "random")
                cfg.workloadMode = WorkloadMode::RANDOM;
            else if (v == "prefix_tree")
                cfg.workloadMode = WorkloadMode::PREFIX_TREE;
            else {
                std::cerr << "Invalid workload: " << v << "\n";
                return false;
            }
        } else if (a == "--prefix-roots")
            cfg.prefixRootCount = static_cast<uint32_t>(std::max(1, std::atoi(v.c_str())));
        else if (a == "--prefix-depth")
            cfg.prefixDepth = static_cast<uint32_t>(std::max(1, std::atoi(v.c_str())));
        else if (a == "--prefix-fanout")
            cfg.prefixFanout = static_cast<uint32_t>(std::max(1, std::atoi(v.c_str())));
        else if (a == "--shared-prefix-percent")
            cfg.sharedPrefixPercent = static_cast<uint32_t>(std::clamp(std::atoi(v.c_str()), 0, 100));
        else if (a == "--shared-prefix-pages")
            cfg.sharedPrefixPages = static_cast<uint32_t>(std::max(0, std::atoi(v.c_str())));
        else if (a == "--request-pages")
            cfg.prefixRequestPages = static_cast<uint32_t>(std::max(1, std::atoi(v.c_str())));
        else if (a == "--components")
            cfg.prefixComponentCount = static_cast<uint32_t>(std::max(1, std::atoi(v.c_str())));
        else if (a == "--seed")
            cfg.prefixSeed = std::strtoull(v.c_str(), nullptr, kDecimalBase);
        else if (a == "--prefix-allocation") {
            if (v == "legacy")
                cfg.prefixAllocationMode = PrefixAllocationMode::LEGACY;
            else if (v == "parent-aware")
                cfg.prefixAllocationMode = PrefixAllocationMode::PARENT_AWARE;
            else {
                std::cerr << "Invalid prefix allocation mode: " << v << "\n";
                return false;
            }
        } else if (a == "--perf-target") {
            if (v == "meta")
                cfg.perfTarget = PerfTarget::kMeta;
            else if (v == "clients")
                cfg.perfTarget = PerfTarget::kClients;
            else if (v == "client0")
                cfg.perfTarget = PerfTarget::kClient0;
            else {
                std::cerr << "Invalid --perf-target: " << v << " (expected meta|clients|client0)\n";
                return false;
            }
        } else if (a == "--profile-control-fd") {
            char *end = nullptr;
            long descriptor = std::strtol(v.c_str(), &end, kDecimalBase);
            if (end == v.c_str() || *end != '\0' || descriptor < 0 || descriptor > INT_MAX) {
                std::cerr << "Invalid profile control descriptor\n";
                return false;
            }
            cfg.profileControlFd = static_cast<int>(descriptor);
        } else if (a == "--meta-numa") {
            cfg.metaNumaNodes = v;
        } else if (a == "--worker-numa") {
            cfg.workerNumaNodes = v;
        } else if (a == "--numa-mem") {
            if (v == "bind")
                cfg.numaMemPolicy = NumaMemPolicy::kBind;
            else if (v == "preferred")
                cfg.numaMemPolicy = NumaMemPolicy::kPreferred;
            else if (v == "none")
                cfg.numaMemPolicy = NumaMemPolicy::kNone;
            else {
                std::cerr << "Invalid --numa-mem: " << v << " (expected bind|preferred|none)\n";
                return false;
            }
        } else {
            std::cerr << "Unknown: " << a << "\n";
            return false;
        }
    }
    if (!ConfigureWorkload(workloadArgs, cfg)) {
        return false;
    }
    if (static_cast<uint64_t>(cfg.threadCount) * cfg.queueDepth > UINT16_MAX) {
        std::cerr << "Threads times queue depth exceeds transport capacity\n";
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char *argv[])
{
    BenchConfig cfg;
    if (!ParseArgs(argc, argv, cfg))
        return 1;
    if (!InstallStopHandlers()) {
        std::cerr << "Failed to install shutdown handlers: " << strerror(errno) << std::endl;
        return 1;
    }

    if (!cfg.trace.path.empty()) {
        try {
            bench::IndexTraces(cfg.trace, cfg.capacityMB * kBytesPerMB);
        } catch (const std::exception &error) {
            std::cerr << "Cannot index traces: " << error.what() << "\n";
            return 1;
        }
    }

    if (cfg.profileControlFd >= 0 && fcntl(cfg.profileControlFd, F_SETFD, FD_CLOEXEC) < 0) {
        std::cerr << "Invalid profile control descriptor: " << strerror(errno) << std::endl;
        return 1;
    }

    // Arguments have been copied into cfg. Reuse only contiguous argv storage,
    // leaving the environment untouched. Children inherit this storage and size.
    char *processTitle = argv[0];
    size_t processTitleSize = std::strlen(argv[0]) + 1;
    for (int i = 1; i < argc && argv[i] == processTitle + processTitleSize; ++i) {
        processTitleSize += std::strlen(argv[i]) + 1;
    }
    SetProcessName(kCoordinatorProcName, processTitle, processTitleSize);

    NumaBinding metaNuma;
    NumaBinding workerNuma;
    if (!ResolveNumaBinding(cfg.metaNumaNodes, metaNuma) || !ResolveNumaBinding(cfg.workerNumaNodes, workerNuma))
        return 1;

    if (cfg.validatePrefixWorkload) {
        std::string error;
        if (!ock::mmc::bench::ValidatePrefixWorkload(error)) {
            std::cerr << "Prefix workload self-check failed: " << error << std::endl;
            return 1;
        }
        std::cout << "Prefix workload self-check passed." << std::endl;
        return 0;
    }
    if (cfg.treeEvictionEnabled && (cfg.prefixEvictionEnabled || cfg.fifoEvictionEnabled)) {
        std::cerr << "Tree eviction cannot be combined with --prefix-eviction or --fifo-eviction\n";
        return 1;
    }
    if (cfg.workloadMode == WorkloadMode::PREFIX_TREE) {
        if ((cfg.prefixEvictionEnabled || cfg.treeEvictionEnabled) &&
            cfg.prefixAllocationMode != PrefixAllocationMode::PARENT_AWARE) {
            std::cerr << "Prefix or tree eviction requires --prefix-allocation parent-aware\n";
            return 1;
        }
        ock::mmc::bench::PrefixWorkload workload(ToPrefixWorkloadConfig(cfg));
        std::string error;
        if (!workload.IsValid(error)) {
            std::cerr << "Invalid prefix workload: " << error << std::endl;
            return 1;
        }
    }

    gTermFd = dup(STDERR_FILENO);
    if (gTermFd < 0)
        gTermFd = STDERR_FILENO;

    FILE *truncateLog = fopen(cfg.logFile.c_str(), "w");
    if (truncateLog)
        fclose(truncateLog);

    std::cout << "============================================================\n"
              << "  MetaService Multi-Process Benchmark (Put/Get)\n"
              << "============================================================" << std::endl;
    for (int node : metaNuma.nodes) {
        if (std::find(workerNuma.nodes.begin(), workerNuma.nodes.end(), node) != workerNuma.nodes.end()) {
            TermLog("[numa] Warning, meta_service and workers share NUMA node %d\n", node);
        }
    }

    if (cfg.workloadMode == WorkloadMode::PREFIX_TREE) {
        std::cout << "Prefix config: roots=" << cfg.prefixRootCount << ", depth=" << cfg.prefixDepth
                  << ", fanout=" << cfg.prefixFanout << ", shared=" << cfg.sharedPrefixPercent << "%/"
                  << cfg.sharedPrefixPages << " pages, request_pages=" << cfg.prefixRequestPages
                  << ", components=" << cfg.prefixComponentCount << ", seed=" << cfg.prefixSeed << "\n\n";
    }

    std::string metaUrl = "tcp://127.0.0.1:" + std::to_string(kMetaServicePort);
    std::string bmUrl = "tcp://127.0.0.1:" + std::to_string(kConfigStorePort);

    constexpr size_t shmSize = sizeof(SharedResults);
    void *resultMapping = mmap(nullptr, shmSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (resultMapping == MAP_FAILED) {
        std::cerr << "Failed to create shared memory!" << std::endl;
        return 1;
    }
    auto *sharedResults = new (resultMapping) SharedResults{};

    bench::QueueDepthMonitor queueDepthMonitor(cfg.processCount, cfg.threadCount);
    if (!queueDepthMonitor.Valid()) {
        std::cerr << "Failed to allocate queue depth counters!" << std::endl;
        munmap(sharedResults, shmSize);
        return 1;
    }

    int metaControl[bench::kBarrierSocketCount];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, metaControl) != 0) {
        std::cerr << "Failed to create MetaService startup channel: " << strerror(errno) << std::endl;
        munmap(sharedResults, shmSize);
        return 1;
    }
    std::cout << "[1/3] Starting meta_service process..." << std::endl;
    const pid_t coordinatorPid = getpid();
    pid_t metaPid = fork();
    if (metaPid == 0) {
        PrepareChildProcess(coordinatorPid);
        close(metaControl[bench::kBarrierParentEnd]);
        if (cfg.profileControlFd >= 0) {
            close(cfg.profileControlFd);
        }
        SetProcessName(kMetaServiceProcName, processTitle, processTitleSize);
        if (!ApplyNumaBinding(metaNuma, cfg.numaMemPolicy, kMetaServiceProcName)) {
            _exit(1);
        }
        return RunMetaService(metaUrl, bmUrl, cfg, *sharedResults, queueDepthMonitor,
                              metaControl[bench::kBarrierClientEnd]);
    }
    close(metaControl[bench::kBarrierClientEnd]);
    if (metaPid < 0) {
        std::cerr << "Failed to fork meta_service!" << std::endl;
        close(metaControl[bench::kBarrierParentEnd]);
        munmap(sharedResults, shmSize);
        return 1;
    }
    // Bind the coordinator only after meta_service is forked, so that perf, the metrics sampler and all
    // client processes (forked below) inherit the worker nodes while meta_service keeps its own nodes.
    if (!ApplyNumaBinding(workerNuma, cfg.numaMemPolicy, "coordinator/clients")) {
        close(metaControl[bench::kBarrierParentEnd]);
        ReapChildren({metaPid}, SIGTERM);
        munmap(sharedResults, shmSize);
        return 1;
    }
    const bool metaReady =
        bench::ReceiveBarrierMessage(metaControl[bench::kBarrierParentEnd], bench::BarrierMessage::READY, &gStopSignal);
    close(metaControl[bench::kBarrierParentEnd]);
    if (!metaReady) {
        std::cerr << "MetaService startup did not complete." << std::endl;
        ReapChildren({metaPid}, SIGTERM);
        munmap(sharedResults, shmSize);
        return gStopSignal != 0 ? kSignalExitCodeBase + gStopSignal : 1;
    }
    std::cout << "meta_service started (pid=" << metaPid << ")" << std::endl;

    const auto &metaService = sharedResults->metaService;
    const bool sharded = metaService.lruType == MMC_META_LRU_TYPE_SHARDED_LRU;
    std::cout << "\nConfiguration:\n"
              << "  Build mode:   " << BENCH_BUILD_MODE << "\n"
              << "  Processes:    " << cfg.processCount << "\n"
              << "  Threads/proc: " << cfg.threadCount << "\n"
              << "  Generator:    " << cfg.workloadGenerator << "\n";
    if (!cfg.trace.path.empty()) {
        std::cout << "  Traces file:  " << cfg.trace.path << "\n"
                  << "  Traces/proc:  " << cfg.trace.offsets.size() << "\n"
                  << "  Warmup traces/proc: " << cfg.trace.warmupTraces << "\n"
                  << "  Active traces: " << cfg.trace.maxActiveTraces << " per process\n"
                  << "  Gap cap:      " << (cfg.trace.maxIdleGapMs ?
                      std::to_string(*cfg.trace.maxIdleGapMs) + " ms" : "uncapped") << "\n"
                  << "  Shuffle seed:  " << cfg.trace.shuffleSeed << "\n"
                  << "  Share prefixes: " << (cfg.trace.sharePrefixes ? "true" : "false") << "\n"
                  << "  Page size:    " << bench::kTracePageTokens << " tokens\n"
                  << "  Batch limit:  " << cfg.trace.batchPages << " pages\n"
                  << "  L3/proc:      " << cfg.capacityMB << " MB (mock DRAM)\n"
                  << "  Read delay:   " << cfg.trace.readDelayMs << " ms\n"
                  << "  Write delay:  " << cfg.trace.writeDelayMs << " ms\n";
    } else {
        std::cout << "  Ops/thread:   " << cfg.opsPerThread << "\n"
                  << "  Total ops:    " << (cfg.processCount * cfg.threadCount * cfg.opsPerThread) << "\n"
                  << "  Key space:    " << cfg.keySpaceSize << "\n"
                  << "  Blob size:    " << cfg.blobSize << " bytes\n"
                  << "  Warmup keys:  " << cfg.warmupKeyCount << "\n"
                  << "  Put percent:  " << (cfg.workloadGenerator == kRandomRead ? 0 :
                      cfg.workloadGenerator == kRandomWrite ? kPercentileDivisor : cfg.putPercent) << "%\n"
                  << "  Batch range:  [" << cfg.minBatch << ", " << cfg.maxBatch << "]\n"
                  << "  HBM/proc:     " << cfg.capacityMB << " MB\n";
    }
    std::cout << "  Log file:      " << cfg.logFile << "\n"
              << "  Queue depth:  " << cfg.queueDepth << " (in flight/proc: "
              << (cfg.threadCount * cfg.queueDepth) << ")\n"
              << "  Perf:          "
              << (cfg.perfEnable ? std::string("record ") + PerfTargetName(cfg.perfTarget) + " -> " +
                                       kDefaultPerfDataFile
                                 : std::string("off"))
              << "\n"
              << "  Metrics:       "
              << (cfg.metricsIntervalMs > 0 ? std::to_string(cfg.metricsIntervalMs) + " ms" : std::string("off"))
              << "\n"
              << "  NUMA meta:     " << DescribeNumaBinding(metaNuma) << "\n"
              << "  NUMA worker:   " << DescribeNumaBinding(workerNuma) << "\n"
              << "  NUMA mem:      " << NumaMemPolicyName(cfg.numaMemPolicy) << "\n"
              << "  MetaService LRU type:    " << (sharded ? "sharded_lru" : "lru") << "\n"
              << "  LRU shards:              " << (sharded ? std::to_string(metaService.lruShardCount) : "N/A") << "\n"
              << "  Async network workers:   " << metaService.asyncWorkerCount << "\n"
              << "  TCP transport workers:   " << metaService.tcpWorkerCount << "\n"
              << std::endl;

    if (cfg.trace.path.empty() && cfg.workloadGenerator != kLegacyWorkloadGenerator) {
        std::cout << "  Distribution: " << cfg.distribution;
        if (cfg.zipfTheta > 0) {
            std::cout << " (theta=" << cfg.zipfTheta << ", shift=" << cfg.hotShiftKeys << " keys every "
                      << cfg.hotShiftMs << " ms)";
        }
        std::cout << std::endl;
    }
    MetricsSampler metricsSampler(cfg.metricsIntervalMs);
    if (cfg.trace.warmupTraces == 0) {
        metricsSampler.Start();
    }

    pid_t perfPid = -1;

    std::cout << "\n[2/3] Forking " << cfg.processCount << " client processes..." << std::endl;
    std::vector<pid_t> clientPids;
    std::vector<int> barrierFds;
    std::vector<SampleFile> sampleFiles;
    for (int i = 0; i < cfg.processCount; ++i) {
        if (gStopSignal != 0) {
            break;
        }
        // Each worker can publish after timing stops, while the coordinator waits at the reporting barrier.
        const int sampleFd = memfd_create("bench-latency", MFD_CLOEXEC);
        SampleFile sampleFile(sampleFd < 0 ? nullptr : fdopen(sampleFd, "w+b"), std::fclose);
        if (!sampleFile) {
            std::cerr << "Failed to open client latency sample file: " << strerror(errno) << std::endl;
            if (sampleFd >= 0) {
                close(sampleFd);
            }
            break;
        }
        int controlSocket[bench::kBarrierSocketCount];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, controlSocket) != 0) {
            std::cerr << "Failed to create client barrier channel: " << strerror(errno) << std::endl;
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            PrepareChildProcess(coordinatorPid);
            if (cfg.profileControlFd >= 0) {
                close(cfg.profileControlFd);
            }
            SetProcessName(kClientProcNamePrefix + std::to_string(i), processTitle, processTitleSize);
            close(controlSocket[bench::kBarrierParentEnd]);
            for (int barrierFd : barrierFds) {
                close(barrierFd);
            }
            sampleFiles.clear();
            int ret = RunClient(cfg, i, *sharedResults, metaUrl, cfg.logFile,
                                controlSocket[bench::kBarrierClientEnd], queueDepthMonitor, sampleFile.get());
            close(controlSocket[bench::kBarrierClientEnd]);
            _exit(ret);
        }
        close(controlSocket[bench::kBarrierClientEnd]);
        if (pid < 0) {
            close(controlSocket[bench::kBarrierParentEnd]);
            std::cerr << "Failed to fork client " << i << "!" << std::endl;
            break;
        } else {
            clientPids.push_back(pid);
            barrierFds.push_back(controlSocket[bench::kBarrierParentEnd]);
            sampleFiles.push_back(std::move(sampleFile));
        }
    }

    bench::NetWorkerStats netWorkerStats(metaPid);
    std::optional<int64_t> startRssKiB;
    std::optional<int64_t> endRssKiB;
    const auto startProfiling = [&]() {
        if (gStopSignal != 0) {
            return false;
        }
        // Every client has finished warmup and transport setup and is waiting for START.
        if (cfg.trace.warmupTraces != 0) {
            // Include the warmed cache occupancy in the baseline, excluding warmup RPCs from deltas.
            metricsSampler.Start(true);
        }
        std::vector<pid_t> targets = clientPids;
        if (cfg.perfTarget == PerfTarget::kMeta) {
            targets = {metaPid};
        } else if (cfg.perfTarget == PerfTarget::kClient0) {
            targets = {clientPids.front()};
        }
        if (cfg.perfEnable) {
            perfPid = StartPerfChecked(targets, cfg);
        }
        if (cfg.profileControlFd >= 0) {
            // Include target process IDs so the runner can capture every named pool thread.
            std::string request = "R " + JoinPids(targets);
            ssize_t sent;
            do {
                sent = send(cfg.profileControlFd, request.data(), request.size(), MSG_NOSIGNAL);
            } while (sent < 0 && errno == EINTR);
            if (sent != static_cast<ssize_t>(request.size()) ||
                !bench::ReceiveBarrierMessage(cfg.profileControlFd, bench::BarrierMessage::START, &gStopSignal)) {
                return false;
            }
        }
        queueDepthMonitor.Start();
        netWorkerStats.Start();
        startRssKiB = ReadRssKiB(metaPid);
        return true;
    };
    const auto stopProfiling = [&]() {
        if (perfPid <= 0) {
            return true;
        }
        StopPerf(perfPid);
        perfPid = -1;
        TermLog("[perf] data saved to %s (view: perf report -i %s)\n", kDefaultPerfDataFile, kDefaultPerfDataFile);
        return true;
    };
    const auto finishProfiling = [&]() {
        endRssKiB = ReadRssKiB(metaPid);
        netWorkerStats.Stop();
        queueDepthMonitor.Stop();
        stopProfiling();
        // Ask the runner to freeze its collection before releasing any client to disconnect.
        bool runnerStopped = cfg.profileControlFd < 0 ||
                             bench::WaitForBarrier(cfg.profileControlFd, bench::BarrierMessage::DRAINED,
                                                   bench::BarrierMessage::TEARDOWN, &gStopSignal);
        return runnerStopped;
    };

    std::cout << "\n[3/3] Waiting for " << clientPids.size() << " clients to finish..." << std::endl;
    bool clientsFailed = clientPids.size() != static_cast<size_t>(cfg.processCount);
    if (!clientsFailed) {
        clientsFailed = !bench::CoordinateClients(barrierFds, startProfiling, finishProfiling, &gStopSignal);
        if (!clientsFailed) {
            // Publishing latency samples may take longer than the child shutdown timeout.
            clientsFailed = !bench::CoordinateBarrier(barrierFds, bench::BarrierMessage::READY,
                                                     bench::BarrierMessage::START, {}, &gStopSignal);
        }
    }
    queueDepthMonitor.Stop();
    // Also stop an active recorder if coordination failed before every client drained.
    stopProfiling();
    if (cfg.profileControlFd >= 0) {
        close(cfg.profileControlFd);
    }
    if (clientsFailed) {
        std::cerr << "Client coordination failed; aborting benchmark." << std::endl;
    }
    for (int barrierFd : barrierFds) {
        close(barrierFd);
    }
    // Reap every child even when an earlier child failed or shutdown was interrupted.
    if (!ReapChildren(clientPids, clientsFailed ? SIGTERM : 0)) {
        clientsFailed = true;
    }

    sharedResults->activeClients.store(0);
    metricsSampler.Stop();

    if (!ReapChildren({metaPid}, SIGTERM)) {
        clientsFailed = true;
    }

    std::vector<ProcessResult> results;
    auto latencies = std::make_unique<ProcessLatencies>();
    for (size_t i = 0; i < sampleFiles.size(); ++i) {
        if (sharedResults->clients[i].valid) {
            if (!latencies->MergeSamples(sampleFiles[i].get())) {
                std::cerr << "Failed to read latency samples from client " << i << std::endl;
                clientsFailed = true;
                results.clear();
                break;
            }
            results.push_back(sharedResults->clients[i]);
        }
        sampleFiles[i].reset();
    }

    if (!results.empty()) {
        PrintAggReport(results, *latencies, cfg);
    } else {
        std::cerr << "No valid results collected!" << std::endl;
    }
    netWorkerStats.PrintReport(std::cout);
    PrintRssDelta(startRssKiB, endRssKiB);
    metricsSampler.PrintReport();

    const bool evictionRequiredButMissing = cfg.requireEviction &&
                                            (sharedResults->metrics.valid == 0 ||
                                             sharedResults->metrics.evictCount == 0U);
    if (evictionRequiredButMissing) {
        std::cerr << "Benchmark expected eviction, but MetaService recorded none.\n";
    }
    munmap(sharedResults, shmSize);
    std::cout << (clientsFailed ? "Benchmark failed." : "Benchmark finished.") << std::endl;
    return gStopSignal != 0
               ? kSignalExitCodeBase + gStopSignal
               : (clientsFailed || results.empty() || evictionRequiredButMissing ? 1 : 0);
}
