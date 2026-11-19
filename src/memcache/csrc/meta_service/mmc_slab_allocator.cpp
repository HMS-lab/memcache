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
    // Usuwamy drzewa bo w Slabie zarządzamy pamięcią przez ramki.
    addressTree_.clear();
    sizeTree_.clear();
    poolCount_.store(0, std::memory_order_relaxed);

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
    frames_.reserve(fullFrameCount + hasTailFrame);
    freeFrameStack_.reserve(fullFrameCount);
    freeTailFrameId_ = -1;

    uint64_t offset = 0;
    size_t frameId = 0;
    while (offset + frameSize_ <= capacity_) {
        SlabFrame frame;
        frame.frameId = frameId;
        frame.offset = offset;
        frame.size = frameSize_;
        frame.poolIndex = -1;
        frames_.push_back(std::move(frame));
        freeFrameStack_.push_back(fullFrameCount - 1U - frameId);
        offset += frameSize_;
        ++frameId;
    }

    if (offset < capacity_) {
        SlabFrame tailFrame;
        tailFrame.frameId = frameId;
        tailFrame.offset = offset;
        tailFrame.size = capacity_ - offset;
        tailFrame.poolIndex = -1;
        frames_.push_back(std::move(tailFrame));
        freeTailFrameId_ = static_cast<int32_t>(frameId);
    }
}

void MmcSlabAllocator::Stop()
{
    // Kolejność blokad (globalPoolLock_ -> poolLock -> frameMgrLock_) gwarantuje wygaszenie
    // wszystkich trwających operacji przed powrotem ze Stop().
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    started_ = false;
    const size_t count = poolCount_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count; ++i) {
        std::lock_guard<Spinlock> poolGuard(pools_[i].poolLock);
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
}

int MmcSlabAllocator::FindExactClass(uint64_t alignedSize) const
{
    const size_t count = poolCount_.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (pools_[i].slotSize.load(std::memory_order_acquire) == alignedSize) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool MmcSlabAllocator::HasFreeFrameFor(uint64_t alignedSize) const
{
    return !freeFrameStack_.empty() ||
        (freeTailFrameId_ >= 0 && frames_[static_cast<size_t>(freeTailFrameId_)].size >= alignedSize);
}

void MmcSlabAllocator::SlabPool::Reset(uint64_t newSlotSize)
{
    activeFrameId = -1;
    partialHead = -1;
    partialTail = -1;
    partialCount = 0;
    ownedFrames = 0;
    slotSize.store(newSlotSize, std::memory_order_release);
}

void MmcSlabAllocator::SlabFrame::ResetForPool(uint64_t newSlotSize, size_t newNumSlots)
{
    slotSize = newSlotSize;
    numSlots = newNumSlots;
    nextUninitSlot = 0;
    allocatedCount = 0;
    prevPartial = -1;
    nextPartial = -1;
    inPartialList = false;
    freeSlotStack.clear();
    slotAllocated.clear();
}

int MmcSlabAllocator::AcquirePool(uint64_t alignedSize, std::unique_lock<Spinlock> &outPoolGuard)
{
    // Fast path: oportunistyczne wyszukiwanie slotSize, potem poolLock i powtórne sprawdzenie.
    const int fastIdx = FindExactClass(alignedSize);
    if (fastIdx >= 0) {
        std::unique_lock<Spinlock> poolGuard(pools_[fastIdx].poolLock);
        if (!started_) {
            return -1;
        }
        if (pools_[fastIdx].slotSize.load(std::memory_order_relaxed) == alignedSize) {
            outPoolGuard = std::move(poolGuard);
            return fastIdx;
        }
    }

    // Slow path: globalPoolLock_ -> poolLock (1 -> 2), potem zwolnienie globalPoolLock_.
    std::unique_lock<Spinlock> globalGuard(globalPoolLock_);
    if (!started_) {
        return -1;
    }

    const int existingIdx = FindExactClass(alignedSize);
    if (existingIdx >= 0) {
        std::unique_lock<Spinlock> poolGuard(pools_[existingIdx].poolLock);
        globalGuard.unlock();
        outPoolGuard = std::move(poolGuard);
        return existingIdx;
    }

    // Przy pełnym regionie nie publikujemy nowych klas dla nieudanych żądań.
    {
        std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
        if (!HasFreeFrameFor(alignedSize)) {
            return -1;
        }
    }

    // Szukamy pierwszego nieaktywnego slotu (slotSize == 0) w 0..poolCount_-1.
    const size_t count = poolCount_.load(std::memory_order_relaxed);
    int targetIdx = -1;
    for (size_t i = 0; i < count; ++i) {
        if (pools_[i].slotSize.load(std::memory_order_relaxed) == 0) {
            targetIdx = static_cast<int>(i);
            break;
        }
    }

    if (targetIdx < 0) {
        if (count >= SLAB_MAX_POOLS) {
            return -1;
        }
        targetIdx = static_cast<int>(count);
        std::unique_lock<Spinlock> poolGuard(pools_[targetIdx].poolLock);
        pools_[targetIdx].Reset(alignedSize);
        poolCount_.store(count + 1, std::memory_order_release);
        globalGuard.unlock();
        outPoolGuard = std::move(poolGuard);
        return targetIdx;
    }

    std::unique_lock<Spinlock> poolGuard(pools_[targetIdx].poolLock);
    if (pools_[targetIdx].slotSize.load(std::memory_order_relaxed) != 0) {
        return -1;
    }
    pools_[targetIdx].Reset(alignedSize);
    globalGuard.unlock();
    outPoolGuard = std::move(poolGuard);
    return targetIdx;
}

void MmcSlabAllocator::DeactivatePoolIfEmpty(int classIdx)
{
    if (classIdx < 0 || static_cast<size_t>(classIdx) >= SLAB_MAX_POOLS) {
        return;
    }
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    std::lock_guard<Spinlock> poolGuard(pools_[classIdx].poolLock);
    if (pools_[classIdx].ownedFrames == 0) {
        pools_[classIdx].slotSize.store(0, std::memory_order_release);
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

int32_t MmcSlabAllocator::SlabPool::GetFrame(std::vector<SlabFrame> &frames)
{
    // Dopóki aktywna ramka ma wolne miejsce, alokujemy z niej.
    if (activeFrameId != -1) {
        SlabFrame &active = frames[static_cast<size_t>(activeFrameId)];
        if (active.inPartialList && active.allocatedCount < active.numSlots) {
            return activeFrameId;
        }
        activeFrameId = -1;
    }

    // Gdy aktywna ramka się zapełni, bierzemy głowę listy
    activeFrameId = partialHead;
    return activeFrameId;
}

void MmcSlabAllocator::SlabFrame::PrepareSlots()
{
    // Przygotowujemy oba bufory zanim ramka stanie się dostępna dla alokacji.
    // Jeśli druga rezerwacja rzuci wyjątek, pierwsza może zachować większe capacity,
    // ale żaden slot nie jest jeszcze zajęty i ramkę można bezpiecznie oddać.
    slotAllocated.reserve(numSlots);
    freeSlotStack.reserve(numSlots);
}

uint64_t MmcSlabAllocator::SlabFrame::NextSlotOffset() const
{
    // Pod blokadą puli podglądamy ten sam slot, który za chwilę pobierze AllocateSlot.
    // Pozwala to utworzyć deskryptor przed zmianą mapy zajętości i liczników.
    const size_t slotIndex = freeSlotStack.empty() ? nextUninitSlot : freeSlotStack.back();
    return offset + slotIndex * slotSize;
}

uint64_t MmcSlabAllocator::SlabFrame::AllocateSlot()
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
    return offset + slotIdx * slotSize;
}

void MmcSlabAllocator::SlabFrame::ReleaseSlot(size_t slotIndex)
{
    freeSlotStack.push_back(static_cast<uint32_t>(slotIndex));
    slotAllocated[slotIndex] = 0;
    --allocatedCount;
}

bool MmcSlabAllocator::SlabFrame::FindAllocatedSlot(uint64_t blockOffset, uint64_t requestedSize,
                                                   uint64_t allocatedSize, size_t &slotIndex) const
{
    // Jedna walidacja dla obu ścieżek Release. Wywołujący najpierw sprawdza właściciela
    // ramki pod jego blokadą, dzięki czemu jej rozmiar i mapa zajętości są stabilne.
    // Odejmujemy offset zamiast dodawać końce zakresów, żeby uniknąć przepełnienia.
    if (slotSize == 0 || allocatedSize != slotSize || requestedSize > slotSize || blockOffset < offset) {
        return false;
    }
    const uint64_t relativeOffset = blockOffset - offset;
    if (relativeOffset % slotSize != 0) {
        return false;
    }
    const uint64_t index = relativeOffset / slotSize;
    if (index >= numSlots || index >= nextUninitSlot || slotAllocated[index] == 0) {
        return false;
    }
    slotIndex = static_cast<size_t>(index);
    return true;
}

MmcMemBlobPtr MmcSlabAllocator::CommitAllocationLocked(int classIdx, size_t frameId, uint64_t requestedSize)
{
    SlabFrame &frame = frames_[frameId];
    // Deskryptor może nie powstać z powodu braku pamięci albo wyjątku konstruktora.
    // W obu przypadkach slot i liczniki pozostają nietknięte. Po utworzeniu deskryptora
    // korzystamy wyłącznie z wcześniej zarezerwowanych buforów ramki.
    MmcMemBlobPtr blob;
    try {
        blob = MmcMakeRef<MmcMemBlob>(rank_, bmAddr_ + frame.NextSlotOffset(), requestedSize,
                                      mediaType_, ALLOCATED, frame.slotSize);
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
    if (blob == nullptr) {
        return nullptr;
    }
    frame.AllocateSlot();
    if (frame.IsFull()) {
        pools_[classIdx].RemoveFrame(frames_, frameId);
    }
    __atomic_fetch_add(&allocatedSize_, frame.slotSize, __ATOMIC_RELAXED);
    __atomic_fetch_add(&requestedSize_, requestedSize, __ATOMIC_RELAXED);
    if (frame.slotSize >= requestedSize) {
        internalFragSize_.fetch_add(frame.slotSize - requestedSize, std::memory_order_relaxed);
    }
    return blob;
}

bool MmcSlabAllocator::GetFrame(int classIdx, size_t &outFrameId)
{
    // Wywołujący trzyma pools_[classIdx].poolLock (poziom 2). Tu bierzemy tylko frameMgrLock_ (poziom 3).
    const uint64_t slotSize = pools_[classIdx].slotSize.load(std::memory_order_relaxed);
    size_t fId = 0;
    bool found = false;

    {
        std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
        // Najpierw próbujemy pełnowymiarową ramkę, jeśli nie ma to bierzemy ogonową.
        if (!freeFrameStack_.empty() && frameSize_ >= slotSize) {
            fId = freeFrameStack_.back();
            freeFrameStack_.pop_back();
            found = true;
        } else if (freeTailFrameId_ != -1 && frames_[static_cast<size_t>(freeTailFrameId_)].size >= slotSize) {
            fId = static_cast<size_t>(freeTailFrameId_);
            freeTailFrameId_ = -1;
            found = true;
        }
    }

    if (!found) {
        return false;
    }

    SlabFrame &frame = frames_[fId];
    frame.ResetForPool(slotSize, frame.size / slotSize);

    const uint64_t tailWaste = frame.size - frame.numSlots * frame.slotSize;
    if (tailWaste > 0) {
        tailWasteSize_.fetch_add(tailWaste, std::memory_order_relaxed);
    }

    pools_[classIdx].ownedFrames++;
    __atomic_store_n(&frame.poolIndex, classIdx, __ATOMIC_RELEASE);
    outFrameId = fId;
    return true;
}

void MmcSlabAllocator::ReturnEmptyFrameToManagerLocked(size_t frameId)
{
    // Wywołujący trzyma poolLock właściciela ramki (poziom 2). Tu bierzemy tylko frameMgrLock_ (poziom 3).
    SlabFrame &frame = frames_[frameId];
    const int ownerPool = frame.poolIndex;
    if (ownerPool >= 0 && static_cast<size_t>(ownerPool) < SLAB_MAX_POOLS) {
        SlabPool &pool = pools_[static_cast<size_t>(ownerPool)];
        if (pool.ownedFrames > 0) {
            pool.ownedFrames--;
        }
    }
    if (frame.poolIndex >= 0 && frame.slotSize > 0) {
        const uint64_t tailWaste = frame.size - frame.numSlots * frame.slotSize;
        if (tailWaste > 0) {
            tailWasteSize_.fetch_sub(tailWaste, std::memory_order_relaxed);
        }
    }
    __atomic_store_n(&frame.poolIndex, -1, __ATOMIC_RELEASE);
    frame.slotSize = 0;
    frame.numSlots = 0;
    frame.nextUninitSlot = 0;
    frame.prevPartial = -1;
    frame.nextPartial = -1;
    frame.inPartialList = false;

    // Zostawiamy wyczyszczone wektory z zachowanym capacity(), żeby przy kolejnym użyciu
    // tej ramki nie alokować sterty od nowa.
    frame.freeSlotStack.clear();
    frame.slotAllocated.clear();

    // Zwrot ramki do FrameManagera
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
    if (frame.size == frameSize_) {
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
    int classIdx = FindExactClass(alignedSize);
    if (classIdx >= 0) {
        // Istniejąca pula działa niezależnie od zarządcy ramek i innych pul.
        // Wynik pozostaje wskazówką: inny wątek może zająć slot przed Alloc().
        std::lock_guard<Spinlock> poolGuard(pools_[classIdx].poolLock);
        if (!started_) {
            return;
        }
        if (pools_[classIdx].slotSize.load(std::memory_order_relaxed) == alignedSize &&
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
    classIdx = FindExactClass(alignedSize);
    if (classIdx >= 0) {
        std::lock_guard<Spinlock> poolGuard(pools_[classIdx].poolLock);
        if (pools_[classIdx].HasAvailableFrame()) {
            outCanAlloc = true;
            return;
        }
    } else if (poolCount_.load(std::memory_order_relaxed) >= SLAB_MAX_POOLS) {
        const size_t count = poolCount_.load(std::memory_order_relaxed);
        bool hasEmptyClass = false;
        for (size_t i = 0; i < count; ++i) {
            if (pools_[i].slotSize.load(std::memory_order_relaxed) == 0) {
                hasEmptyClass = true;
                break;
            }
        }
        if (!hasEmptyClass) {
            outFragmented = true;
            return;
        }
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
    std::unique_lock<Spinlock> poolGuard;
    const int classIdx = AcquirePool(alignedSize, poolGuard);
    if (classIdx < 0) {
        MMC_LOG_WARN("Allocator rank: " << rank_ << " cannot acquire slab class for alignedSize: " << alignedSize
                                        << " (no free frame or class limit reached)");
        return nullptr;
    }
    MmcMemBlobPtr blob = AllocateFromPool(classIdx, poolGuard, blobSize);
    if (blob == nullptr) {
        return nullptr;
    }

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

std::vector<MmcMemBlobPtr> MmcSlabAllocator::AllocBatch(const std::vector<uint64_t> &sizes)
{
    std::vector<MmcMemBlobPtr> result(sizes.size());
    if (!started_ || sizes.empty()) {
        return result;
    }

    // Szybka ścieżka dla jednorodnych paczek (>95% ruchu KV-cache): 1 przebieg bez std::map
    // i bez dodatkowych wektorów indeksów.
    uint64_t commonAligned = 0;
    bool allSameAligned = true;
    size_t validCount = 0;
    for (size_t i = 0; i < sizes.size(); ++i) {
        const uint64_t aligned = AllocSizeAlignUp(sizes[i]);
        if (sizes[i] == 0 || aligned == UINT64_MAX || aligned > frameSize_ || aligned > capacity_) {
            continue;
        }
        ++validCount;
        if (commonAligned == 0) {
            commonAligned = aligned;
        } else if (aligned != commonAligned) {
            allSameAligned = false;
            break;
        }
    }
    if (validCount == 0) {
        return result;
    }

    constexpr size_t kBatchChunkSize = 64;
    // RAII flusher gwarantuje publikację lokalnie zakumulowanych liczników przed każdym
    // odblokowaniem poolLock oraz przed ewentualnym rollbackiem Release() w catch(...).
    struct CounterFlusher {
        uint64_t &allocatedSizeRef;
        uint64_t &requestedSizeRef;
        std::atomic<uint64_t> &internalFragRef;
        uint64_t allocatedDelta = 0;
        uint64_t requestedDelta = 0;
        uint64_t fragDelta = 0;

        void Flush() noexcept
        {
            if (allocatedDelta > 0) {
                __atomic_fetch_add(&allocatedSizeRef, allocatedDelta, __ATOMIC_RELAXED);
                allocatedDelta = 0;
            }
            if (requestedDelta > 0) {
                __atomic_fetch_add(&requestedSizeRef, requestedDelta, __ATOMIC_RELAXED);
                requestedDelta = 0;
            }
            if (fragDelta > 0) {
                internalFragRef.fetch_add(fragDelta, std::memory_order_relaxed);
                fragDelta = 0;
            }
        }
        ~CounterFlusher() noexcept { Flush(); }
    };

    auto recordFragTrace = [](uint64_t alignedSize, uint64_t requestedSize) {
        if (alignedSize <= requestedSize) {
            return;
        }
        try {
            TP_TRACE_RECORD(TP_MMC_ALLOC_FRAG, alignedSize - requestedSize, 0);
        } catch (const std::bad_alloc &) {
            // Pomijamy diagnostykę, ale przekazujemy właścicielowi istniejący deskryptor.
        }
    };

    auto allocateGroup = [&](uint64_t alignedSize, const size_t *indices, size_t count) {
        size_t pos = 0;
        while (pos < count && started_) {
            bool oomStop = false;
            int deactivateIdx = -1;
            {
                std::unique_lock<Spinlock> guard;
                const int classIdx = AcquirePool(alignedSize, guard);
                if (classIdx < 0) {
                    break;
                }
                CounterFlusher flusher{allocatedSize_, requestedSize_, internalFragSize_};
                SlabPool &pool = pools_[classIdx];
                int32_t frameId = pool.GetFrame(frames_);
                size_t chunkDone = 0;
                while (pos < count && chunkDone < kBatchChunkSize) {
                    const size_t idx = (indices != nullptr) ? indices[pos] : pos;
                    const uint64_t reqSize = sizes[idx];
                    if (indices == nullptr) {
                        const uint64_t a = AllocSizeAlignUp(reqSize);
                        if (reqSize == 0 || a == UINT64_MAX || a > frameSize_ || a > capacity_) {
                            ++pos;
                            continue;
                        }
                    }
                    if (frameId < 0) {
                        size_t newFrameId = 0;
                        if (!GetFrame(classIdx, newFrameId)) {
                            if (pool.ownedFrames == 0) {
                                deactivateIdx = classIdx;
                            }
                            oomStop = true;
                            break;
                        }
                        try {
                            frames_[newFrameId].PrepareSlots();
                        } catch (const std::bad_alloc &) {
                            ReturnEmptyFrameToManagerLocked(newFrameId);
                            if (pool.ownedFrames == 0) {
                                deactivateIdx = classIdx;
                            }
                            oomStop = true;
                            break;
                        } catch (...) {
                            ReturnEmptyFrameToManagerLocked(newFrameId);
                            const bool needDeactivate = (pool.ownedFrames == 0);
                            flusher.Flush();
                            guard.unlock();
                            if (needDeactivate) {
                                DeactivatePoolIfEmpty(classIdx);
                            }
                            throw;
                        }
                        pool.AddFrameBack(frames_, newFrameId);
                        if (pool.activeFrameId == -1) {
                            pool.activeFrameId = static_cast<int32_t>(newFrameId);
                        }
                        frameId = static_cast<int32_t>(newFrameId);
                    }

                    SlabFrame &frame = frames_[static_cast<size_t>(frameId)];
                    MmcMemBlobPtr blob;
                    try {
                        blob = MmcMakeRef<MmcMemBlob>(rank_, bmAddr_ + frame.NextSlotOffset(), reqSize,
                                                      mediaType_, ALLOCATED, frame.slotSize);
                    } catch (const std::bad_alloc &) {
                        blob = nullptr;
                    }
                    if (blob != nullptr) {
                        frame.AllocateSlot();
                        if (frame.IsFull()) {
                            pool.RemoveFrame(frames_, static_cast<size_t>(frameId));
                            frameId = pool.GetFrame(frames_);
                        }
                        flusher.allocatedDelta += alignedSize;
                        flusher.requestedDelta += reqSize;
                        if (alignedSize > reqSize) {
                            flusher.fragDelta += (alignedSize - reqSize);
                        }
                        result[idx] = std::move(blob);
                        recordFragTrace(alignedSize, reqSize);
                    } else if (frame.IsEmpty()) {
                        pool.RemoveFrame(frames_, static_cast<size_t>(frameId));
                        ReturnEmptyFrameToManagerLocked(static_cast<size_t>(frameId));
                        frameId = pool.GetFrame(frames_);
                        if (pool.ownedFrames == 0) {
                            deactivateIdx = classIdx;
                        }
                    }
                    ++pos;
                    ++chunkDone;
                }
            }
            if (deactivateIdx >= 0) {
                DeactivatePoolIfEmpty(deactivateIdx);
            }
            if (oomStop) {
                break;
            }
        }
    };

    try {
        if (allSameAligned) {
            allocateGroup(commonAligned, nullptr, sizes.size());
        } else {
            // Paczka mieszana: pojedynczy płaski wektor indeksów stabilnie posortowany po alignedSize.
            std::vector<size_t> order;
            order.reserve(sizes.size());
            for (size_t i = 0; i < sizes.size(); ++i) {
                const uint64_t aligned = AllocSizeAlignUp(sizes[i]);
                if (sizes[i] != 0 && aligned != UINT64_MAX && aligned <= frameSize_ && aligned <= capacity_) {
                    order.push_back(i);
                }
            }
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                return AllocSizeAlignUp(sizes[a]) < AllocSizeAlignUp(sizes[b]);
            });
            size_t begin = 0;
            while (begin < order.size()) {
                const uint64_t groupAligned = AllocSizeAlignUp(sizes[order[begin]]);
                size_t end = begin + 1;
                while (end < order.size() && AllocSizeAlignUp(sizes[order[end]]) == groupAligned) {
                    ++end;
                }
                allocateGroup(groupAligned, order.data() + begin, end - begin);
                begin = end;
            }
        }
    } catch (...) {
        for (const auto &blob : result) {
            if (blob != nullptr) {
                Release(blob);
            }
        }
        throw;
    }
    return result;
}

MmcMemBlobPtr MmcSlabAllocator::AllocateFromPool(int classIdx, std::unique_lock<Spinlock> &poolGuard,
                                                 uint64_t requestedSize)
{
    // Wywołujący trzyma już poolGuard (pools_[classIdx].poolLock) ze zweryfikowanym slotSize i started_.
    SlabPool &pool = pools_[classIdx];
    const int32_t activeId = pool.GetFrame(frames_);
    if (activeId >= 0) {
        return CommitAllocationLocked(classIdx, static_cast<size_t>(activeId), requestedSize);
    }

    size_t frameId = 0;
    if (!GetFrame(classIdx, frameId)) {
        const bool shouldDeactivate = (pool.ownedFrames == 0);
        poolGuard.unlock();
        if (shouldDeactivate) {
            DeactivatePoolIfEmpty(classIdx);
        }
        return nullptr;
    }

    auto rollbackUnusedFrame = [&]() {
        ReturnEmptyFrameToManagerLocked(frameId);
        const bool shouldDeactivate = (pool.ownedFrames == 0);
        poolGuard.unlock();
        if (shouldDeactivate) {
            DeactivatePoolIfEmpty(classIdx);
        }
    };

    MmcMemBlobPtr blob;
    try {
        frames_[frameId].PrepareSlots();
        blob = CommitAllocationLocked(classIdx, frameId, requestedSize);
    } catch (const std::bad_alloc &) {
        rollbackUnusedFrame();
        return nullptr;
    } catch (...) {
        rollbackUnusedFrame();
        throw;
    }
    if (blob == nullptr) {
        rollbackUnusedFrame();
        return nullptr;
    }
    if (!frames_[frameId].IsFull()) {
        pool.AddFrameBack(frames_, frameId);
        if (pool.activeFrameId == -1) {
            pool.activeFrameId = static_cast<int32_t>(frameId);
        }
    }
    return blob;
}

bool MmcSlabAllocator::SlabPool::ReleaseBlock(std::vector<SlabFrame> &frames,
                                            size_t frameId, size_t slotIndex)
{
    SlabFrame &frame = frames[frameId];
    const bool wasFull = frame.IsFull();
    frame.ReleaseSlot(slotIndex);
    if (frame.IsEmpty()) {
        if (!wasFull) {
            RemoveFrame(frames, frameId);
        }
        return true;
    }
    if (wasFull) {
        AddFrameFront(frames, frameId);
        if (activeFrameId == -1) {
            activeFrameId = static_cast<int32_t>(frameId);
        }
    }
    return false;
}

void MmcSlabAllocator::ReleaseSlotLocked(int classIdx, size_t frameId, size_t slotIndex,
                                        uint64_t requestedSize)
{
    // Wywołujący trzyma pools_[classIdx].poolLock (poziom 2).
    // Przy opróżnieniu ramki ReturnEmptyFrameToManagerLocked bierze frameMgrLock_ (poziom 3).
    const uint64_t releasedSize = frames_[frameId].slotSize;
    if (pools_[classIdx].ReleaseBlock(frames_, frameId, slotIndex)) {
        ReturnEmptyFrameToManagerLocked(frameId);
    }
    __atomic_fetch_sub(&allocatedSize_, releasedSize, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&requestedSize_, requestedSize, __ATOMIC_RELAXED);
    if (releasedSize >= requestedSize) {
        internalFragSize_.fetch_sub(releasedSize - requestedSize, std::memory_order_relaxed);
    }
}

Result MmcSlabAllocator::Release(const MmcMemBlobPtr &blob)
{
    if (blob == nullptr || frames_.empty()) {
        return MMC_ERROR;
    }
    const uint64_t allocSize = blob->AllocSize();
    if (__atomic_load_n(&allocatedSize_, __ATOMIC_RELAXED) < allocSize ||
        __atomic_load_n(&requestedSize_, __ATOMIC_RELAXED) < blob->Size()) {
        return MMC_ERROR;
    }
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
    size_t slotIndex = 0;

    // Zwrot slotu i ewentualny zwrot pustej ramki do FrameManagera wymaga wyłącznie poolLock -> frameMgrLock_.
    // Właściciela ramki sprawdzamy ponownie po zdobyciu poolLock.
    const int poolIdx = __atomic_load_n(&frame.poolIndex, __ATOMIC_ACQUIRE);
    if (poolIdx < 0 || static_cast<size_t>(poolIdx) >= poolCount_.load(std::memory_order_acquire)) {
        return MMC_ERROR;
    }

    bool shouldDeactivate = false;
    {
        std::unique_lock<Spinlock> poolGuard(pools_[poolIdx].poolLock);
        if (__atomic_load_n(&frame.poolIndex, __ATOMIC_ACQUIRE) != poolIdx ||
            !frame.FindAllocatedSlot(offset, blob->Size(), allocSize, slotIndex)) {
            return MMC_ERROR;
        }
        ReleaseSlotLocked(poolIdx, frameId, slotIndex, blob->Size());
        shouldDeactivate = (pools_[poolIdx].ownedFrames == 0);
    }

    if (shouldDeactivate) {
        DeactivatePoolIfEmpty(poolIdx);
    }
    return MMC_OK;
}

uint64_t MmcSlabAllocator::GetMaxContiguousFreeSize()
{
    uint64_t maxFreeSize = 0;

    // Stała tablica strażników nie wymaga alokacji pamięci. Zachowujemy kolejność
    // globalPoolLock_ -> poolLock -> frameMgrLock_.
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    std::array<std::unique_lock<Spinlock>, SLAB_MAX_POOLS> poolGuards;
    size_t count = poolCount_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count; ++i) {
        poolGuards[i] = std::unique_lock<Spinlock>(pools_[i].poolLock);
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);
    if (!freeFrameStack_.empty()) {
        return frameSize_;
    }

    // Zwracamy wyłącznie faktycznie używalne wolne ramki oraz wolne sloty.
    for (const auto &frame : frames_) {
        if (frame.poolIndex < 0) {
            if (frame.size >= SLAB_MIN_ALIGN_SIZE) {
                maxFreeSize = std::max(maxFreeSize, frame.size);
            }
        } else if (frame.allocatedCount < frame.numSlots) {
            maxFreeSize = std::max(maxFreeSize, frame.slotSize);
        }
    }

    return maxFreeSize;
}

std::vector<SpaceRange> MmcSlabAllocator::GetFreeSegments()
{
    // Alokator slabowy nie korzysta z drzewa adresowego ani z defragmentacji okien GVA (DefragEvict).
    // Zwrócenie pustego wektora sprawia, że DetectDefragLocs / DefragEvictForRank pomijają ranki slabowe.
    // Szczegółowe statystyki ramek i slotów są dostępne przez GetSlabFreeStats().
    return {};
}

Result MmcSlabAllocator::ValidateAndAddSlabAllocation(uint64_t offset, uint64_t size, uint64_t allocSize)
{
    // 1. Pełna walidacja przed jakąkolwiek modyfikacją stanu ramki lub puli
    if (frames_.empty() || size == 0 || offset > std::numeric_limits<uint64_t>::max() - size || offset >= capacity_ ||
        (offset + size) > capacity_) {
        return MMC_ERROR;
    }

    // Bierzemy większą z wartości (allocSize, size), aby uniknąć przydzielenia slotu mniejszego niż rozmiar logiczny
    uint64_t effectiveSize = std::max(allocSize, size);
    uint64_t slotSize = AllocSizeAlignUp(effectiveSize);
    if (slotSize == UINT64_MAX || slotSize == 0 || slotSize > frameSize_ || slotSize > capacity_) {
        return MMC_ERROR;
    }
    if (offset > std::numeric_limits<uint64_t>::max() - slotSize || (offset + slotSize) > capacity_) {
        return MMC_ERROR;
    }

    size_t frameId = offset / frameSize_;
    if (frameId >= frames_.size()) {
        frameId = frames_.size() - 1;
    }
    SlabFrame &frame = frames_[frameId];

    if (offset < frame.offset || (offset + slotSize) > (frame.offset + frame.size)) {
        return MMC_ERROR;
    }

    if (frame.poolIndex >= 0 && allocSize == 0 && frame.slotSize >= slotSize) {
        slotSize = frame.slotSize;
    }

    if (frame.poolIndex >= 0 && frame.slotSize != slotSize) {
        return MMC_ERROR;
    }

    size_t numSlots = frame.size / slotSize;
    if (numSlots == 0) {
        return MMC_ERROR;
    }

    uint64_t offsetInFrame = offset - frame.offset;
    if (offsetInFrame % slotSize != 0) {
        return MMC_ERROR;
    }

    size_t slotIdx = offsetInFrame / slotSize;
    if (slotIdx >= numSlots) {
        return MMC_ERROR;
    }
    if (frame.poolIndex >= 0 && slotIdx < frame.nextUninitSlot && frame.slotAllocated[slotIdx] != 0) {
        return MMC_ERROR;
    }

    int classIdx = FindExactClass(slotSize);
    size_t count = poolCount_.load(std::memory_order_relaxed);
    int reusableIdx = -1;
    if (classIdx < 0) {
        for (size_t i = 0; i < count; ++i) {
            if (pools_[i].slotSize.load(std::memory_order_relaxed) == 0) {
                reusableIdx = static_cast<int>(i);
                break;
            }
        }
        if (reusableIdx < 0 && count >= SLAB_MAX_POOLS) {
            return MMC_ERROR;
        }
    }

    auto freeIt = freeFrameStack_.end();
    if (frame.poolIndex < 0 && freeTailFrameId_ != static_cast<int32_t>(frameId)) {
        freeIt = std::find(freeFrameStack_.begin(), freeFrameStack_.end(), frameId);
        if (freeIt == freeFrameStack_.end()) {
            return MMC_ERROR;
        }
    }

    // 2. Rezerwacja buforów ramki przed modyfikacją stanu puli i zarządcy, aby bad_alloc nie wyciekał ramki
    if (frame.poolIndex < 0) {
        frame.slotAllocated.clear();
        frame.freeSlotStack.clear();
        try {
            frame.slotAllocated.reserve(numSlots);
            frame.freeSlotStack.reserve(numSlots);
        } catch (const std::bad_alloc &) {
            return MMC_MALLOC_FAILED;
        }
    }

    // 3. Wszystkie kontrole i rezerwacje pamięci przeszły - bezpiecznie modyfikujemy stan puli i ramki
    if (classIdx < 0) {
        if (reusableIdx >= 0) {
            classIdx = reusableIdx;
            pools_[classIdx].Reset(slotSize);
        } else {
            classIdx = static_cast<int>(count);
            pools_[classIdx].Reset(slotSize);
            poolCount_.store(count + 1, std::memory_order_release);
        }
    }

    if (frame.poolIndex < 0) {
        if (freeTailFrameId_ == static_cast<int32_t>(frameId)) {
            freeTailFrameId_ = -1;
        } else {
            freeFrameStack_.erase(freeIt);
        }
        pools_[classIdx].ownedFrames++;
        frame.poolIndex = classIdx;
        frame.ResetForPool(slotSize, numSlots);
        const uint64_t tailWaste = frame.size - numSlots * slotSize;
        if (tailWaste > 0) {
            tailWasteSize_.fetch_add(tailWaste, std::memory_order_relaxed);
        }
    }

    if (slotIdx >= frame.nextUninitSlot) {
        for (size_t s = frame.nextUninitSlot; s < slotIdx; ++s) {
            frame.freeSlotStack.push_back(static_cast<uint32_t>(s));
        }
        frame.slotAllocated.resize(slotIdx + 1, 0);
        frame.nextUninitSlot = slotIdx + 1;
    } else {
        auto stackIt = std::find(frame.freeSlotStack.begin(), frame.freeSlotStack.end(), static_cast<uint32_t>(slotIdx));
        if (stackIt != frame.freeSlotStack.end()) {
            *stackIt = frame.freeSlotStack.back();
            frame.freeSlotStack.pop_back();
        }
    }

    frame.slotAllocated[slotIdx] = 1;
    frame.allocatedCount++;

    if (frame.allocatedCount < frame.numSlots) {
        pools_[classIdx].AddFrameFront(frames_, frameId);
        if (pools_[classIdx].activeFrameId == -1) {
            pools_[classIdx].activeFrameId = static_cast<int32_t>(frameId);
        }
    } else {
        pools_[classIdx].RemoveFrame(frames_, frameId);
    }

    __atomic_fetch_add(&allocatedSize_, frame.slotSize, __ATOMIC_RELAXED);
    return MMC_OK;
}

Result MmcSlabAllocator::BuildFromBlobs(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList)
{
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    if (started_) {
        return MMC_ERROR;
    }

    for (auto it = blobList.begin(); it != blobList.end();) {
        if (it->second.rank_ != rank_) {
            it = blobList.erase(it);
            continue;
        }
        if (it->second.mediaType_ != mediaType_) {
            ++it;
            continue;
        }
        if (it->second.gva_ < bmAddr_) {
            it = blobList.erase(it);
            continue;
        }
        uint64_t offset = it->second.gva_ - bmAddr_;
        uint64_t size = it->second.size_;
        Result res = ValidateAndAddSlabAllocation(offset, size, it->second.allocSize_);
        if (res == MMC_MALLOC_FAILED) {
            // Wycofujemy bloki zaakceptowane w tym wywołaniu bez dodatkowych alokacji sterty,
            // aby nieudane BuildFromBlobs zostawiło alokator w spójnym stanie.
            for (auto rollbackIt = blobList.begin(); rollbackIt != it; ++rollbackIt) {
                if (rollbackIt->second.rank_ != rank_ || rollbackIt->second.mediaType_ != mediaType_) {
                    continue;
                }
                const uint64_t rbOffset = rollbackIt->second.gva_ - bmAddr_;
                size_t rbFrameId = rbOffset / frameSize_;
                if (rbFrameId >= frames_.size()) {
                    rbFrameId = frames_.size() - 1;
                }
                SlabFrame &rbFrame = frames_[rbFrameId];
                const int rbPoolIdx = rbFrame.poolIndex;
                if (rbPoolIdx >= 0 && rbFrame.slotSize > 0 && rbOffset >= rbFrame.offset) {
                    const size_t rbSlotIdx = (rbOffset - rbFrame.offset) / rbFrame.slotSize;
                    std::lock_guard<Spinlock> poolGuard(pools_[rbPoolIdx].poolLock);
                    ReleaseSlotLocked(rbPoolIdx, rbFrameId, rbSlotIdx, rollbackIt->second.size_);
                    if (pools_[rbPoolIdx].ownedFrames == 0) {
                        pools_[rbPoolIdx].slotSize.store(0, std::memory_order_release);
                    }
                }
            }
            return MMC_MALLOC_FAILED;
        }
        if (res != MMC_OK) {
            it = blobList.erase(it);
            continue;
        }
        __atomic_fetch_add(&requestedSize_, size, __ATOMIC_RELAXED);
        size_t frameId = std::min(static_cast<size_t>(offset / frameSize_), frames_.size() - 1);
        uint64_t recorded = frames_[frameId].slotSize;
        it->second.allocSize_ = recorded;
        if (recorded >= size) {
            internalFragSize_.fetch_add(recorded - size, std::memory_order_relaxed);
        }
        ++it;
    }
    return MMC_OK;
}

SlabFreeSummary MmcSlabAllocator::GetSlabFreeStats()
{
    SlabFreeSummary summary;
    summary.frameSize = frameSize_;

    // Stała tablica strażników nie wymaga alokacji pamięci. Zachowujemy kolejność
    // globalPoolLock_ -> poolLock -> frameMgrLock_.
    std::lock_guard<Spinlock> globalGuard(globalPoolLock_);
    std::array<std::unique_lock<Spinlock>, SLAB_MAX_POOLS> poolGuards;
    size_t count = poolCount_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count; ++i) {
        poolGuards[i] = std::unique_lock<Spinlock>(pools_[i].poolLock);
    }
    std::lock_guard<Spinlock> frameGuard(frameMgrLock_);

    summary.freeFullFrames = freeFrameStack_.size();
    summary.freeFullFrameBytes = freeFrameStack_.size() * frameSize_;
    if (freeTailFrameId_ != -1) {
        summary.freeTailFrameBytes = frames_[static_cast<size_t>(freeTailFrameId_)].size;
    }

    std::array<int, SLAB_MAX_POOLS> poolToSummaryIdx;
    poolToSummaryIdx.fill(-1);
    summary.pools.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const uint64_t s = pools_[i].slotSize.load(std::memory_order_relaxed);
        if (s > 0) {
            poolToSummaryIdx[i] = static_cast<int>(summary.pools.size());
            SlabPoolFreeStats ps;
            ps.slotSize = s;
            summary.pools.push_back(ps);
        }
    }

    for (const auto &frame : frames_) {
        if (frame.poolIndex >= 0 && static_cast<size_t>(frame.poolIndex) < count) {
            const int summaryIdx = poolToSummaryIdx[static_cast<size_t>(frame.poolIndex)];
            if (summaryIdx < 0) {
                continue;
            }
            auto &ps = summary.pools[static_cast<size_t>(summaryIdx)];
            size_t freeInFrame = frame.numSlots - frame.allocatedCount;
            ps.activeFrames++;
            ps.allocatedSlots += frame.allocatedCount;
            ps.freeSlots += freeInFrame;
            ps.freeBytes += freeInFrame * frame.slotSize;
            ps.tailWasteBytes += (frame.size - frame.numSlots * frame.slotSize);
        }
    }

    // Sortujemy klasy rosnąco po rozmiarze slotu dla czytelnego wypisywania
    std::sort(summary.pools.begin(), summary.pools.end(),
              [](const SlabPoolFreeStats &a, const SlabPoolFreeStats &b) { return a.slotSize < b.slotSize; });

    return summary;
}

} // namespace mmc
} // namespace ock
