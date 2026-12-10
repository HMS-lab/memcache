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

#include "mmc_slab_allocator.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>

#include "mmc_ptracer.h"

namespace ock {
namespace mmc {

// Tu zaczyna sie implementacja MmcSlabAllocator

MmcSlabAllocator::MmcSlabAllocator(const uint32_t rank, const MediaType mediaType, const uint64_t bmAddr,
                                   const uint64_t capacity, uint64_t frameSize)
    : MmcBlobAllocator(rank, mediaType, bmAddr, capacity, false, nullptr)
{
    for (auto &slotSize : poolSlotSizes_) {
        std::atomic_init(&slotSize, uint64_t{0});
    }

    // Usuwamy drzewa bo w Slabie zarządzamy pamięcią przez ramki.
    addressTree_.clear();
    sizeTree_.clear();

    // Dla dużych przestrzeni co najmniej 2.5 GiB (10 * 256 MiB) używamy docelowej ramki 256 MiB.
    // Dla mniejszych przy domyślnym frameSize dzielimy na 16 mniejszych ramek wyrównanych do 4 KiB.
    if (frameSize == SLAB_DEFAULT_FRAME_SIZE) {
        if (capacity_ >= 10ULL * SLAB_DEFAULT_FRAME_SIZE) {
            frameSize_ = SLAB_DEFAULT_FRAME_SIZE;
        } else if (capacity_ > 0) {
            uint64_t rawChunk = std::max<uint64_t>(capacity_ / 16ULL, SLAB_MIN_ALIGN_SIZE);
            uint64_t alignedChunk = AllocSizeAlignUp(rawChunk);
            frameSize_ = std::min(SLAB_DEFAULT_FRAME_SIZE, alignedChunk);
        } else {
            frameSize_ = SLAB_MIN_ALIGN_SIZE;
        }
    } else {
        uint64_t rawFrame = std::max<uint64_t>(frameSize, SLAB_MIN_ALIGN_SIZE);
        uint64_t alignedFrame = AllocSizeAlignUp(rawFrame);
        frameSize_ = (alignedFrame == UINT64_MAX) ? SLAB_DEFAULT_FRAME_SIZE : alignedFrame;
    }

    // Dzielimy pamięć na pełnowymiarowe ramki (odkładane na stos w kolejności od końca, żeby nr 0 był na szczycie)
    // oraz opcjonalną pojedynczą ramkę ogonową poza pętlą.
    const size_t fullFrameCount = static_cast<size_t>(capacity_ / frameSize_);
    const size_t hasTailFrame = (capacity_ % frameSize_ != 0) ? 1U : 0U;
    frames_.resize(fullFrameCount + hasTailFrame);
    freeFrameStack_.reserve(fullFrameCount);
    for (size_t frameId = fullFrameCount; frameId > 0; --frameId) {
        freeFrameStack_.push_back(frameId - 1);
    }
    freeTailFrameId_ = hasTailFrame != 0 ? static_cast<int32_t>(fullFrameCount) : -1;
}

void MmcSlabAllocator::Stop()
{
    // Kolejność blokad (globalPoolLock_ -> poolLock -> frameMgrLock_) gwarantuje wygaszenie
    // wszystkich trwających operacji przed powrotem ze Stop().
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    started_ = false;
    for (size_t i = 0; i < SLAB_MAX_POOLS; ++i) {
        std::lock_guard<Spinlock> poolGuard(pools_[i].poolLock);
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
}

int MmcSlabAllocator::FindPoolBySlotSize(uint64_t alignedSize) const
{
    for (size_t i = 0; i < SLAB_MAX_POOLS; ++i) {
        if (poolSlotSizes_[i].load(std::memory_order_acquire) == alignedSize) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

uint64_t MmcSlabAllocator::FrameOffset(size_t frameId) const
{
    return frameId * frameSize_;
}

uint64_t MmcSlabAllocator::FrameSize(size_t frameId) const
{
    return std::min(frameSize_, capacity_ - FrameOffset(frameId));
}

bool MmcSlabAllocator::HasFreeFrameFor(uint64_t alignedSize) const
{
    return !freeFrameStack_.empty() ||
        (freeTailFrameId_ >= 0 && FrameSize(static_cast<size_t>(freeTailFrameId_)) >= alignedSize);
}

void MmcSlabAllocator::SlabPool::Initialize()
{
    activeFrameId = -1;
    partialHead = -1;
    partialTail = -1;
    partialCount = 0;
    ownedFrames = 0;
}

void MmcSlabAllocator::SlabFrame::ResetForPool()
{
    nextUninitSlot = 0;
    allocatedCount = 0;
    prevPartial = -1;
    nextPartial = -1;
    inPartialList = false;
    freeSlotStack.clear();
    slotAllocated.clear();
}

std::optional<MmcSlabAllocator::LockedPool> MmcSlabAllocator::AcquirePool(uint64_t alignedSize)
{
    // Fast path: oportunistyczne wyszukiwanie slotSize, potem poolLock i powtórne sprawdzenie.
    const int fastIdx = FindPoolBySlotSize(alignedSize);
    if (fastIdx >= 0) {
        std::unique_lock<Spinlock> poolGuard(pools_[fastIdx].poolLock);
        if (!started_) {
            return std::nullopt;
        }
        if (poolSlotSizes_[fastIdx].load(std::memory_order_relaxed) == alignedSize) {
            return LockedPool{fastIdx, std::move(poolGuard)};
        }
    }

    // Slow path: globalPoolLock_ -> poolLock (1 -> 2), potem zwolnienie globalPoolLock_.
    std::unique_lock<Spinlock> globalGuard(globalPoolLock_);
    if (!started_) {
        return std::nullopt;
    }

    const int existingIdx = FindPoolBySlotSize(alignedSize);
    if (existingIdx >= 0) {
        std::unique_lock<Spinlock> poolGuard(pools_[existingIdx].poolLock);
        globalGuard.unlock();
        return LockedPool{existingIdx, std::move(poolGuard)};
    }

    // Przy pełnym regionie nie publikujemy nowych klas dla nieudanych żądań.
    {
        std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
        if (!HasFreeFrameFor(alignedSize)) {
            return std::nullopt;
        }
    }

    const int targetIdx = FindPoolBySlotSize(0);
    if (targetIdx < 0) {
        return std::nullopt;
    }
    std::unique_lock<Spinlock> poolGuard(pools_[targetIdx].poolLock);
    pools_[targetIdx].Initialize();
    poolSlotSizes_[targetIdx].store(alignedSize, std::memory_order_release);
    globalGuard.unlock();
    return LockedPool{targetIdx, std::move(poolGuard)};
}

void MmcSlabAllocator::DeactivatePoolIfEmpty(int classIdx)
{
    if (classIdx < 0 || static_cast<size_t>(classIdx) >= SLAB_MAX_POOLS) {
        return;
    }
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    std::lock_guard<Spinlock> poolGuard(pools_[classIdx].poolLock);
    if (pools_[classIdx].ownedFrames == 0) {
        poolSlotSizes_[classIdx].store(0, std::memory_order_release);
    }
}

void MmcSlabAllocator::SlabPool::AddFrameFront(std::vector<SlabFrame> &frames, size_t frameId)
{
    // Ramka, która przestała być pełna, trafia na początek listy.
    // Po zapełnieniu bieżącej aktywnej ramki GetFrame wybierze właśnie ten początek.
    SlabFrame &frame = frames[frameId];
    if (frame.inPartialList) {
        return;
    }
    int32_t fId = static_cast<int32_t>(frameId);
    frame.prevPartial = -1;
    frame.nextPartial = partialHead;
    if (partialHead != -1) {
        frames[static_cast<size_t>(partialHead)].prevPartial = fId;
    } else {
        partialTail = fId;
    }
    partialHead = fId;
    frame.inPartialList = true;
    partialCount++;
}

void MmcSlabAllocator::SlabPool::AddFrameBack(std::vector<SlabFrame> &frames, size_t frameId)
{
    // Nową ramkę dodajemy na koniec, żeby wcześniej wykorzystać wolne sloty
    // w już używanych ramkach. Lista nie jest sortowana według zajętości.
    SlabFrame &frame = frames[frameId];
    if (frame.inPartialList) {
        return;
    }
    int32_t fId = static_cast<int32_t>(frameId);
    frame.prevPartial = partialTail;
    frame.nextPartial = -1;
    if (partialTail != -1) {
        frames[static_cast<size_t>(partialTail)].nextPartial = fId;
    } else {
        partialHead = fId;
    }
    partialTail = fId;
    frame.inPartialList = true;
    partialCount++;
}

void MmcSlabAllocator::SlabPool::RemoveFrame(std::vector<SlabFrame> &frames, size_t frameId)
{
    SlabFrame &frame = frames[frameId];
    if (!frame.inPartialList) {
        return;
    }
    if (frame.prevPartial != -1) {
        frames[static_cast<size_t>(frame.prevPartial)].nextPartial = frame.nextPartial;
    } else {
        partialHead = frame.nextPartial;
    }
    if (frame.nextPartial != -1) {
        frames[static_cast<size_t>(frame.nextPartial)].prevPartial = frame.prevPartial;
    } else {
        partialTail = frame.prevPartial;
    }
    frame.prevPartial = -1;
    frame.nextPartial = -1;
    frame.inPartialList = false;
    if (partialCount > 0) {
        partialCount--;
    }
    if (activeFrameId == static_cast<int32_t>(frameId)) {
        activeFrameId = -1;
    }
}

int32_t MmcSlabAllocator::SlabPool::FindAvailableFrame(std::vector<SlabFrame> &frames)
{
    // Dopóki aktywna ramka ma wolne miejsce, alokujemy z niej.
    if (activeFrameId != -1) {
        SlabFrame &active = frames[static_cast<size_t>(activeFrameId)];
        if (active.inPartialList) {
            return activeFrameId;
        }
        activeFrameId = -1;
    }

    // Gdy aktywna ramka się zapełni, bierzemy głowę listy
    activeFrameId = partialHead;
    return activeFrameId;
}

void MmcSlabAllocator::SlabFrame::PrepareSlots(size_t numSlots)
{
    // Przygotowujemy oba bufory zanim ramka stanie się dostępna dla alokacji.
    // Jeśli druga rezerwacja rzuci wyjątek, pierwsza może zachować większe capacity,
    // ale żaden slot nie jest jeszcze zajęty i ramkę można bezpiecznie oddać.
    slotAllocated.reserve(numSlots);
    freeSlotStack.reserve(numSlots);
}

uint64_t MmcSlabAllocator::SlabFrame::NextSlotOffset(uint64_t slotSize) const
{
    // Pod blokadą puli podglądamy ten sam slot, który za chwilę pobierze AllocateSlot.
    // Pozwala to utworzyć deskryptor przed zmianą mapy zajętości i liczników.
    const size_t slotIndex = freeSlotStack.empty() ? nextUninitSlot : freeSlotStack.back();
    return slotIndex * slotSize;
}

void MmcSlabAllocator::SlabFrame::AllocateSlot()
{
    size_t slotIdx = 0;

    // Jeśli mamy wcześniej zwolnione sloty na stosie, bierzemy ze stosu.
    // W przeciwnym razie bierzemy z indexu nieużywanego slotu
    if (!freeSlotStack.empty()) {
        slotIdx = freeSlotStack.back();
        freeSlotStack.pop_back();
        slotAllocated[slotIdx] = 1;
    } else {
        slotIdx = nextUninitSlot++;
        if (slotIdx < slotAllocated.size()) {
            slotAllocated[slotIdx] = 1;
        } else {
            slotAllocated.push_back(1);
        }
    }

    allocatedCount++;
}

MmcMemBlobPtr MmcSlabAllocator::CommitAllocationLocked(int classIdx, size_t frameId, uint64_t requestedSize,
                                                       uint64_t slotSize)
{
    SlabFrame &frame = frames_[frameId];
    // Deskryptor może nie powstać z powodu braku pamięci albo wyjątku konstruktora.
    // W obu przypadkach slot i liczniki pozostają nietknięte. Po utworzeniu deskryptora
    // korzystamy wyłącznie z wcześniej zarezerwowanych buforów ramki.
    MmcMemBlobPtr blob;
    try {
        blob = MmcMakeRef<MmcMemBlob>(rank_, bmAddr_ + FrameOffset(frameId) + frame.NextSlotOffset(slotSize),
                                      requestedSize, mediaType_, ALLOCATED, slotSize);
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
    if (blob == nullptr) {
        return nullptr;
    }
    frame.AllocateSlot();
    if (FrameSize(frameId) - frame.allocatedCount * slotSize < slotSize) {
        pools_[classIdx].RemoveFrame(frames_, frameId);
    }
    __atomic_fetch_add(&allocatedSize_, slotSize, __ATOMIC_RELAXED);
    __atomic_fetch_add(&requestedSize_, requestedSize, __ATOMIC_RELAXED);
    if (slotSize > requestedSize) {
        internalFragSize_.fetch_add(slotSize - requestedSize, std::memory_order_relaxed);
    }
    return blob;
}

std::optional<MmcSlabAllocator::PreparedFrame> MmcSlabAllocator::AcquirePreparedFrameLocked(int classIdx)
{
    // Wywołujący trzyma pools_[classIdx].poolLock (poziom 2). Tu bierzemy tylko frameMgrLock_ (poziom 3).
    const uint64_t slotSize = poolSlotSizes_[classIdx].load(std::memory_order_relaxed);
    size_t frameId;

    {
        std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
        // Najpierw próbujemy pełnowymiarową ramkę, jeśli nie ma to bierzemy ogonową.
        if (!freeFrameStack_.empty()) {
            frameId = freeFrameStack_.back();
            freeFrameStack_.pop_back();
        } else if (freeTailFrameId_ != -1 && FrameSize(static_cast<size_t>(freeTailFrameId_)) >= slotSize) {
            frameId = static_cast<size_t>(freeTailFrameId_);
            freeTailFrameId_ = -1;
        } else {
            return std::nullopt;
        }
    }

    SlabFrame &frame = frames_[frameId];
    const uint64_t frameSize = FrameSize(frameId);
    frame.ResetForPool();

    const uint64_t tailWaste = frameSize % slotSize;
    if (tailWaste > 0) {
        tailWasteSize_.fetch_add(tailWaste, std::memory_order_relaxed);
    }

    pools_[classIdx].ownedFrames++;
    __atomic_store_n(&frame.poolIndex, classIdx, __ATOMIC_RELEASE);
    const size_t numSlots = frameSize / slotSize;
    try {
        frame.PrepareSlots(numSlots);
    } catch (const std::bad_alloc &) {
        ReturnEmptyFrameToManagerLocked(frameId);
        return std::nullopt;
    } catch (...) {
        ReturnEmptyFrameToManagerLocked(frameId);
        throw;
    }
    return PreparedFrame{frameId, numSlots};
}

void MmcSlabAllocator::ReturnEmptyFrameToManagerLocked(size_t frameId)
{
    // The caller holds the lock of the pool that still owns this frame.
    // The pool's slot size stays nonzero until its last frame is returned.
    SlabFrame &frame = frames_[frameId];
    const int ownerPool = frame.poolIndex;
    SlabPool &pool = pools_[ownerPool];
    const uint64_t slotSize = poolSlotSizes_[ownerPool].load(std::memory_order_relaxed);

    --pool.ownedFrames;
    const uint64_t tailWaste = FrameSize(frameId) % slotSize;
    if (tailWaste > 0) {
        tailWasteSize_.fetch_sub(tailWaste, std::memory_order_relaxed);
    }
    __atomic_store_n(&frame.poolIndex, -1, __ATOMIC_RELEASE);
    // Reset zachowuje pojemność buforów do następnego użycia ramki.
    frame.ResetForPool();

    // Zwrot ramki do FrameManagera
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
    if (FrameSize(frameId) == frameSize_) {
        freeFrameStack_.push_back(frameId);
    } else {
        freeTailFrameId_ = static_cast<int32_t>(frameId);
    }
}

void MmcSlabAllocator::ProbeAllocation(uint64_t alignedSize, bool &outCanAlloc, bool &outFragmented) const
{
    outCanAlloc = false;
    outFragmented = false;
    if (!started_ || alignedSize == 0 || alignedSize == UINT64_MAX ||
        alignedSize > frameSize_ || alignedSize > capacity_) {
        return;
    }
    int classIdx = FindPoolBySlotSize(alignedSize);
    if (classIdx >= 0) {
        // Istniejąca pula działa niezależnie od zarządcy ramek i innych pul.
        // Wynik pozostaje wskazówką: inny wątek może zająć slot przed Alloc().
        std::lock_guard<Spinlock> poolGuard(pools_[classIdx].poolLock);
        if (!started_) {
            return;
        }
        if (poolSlotSizes_[classIdx].load(std::memory_order_relaxed) == alignedSize &&
            pools_[classIdx].HasAvailableFrame()) {
            outCanAlloc = true;
            return;
        }
    }
    // Wolna ścieżka z zachowaniem kolejności globalPoolLock_ -> poolLock -> frameMgrLock_.
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    if (!started_) {
        return;
    }
    classIdx = FindPoolBySlotSize(alignedSize);
    if (classIdx >= 0) {
        std::lock_guard<Spinlock> poolGuard(pools_[classIdx].poolLock);
        if (pools_[classIdx].HasAvailableFrame()) {
            outCanAlloc = true;
            return;
        }
    } else if (FindPoolBySlotSize(0) < 0) {
        outFragmented = true;
        return;
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
    const bool hasFreeFrame = HasFreeFrameFor(alignedSize);
    outCanAlloc = hasFreeFrame;
    outFragmented = !hasFreeFrame;
}

bool MmcSlabAllocator::CanAlloc(uint64_t blobSize)
{
    if (blobSize == 0) {
        return false;
    }
    bool canAlloc = false;
    bool fragmented = false;
    ProbeAllocation(AllocSizeAlignUp(blobSize), canAlloc, fragmented);
    return canAlloc;
}

bool MmcSlabAllocator::IsFragmentedFor(uint64_t alignedSize)
{
    bool canAlloc = false;
    bool fragmented = false;
    ProbeAllocation(alignedSize, canAlloc, fragmented);
    return fragmented;
}

MmcMemBlobPtr MmcSlabAllocator::Alloc(uint64_t blobSize)
{
    if (!started_) {
        MMC_LOG_WARN("Allocator rank: " << rank_ << " mediaType: " << mediaType_ << " is stopped");
        return nullptr;
    }
    const uint64_t alignedSize = AllocSizeAlignUp(blobSize);
    if (blobSize == 0 || alignedSize == UINT64_MAX || alignedSize > frameSize_ || alignedSize > capacity_) {
        MMC_LOG_WARN("Allocator rank: " << rank_ << " blobSize: " << blobSize << " (aligned: " << alignedSize
                                        << ") exceeds max slab slot size (frameSize=" << frameSize_
                                        << ", capacity=" << capacity_ << ")");
        return nullptr;
    }
    auto lockedPool = AcquirePool(alignedSize);
    if (!lockedPool) {
        MMC_LOG_WARN("Allocator rank: " << rank_ << " cannot acquire slab class for alignedSize: " << alignedSize
                                        << " (no free frame or class limit reached)");
        return nullptr;
    }
    const int classIdx = lockedPool->classIdx;
    auto finishFailedAllocation = [&]() {
        const bool shouldDeactivate = (pools_[classIdx].ownedFrames == 0);
        lockedPool->guard.unlock();
        if (shouldDeactivate) {
            DeactivatePoolIfEmpty(classIdx);
        }
    };

    MmcMemBlobPtr blob;
    try {
        blob = AllocateFromPool(classIdx, blobSize, alignedSize);
    } catch (...) {
        finishFailedAllocation();
        throw;
    }
    if (blob == nullptr) {
        finishFailedAllocation();
        return nullptr;
    }

    lockedPool->guard.unlock();

    // Przydział jest już zatwierdzony. Brak pamięci przy formatowaniu diagnostyki
    // nie może zgubić poprawnego bloku ani zamienić udanej alokacji w wyciek slotu.
    try {
        uint64_t internalFragBytes = alignedSize - blobSize;
        if (internalFragBytes > 0) {
            TP_TRACE_RECORD(TP_MMC_ALLOC_FRAG, internalFragBytes, 0);
        }

        MMC_LOG_DEBUG("SlabAlloc rank=" << rank_ << ", type=" << mediaType_ << " requested=" << blobSize
                                        << " slotSize=" << alignedSize << " total="
                                        << __atomic_load_n(&allocatedSize_, __ATOMIC_RELAXED) << "/" << capacity_);
    } catch (const std::bad_alloc &) {
        // Pomijamy diagnostykę, ale przekazujemy właścicielowi istniejący deskryptor.
    }
    return blob;
}

MmcMemBlobPtr MmcSlabAllocator::AllocateFromPool(int classIdx, uint64_t requestedSize, uint64_t slotSize)
{
    // Wywołujący trzyma pools_[classIdx].poolLock ze zweryfikowanym slotSize i started_.
    SlabPool &pool = pools_[classIdx];
    const int32_t activeId = pool.FindAvailableFrame(frames_);
    if (activeId >= 0) {
        return CommitAllocationLocked(classIdx, static_cast<size_t>(activeId), requestedSize, slotSize);
    }

    const auto prepared = AcquirePreparedFrameLocked(classIdx);
    if (!prepared) {
        return nullptr;
    }
    const size_t frameId = prepared->frameId;
    MmcMemBlobPtr blob;
    try {
        blob = CommitAllocationLocked(classIdx, frameId, requestedSize, slotSize);
    } catch (...) {
        ReturnEmptyFrameToManagerLocked(frameId);
        throw;
    }
    if (blob == nullptr) {
        ReturnEmptyFrameToManagerLocked(frameId);
        return nullptr;
    }
    if (!frames_[frameId].IsFull(prepared->numSlots)) {
        pool.AddFrameBack(frames_, frameId);
        if (pool.activeFrameId == -1) {
            pool.activeFrameId = static_cast<int32_t>(frameId);
        }
    }
    return blob;
}

void MmcSlabAllocator::ReleaseSlotLocked(int classIdx, size_t frameId, size_t slotIndex,
                                        uint64_t requestedSize, uint64_t slotSize)
{
    SlabPool &pool = pools_[classIdx];
    SlabFrame &frame = frames_[frameId];
    const bool wasFull = !frame.inPartialList;
    frame.freeSlotStack.push_back(static_cast<uint32_t>(slotIndex));
    frame.slotAllocated[slotIndex] = 0;
    --frame.allocatedCount;

    if (frame.IsEmpty()) {
        if (!wasFull) {
            pool.RemoveFrame(frames_, frameId);
        }
        ReturnEmptyFrameToManagerLocked(frameId);
    } else if (wasFull) {
        pool.AddFrameFront(frames_, frameId);
        if (pool.activeFrameId == -1) {
            pool.activeFrameId = static_cast<int32_t>(frameId);
        }
    }
    __atomic_fetch_sub(&allocatedSize_, slotSize, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&requestedSize_, requestedSize, __ATOMIC_RELAXED);
    if (slotSize > requestedSize) {
        internalFragSize_.fetch_sub(slotSize - requestedSize, std::memory_order_relaxed);
    }
}

Result MmcSlabAllocator::Release(const MmcMemBlobPtr &blob)
{
    if (blob == nullptr || frames_.empty()) {
        return MMC_ERROR;
    }
    const uint64_t allocSize = blob->AllocSize();
    const uint64_t reqSize = blob->Size();
    const uint64_t blobAddr = blob->Gva();
    if (allocSize == 0 || blobAddr < bmAddr_) {
        return MMC_ERROR;
    }
    const uint64_t offset = blobAddr - bmAddr_;
    if (offset >= capacity_ || allocSize > capacity_ - offset) {
        return MMC_ERROR;
    }
    const size_t frameId = offset / frameSize_;
    SlabFrame &frame = frames_[frameId];
    const int poolIdx = __atomic_load_n(&frame.poolIndex, __ATOMIC_ACQUIRE);
    if (poolIdx < 0 || static_cast<size_t>(poolIdx) >= SLAB_MAX_POOLS) {
        return MMC_ERROR;
    }

    bool shouldDeactivate = false;
    {
        std::lock_guard<Spinlock> poolGuard(pools_[poolIdx].poolLock);
        if (__atomic_load_n(&frame.poolIndex, __ATOMIC_ACQUIRE) != poolIdx) {
            return MMC_ERROR;
        }
        const uint64_t slotSize = poolSlotSizes_[poolIdx].load(std::memory_order_relaxed);
        const uint64_t relOffset = offset - FrameOffset(frameId);
        if (slotSize == 0 || allocSize != slotSize || reqSize > slotSize || relOffset % slotSize != 0) {
            return MMC_ERROR;
        }
        const size_t slotIdx = relOffset / slotSize;
        if (slotIdx >= frame.nextUninitSlot || frame.slotAllocated[slotIdx] == 0) {
            return MMC_ERROR;
        }
        ReleaseSlotLocked(poolIdx, frameId, slotIdx, reqSize, slotSize);
        shouldDeactivate = (pools_[poolIdx].ownedFrames == 0);
    }
    if (shouldDeactivate) {
        DeactivatePoolIfEmpty(poolIdx);
    }
    return MMC_OK;
}

uint64_t MmcSlabAllocator::GetMaxContiguousFreeSize()
{
    // Lock hierarchy: globalPoolLock_ -> poolLock -> frameMgrLock_.
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    std::array<std::unique_lock<Spinlock>, SLAB_MAX_POOLS> poolGuards;
    for (size_t i = 0; i < SLAB_MAX_POOLS; ++i) {
        if (poolSlotSizes_[i].load(std::memory_order_relaxed) != 0) {
            poolGuards[i] = std::unique_lock<Spinlock>(pools_[i].poolLock);
        }
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
    if (!freeFrameStack_.empty()) {
        return frameSize_;
    }

    uint64_t maxFree = (freeTailFrameId_ >= 0 && FrameSize(static_cast<size_t>(freeTailFrameId_)) >= SLAB_MIN_ALIGN_SIZE)
        ? FrameSize(static_cast<size_t>(freeTailFrameId_)) : 0;
    for (size_t i = 0; i < SLAB_MAX_POOLS; ++i) {
        const uint64_t slotSize = poolSlotSizes_[i].load(std::memory_order_relaxed);
        if (slotSize > maxFree && pools_[i].partialHead != -1) {
            maxFree = slotSize;
        }
    }
    return maxFree;
}

std::vector<SpaceRange> MmcSlabAllocator::GetFreeSegments()
{
    // Slab allocator does not expose contiguous free segments for window defragmentation.
    return {};
}

Result MmcSlabAllocator::RecoverBlobLocked(MmcMemBlobDesc &desc)
{
    if (frames_.empty() || desc.size_ == 0 || desc.gva_ < bmAddr_) {
        return MMC_ERROR;
    }
    const uint64_t offset = desc.gva_ - bmAddr_;
    uint64_t slotSize = AllocSizeAlignUp(std::max(desc.allocSize_, desc.size_));
    if (offset >= capacity_ || slotSize == 0 || slotSize == UINT64_MAX ||
        slotSize > frameSize_ || slotSize > capacity_) {
        return MMC_ERROR;
    }

    const size_t frameId = offset / frameSize_;
    SlabFrame &frame = frames_[frameId];
    const uint64_t fOffset = FrameOffset(frameId);
    const uint64_t fSize = FrameSize(frameId);
    int classIdx = frame.poolIndex;
    bool initPool = false;
    if (classIdx >= 0) {
        const uint64_t poolSlot = poolSlotSizes_[classIdx].load(std::memory_order_relaxed);
        if (desc.allocSize_ == 0 && poolSlot >= slotSize) {
            slotSize = poolSlot;
        }
        if (poolSlot != slotSize) {
            return MMC_ERROR;
        }
    } else {
        classIdx = FindPoolBySlotSize(slotSize);
        initPool = (classIdx < 0);
        if (initPool && (classIdx = FindPoolBySlotSize(0)) < 0) {
            return MMC_ERROR;
        }
    }

    const size_t numSlots = fSize / slotSize;
    const uint64_t relOffset = offset - fOffset;
    const size_t slotIdx = relOffset / slotSize;
    if (numSlots == 0 || relOffset % slotSize != 0 || slotIdx >= numSlots ||
        (frame.poolIndex >= 0 && slotIdx < frame.nextUninitSlot && frame.slotAllocated[slotIdx] != 0)) {
        return MMC_ERROR;
    }

    if (frame.poolIndex < 0) {
        auto freeIt = freeFrameStack_.end();
        if (freeTailFrameId_ != static_cast<int32_t>(frameId)) {
            freeIt = std::find(freeFrameStack_.begin(), freeFrameStack_.end(), frameId);
            if (freeIt == freeFrameStack_.end()) {
                return MMC_ERROR;
            }
        }
        frame.ResetForPool();
        try {
            frame.PrepareSlots(numSlots);
        } catch (const std::bad_alloc &) {
            return MMC_MALLOC_FAILED;
        }
        if (initPool) {
            pools_[classIdx].Initialize();
            poolSlotSizes_[classIdx].store(slotSize, std::memory_order_release);
        }
        if (freeTailFrameId_ == static_cast<int32_t>(frameId)) {
            freeTailFrameId_ = -1;
        } else {
            *freeIt = freeFrameStack_.back();
            freeFrameStack_.pop_back();
        }
        pools_[classIdx].ownedFrames++;
        frame.poolIndex = classIdx;
        if (const uint64_t tailWaste = fSize - numSlots * slotSize; tailWaste > 0) {
            tailWasteSize_.fetch_add(tailWaste, std::memory_order_relaxed);
        }
    }

    if (slotIdx >= frame.nextUninitSlot) {
        frame.slotAllocated.resize(slotIdx + 1, 0);
        frame.nextUninitSlot = slotIdx + 1;
    }
    frame.slotAllocated[slotIdx] = 1;
    frame.allocatedCount++;
    desc.allocSize_ = slotSize;
    __atomic_fetch_add(&allocatedSize_, slotSize, __ATOMIC_RELAXED);
    __atomic_fetch_add(&requestedSize_, desc.size_, __ATOMIC_RELAXED);
    if (slotSize > desc.size_) {
        internalFragSize_.fetch_add(slotSize - desc.size_, std::memory_order_relaxed);
    }
    return MMC_OK;
}

Result MmcSlabAllocator::BuildFromBlobs(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList)
{
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    if (started_) {
        return MMC_ERROR;
    }

    size_t writePos = 0;
    for (size_t readPos = 0; readPos < blobList.size(); ++readPos) {
        auto &entry = blobList[readPos];
        if (entry.second.rank_ != rank_) {
            continue;
        }
        if (entry.second.mediaType_ == mediaType_) {
            const Result res = RecoverBlobLocked(entry.second);
            if (res == MMC_MALLOC_FAILED) {
                for (size_t j = 0; j < writePos; ++j) {
                    const auto &rb = blobList[j].second;
                    if (rb.mediaType_ != mediaType_) {
                        continue;
                    }
                    const uint64_t rbOffset = rb.gva_ - bmAddr_;
                    const size_t rbFrameId = rbOffset / frameSize_;
                    const int rbPoolIdx = frames_[rbFrameId].poolIndex;
                    if (rbPoolIdx >= 0) {
                        std::lock_guard<Spinlock> poolGuard(pools_[rbPoolIdx].poolLock);
                        const uint64_t slotSize = poolSlotSizes_[rbPoolIdx].load(std::memory_order_relaxed);
                        ReleaseSlotLocked(rbPoolIdx, rbFrameId, (rbOffset - FrameOffset(rbFrameId)) / slotSize,
                                          rb.size_, slotSize);
                        if (pools_[rbPoolIdx].ownedFrames == 0) {
                            poolSlotSizes_[rbPoolIdx].store(0, std::memory_order_release);
                        }
                    }
                }
                using Diff = std::vector<std::pair<std::string, MmcMemBlobDesc>>::difference_type;
                blobList.erase(blobList.begin() + static_cast<Diff>(writePos),
                               blobList.begin() + static_cast<Diff>(readPos));
                return MMC_MALLOC_FAILED;
            }
            if (res != MMC_OK) {
                continue;
            }
        }
        if (writePos != readPos) {
            blobList[writePos] = std::move(entry);
        }
        ++writePos;
    }
    blobList.resize(writePos);

    for (size_t frameId = 0; frameId < frames_.size(); ++frameId) {
        SlabFrame &frame = frames_[frameId];
        if (frame.poolIndex < 0) {
            continue;
        }
        const int classIdx = frame.poolIndex;
        const size_t numSlots = FrameSize(frameId) / poolSlotSizes_[classIdx].load(std::memory_order_relaxed);
        for (size_t s = 0; s < frame.nextUninitSlot; ++s) {
            if (frame.slotAllocated[s] == 0) {
                frame.freeSlotStack.push_back(static_cast<uint32_t>(s));
            }
        }
        if (frame.allocatedCount < numSlots) {
            pools_[classIdx].AddFrameFront(frames_, frameId);
            if (pools_[classIdx].activeFrameId == -1) {
                pools_[classIdx].activeFrameId = static_cast<int32_t>(frameId);
            }
        }
    }
    return MMC_OK;
}

SlabFreeSummary MmcSlabAllocator::GetSlabFreeStats()
{
    SlabFreeSummary summary;
    summary.frameSize = frameSize_;

    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    std::array<std::unique_lock<Spinlock>, SLAB_MAX_POOLS> poolGuards;
    int poolToSummary[SLAB_MAX_POOLS];
    for (size_t i = 0; i < SLAB_MAX_POOLS; ++i) {
        const uint64_t s = poolSlotSizes_[i].load(std::memory_order_relaxed);
        poolToSummary[i] = -1;
        if (s != 0) {
            poolGuards[i] = std::unique_lock<Spinlock>(pools_[i].poolLock);
            poolToSummary[i] = static_cast<int>(summary.pools.size());
            summary.pools.push_back({s, 0, 0, 0, 0, 0});
        }
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);

    summary.freeFullFrames = freeFrameStack_.size();
    summary.freeFullFrameBytes = freeFrameStack_.size() * frameSize_;
    if (freeTailFrameId_ != -1) {
        summary.freeTailFrameBytes = FrameSize(static_cast<size_t>(freeTailFrameId_));
    }
    for (size_t frameId = 0; frameId < frames_.size(); ++frameId) {
        const auto &frame = frames_[frameId];
        if (frame.poolIndex < 0 || static_cast<size_t>(frame.poolIndex) >= SLAB_MAX_POOLS) {
            continue;
        }
        const int idx = poolToSummary[frame.poolIndex];
        if (idx < 0) {
            continue;
        }
        auto &ps = summary.pools[static_cast<size_t>(idx)];
        const uint64_t fSize = FrameSize(frameId);
        const size_t freeInFrame = fSize / ps.slotSize - frame.allocatedCount;
        ps.activeFrames++;
        ps.allocatedSlots += frame.allocatedCount;
        ps.freeSlots += freeInFrame;
        ps.freeBytes += freeInFrame * ps.slotSize;
        ps.tailWasteBytes += fSize % ps.slotSize;
    }
    std::sort(summary.pools.begin(), summary.pools.end());
    return summary;
}

} // namespace mmc
} // namespace ock
