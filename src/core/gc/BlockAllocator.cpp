/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/gc/BlockAllocator.h"
#include "quanta/core/gc/Heap.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#ifdef _WIN32
#include <windows.h>
#include <memoryapi.h>
#else
#include <sys/mman.h>
#endif

namespace Quanta {

namespace {

// Process-wide sorted chunk ranges. `contains` runs on every explicit
// delete (and per scanned word in conservative root scans), so reads are
// lock-free against
// an immutable snapshot; writers (chunk map/unmap, rare) rebuild the
// snapshot under a mutex. Retired snapshots are kept, not freed: readers
// may still hold them, and their total size is bounded by chunk churn.
struct ChunkRegistry {
    // The sorted ranges plus the span they all fall inside. Conservative
    // scanning asks about far more addresses than it owns -- stack words,
    // immediates, pointers into malloc'd memory -- and on a real workload
    // over nine in ten of the non-zero ones land outside the span entirely,
    // where two comparisons answer what a binary search was answering. The
    // span travels WITH the ranges rather than beside them: a reader that
    // saw a fresh snapshot through a stale span could reject an address in a
    // chunk that snapshot contains, and drop a live cell.
    struct Ranges {
        std::vector<std::pair<uintptr_t, uintptr_t>> v;  // sorted [base, end)
        uintptr_t lo = UINTPTR_MAX;
        uintptr_t hi = 0;

        void rebuild_span() {
            lo = UINTPTR_MAX; hi = 0;
            for (const auto& r : v) {
                if (r.first < lo) lo = r.first;
                if (r.second > hi) hi = r.second;
            }
        }
    };

    std::mutex write_mutex;
    std::atomic<const Ranges*> snapshot{new Ranges()};
    std::vector<const Ranges*> retired;

    void publish(Ranges next) {
        next.rebuild_span();
        const Ranges* fresh = new Ranges(std::move(next));
        retired.push_back(snapshot.exchange(fresh, std::memory_order_acq_rel));
    }

    void add(void* base) {
        std::lock_guard<std::mutex> lock(write_mutex);
        uintptr_t b = reinterpret_cast<uintptr_t>(base);
        Ranges next = *snapshot.load(std::memory_order_relaxed);
        auto entry = std::make_pair(b, b + BlockAllocator::kChunkSize);
        next.v.insert(std::lower_bound(next.v.begin(), next.v.end(), entry), entry);
        publish(std::move(next));
    }

    void remove(void* base) {
        std::lock_guard<std::mutex> lock(write_mutex);
        uintptr_t b = reinterpret_cast<uintptr_t>(base);
        Ranges next = *snapshot.load(std::memory_order_relaxed);
        for (auto it = next.v.begin(); it != next.v.end(); ++it) {
            if (it->first == b) { next.v.erase(it); break; }
        }
        publish(std::move(next));
    }

    bool contains(const void* p) const {
        uintptr_t a = reinterpret_cast<uintptr_t>(p);
        // MRU: the collector's mark phase visits many pointers from the same
        // chunk in a row (an array's elements, a block's bump-allocated
        // neighbors), so the last hit usually covers the next call too --
        // skips the atomic load and binary search entirely on a hit.
        static thread_local std::pair<uintptr_t, uintptr_t> mru{0, 0};
        if (a >= mru.first && a < mru.second) return true;

        const Ranges& ranges = *snapshot.load(std::memory_order_acquire);
        if (a < ranges.lo || a >= ranges.hi) return false;
        auto it = std::upper_bound(ranges.v.begin(), ranges.v.end(),
                                   std::make_pair(a, UINTPTR_MAX));
        if (it == ranges.v.begin()) return false;
        --it;
        if (a >= it->first && a < it->second) {
            mru = *it;
            return true;
        }
        return false;
    }
};

ChunkRegistry& registry() {
    static ChunkRegistry r;
    return r;
}

}

BlockAllocator::~BlockAllocator() {
    // Chunks deliberately outlive the allocator. Static destructors (e.g.
    // builtin-owned function vectors) delete cells after the engine's heap
    // is gone; keeping chunk memory and the registry alive turns those late
    // deletes into harmless bitmap flips instead of use-after-free. Real
    // reclamation arrives with the collector's shutdown protocol.
}

void BlockAllocator::grow() {
    // Chunks come straight from the OS on both platforms, because
    // decommit_idle_chunks hands their pages back and that is only safe on
    // memory this process owns outright. aligned_alloc here meant malloc still
    // owned the range and kept its own bookkeeping inside it, so discarding
    // those pages zeroed the allocator's records and later corrupted unrelated
    // allocations -- a fault that surfaced far from here, in whatever touched
    // malloc next. Windows already did the right thing via VirtualAlloc.
#ifdef _WIN32
    void* chunk = VirtualAlloc(nullptr, kChunkSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    // mmap gives no alignment guarantee beyond a page, so reserve 2 MiB extra
    // and give back whatever falls outside the chunk aligned to 2 MiB (block
    // alignment, and where a huge page can start).
    constexpr size_t kAlign = 2u << 20;
    size_t span = kChunkSize + kAlign;
    void* raw = mmap(nullptr, span, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* chunk = nullptr;
    if (raw != MAP_FAILED) {
        uintptr_t base = reinterpret_cast<uintptr_t>(raw);
        uintptr_t aligned = (base + kAlign - 1) & ~(kAlign - 1);
        if (aligned > base) munmap(raw, aligned - base);
        uintptr_t tail = aligned + kChunkSize;
        uintptr_t span_end = base + span;
        if (span_end > tail) munmap(reinterpret_cast<void*>(tail), span_end - tail);
        chunk = reinterpret_cast<void*>(aligned);
        // Huge pages for the first chunks: a program's working set walks the heap's pointers, and a 2 MiB page covers 128 blocks with one TLB entry. Past
        // kHugeHeapBytes a heap is large enough that a huge page held for a few live blocks costs more memory than it saves time.
#ifdef MADV_HUGEPAGE
        constexpr size_t kHugeHeapBytes = size_t(128) << 20;
        // (Not in the lean way: a huge page is held whole for any block of it that is used, and its free blocks' pages are given back one by one.)
        madvise(chunk, kChunkSize, !Heap::lean() && chunks_.size() * kChunkSize < kHugeHeapBytes ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
#endif
    }
#endif
    if (!chunk) std::abort();  // OOM on chunk map: no sane recovery path
    chunks_.push_back(chunk);
    used_.push_back({});
    touched_.push_back({});
    by_address_.insert(std::upper_bound(by_address_.begin(), by_address_.end(), std::make_pair(reinterpret_cast<uintptr_t>(chunk), size_t(0))),
                       std::make_pair(reinterpret_cast<uintptr_t>(chunk), chunks_.size() - 1));
    registry().add(chunk);
    char* base = static_cast<char*>(chunk);
    // LIFO order so the first allocation after grow() reuses the coldest end.
    for (size_t i = kBlocksPerChunk; i-- > 0;) {
        free_regions_.push_back(base + i * HeapBlock::kBlockSize);
    }
}

void* BlockAllocator::allocate_block_region() {
    if (free_regions_.empty()) grow();
    void* region = free_regions_.back();
    free_regions_.pop_back();
    set_used(region, true);
    return region;
}

void BlockAllocator::release_block_region(void* region) {
    set_used(region, false);
    free_regions_.push_back(region);
}

void BlockAllocator::set_used(void* region, bool used) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(region);
    auto it = std::upper_bound(by_address_.begin(), by_address_.end(), std::make_pair(a, SIZE_MAX));
    if (it == by_address_.begin()) return;
    --it;
    if (a >= it->first + kChunkSize) return;
    const size_t r = (a - it->first) / HeapBlock::kBlockSize;
    uint64_t& w = used_[it->second][r / 64];
    if (used) w |= uint64_t(1) << (r % 64);
    else w &= ~(uint64_t(1) << (r % 64));
    if (used) touched_[it->second][r / 64] |= uint64_t(1) << (r % 64);
}

void BlockAllocator::decommit_free_blocks() {
    for (size_t i = 0; i < chunks_.size(); ++i) {
        char* base = chunk_base(i);
        for (size_t w = 0; w < kUsedWords; ++w) {
            uint64_t candidates = touched_[i][w] & ~used_[i][w];
            while (candidates) {
                const int start = __builtin_ctzll(candidates);
                const uint64_t from = candidates >> start;
                const int length = ~from == 0 ? 64 - start : __builtin_ctzll(~from);
                const uint64_t run = (length == 64 ? ~uint64_t(0) : ((uint64_t(1) << length) - 1)) << start;
                char* at = base + (w * 64 + static_cast<size_t>(start)) * HeapBlock::kBlockSize;
                const size_t bytes = static_cast<size_t>(length) * HeapBlock::kBlockSize;
#ifdef _WIN32
                DiscardVirtualMemory(at, bytes);
#else
                madvise(at, bytes, MADV_DONTNEED);
#endif
                candidates &= ~run;
                touched_[i][w] &= ~run;
            }
        }
    }
}

void BlockAllocator::decommit_idle_chunks() const {
    // One pass over the free regions, not one per chunk (that was chunks x regions): each region is counted into the chunk that holds it, found by a search
    // among the chunk addresses in order.
    std::vector<uintptr_t> bases;
    bases.reserve(chunks_.size());
    for (void* chunk : chunks_) bases.push_back(reinterpret_cast<uintptr_t>(chunk));
    std::sort(bases.begin(), bases.end());
    std::vector<uint32_t> free_in(bases.size(), 0);
    for (void* r : free_regions_) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(r);
        auto it = std::upper_bound(bases.begin(), bases.end(), a);
        if (it == bases.begin()) continue;
        const size_t i = static_cast<size_t>(it - bases.begin()) - 1;
        if (a < bases[i] + kChunkSize) free_in[i]++;
    }
    for (size_t i = 0; i < bases.size(); i++) {
        if (free_in[i] < kBlocksPerChunk) continue;
        void* chunk = reinterpret_cast<void*>(bases[i]);
        // Every block in this chunk is free: hand its physical pages back to
        // the OS without unmapping the virtual range. The chunk stays a
        // known-valid address for the registry and its thread-local MRU
        // cache, so a stale hit here just faults in a fresh zero page
        // instead of touching unmapped memory -- HeapBlock::init()
        // overwrites every field on the next use regardless of what the OS
        // hands back.
#ifdef _WIN32
        DiscardVirtualMemory(chunk, kChunkSize);
#else
        madvise(chunk, kChunkSize, MADV_DONTNEED);
#endif
    }
}

bool BlockAllocator::owns_address(const void* p) {
    return registry().contains(p);
}

}
