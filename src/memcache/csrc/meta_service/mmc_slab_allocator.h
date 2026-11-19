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
#ifndef MEM_FABRIC_MMC_SLAB_ALLOCATOR_H
#define MEM_FABRIC_MMC_SLAB_ALLOCATOR_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "mmc_blob_allocator.h"

namespace ock {
namespace mmc {

// Parametry bazowe Slab Allocatora.
constexpr uint64_t SLAB_DEFAULT_FRAME_SIZE = 256ULL * 1024ULL * 1024ULL; // 256 MiB
constexpr uint64_t SLAB_MIN_ALIGN_SIZE = 4096ULL;                        // 4 KiB (wyrównanie sprzętowe)
constexpr size_t SLAB_MAX_POOLS = 256;                                   // Maksymalna liczba dynamicznych klas

struct SlabPoolFreeStats {
    uint64_t slotSize = 0;
    size_t activeFrames = 0;     // Ile ramek należy obecnie do tej puli
    size_t allocatedSlots = 0;   // Ile slotów jest zajętych
    size_t freeSlots = 0;        // Ile slotów jest wolnych (ze stosu + jeszcze nienaruszonych)
    uint64_t freeBytes = 0;      // Łączna wolna pamięć w slotach tej klasy
    uint64_t tailWasteBytes = 0; // Niewykorzystane końcówki ramek w tej klasie (frame.size % slotSize)
};

struct SlabFreeSummary {
    uint64_t frameSize = 0;
    size_t freeFullFrames = 0;       // Liczba całkowicie pustych ramek 256 MiB w FrameManagerze
    uint64_t freeFullFrameBytes = 0; // Pojemność w pustych ramkach 256 MiB
    uint64_t freeTailFrameBytes = 0; // Pojemność w pustej ramce ogonowej (jeśli jest wolna)
    std::vector<SlabPoolFreeStats> pools;
};

class MmcSlabAllocator : public MmcBlobAllocator {
public:
    MmcSlabAllocator(const uint32_t rank, const MediaType mediaType, const uint64_t bmAddr, const uint64_t capacity,
                     uint64_t frameSize = SLAB_DEFAULT_FRAME_SIZE);
    ~MmcSlabAllocator() override = default;

    bool CanAlloc(uint64_t blobSize) override;
    bool IsFragmentedFor(uint64_t alignedSize) override;
    MmcMemBlobPtr Alloc(uint64_t blobSize) override;
    std::vector<MmcMemBlobPtr> AllocBatch(const std::vector<uint64_t> &sizes) override;
    Result Release(const MmcMemBlobPtr &blob) override;
    void Stop() override;
    Result BuildFromBlobs(std::vector<std::pair<std::string, MmcMemBlobDesc>> &blobList) override;

    uint64_t GetMaxContiguousFreeSize() override;
    std::vector<SpaceRange> GetFreeSegments() override;
    uint64_t GetFragmentationBytes() const override
    {
        return internalFragSize_.load(std::memory_order_relaxed);
    }
    uint64_t GetReservedSize() const
    {
        return __atomic_load_n(&allocatedSize_, __ATOMIC_RELAXED) + tailWasteSize_.load(std::memory_order_relaxed);
    }

    SlabFreeSummary GetSlabFreeStats();

private:
    // Pojedyńcza ramka pamięci
    class SlabFrame {
    public:
        void ResetForPool(uint64_t newSlotSize, size_t newNumSlots);
        uint64_t NextSlotOffset() const;
        void PrepareSlots();
        uint64_t AllocateSlot();
        void ReleaseSlot(size_t slotIndex);
        bool FindAllocatedSlot(uint64_t blockOffset, uint64_t requestedSize,
                               uint64_t allocatedSize, size_t &slotIndex) const;
        bool IsFull() const { return allocatedCount == numSlots; }
        bool IsEmpty() const { return allocatedCount == 0; }

    private:
        friend class MmcSlabAllocator;
        size_t frameId = 0;
        uint64_t offset = 0;
        uint64_t size = 0;
        int poolIndex = -1; // -1 oznacza, że ramka jest pusta i leży w FrameManagerze
        uint64_t slotSize = 0;
        size_t numSlots = 0;
        size_t nextUninitSlot = 0; // Granica ostatniego jeszcze nie ruszanego (czyli napewno wolnego slotu, gdy nie ma wolnych na stosie)
        size_t allocatedCount = 0;

        // Wskaźniki dla listy ramek
        int32_t prevPartial = -1;
        int32_t nextPartial = -1;
        bool inPartialList = false;

        std::vector<uint32_t> freeSlotStack; // Stos zwolnionych slotów (tylko te które, był zajęte i zostały zwolnione
        std::vector<uint8_t> slotAllocated;  // Leniwie rozwijana mapa zajętości (rozmiar == nextUninitSlot),
                                             // potrzebna np. żeby nie zwolnić fragmentu dwa razy, co dodałoby go dwa razy na stack
    };

    // Pojedyncza klasa rozmiaru (pula). Wyrównanie do linii cache eliminuje false sharing.
    class alignas(64) SlabPool {
    public:
        void Reset(uint64_t newSlotSize);
        bool HasAvailableFrame() const { return activeFrameId != -1 || partialHead != -1; }
        int32_t GetFrame(std::vector<SlabFrame> &frames);
        void AddFrameFront(std::vector<SlabFrame> &frames, size_t frameId);
        void AddFrameBack(std::vector<SlabFrame> &frames, size_t frameId);
        void RemoveFrame(std::vector<SlabFrame> &frames, size_t frameId);
        // Wywołujący trzyma blokadę puli (poolLock).
        bool ReleaseBlock(std::vector<SlabFrame> &frames, size_t frameId, size_t slotIndex);

    private:
        friend class MmcSlabAllocator;
        std::atomic<uint64_t> slotSize{0}; // 0 oznacza nieaktywną (wolną do ponownego użycia) klasę
        int32_t activeFrameId = -1; // Aktywnie dopychana ramka robocza
        int32_t partialHead = -1;   // Przód listy niepełnych ramek (tu trafiają ramki prawie pełne po zwolnieniu slotu)
        int32_t partialTail = -1;   // Tył listy niepełnych ramek (tu trafiają świeżo pobrane, puste ramki)
        size_t partialCount = 0;
        size_t ownedFrames = 0;     // Liczba ramek aktualnie przypisanych do tej klasy (chroniona przez poolLock)

        mutable Spinlock poolLock;  // Poziom 2 hierarchii: globalPoolLock_ -> poolLock -> frameMgrLock_
    };

    int FindExactClass(uint64_t alignedSize) const;
    bool HasFreeFrameFor(uint64_t alignedSize) const;
    int AcquirePool(uint64_t alignedSize, std::unique_lock<Spinlock> &outPoolGuard);
    void DeactivatePoolIfEmpty(int classIdx);
    void ProbeAllocation(uint64_t alignedSize, bool &outCanAlloc, bool &outFragmented) const;

    MmcMemBlobPtr CommitAllocationLocked(int classIdx, size_t frameId, uint64_t requestedSize);
    MmcMemBlobPtr AllocateFromPool(int classIdx, std::unique_lock<Spinlock> &poolGuard, uint64_t requestedSize);
    void ReleaseSlotLocked(int classIdx, size_t frameId, size_t slotIndex, uint64_t requestedSize);
    bool GetFrame(int classIdx, size_t &outFrameId);
    void ReturnEmptyFrameToManagerLocked(size_t frameId);
    Result ValidateAndAddSlabAllocation(uint64_t offset, uint64_t size, uint64_t allocSize);

private:
    uint64_t frameSize_ = SLAB_DEFAULT_FRAME_SIZE;

    std::vector<SlabFrame> frames_;
    std::vector<size_t> freeFrameStack_; // Stos wyłącznie pełnowymiarowych wolnych ramek (zdejmowanie pop_back w O(1))
    int32_t freeTailFrameId_ = -1;       // Osobny uchwyt na niepełną ramkę z końca pamięci (jeśli capacity % frameSize != 0)

    std::atomic<size_t> poolCount_{0};
    SlabPool pools_[SLAB_MAX_POOLS];
    mutable Spinlock globalPoolLock_;    // Poziom 1: tworzenie i dezaktywacja klas w pools_
    mutable Spinlock frameMgrLock_;      // Poziom 3: stos wolnych ramek w FrameManagerze
    std::atomic<uint64_t> internalFragSize_{0};
    std::atomic<uint64_t> tailWasteSize_{0};
};

} // namespace mmc
} // namespace ock

#endif // MEM_FABRIC_MMC_SLAB_ALLOCATOR_H
