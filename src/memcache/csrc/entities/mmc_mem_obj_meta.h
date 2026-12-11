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
#ifndef MEM_FABRIC_MMC_MEM_OBJ_META_H
#define MEM_FABRIC_MMC_MEM_OBJ_META_H

#include <algorithm>
#include <vector>
#include <atomic>
#include <mutex>
#include <list>
#include <limits>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <new>
#include <string>
#include <algorithm>
#include <optional>

#include "mmc_logger.h"
#include "mmc_mem_blob.h"
#include "mmc_meta_lease_manager.h"
#include "mmc_montotonic.h"
#include "mmc_msg_packer.h"
#include "mmc_ref.h"
#include "mmc_spinlock.h"
#include "mmc_global_allocator.h"

namespace ock {
namespace mmc {

class MmcRankBlobIndex;

constexpr uint64_t kInfiniteSoftPin = std::numeric_limits<uint64_t>::max();

/**
 * @brief Read the monotonic clock for deadlines and expiry checks.
 * @return Monotonic milliseconds
 */
inline uint64_t SoftPinNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

class MmcMemObjMeta : public MmcReferable {
    class BlobRange {
    public:
        class Iterator {
        public:
            explicit Iterator(const BlobRange &range) : range_{range}, current_{range.blobs_.begin()}
            {
                SkipUnmatched();
            }

            const MmcMemBlobPtr &operator*() const
            {
                return *current_;
            }

            Iterator &operator++()
            {
                ++current_;
                SkipUnmatched();
                return *this;
            }

            bool operator==(std::list<MmcMemBlobPtr>::const_iterator other) const
            {
                return current_ == other;
            }

            bool operator!=(std::list<MmcMemBlobPtr>::const_iterator other) const
            {
                return !(*this == other);
            }

        private:
            void SkipUnmatched()
            {
                current_ = std::find_if(current_, range_.blobs_.end(), [this](const MmcMemBlobPtr &blob) {
                    return (blob != nullptr) && (blob->MatchFilter(range_.filter_) ^ range_.revert_);
                });
            }

            const BlobRange &range_;
            std::list<MmcMemBlobPtr>::const_iterator current_;
        };

        BlobRange(const std::list<MmcMemBlobPtr> &blobs, const MmcBlobFilterPtr &filter, bool revert)
            : blobs_{blobs}, filter_{filter}, revert_{revert}
        {}

        BlobRange(const BlobRange &) = delete;

        Iterator begin() const
        {
            if (!beginCached_.has_value()) {
                beginCached_.emplace(Iterator(*this));
            }
            return beginCached_.value();
        }

        std::list<MmcMemBlobPtr>::const_iterator end() const
        {
            return blobs_.end();
        }

    private:
        const std::list<MmcMemBlobPtr> &blobs_;
        const MmcBlobFilterPtr filter_;
        bool revert_;
        mutable std::optional<Iterator> beginCached_;
    };

public:
    MmcMemObjMeta() = default;
    MmcMemObjMeta(uint8_t priority, std::vector<MmcMemBlobPtr> blobs, uint64_t size) : priority_(priority)
    {
        for (auto &blob : blobs) {
            AddBlob(blob);
        }
    }
    ~MmcMemObjMeta() override = default;

    // Set only before publication; ownership remains immutable while the object is resident.
    void SetSessionId(const std::string &sessionId)
    {
        sessionId_ = sessionId;
    }

    const std::string &SessionId() const
    {
        return sessionId_;
    }

    /**
     * @brief Add blob info into the mem object,
     * for replicated blob on different rank ids
     *
     * @param blob         [in] blob pointer to be added
     */
    /**
     * @brief Add blob to blobs_ and decide whether to mount (rank, media) the index chain in reverse by parameters.
     * The caller must hold this object Mutex.
     * @param attachToIndex publishes the meta as the normal path to keep the default fact (completed with blobs_strung atoms);
     * The path to the construction in transit before the container is inserted (alloc/ return to temperature/ RebuildMeta) is transmitted false, only in blobs_,
     * The chain is delayed until the successful release of AttachLinkedBlobs() - the structural guarantee "blob  ⁇  its meta has been released",
     * Breaking the chain cleanup (drain) is unlikely to see unpublished objects, circumvent GVA early recovery with blobs_ and write.
     */
    Result AddBlob(const MmcMemBlobPtr &blob, bool attachToIndex = true);

    /**
     * @brief Attachs blobs in this meta that have been added to the blobs_, but are not chained to the reverse index (self-linked object locks, thorium etc.).
     * Creating a path in transit must be called after the container Insert has been successfully published; check if the rob's rank has stopped,
     * When stop is removed and returns MMC_NOT_ENOUGH_MEMORY, the caller withdraws the container entry and returns space.
     * no-op is not injected into the index.
     */
    Result AttachLinkedBlobs();

    /**
     * @brief Detach blobs from blobs_ list by filter (caller must hold Mutex)
     * @param filter blob filter, nullptr for all
     * @return detached blobs
     */
    std::vector<MmcMemBlobPtr> DetachBlobs(const MmcBlobFilterPtr &filter = nullptr);

    /**
     * @brief Finalize detached blobs: BackupRemove, UpdateState, Free (no lock held)
     * @param blobs blobs to finalize
     */
    void FinalizeBlobs(const std::string &key, MmcGlobalAllocatorPtr &allocator, std::vector<MmcMemBlobPtr> &blobs,
                       bool doBackupRemove = true, bool triggerSsdPreFree = false);

    /**
     * @brief Get the priority
     * @return priority
     */
    uint8_t Priority();

    /**
     * @brief Get the number of blobs
     * @return number of blobs
     */
    uint16_t NumBlobs();

    /**
     * @brief Read the published protection deadline.
     * @return Zero if unprotected, kInfiniteSoftPin if indefinite, otherwise monotonic milliseconds
     */
    uint64_t SoftPinExpireAtMs() const
    {
        return softPinExpireAtMs_.load(std::memory_order_acquire);
    }

    /**
     * @brief Compare now with the published deadline. Indefinite pins always remain valid.
     * @param nowMs [in] Current monotonic milliseconds
     * @return True while protected
     */
    bool IsSoftPinned(uint64_t nowMs = SoftPinNowMs()) const
    {
        const auto expireAt = SoftPinExpireAtMs();
        return expireAt == kInfiniteSoftPin || (expireAt != 0 && nowMs < expireAt);
    }

    /**
     * @brief Check whether finite protection reached its deadline.
     * @param nowMs [in] Current monotonic milliseconds
     * @return True only for expired finite protection awaiting cleanup
     */
    bool IsSoftPinExpired(uint64_t nowMs = SoftPinNowMs()) const
    {
        const auto expireAt = SoftPinExpireAtMs();
        return expireAt != 0 && expireAt != kInfiniteSoftPin && nowMs >= expireAt;
    }

    /**
     * @brief Read the recorded count, which may include expired references pending cleanup.
     * @return Recorded reference count
     */
    uint32_t SoftPinRefCount() const
    {
        return softPinRefCount_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Add under Mutex(). Restart after expiry and preserve longer deadlines and concurrent renewals.
     * @param nowMs [in] Current monotonic milliseconds
     * @param ttlMs [in] Soft pin TTL in milliseconds, zero for permanent protection
     * @return MMC_OK or MMC_ERROR at the count limit
     */
    Result AddSoftPinRef(uint64_t nowMs, uint64_t ttlMs)
    {
        const auto newExpire = SoftPinDeadline(nowMs, ttlMs);
        auto current = SoftPinExpireAtMs();
        const auto count = SoftPinRefCount();
        if (count == 0 || current == 0 || (current != kInfiniteSoftPin && nowMs >= current)) {
            softPinTtlMs_.store(ttlMs, std::memory_order_relaxed);
            softPinRefCount_.store(1, std::memory_order_relaxed);
            softPinExpireAtMs_.store(newExpire, std::memory_order_release);
            return MMC_OK;
        }
        if (count == UINT32_MAX) {
            return MMC_ERROR;
        }
        const auto mergedTtl = current == kInfiniteSoftPin || newExpire == kInfiniteSoftPin
                                   ? 0
                                   : std::max(softPinTtlMs_.load(std::memory_order_relaxed), ttlMs);
        softPinTtlMs_.store(mergedTtl, std::memory_order_relaxed);
        softPinRefCount_.store(count + 1, std::memory_order_relaxed);
        // A reader may renew the live deadline while the writer holds Mutex(). Infinity sorts last.
        while (!softPinExpireAtMs_.compare_exchange_weak(current, std::max(current, newExpire),
                                                         std::memory_order_release, std::memory_order_acquire)) {}
        return MMC_OK;
    }

    /**
     * @brief Decrement under Mutex(). Clear protection on last release or expiry.
     * @param nowMs [in] Current monotonic milliseconds
     * @return True for an active decrement, false for absent or expired references
     */
    bool DecSoftPinRef(uint64_t nowMs)
    {
        const auto count = SoftPinRefCount();
        if (count == 0 || ClearExpiredSoftPin(nowMs)) {
            return false;
        }
        if (count == 1) {
            ClearSoftPin();
        } else {
            softPinRefCount_.store(count - 1, std::memory_order_relaxed);
        }
        return true;
    }

    /**
     * @brief Recheck under Mutex() and clear all references only after expiry.
     * @param nowMs [in] Current monotonic milliseconds
     * @return True if expired protection was cleared
     */
    bool ClearExpiredSoftPin(uint64_t nowMs)
    {
        if (!IsSoftPinExpired(nowMs)) {
            return false;
        }
        ClearSoftPin();
        return true;
    }

    /**
     * @brief Extend active deadlines by CAS with less than half an interval left.
     * @param nowMs [in] Current monotonic milliseconds
     */
    void TouchSoftPin(uint64_t nowMs)
    {
        auto expireAt = SoftPinExpireAtMs();
        while (expireAt != 0 && expireAt != kInfiniteSoftPin && nowMs < expireAt) {
            const auto ttl = softPinTtlMs_.load(std::memory_order_relaxed);
            if (ttl == 0 || expireAt - nowMs >= ttl / 2 + ttl % 2) {
                return;
            }
            const auto newExpire = SoftPinDeadline(nowMs, ttl);
            if (newExpire <= expireAt ||
                softPinExpireAtMs_.compare_exchange_weak(expireAt, newExpire, std::memory_order_release,
                                                         std::memory_order_acquire)) {
                return;
            }
        }
    }

    /**
     * @brief View replicas without copying while the caller holds the object lock.
     * @return Const reference to current replicas
     */
    const std::list<MmcMemBlobPtr> &GetBlobs() const
    {
        return blobs_;
    }

    /**
     * @brief Get blobs with filter
     * @return blobs passing the filter
     */
    std::vector<MmcMemBlobPtr> GetBlobs(const MmcBlobFilterPtr &filter = nullptr, bool revert = false);

    BlobRange BlobsView(const MmcBlobFilterPtr &filter = nullptr, bool revert = false) const;

    bool HasBlob(const MmcBlobFilterPtr &filter = nullptr, bool revert = false) const;

    void GetBlobsDesc(std::vector<MmcMemBlobDesc> &blobsDesc, const MmcBlobFilterPtr &filter = nullptr,
                      bool revert = false);

    Result UpdateBlobsState(const std::string &key, const MmcBlobFilterPtr &filter, uint64_t operateId,
                            BlobActionResult actRet);

    /**
     * @brief Get the size
     * @return size
     */
    uint64_t Size();

    /**
     * @brief move to next level
     * @return size
     */
    MediaType MoveTo(bool down);

    MediaType GetBlobType();

    /**
     * @brief Injection (rank, media) reverse index. It must be called before the first AddBlob;
     * When not injected, AddBlob / DetachBlobs does not maintain an index and behaviour is consistent with the old version (degraded to full-table scanning clean-up).
     */
    void SetRankBlobIndex(MmcRankBlobIndex *rankBlobIndex)
    {
        rankBlobIndex_ = rankBlobIndex;
    }

    /**
     * @brief logkey(own copy). Broken chain dry clean-up requires a key closing container to delete with FinalizeBlobs.
     * The packaging points to this string with string_view and is therefore allowed only once before entering: the secondary value releases/rewrites the buffer.
     * (c) Suspend the stored view in the container, which is directly refused and warned.
     */
    void SetKey(const std::string &key)
    {
        if (!key_.empty()) {
            MMC_LOG_ERROR("SetKey rejected: key already set, existing:" << key_ << ", incoming:" << key);
            return;
        }
        key_ = key;
    }

    const std::string &Key() const
    {
        return key_;
    }

    inline std::mutex &Mutex()
    {
        return mutex_;
    }

    // Caller holds Mutex(). Return false on timeout or wait state creation failure, true when satisfied.
    template<typename Rep, typename Period, typename Predicate>
    bool WaitUntil(std::unique_lock<std::mutex> &guard, const std::chrono::duration<Rep, Period> &timeout,
                   Predicate pred)
    {
        if (!readWait_) {
            // Use nothrow new and return false on allocation failure.
            readWait_.reset(new (std::nothrow) ReadWaitState());
            if (!readWait_) {
                MMC_LOG_ERROR_SIGNAL_SAFE("Cannot initialize read wait state: out of memory\n");
                return false;
            }
        }

        struct WaiterGuard {
            std::unique_ptr<ReadWaitState> &state;
            ~WaiterGuard()
            {
                if (--state->waiterCount == 0) {
                    state.reset();
                }
            }
        };
        ++readWait_->waiterCount;
        const WaiterGuard onExit{readWait_};
        return readWait_->cv.wait_for(guard, timeout, pred);
    }

    // Caller holds Mutex() and has updated blob state.
    void NotifyReadable()
    {
        if (readWait_) {
            readWait_->cv.notify_all();
        }
    }

    friend std::ostream &operator<<(std::ostream &os, const MmcMemObjMeta &obj)
    {
        os << "MmcMemObjMeta{numBlobs=" << static_cast<int>(obj.numBlobs_) << ",size=" << obj.size_
           << ",priority=" << static_cast<int>(obj.priority_) << "}";

        for (const auto &blob : obj.blobs_) {
            os << blob;
        }

        return os;
    }

    friend std::ostream &operator<<(std::ostream &os, const MmcRef<MmcMemObjMeta> &obj)
    {
        return os << *obj.Get();
    }

private:
    Result RemoveBlobs(const MmcBlobFilterPtr &filter = nullptr, bool revert = false);

    /**
     * @brief Compute deadline from now and TTL, reserving the maximum for indefinite pins.
     * @param nowMs [in] Current monotonic milliseconds
     * @param ttlMs [in] Soft pin TTL in milliseconds, zero for permanent protection
     * @return kInfiniteSoftPin for zero TTL, otherwise at most kInfiniteSoftPin - 1
     */
    static uint64_t SoftPinDeadline(uint64_t nowMs, uint64_t ttlMs)
    {
        if (ttlMs == 0) {
            return kInfiniteSoftPin;
        }
        return ttlMs >= kInfiniteSoftPin - nowMs ? kInfiniteSoftPin - 1 : nowMs + ttlMs;
    }

    /**
     * @brief Under Mutex(), clear interval and count before publishing unprotected state.
     */
    void ClearSoftPin()
    {
        softPinTtlMs_.store(0, std::memory_order_relaxed);
        softPinRefCount_.store(0, std::memory_order_relaxed);
        softPinExpireAtMs_.store(0, std::memory_order_release);
    }

private:
    friend class TestMmcMetaManager;
    struct ReadWaitState {
        std::condition_variable cv;
        std::size_t waiterCount{0};
    };

    std::string sessionId_;
    uint8_t priority_{0}; /* priority of the memory object, used for eviction */
    uint8_t numBlobs_{0}; /* number of blob that the memory object, i.e. replica count */
    std::atomic<uint32_t> softPinRefCount_{0};
    std::atomic<uint64_t> softPinExpireAtMs_{0};
    std::atomic<uint64_t> softPinTtlMs_{0};
    std::list<MmcMemBlobPtr> blobs_;          /* 24 bytes */
    uint64_t size_{0};                        /* byteSize of each blob */
    std::mutex mutex_;                        /* must lock before read/write this meta */
    std::unique_ptr<ReadWaitState> readWait_; /* protected by mutex_ */
    /* rankBlobIndex_ and key_ support the (rank, media) reverse index.
     * Own a key_ copy because disconnect drain finishes container removal after detaching blobs
     * and cannot rely on the container key lifetime under concurrency. */
    MmcRankBlobIndex *rankBlobIndex_{nullptr}; /* not owned; injected by MmcMetaManager at creation */
    std::string key_;                          /* own copy of container key, for index-based cleanup */
};

using MmcMemObjMetaPtr = MmcRef<MmcMemObjMeta>;

struct BackupReadLease {
    std::string key;
    MmcMemObjMetaPtr object;
    uint32_t sequence{0};
};

inline uint8_t MmcMemObjMeta::Priority()
{
    return priority_;
}

inline uint16_t MmcMemObjMeta::NumBlobs()
{
    return numBlobs_;
}

inline uint64_t MmcMemObjMeta::Size()
{
    return size_;
}

} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_MEM_OBJ_META_H
