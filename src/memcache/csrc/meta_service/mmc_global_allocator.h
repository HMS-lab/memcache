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
#ifndef MEM_FABRIC_MMC_GLOBAL_ALLOCATOR_H
#define MEM_FABRIC_MMC_GLOBAL_ALLOCATOR_H

#include "nlohmann/json.hpp"

#include "mmc_blob_allocator.h"
#include "mmc_locality_strategy.h"
#include "mmc_read_write_lock.h"
#include "mmc_meta_metric_manager.h"

namespace ock {
namespace mmc {

constexpr int LEVEL_BASE = 100;

using MmcMemPoolInitInfo = std::map<MmcLocation, MmcLocalMemlInitInfo>;

inline std::ostream &operator<<(std::ostream &os, const std::vector<MmcMemBlobPtr> &vec)
{
    os << ", Rank[";
    for (size_t i = 0; i < vec.size(); ++i) {
        if (i > 0) {
            os << ", ";
        }
        os << vec[i]->Rank();
    }
    os << "]";
    return os;
}

class MmcGlobalAllocator : public MmcReferable {
public:
    MmcGlobalAllocator() = default;

    /**
     * @brief
     * Implements the blob allocation strategy.
     * @param allocOpt
     * 1. When preferredRank is empty (in practice, there is at least one local rank), numBlobs can be any value
     *    <= MAX_BLOB_COPIES.
     * 2. When preferredRank is nonempty, ranks must be unique, and the number of ranks must be <= numBlobs.
     * 3. When preferredRank contains more than one rank, allocation is always forced. For example:
     *    with replicaNum=4 and preferredLocalServiceIDs=[0,1], allocate one replica on each of ranks 0 and 1.
     *    Allocate the remaining two replicas using the default strategy, excluding ranks already allocated to.
     * @param blobs
     * @return Result
     */
    Result Alloc(const AllocOptions &allocOpt, std::vector<MmcMemBlobPtr> &blobs)
    {
        std::unordered_set<uint32_t> uniqueRanks(allocOpt.preferredRank_.begin(), allocOpt.preferredRank_.end());
        // ALLOC_LOCAL_FIRST: preferredRank_ contains candidate local ranks; numBlobs >= preferredRank_.size() is not
        // required.
        bool isLocalFirst = (allocOpt.flags_ & 0xFF) == ALLOC_LOCAL_FIRST;
        if ((!isLocalFirst && allocOpt.numBlobs_ < allocOpt.preferredRank_.size()) ||
            uniqueRanks.size() != allocOpt.preferredRank_.size()) {
            MMC_LOG_ERROR("Invalid alloc option: " << allocOpt);
            return MMC_ERROR;
        }

        AllocOptions allocReq = allocOpt;
        if (allocReq.mediaType_ == MEDIA_NONE) {
            allocReq.mediaType_ = static_cast<uint16_t>(GetTopLayerMediumType());
        }
        std::unordered_set<uint32_t> excludeRanks;
        AppendDrainingRanks(excludeRanks);
        // ForceAssign does not receive extludeRans (see mMmcLocalityStrategy::ForceAssign) and can only be pre-rejected;
        // The rest of the flag (ARRANGE/RANDOM/ LOCAL_FIRST) candidate filters were completed by extludeRanks inside InnerAlloc.
        // You can't refuse here as a whole, otherwise a single candidate for the same node of LOCAL_FIRST will be killed by mistake.
        if ((allocReq.flags_ & 0xFF) == ALLOC_FORCE_BY_RANK && !allocReq.preferredRank_.empty()) {
            for (const auto rank : allocReq.preferredRank_) {
                if (excludeRanks.find(rank) != excludeRanks.end()) {
                    // returns -3016 (short capacity) instead of MMC_ERROR:drain's workker retrying only -3016 for target,
                    // "Target rank is automatically converted to another rank when it's marked as driving" during the migration.
                    // Also block the window where the data is copied to rank, which is no longer moved by anyone.
                    MMC_LOG_WARN("Alloc rejected: rank " << rank << " is draining, req: " << allocReq);
                    return MMC_NOT_ENOUGH_MEMORY;
                }
            }
        }
        globalAllocLock_.LockRead();
        // ALLOC_LOCAL_FIRST: HandleAlloc has expanded preferredRank_ to all ranks on the same node.
        if (isLocalFirst) {
            auto ret = InnerAlloc(allocReq, blobs, excludeRanks);
            if (ret == MMC_OK) {
                globalAllocLock_.UnlockRead();
                return ret;
            }
            // Allocation failed on every rank in the weighted target backendId (no space/rank offline); fall back to
            // all ranks randomly.
            // globalAllocLock_ is still read-locked here, and Free() -> Free(blob) calls LockRead() again.
            // std::shared_mutex is not reentrant: a queued writer (Mount/Unmount) can deadlock with the second read
            // lock.
            // Unlock before freeing, then relock for fallback retry, consistent with other Free call sites in this
            // file.
            globalAllocLock_.UnlockRead();
            Free(blobs);
            globalAllocLock_.LockRead();
            excludeRanks.clear();
            // Back to all ranks randomly avoids driving runk, otherwise the data will be written back to the source node during the drain
            AppendDrainingRanks(excludeRanks);
            AllocOptions randomReq = allocReq;
            randomReq.flags_ = static_cast<uint32_t>(ALLOC_RANDOM);
            randomReq.preferredRank_.clear();
            MmcMetaMetricManager::GetInstance().IncrementLocalFirstFallbackCounter();
            MMC_LOG_WARN("ALLOC_LOCAL_FIRST: target backendId[" << allocReq.targetBackendId_ << "] alloc failed for "
                                                                << "callerRank=" << allocReq.callerRank_
                                                                << ", retry with ALLOC_RANDOM");
            ret = InnerAlloc(randomReq, blobs, excludeRanks);
            globalAllocLock_.UnlockRead();
            if (ret != MMC_OK) {
                Free(blobs);
                MMC_LOG_ERROR("Local first alloc failed, ret: " << ret << ", allocReq: " << allocReq);
            }
            return ret;
        }
        if (allocReq.preferredRank_.size() <= 1u) {
            auto ret = InnerAlloc(allocReq, blobs, excludeRanks);
            globalAllocLock_.UnlockRead();
            if (ret != MMC_OK) {
                Free(blobs);
                if (ret == MMC_NOT_ENOUGH_MEMORY) {
                    // Capacity failed (retryable): the caller retrys/replaces the target and cannot play ERRO here
                    MMC_LOG_WARN("Simple alloc out of space, ret: " << ret << ", allocReq: " << allocReq);
                } else {
                    MMC_LOG_ERROR("Simple alloc failed, ret: " << ret << ", allocReq: " << allocReq);
                }
            }
            return ret;
        }
        Result result{};
        for (const uint32_t rank : allocReq.preferredRank_) {
            AllocOptions tmpAllocReq = allocReq;
            tmpAllocReq.preferredRank_ = {rank};
            tmpAllocReq.numBlobs_ = 1u;
            tmpAllocReq.flags_ = static_cast<uint32_t>(ALLOC_FORCE_BY_RANK);
            if ((result = InnerAlloc(tmpAllocReq, blobs, excludeRanks)) != MMC_OK) {
                MMC_LOG_ERROR("Force alloc failed, result: " << result << ", allocReq: " << tmpAllocReq);
                globalAllocLock_.UnlockRead();
                Free(blobs);
                return result;
            }
        }
        excludeRanks.insert(allocReq.preferredRank_.begin(), allocReq.preferredRank_.end());
        if (allocReq.numBlobs_ - allocReq.preferredRank_.size() > 0) {
            AllocOptions tmpAllocReq = allocReq;
            tmpAllocReq.numBlobs_ = allocReq.numBlobs_ - allocReq.preferredRank_.size();
            tmpAllocReq.flags_ = static_cast<uint32_t>(ALLOC_RANDOM);
            if ((result = InnerAlloc(tmpAllocReq, blobs, excludeRanks)) != MMC_OK) {
                MMC_LOG_ERROR("Arrange alloc failed, result: " << result << ", allocReq: " << tmpAllocReq);
                globalAllocLock_.UnlockRead();
                Free(blobs);
                return result;
            }
        }
        globalAllocLock_.UnlockRead();
        if (blobs.size() != allocReq.numBlobs_) {
            MMC_LOG_ERROR("More alloc failed, " << allocReq << blobs);
            Free(blobs);
            return MMC_ERROR;
        }
        MMC_LOG_DEBUG("More alloc, " << allocReq << blobs);
        return MMC_OK;
    }

    // Wyniki pozostają w kolejności wejścia. Sukces oznacza komplet replik jednego
    // klucza; brak którejkolwiek wymaganej repliki wycofuje tylko ten klucz.
    // Parametry wyjściowe nie mogą zawierać bloków oczekujących na zwolnienie.
    void AllocBatch(const std::vector<AllocOptions> &options,
                    std::vector<std::vector<MmcMemBlobPtr>> &blobs, std::vector<Result> &results)
    {
        blobs.clear();
        blobs.resize(options.size());
        results.assign(options.size(), MMC_ERROR);
        if (options.empty()) {
            return;
        }

        auto nextRand = []() -> uint64_t {
            thread_local uint64_t state = []() {
                uint64_t seed = static_cast<uint64_t>(std::random_device{}()) << 32 |
                                static_cast<uint64_t>(std::random_device{}());
                return (seed != 0) ? seed : 0x9E3779B97F4A7C15ULL;
            }();
            state ^= state >> 12;
            state ^= state << 25;
            state ^= state >> 27;
            return state * 0x2545F4914F6CDD1DULL;
        };

        auto hasDuplicateRanks = [](const std::vector<uint32_t> &ranks) -> bool {
            const size_t k = ranks.size();
            if (k <= 1) {
                return false;
            }
            if (k <= 8) {
                for (size_t a = 0; a < k; ++a) {
                    for (size_t b = a + 1; b < k; ++b) {
                        if (ranks[a] == ranks[b]) {
                            return true;
                        }
                    }
                }
                return false;
            }
            std::vector<uint32_t> copy(ranks);
            std::sort(copy.begin(), copy.end());
            return std::adjacent_find(copy.begin(), copy.end()) != copy.end();
        };

        struct RankEntry {
            uint32_t rank = 0;
            MmcBlobAllocator *alloc = nullptr;
        };

        auto findRankIdx = [](const std::vector<RankEntry> &snap, uint32_t rank) -> int {
            if (rank < snap.size() && snap[rank].rank == rank) {
                return static_cast<int>(rank);
            }
            auto it = std::lower_bound(snap.begin(), snap.end(), rank,
                                       [](const RankEntry &e, uint32_t r) { return e.rank < r; });
            if (it != snap.end() && it->rank == rank) {
                return static_cast<int>(it - snap.begin());
            }
            return -1;
        };

        // Blokada odczytu chroni zamontowane alokatory przez planowanie i przydział.
        // Nie blokuje innych czytelników, w tym równoległego Alloc/Free.
        ReadLock batchGuard(globalAllocLock_);
        try {
            if (allocators_.empty()) {
                return;
            }
            const MediaType topMedia = allocators_.begin()->first.mediaType_;
            auto resolveMedia = [&](uint16_t rawMedia) -> MediaType {
                MediaType m = static_cast<MediaType>(rawMedia);
                return (m == MEDIA_NONE) ? topMedia : m;
            };
            auto buildMediaSnapshot = [&](MediaType media) {
                std::vector<RankEntry> snap;
                if (media >= MEDIA_NONE) {
                    return snap;
                }
                for (auto it = allocators_.lower_bound({0, media});
                     it != allocators_.end() && it->first.mediaType_ == media; ++it) {
                    if (it->second != nullptr) {
                        snap.push_back({it->first.rank_, it->second.Get()});
                    }
                }
                return snap;
            };

            // Sprawdzenie warunków szybkiej ścieżki (>95% paczek KV-cache):
            // numBlobs == 1, wspólne medium, wspólny alignedSize (obejmuje też ALLOC_LOCAL_FIRST).
            const MediaType firstMedia = resolveMedia(options[0].mediaType_);
            const uint64_t firstAligned = MmcBlobAllocator::AllocSizeAlignUp(options[0].blobSize_);
            bool canFastPath = (firstMedia < MEDIA_NONE && options[0].blobSize_ > 0 && firstAligned != UINT64_MAX);
            if (canFastPath) {
                for (size_t i = 0; i < options.size(); ++i) {
                    const auto &opt = options[i];
                    const bool isLocalFirst = (opt.flags_ & 0xFF) == ALLOC_LOCAL_FIRST;
                    if (opt.numBlobs_ != 1 || opt.blobSize_ == 0 ||
                        MmcBlobAllocator::AllocSizeAlignUp(opt.blobSize_) != firstAligned ||
                        resolveMedia(opt.mediaType_) != firstMedia ||
                        (!isLocalFirst && opt.preferredRank_.size() > 1) ||
                        hasDuplicateRanks(opt.preferredRank_)) {
                        canFastPath = false;
                        break;
                    }
                }
            }

            if (canFastPath) {
                const auto snap = buildMediaSnapshot(firstMedia);
                const size_t R = snap.size();
                if (R == 0) {
                    return;
                }
                std::vector<size_t> order(R);
                for (size_t r = 0; r < R; ++r) {
                    order[r] = r;
                }
                for (size_t r = R; r > 1; --r) {
                    std::swap(order[r - 1], order[nextRand() % r]);
                }

                struct FastKey {
                    size_t next = 0;
                    uint32_t baseOrder = 0;
                    int preferredIdx = -1;
                    uint8_t strategy = 0;
                    bool inFallback = false;
                };
                std::vector<FastKey> keys(options.size());
                std::vector<uint8_t> exhausted(R, 0);
                std::vector<std::vector<size_t>> buckets(R);
                std::vector<std::vector<size_t>> nextBuckets(R);
                std::vector<size_t> touched;
                std::vector<size_t> nextTouched;
                touched.reserve(R);
                nextTouched.reserve(R);

                auto enqueue = [&](std::vector<std::vector<size_t>> &b, std::vector<size_t> &t,
                                   size_t rankIdx, size_t keyIdx) {
                    if (b[rankIdx].empty()) {
                        t.push_back(rankIdx);
                    }
                    b[rankIdx].push_back(keyIdx);
                };

                auto triggerFastFallback = [&](size_t keyIdx, std::vector<std::vector<size_t>> &b,
                                               std::vector<size_t> &t) {
                    const auto &opt = options[keyIdx];
                    auto &fk = keys[keyIdx];
                    MmcMetaMetricManager::GetInstance().IncrementLocalFirstFallbackCounter();
                    MMC_LOG_WARN("ALLOC_LOCAL_FIRST: target backendId[" << opt.targetBackendId_
                                                                        << "] alloc failed for callerRank="
                                                                        << opt.callerRank_
                                                                        << ", retry with ALLOC_RANDOM");
                    fk.inFallback = true;
                    fk.next = 0;
                    while (fk.next < R) {
                        const size_t cand = order[(fk.baseOrder + fk.next++) % R];
                        if (!exhausted[cand]) {
                            enqueue(b, t, cand, keyIdx);
                            return;
                        }
                    }
                };

                // Paskowe grupowanie po 32 klucze dla ALLOC_RANDOM daje prawdziwe paczki na rank
                // zamiast rozsypywania małego batcha po 1-2 klucze na wszystkie ranki klastra.
                constexpr size_t kRandomStripeSize = 32;
                const size_t batchBase = static_cast<size_t>(nextRand() % R);
                for (size_t i = 0; i < options.size(); ++i) {
                    blobs[i].reserve(1);
                    const auto &opt = options[i];
                    auto &fk = keys[i];
                    fk.strategy = static_cast<uint8_t>(opt.flags_ & 0xFF);
                    fk.baseOrder = static_cast<uint32_t>((batchBase + (i / kRandomStripeSize)) % R);

                    if (fk.strategy == ALLOC_FORCE_BY_RANK) {
                        const uint32_t targetRank = opt.preferredRank_.empty() ? 0U : opt.preferredRank_[0];
                        const int rIdx = findRankIdx(snap, targetRank);
                        if (rIdx >= 0) {
                            enqueue(buckets, touched, static_cast<size_t>(rIdx), i);
                        }
                    } else if (fk.strategy == ALLOC_LOCAL_FIRST) {
                        bool foundLocal = false;
                        while (fk.next < opt.preferredRank_.size()) {
                            const int rIdx = findRankIdx(snap, opt.preferredRank_[fk.next++]);
                            if (rIdx >= 0) {
                                enqueue(buckets, touched, static_cast<size_t>(rIdx), i);
                                foundLocal = true;
                                break;
                            }
                        }
                        if (!foundLocal) {
                            triggerFastFallback(i, buckets, touched);
                        }
                    } else if (fk.strategy != ALLOC_RANDOM && !opt.preferredRank_.empty()) {
                        const int rIdx = findRankIdx(snap, opt.preferredRank_[0]);
                        if (rIdx >= 0) {
                            fk.preferredIdx = rIdx;
                            enqueue(buckets, touched, static_cast<size_t>(rIdx), i);
                        } else {
                            const size_t cand = order[fk.baseOrder];
                            fk.next = 1;
                            enqueue(buckets, touched, cand, i);
                        }
                    } else {
                        const size_t cand = order[fk.baseOrder];
                        fk.next = 1;
                        enqueue(buckets, touched, cand, i);
                    }
                }

                std::vector<uint64_t> sizes;
                uint64_t totalAllocated = 0;
                auto advanceFailedFastKey = [&](size_t keyIdx) {
                    auto &fk = keys[keyIdx];
                    if (fk.strategy == ALLOC_FORCE_BY_RANK) {
                        return;
                    }
                    if (fk.strategy == ALLOC_LOCAL_FIRST && !fk.inFallback) {
                        bool foundLocal = false;
                        while (fk.next < options[keyIdx].preferredRank_.size()) {
                            const int rIdx2 = findRankIdx(snap, options[keyIdx].preferredRank_[fk.next++]);
                            if (rIdx2 >= 0 && !exhausted[static_cast<size_t>(rIdx2)]) {
                                enqueue(nextBuckets, nextTouched, static_cast<size_t>(rIdx2), keyIdx);
                                foundLocal = true;
                                break;
                            }
                        }
                        if (!foundLocal) {
                            triggerFastFallback(keyIdx, nextBuckets, nextTouched);
                        }
                    } else {
                        while (fk.next < R) {
                            const size_t cand = order[(fk.baseOrder + fk.next++) % R];
                            if (static_cast<int>(cand) == fk.preferredIdx || exhausted[cand]) {
                                continue;
                            }
                            enqueue(nextBuckets, nextTouched, cand, keyIdx);
                            break;
                        }
                    }
                };

                while (!touched.empty()) {
                    for (size_t rIdx : touched) {
                        auto &bucket = buckets[rIdx];
                        if (exhausted[rIdx]) {
                            // Rank został wyczerpany wcześniej w poprzedniej iteracji — omijamy zbędne AllocBatch.
                            for (size_t keyIdx : bucket) {
                                advanceFailedFastKey(keyIdx);
                            }
                            bucket.clear();
                            continue;
                        }
                        sizes.clear();
                        sizes.reserve(bucket.size());
                        for (size_t keyIdx : bucket) {
                            sizes.push_back(options[keyIdx].blobSize_);
                        }
                        auto allocated = snap[rIdx].alloc->AllocBatch(sizes);
                        // Przekazujemy najpierw wszystkie udane bloki do blobs (noexcept dzięki reserve).
                        bool anyFailed = false;
                        for (size_t j = 0; j < bucket.size(); ++j) {
                            if (j < allocated.size() && allocated[j] != nullptr) {
                                totalAllocated += allocated[j]->AllocSize();
                                blobs[bucket[j]].push_back(std::move(allocated[j]));
                            } else {
                                anyFailed = true;
                            }
                        }
                        if (anyFailed) {
                            exhausted[rIdx] = 1;
                            for (size_t j = 0; j < bucket.size(); ++j) {
                                const size_t keyIdx = bucket[j];
                                if (blobs[keyIdx].empty()) {
                                    advanceFailedFastKey(keyIdx);
                                }
                            }
                        }
                        bucket.clear();
                    }
                    touched.clear();
                    std::swap(buckets, nextBuckets);
                    std::swap(touched, nextTouched);
                }

                // Publikacja wyników i pojedyncza aktualizacja usedSize_ (noexcept).
                for (size_t i = 0; i < options.size(); ++i) {
                    if (blobs[i].size() == 1) {
                        results[i] = MMC_OK;
                    }
                }
                if (totalAllocated > 0) {
                    usedSize_[firstMedia].fetch_add(totalAllocated, std::memory_order_relaxed);
                }
                return;
            }

            // Ścieżka ogólna: numBlobs > 1, mieszane rozmiary lub mieszane media.
            std::array<std::vector<RankEntry>, MEDIA_NONE> snapshots;
            std::array<bool, MEDIA_NONE> snapBuilt{};
            auto getSnap = [&](MediaType m) -> const std::vector<RankEntry> & {
                if (!snapBuilt[m]) {
                    snapshots[m] = buildMediaSnapshot(m);
                    snapBuilt[m] = true;
                }
                return snapshots[m];
            };

            struct Request {
                std::vector<MmcLocation> candidates;
                size_t next = 0;
                size_t mandatory = 0;
                MediaType media = MEDIA_NONE;
                uint64_t alignedSize = 0;
                bool isLocalFirst = false;
                bool inFallback = false;
                bool failed = false;
            };
            std::vector<Request> requests(options.size());

            auto releaseKeyBlobs = [&](size_t index) {
                for (const auto &blob : blobs[index]) {
                    allocators_.at({blob->Rank(), static_cast<MediaType>(blob->Type())})->Release(blob);
                }
                blobs[index].clear();
            };
            auto buildShuffledCandidates = [&](MediaType media, const std::vector<MmcLocation> &exclude) {
                std::vector<MmcLocation> remaining;
                const auto &snap = getSnap(media);
                remaining.reserve(snap.size());
                for (const auto &entry : snap) {
                    bool listed = false;
                    for (const auto &loc : exclude) {
                        if (loc.rank_ == entry.rank) {
                            listed = true;
                            break;
                        }
                    }
                    if (!listed) {
                        remaining.push_back({entry.rank, media});
                    }
                }
                for (size_t r = remaining.size(); r > 1; --r) {
                    std::swap(remaining[r - 1], remaining[nextRand() % r]);
                }
                return remaining;
            };
            auto triggerLocalFirstFallback = [&](size_t index) {
                auto &req = requests[index];
                const auto &opt = options[index];
                releaseKeyBlobs(index);
                MmcMetaMetricManager::GetInstance().IncrementLocalFirstFallbackCounter();
                MMC_LOG_WARN("ALLOC_LOCAL_FIRST: target backendId[" << opt.targetBackendId_ << "] alloc failed for "
                                                                    << "callerRank=" << opt.callerRank_
                                                                    << ", retry with ALLOC_RANDOM");
                req.inFallback = true;
                req.next = 0;
                req.mandatory = 0;
                req.candidates = buildShuffledCandidates(req.media, {});
                if (req.candidates.size() < opt.numBlobs_) {
                    req.failed = true;
                }
            };
            auto countMountedCandidates = [&](MediaType media, const std::vector<MmcLocation> &candidates) -> size_t {
                const auto &snap = getSnap(media);
                size_t count = 0;
                for (const auto &loc : candidates) {
                    if (findRankIdx(snap, loc.rank_) >= 0) {
                        ++count;
                    }
                }
                return count;
            };

            for (size_t i = 0; i < options.size(); ++i) {
                const auto &opt = options[i];
                auto &request = requests[i];
                const bool isLocalFirst = (opt.flags_ & 0xFF) == ALLOC_LOCAL_FIRST;
                if (opt.numBlobs_ == 0 || hasDuplicateRanks(opt.preferredRank_) ||
                    (!isLocalFirst && opt.numBlobs_ < opt.preferredRank_.size())) {
                    request.failed = true;
                    continue;
                }
                MediaType media = resolveMedia(opt.mediaType_);
                if (media >= MEDIA_NONE) {
                    request.failed = true;
                    continue;
                }
                request.media = media;
                request.alignedSize = MmcBlobAllocator::AllocSizeAlignUp(opt.blobSize_);
                request.isLocalFirst = isLocalFirst;
                blobs[i].reserve(opt.numBlobs_);
                if (getSnap(media).size() < opt.numBlobs_) {
                    request.failed = true;
                    continue;
                }

                if (isLocalFirst) {
                    request.candidates.reserve(opt.preferredRank_.size());
                    for (uint32_t rank : opt.preferredRank_) {
                        request.candidates.push_back({rank, media});
                    }
                    if (countMountedCandidates(media, request.candidates) < opt.numBlobs_) {
                        triggerLocalFirstFallback(i);
                    }
                    continue;
                }

                const bool force = (opt.flags_ & 0xFF) == ALLOC_FORCE_BY_RANK;
                if (opt.preferredRank_.size() > 1 || force) {
                    if (force && opt.preferredRank_.size() <= 1 && opt.numBlobs_ != 1) {
                        request.failed = true;
                        continue;
                    }
                    for (uint32_t rank : opt.preferredRank_) {
                        request.candidates.push_back({rank, media});
                    }
                    if (request.candidates.empty()) {
                        request.candidates.push_back({0, media});
                    }
                    request.mandatory = request.candidates.size();
                } else if ((opt.flags_ & 0xFF) != ALLOC_RANDOM && !opt.preferredRank_.empty()) {
                    request.candidates.push_back({opt.preferredRank_[0], media});
                }
                if (!force || opt.preferredRank_.size() > 1) {
                    auto remaining = buildShuffledCandidates(media, request.candidates);
                    request.candidates.insert(request.candidates.end(), remaining.begin(), remaining.end());
                }
                if (countMountedCandidates(media, request.candidates) < opt.numBlobs_) {
                    request.failed = true;
                }
            }

            // Zbiór wyczerpanych (MmcLocation, alignedSize) dla tej paczki.
            std::set<std::pair<MmcLocation, uint64_t>> exhaustedLocSizes;
            for (;;) {
                std::map<MmcLocation, std::vector<size_t>> groups;
                for (size_t i = 0; i < options.size(); ++i) {
                    auto &req = requests[i];
                    if (req.failed || blobs[i].size() >= options[i].numBlobs_) {
                        continue;
                    }
                    bool scheduled = false;
                    while (req.next < req.candidates.size()) {
                        const MmcLocation &cand = req.candidates[req.next];
                        if (exhaustedLocSizes.count({cand, req.alignedSize}) == 0) {
                            groups[cand].push_back(i);
                            ++req.next;
                            scheduled = true;
                            break;
                        }
                        ++req.next;
                        if (!(req.isLocalFirst && !req.inFallback) && req.next <= req.mandatory) {
                            req.failed = true;
                            releaseKeyBlobs(i);
                            break;
                        }
                    }
                    if (!scheduled && !req.failed && blobs[i].size() < options[i].numBlobs_ &&
                        req.isLocalFirst && !req.inFallback) {
                        triggerLocalFirstFallback(i);
                        while (!req.failed && req.next < req.candidates.size()) {
                            const MmcLocation &cand = req.candidates[req.next++];
                            if (exhaustedLocSizes.count({cand, req.alignedSize}) == 0) {
                                groups[cand].push_back(i);
                                break;
                            }
                        }
                    }
                }
                if (groups.empty()) {
                    break;
                }
                for (const auto &group : groups) {
                    std::vector<uint64_t> sizes;
                    sizes.reserve(group.second.size());
                    for (size_t index : group.second) {
                        sizes.push_back(options[index].blobSize_);
                    }
                    const auto &snap = getSnap(group.first.mediaType_);
                    const int rIdx = findRankIdx(snap, group.first.rank_);
                    std::vector<MmcMemBlobPtr> allocated(group.second.size());
                    if (rIdx >= 0) {
                        allocated = snap[static_cast<size_t>(rIdx)].alloc->AllocBatch(sizes);
                    }
                    // Przekazujemy najpierw wszystkie udane bloki z grupy do blobs (noexcept dzięki reserve),
                    // aby późniejszy std::bad_alloc np. w triggerLocalFirstFallback nie spowodował wycieku slotów.
                    for (size_t j = 0; j < group.second.size(); ++j) {
                        if (j < allocated.size() && allocated[j] != nullptr) {
                            blobs[group.second[j]].push_back(allocated[j]);
                        }
                    }
                    for (size_t j = 0; j < group.second.size(); ++j) {
                        if (j < allocated.size() && allocated[j] != nullptr) {
                            continue;
                        }
                        size_t index = group.second[j];
                        auto &req = requests[index];
                        exhaustedLocSizes.insert({group.first, req.alignedSize});
                        if ((req.isLocalFirst && !req.inFallback)
                                ? ((options[index].numBlobs_ - blobs[index].size()) >
                                   (req.candidates.size() - req.next))
                                : (req.next <= req.mandatory ||
                                   (options[index].numBlobs_ - blobs[index].size()) >
                                       (req.candidates.size() - req.next))) {
                            if (req.isLocalFirst && !req.inFallback) {
                                triggerLocalFirstFallback(index);
                            } else {
                                req.failed = true;
                                releaseKeyBlobs(index);
                            }
                        }
                    }
                }
            }

            std::array<uint64_t, MEDIA_NONE> mediaDelta{};
            for (size_t i = 0; i < options.size(); ++i) {
                if (!requests[i].failed && blobs[i].size() == options[i].numBlobs_) {
                    results[i] = MMC_OK;
                    for (const auto &blob : blobs[i]) {
                        if (blob->Type() < MEDIA_NONE) {
                            mediaDelta[blob->Type()] += blob->AllocSize();
                        }
                    }
                } else {
                    releaseKeyBlobs(i);
                }
            }
            for (size_t m = 0; m < MEDIA_NONE; ++m) {
                if (mediaDelta[m] > 0) {
                    usedSize_[m].fetch_add(mediaDelta[m], std::memory_order_relaxed);
                }
            }
        } catch (...) {
            for (size_t i = 0; i < blobs.size(); ++i) {
                for (const auto &blob : blobs[i]) {
                    allocators_.at({blob->Rank(), static_cast<MediaType>(blob->Type())})->Release(blob);
                }
                blobs[i].clear();
                results[i] = MMC_ERROR;
            }
            throw;
        }
    }

    void Free(std::vector<MmcMemBlobPtr> &blobs) noexcept
    {
        for (const auto &blob : blobs) {
            Free(blob);
        }
        blobs.clear();
    }

    Result Free(const MmcMemBlobPtr &blob)
    {
        if (blob == nullptr) {
            MMC_LOG_ERROR("Free blob failed, blob is nullptr");
            return MMC_INVALID_PARAM;
        }
        if (blob->Type() == MEDIA_SSD) {
            MMC_LOG_DEBUG("Free SSD blob (UBS IO managed), skipping allocator release, blob: " << blob->GetDesc());
            return MMC_OK;
        }
        globalAllocLock_.LockRead();
        const MmcLocation location{blob->Rank(), static_cast<MediaType>(blob->Type())};
        const auto iter = allocators_.find(location);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Free blob failed, location not found, rank: " << location.rank_
                                                                         << ", mediaType: " << location.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Free blob failed, allocator is nullptr");
            return MMC_ERROR;
        }
        Result ret = allocator->Release(blob);
        if (ret == MMC_OK && static_cast<int>(location.mediaType_) < MEDIA_NONE) {
            SubSat(usedSize_[location.mediaType_], blob->AllocSize());
        }
        globalAllocLock_.UnlockRead();
        if (ret != MMC_OK) {
            MMC_LOG_ERROR("Free blob failed, blob: " << blob->GetDesc());
        }
        return ret;
    };

    Result Mount(const MmcLocation &loc, const MmcLocalMemlInitInfo &localMemInitInfo, bool enableMaxValueMode = false)
    {
        globalAllocLock_.LockWrite();
        auto iter = allocators_.find(loc);
        if (iter != allocators_.end()) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_INFO("not need mount at the existing position, loc: " << loc);
            return MMC_OK;
        }

        MMC_LOG_INFO("GlobalAllocator Mount " << loc << " enableMaxValueMode:" << enableMaxValueMode);
        enableMaxValueMode_.store(enableMaxValueMode, std::memory_order_relaxed);
        auto allocator = MmcBlobAllocator::Create(loc, localMemInitInfo, enableMaxValueMode, &maxAlignedSize_);
        allocators_[loc] = allocator;
        if (allocator != nullptr && static_cast<int>(loc.mediaType_) < MEDIA_NONE) {
            totalSize_[loc.mediaType_].fetch_add(allocator->GetUsageInfo().first, std::memory_order_relaxed);
        }

        MMC_LOG_TRACE("Mount bm on " << loc << ", capacity:" << localMemInitInfo.capacity_ << "  successfully");
        globalAllocLock_.UnlockWrite();
        return MMC_OK;
    }

    Result Start(const MmcLocation &loc)
    {
        globalAllocLock_.LockRead();
        const auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("location not found, rank: " << loc.rank_ << ", mediaType: " << loc.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Start failed, allocator is nullptr");
            return MMC_ERROR;
        }
        allocator->Start();
        globalAllocLock_.UnlockRead();
        return MMC_OK;
    }

    Result Stop(const MmcLocation &loc)
    {
        globalAllocLock_.LockRead();
        const auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("location not found, rank: " << loc.rank_ << ", mediaType: " << loc.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Stop failed, allocator is nullptr");
            return MMC_ERROR;
        }
        allocator->Stop();
        MMC_LOG_TRACE("Stop one bm successfully, loc: " << loc);
        globalAllocLock_.UnlockRead();
        return MMC_OK;
    }

    Result Unmount(const MmcLocation &loc)
    {
        globalAllocLock_.LockWrite();
        auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Cannot find the given {rank:" << loc.rank_ << ", type:" << loc.mediaType_
                                                         << "} in the mem pool");
            return MMC_INVALID_PARAM;
        }
        if (iter->second == nullptr) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Unmount failed, allocator is nullptr");
            return MMC_ERROR;
        }
        if (!iter->second->CanUnmount()) {
            globalAllocLock_.UnlockWrite();
            MMC_LOG_ERROR("Cannot unmount the given {rank:" << loc.rank_ << ", type:" << loc.mediaType_
                                                            << "}  in the mem pool, space is in use");
            return MMC_INVALID_PARAM;
        }
        if (static_cast<int>(loc.mediaType_) < MEDIA_NONE) {
            const auto usage = iter->second->GetUsageInfo();
            SubSat(totalSize_[loc.mediaType_], usage.first);
            SubSat(usedSize_[loc.mediaType_], usage.second);
        }
        allocators_.erase(iter);
        MMC_LOG_DEBUG("Unmount one bm successfully, loc: " << loc);
        globalAllocLock_.UnlockWrite();
        return MMC_OK;
    }

    // Dead node cleanup: discard the entire allocator without checking allocatedSize_==0.
    Result ForceUnmount(const MmcLocation &loc)
    {
        globalAllocLock_.LockWrite();
        auto iter = allocators_.find(loc);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockWrite();
            return MMC_OK;
        }
        // For dead nodes, RemoveBlobsForDeadRank discards blobs without calling Free, so usedSize_ still includes
        // this rank's usage. Subtract the allocator's actual capacity and usage, as in Unmount, to prevent Mount
        // from counting them again after reconnection.
        if (static_cast<int>(loc.mediaType_) < MEDIA_NONE && iter->second != nullptr) {
            const auto usage = iter->second->GetUsageInfo();
            SubSat(totalSize_[loc.mediaType_], usage.first);
            SubSat(usedSize_[loc.mediaType_], usage.second);
        }
        allocators_.erase(iter);
        globalAllocLock_.UnlockWrite();
        MMC_LOG_WARN("ForceUnmount bm for dead rank, loc: " << loc);
        return MMC_OK;
    }

    Result BuildFromBlobs(const MmcLocation &location, std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList)
    {
        globalAllocLock_.LockRead();
        const auto iter = allocators_.find(location);
        if (iter == allocators_.end()) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("Build from blobs failed, location not found, rank: " << location.rank_ << ", mediaType: "
                                                                                << location.mediaType_);
            return MMC_INVALID_PARAM;
        }

        const auto &allocator = iter->second;
        if (allocator == nullptr) {
            globalAllocLock_.UnlockRead();
            MMC_LOG_ERROR("BuildFromBlobs failed, allocator is nullptr");
            return MMC_ERROR;
        }
        const bool needUpdateUsage = static_cast<int>(location.mediaType_) < MEDIA_NONE;
        const uint64_t usedBefore = needUpdateUsage ? allocator->GetUsageInfo().second : 0;
        Result ret = allocator->BuildFromBlobs(blobList);
        if (ret == MMC_OK && needUpdateUsage) {
            const uint64_t usedAfter = allocator->GetUsageInfo().second;
            if (usedAfter > usedBefore) {
                usedSize_[location.mediaType_].fetch_add(usedAfter - usedBefore, std::memory_order_relaxed);
            }
        }
        globalAllocLock_.UnlockRead();
        return ret;
    }

    // Check whether (rank, media) still has allocated blobs to allow an early exit before disconnection cleanup.
    bool HasAllocatedBlobs(uint32_t rank, MediaType media)
    {
        globalAllocLock_.LockRead();
        auto iter = allocators_.find(MmcLocation{rank, media});
        bool has = (iter != allocators_.end() && iter->second != nullptr && !iter->second->CanUnmount());
        globalAllocLock_.UnlockRead();
        return has;
    }

    void GetUsedInfo(uint64_t (&totalSize)[MEDIA_NONE], uint64_t (&usedSize)[MEDIA_NONE])
    {
        // Hot path: read the approximate per-media counters instead of taking
        // the global lock and walking every rank allocator.
        for (int i = 0; i < MEDIA_NONE; ++i) {
            totalSize[i] = totalSize_[i].load(std::memory_order_relaxed);
            usedSize[i] = usedSize_[i].load(std::memory_order_relaxed);
        }

        // Draining rank does not participate in distribution (Alloc skips), but its capacity is in the counter that is still in use above.
        // If you use it directly to calculate the water level, it'll be in the middle and later stages.
        // Eviction does not start when the live ranks are full but the global watermark stays low. Writes keep failing with -3016.
        // So here's the water level of the "distributable pool" where you're taking the water and the actual occupancy from the total.
        // Use allocatedSize_ (including the actual number of applications for alignment/padding) instead of resetSize_ (the size of the logical content).
        const auto drainingRanks = GetDrainingRanks();
        if (drainingRanks.empty()) {
            return;
        }
        globalAllocLock_.LockRead();
        for (const auto &entry : allocators_) {
            const auto &location = entry.first;
            const auto &allocator = entry.second;
            if (allocator == nullptr || drainingRanks.find(location.rank_) == drainingRanks.end()) {
                continue;
            }
            const int media = static_cast<int>(location.mediaType_);
            if (media < 0 || media >= MEDIA_NONE) {
                continue;
            }
            const auto usage = allocator->GetUsageInfo(); // {capacity_, allocatedSize_}
            // The counter is similar. It's saturated, so it doesn't have to be negative.
            totalSize[media] = totalSize[media] > usage.first ? totalSize[media] - usage.first : 0;
            usedSize[media] = usedSize[media] > usage.second ? usedSize[media] - usage.second : 0;
        }
        globalAllocLock_.UnlockRead();
    }

    uint64_t GetFreeSpace(MediaType type)
    {
        if (type == MEDIA_NONE || type == MEDIA_SSD) {
            return 0;
        }
        uint64_t totalSize[MEDIA_NONE] = {0};
        uint64_t usedSize[MEDIA_NONE] = {0};
        GetUsedInfo(totalSize, usedSize);
        return totalSize[type] - usedSize[type];
    }

    /**
     * @brief Get the largest contiguous free block size across all ranks for the specified medium.
     * @param type    [in] Medium type; MEDIA_NONE indicates the top-layer medium.
     * @return Largest contiguous free block size, or 0 if no allocator is available.
     */
    uint64_t GetMaxContiguousFreeSize(MediaType type)
    {
        if (type == MEDIA_NONE) {
            type = GetTopLayerMediumType();
        }
        if (type == MEDIA_NONE || type == MEDIA_SSD) {
            return 0;
        }
        globalAllocLock_.LockRead();
        uint64_t maxFreeSize = 0;
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != type || allocator == nullptr) {
                continue;
            }
            maxFreeSize = std::max(maxFreeSize, allocator->GetMaxContiguousFreeSize());
        }
        globalAllocLock_.UnlockRead();
        return maxFreeSize;
    }

    /**
     * @brief Get the total free space and largest contiguous free block size for the specified location.
     * @param loc    [in] Location (rank + medium).
     * @return (total free space, largest contiguous free block size), or (0, 0) if the location does not exist.
     */
    std::pair<uint64_t, uint64_t> GetLocFreeSummary(const MmcLocation &loc)
    {
        if (loc.mediaType_ == MEDIA_NONE || loc.mediaType_ == MEDIA_SSD) {
            return {0, 0};
        }
        globalAllocLock_.LockRead();
        std::pair<uint64_t, uint64_t> freeSummary{0, 0};
        const auto iter = allocators_.find(loc);
        if (iter != allocators_.end() && iter->second != nullptr) {
            const auto usage = iter->second->GetUsageInfo();
            freeSummary.first = usage.first - usage.second;
            freeSummary.second = iter->second->GetMaxContiguousFreeSize();
        }
        globalAllocLock_.UnlockRead();
        return freeSummary;
    }

    /**
     * @brief Get a snapshot of free address ranges in the specified location's allocator addressTree
     *        (absolute GVA addresses).
     * @param loc    [in] Location (rank + medium).
     * @return List of free address ranges, or an empty list if the location does not exist.
     */
    std::vector<SpaceRange> GetFreeSegments(const MmcLocation &loc)
    {
        if (loc.mediaType_ == MEDIA_NONE || loc.mediaType_ == MEDIA_SSD) {
            return {};
        }
        globalAllocLock_.LockRead();
        std::vector<SpaceRange> segments;
        const auto iter = allocators_.find(loc);
        if (iter != allocators_.end() && iter->second != nullptr) {
            segments = iter->second->GetFreeSegments();
        }
        globalAllocLock_.UnlockRead();
        return segments;
    }

    /**
     * @brief List all mounted locations (rank + medium) for the specified medium in map order (ascending rank).
     * @param type    [in] Medium type.
     * @return List of locations, or an empty list if no allocators are mounted.
     */
    std::vector<MmcLocation> GetMediaLocations(MediaType type)
    {
        std::vector<MmcLocation> locations;
        if (type == MEDIA_NONE || type == MEDIA_SSD) {
            return locations;
        }
        globalAllocLock_.LockRead();
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ == type && allocator != nullptr) {
                locations.push_back(loc);
            }
        }
        globalAllocLock_.UnlockRead();
        return locations;
    }

    /**
     * @brief Check whether allocation failed due to fragmentation: total free space is sufficient, but the request
     *        exceeds the largest contiguous free block in the system.
     * @param media       [in] Medium type; MEDIA_NONE indicates the top-layer medium.
     * @param wantSize    [in] Requested blob data size.
     * @return true if fragmentation is the cause and forced eviction can free enough contiguous memory for the request.
     */
    bool IsFragmentation(MediaType media, uint64_t wantSize)
    {
        if (media == MEDIA_NONE) {
            media = GetTopLayerMediumType();
        }
        if (media == MEDIA_NONE || media == MEDIA_SSD) {
            return false;
        }
        auto alignedSize = MmcBlobAllocator::AllocSizeAlignUp(wantSize);
        // In max mode, use the largest historical aligned size to match MmcBlobAllocator::Alloc.
        if (enableMaxValueMode_.load(std::memory_order_relaxed)) {
            alignedSize = std::max(alignedSize, GetMaxAlignedSize());
        }
        // Insufficient total free space means capacity exhaustion, not fragmentation. Handle it through normal
        // watermark eviction, which can move data to a lower-layer medium. Forced eviction discards data directly
        // and should not be triggered by insufficient capacity.
        if (GetFreeSpace(media) < alignedSize) {
            return false;
        }
        bool hasFragmentedRank = false;
        globalAllocLock_.LockRead();
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != media || allocator == nullptr) {
                continue;
            }
            auto [total, used] = allocator->GetUsageInfo();
            uint64_t freeSpace = (total >= used) ? (total - used) : 0;
            if (freeSpace < alignedSize) {
                continue;
            }
            if (allocator->IsFragmentedFor(alignedSize)) {
                hasFragmentedRank = true;
            } else if (allocator->CanAlloc(wantSize)) {
                globalAllocLock_.UnlockRead();
                return false;
            }
        }
        globalAllocLock_.UnlockRead();
        return hasFragmentedRank;
    }

    /**
     * @brief Get ranks on the specified medium that cannot satisfy the request due to fragmentation, to restrict
     *        the target ranks for forced eviction. Each rank has an independent GVA address space; freeing memory
     *        on another rank cannot create contiguous memory on the rank where allocation failed.
     *        Alloc can fail on any rank through ArrangeLocality/RandomAssign, so check all mounted ranks.
     * @param media          [in] Medium type; MEDIA_NONE indicates the top-layer medium.
     * @param wantSize       [in] Requested blob data size.
     * @return Fragmented ranks (total free space >= request, but largest contiguous free block < request or slab
     *         class cannot satisfy it), or an empty list if no ranks are fragmented.
     */
    std::vector<uint32_t> GetFragmentedRanks(MediaType media, uint64_t wantSize)
    {
        if (media == MEDIA_NONE) {
            media = GetTopLayerMediumType();
        }
        if (media == MEDIA_NONE || media == MEDIA_SSD) {
            return {};
        }
        auto alignedSize = MmcBlobAllocator::AllocSizeAlignUp(wantSize);
        if (enableMaxValueMode_.load(std::memory_order_relaxed)) {
            alignedSize = std::max(alignedSize, GetMaxAlignedSize());
        }
        std::vector<uint32_t> ranks;
        globalAllocLock_.LockRead();
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != media || allocator == nullptr) {
                continue;
            }
            auto [total, used] = allocator->GetUsageInfo();
            uint64_t freeSpace = (total >= used) ? (total - used) : 0;
            // Skip ranks with insufficient total free space: evicting a few keys cannot resolve capacity exhaustion.
            if (freeSpace >= alignedSize && allocator->IsFragmentedFor(alignedSize)) {
                ranks.push_back(loc.rank_);
            }
        }
        globalAllocLock_.UnlockRead();
        return ranks;
    }

    MediaType GetTopLayerMediumType()
    {
        MediaType result = MEDIA_NONE;
        globalAllocLock_.LockRead();
        for (const auto &[location, allocator] : allocators_) {
            result = location.mediaType_;
            break;
        }
        globalAllocLock_.UnlockRead();
        return result;
    }

    bool IsAboveUsageRatio(MediaType type, uint16_t watermark)
    {
        if (type == MEDIA_NONE || type == MEDIA_SSD || watermark == 0) {
            return false;
        }
        globalAllocLock_.LockRead();
        uint64_t total = 0;
        uint64_t used = 0;
        for (const auto &[loc, allocator] : allocators_) {
            if (loc.mediaType_ != type || allocator == nullptr) {
                continue;
            }
            auto [t, u] = allocator->GetUsageInfo();
            total += t;
            used += u;
        }
        globalAllocLock_.UnlockRead();
        if (total == 0) {
            return false;
        }
        if (used > std::numeric_limits<uint64_t>::max() / LEVEL_BASE) {
            MMC_LOG_ERROR("overflow in IsAboveUsageRatio: used=" << used << ", LEVEL_BASE=" << LEVEL_BASE);
            return false;
        }
        return (used * LEVEL_BASE / total) >= watermark;
    }

    std::vector<MediaType> GetNeedEvictList(const std::vector<std::pair<uint16_t, uint16_t>> &evictWatermarks,
                                            std::vector<uint16_t> &nowMemoryThresholds, MediaType media,
                                            uint64_t wantAllocSize)
    {
        if (media == MEDIA_NONE) {
            media = GetTopLayerMediumType();
        }
        std::vector<MediaType> results;
        uint64_t totalSize[MEDIA_NONE] = {0};
        uint64_t usedSize[MEDIA_NONE] = {0};
        GetUsedInfo(totalSize, usedSize);
        for (int i = MEDIA_NONE - 1; i >= 0; i--) {
            if (static_cast<MediaType>(i) == MEDIA_SSD) {
                continue;
            }
            uint16_t level = evictWatermarks[i].first;
            if (usedSize[i] > std::numeric_limits<uint64_t>::max() / LEVEL_BASE ||
                (level != 0 && (totalSize[i] > std::numeric_limits<uint64_t>::max() / level))) {
                MMC_LOG_ERROR("overflow: usedSize: " << usedSize[i] << ", LEVEL_BASE: " << LEVEL_BASE
                                                     << ", totalSize: " << totalSize[i] << ", level: " << level);
                continue;
            }
            if (usedSize[i] * LEVEL_BASE > totalSize[i] * level) {
                uint16_t nowMemoryThreshold = usedSize[i] * LEVEL_BASE / totalSize[i];
                results.push_back(static_cast<MediaType>(i));
                nowMemoryThresholds.push_back(nowMemoryThreshold);
                MMC_LOG_DEBUG("Medium " << static_cast<MediaType>(i) << " need evict, usedSize: " << usedSize[i]
                                        << ", totalSize: " << totalSize[i]);
            } else {
                if (media == static_cast<MediaType>(i) && (totalSize[i] - usedSize[i] < wantAllocSize)) {
                    MMC_LOG_WARN("Medium " << static_cast<MediaType>(i)
                                           << " need evict, but the alloc size of req is greater than remain, and it "
                                              "does not meet the conditions of high evict level , the "
                                              "elimination cannot be triggered, usedSize: "
                                           << usedSize[i] << ", totalSize: " << totalSize[i]
                                           << ", wantAllocSize: " << wantAllocSize);
                }
            }
        }
        return results;
    }

    nlohmann::json GetAllSegmentInfo()
    {
        globalAllocLock_.LockRead();
        nlohmann::json segmentArray = nlohmann::json::array();
        for (const auto &[fst, snd] : allocators_) {
            const auto &allocator = snd;
            if (allocator == nullptr) {
                MMC_LOG_ERROR("allocator is nullptr");
                continue;
            }
            segmentArray.push_back(allocator->GetInfo());
        }
        globalAllocLock_.UnlockRead();
        return segmentArray;
    }

    uint64_t GetMaxAlignedSize() const
    {
        return maxAlignedSize_.load(std::memory_order_relaxed);
    }

    /**
     * @brief set a shipment of runks as draining: drain these runks no longer participate in distribution (Alloc skips)
     * @param ranks [in] rank list, repeat/do not exist safe
     */
    void StartDraining(const std::vector<uint32_t> &ranks)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        drainingRanks_.insert(ranks.begin(), ranks.end());
    }

    /**
     * @brief atoms collects a shipment of runks to be drain: return to what is really received this time (not previously in the draining collection).
     *        The same rank is only taken from the same caller to avoid moving the same copies.
     *        semantic equivalent to "rinding rank + mark them as drawing", but check with mark
     *        Finish within the same lock and there are no windows that read the old collection on both calls.
     */
    std::vector<uint32_t> TryStartDraining(const std::vector<uint32_t> &ranks)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        std::vector<uint32_t> claimed;
        claimed.reserve(ranks.size());
        for (const auto rank : ranks) {
            if (drainingRanks_.insert(rank).second) { // second=false means it's been taken away by another
                claimed.push_back(rank);
            }
        }
        return claimed;
    }

    /**
     * @brief clears the driving tag for the specified rank
     */
    void StopDraining(const std::vector<uint32_t> &ranks)
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        for (const auto rank : ranks) {
            drainingRanks_.erase(rank);
        }
    }

    /**
     * @brief whether or not it is in the drawing state
     */
    bool IsDraining(uint32_t rank) const
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        return drainingRanks_.find(rank) != drainingRanks_.end();
    }

    /**
     * @brief Current drawing rank snapshot (used when drinking source selected)
     */
    std::unordered_set<uint32_t> GetDrainingRanks() const
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        return drainingRanks_;
    }

private:
    void AppendDrainingRanks(std::unordered_set<uint32_t> &excludeRanks) const
    {
        std::lock_guard<std::mutex> guard(drainingMutex_);
        excludeRanks.insert(drainingRanks_.begin(), drainingRanks_.end());
    }

    static void SubSat(std::atomic<uint64_t> &value, uint64_t delta)
    {
        uint64_t current = value.load(std::memory_order_relaxed);
        while (current >= delta && !value.compare_exchange_weak(current, current - delta, std::memory_order_relaxed)) {}
    }

    Result InnerAlloc(const AllocOptions &allocReq, std::vector<MmcMemBlobPtr> &blobs,
                      std::unordered_set<uint32_t> &excludeRanks)
    {
        if (allocators_.empty()) {
            MMC_LOG_ERROR("Alloc allocators_ is empty");
            return MMC_ERROR;
        }
        const size_t blobCountBefore = blobs.size();
        Result ret;
        switch (allocReq.flags_ & 0xFF) {
            case ALLOC_ARRANGE:
                ret = MmcLocalityStrategy::ArrangeLocality(allocators_, allocReq, blobs, excludeRanks);
                break;

            case ALLOC_FORCE_BY_RANK:
                ret = MmcLocalityStrategy::ForceAssign(allocators_, allocReq, blobs);
                break;

            case ALLOC_RANDOM:
                ret = MmcLocalityStrategy::RandomAssign(allocators_, allocReq, blobs, excludeRanks);
                break;

            case ALLOC_LOCAL_FIRST:
                ret = MmcLocalityStrategy::LocalFirstAssign(allocators_, allocReq, blobs, excludeRanks);
                break;

            default:
                ret = MmcLocalityStrategy::ArrangeLocality(allocators_, allocReq, blobs, excludeRanks);
                break;
        }
        // Count every blob produced by this call, including partially allocated
        // blobs on failure; Alloc() frees them through Free(), which subtracts.
        for (size_t i = blobCountBefore; i < blobs.size(); ++i) {
            const auto &blob = blobs[i];
            if (blob != nullptr && static_cast<int>(blob->Type()) < MEDIA_NONE) {
                usedSize_[blob->Type()].fetch_add(blob->AllocSize(), std::memory_order_relaxed);
            }
        }
        return ret;
    }

    // Declare maxAlignedSize_ before allocators_ so blob allocators, which hold a pointer to it, are destroyed first.
    std::atomic<uint64_t> maxAlignedSize_{0};
    std::atomic<bool> enableMaxValueMode_{false};
    MmcAllocators allocators_;
    ReadWriteLock globalAllocLock_;
    // Rank collections not allowed to be distributed during the dry; separate a small lock from the global AllocLock_ to avoid the distribution of heat path locks
    mutable std::mutex drainingMutex_;
    std::unordered_set<uint32_t> drainingRanks_;
    // Approximate per-media usage, updated on the allocation/free hot path so
    // watermark checks no longer need to lock and walk every rank allocator.
    std::atomic<uint64_t> usedSize_[MEDIA_NONE]{};
    std::atomic<uint64_t> totalSize_[MEDIA_NONE]{};
};

using MmcGlobalAllocatorPtr = MmcRef<MmcGlobalAllocator>;

} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_GLOBAL_ALLOCATOR_H
