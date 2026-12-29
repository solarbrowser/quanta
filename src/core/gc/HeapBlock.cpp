#include <cstdlib>
/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/gc/HeapBlock.h"
#include "quanta/core/gc/Heap.h"
#include <cassert>
#include <cstring>

namespace Quanta {

HeapBlock* HeapBlock::init(void* region, Heap* heap, CellKind kind,
                           HeapSegment segment, uint32_t cell_size) {
    assert((reinterpret_cast<uintptr_t>(region) & (kBlockSize - 1)) == 0 &&
           "block region must be 16KB aligned");
    assert(cell_size % kCellAlign == 0 && cell_size >= kCellAlign);

    auto* block = static_cast<HeapBlock*>(region);
    Header& h = block->h_;
    h.heap        = heap;
    h.next        = nullptr;
    h.scan_word   = 0;
    h.accounted_live = 0;
    h.cell_size   = cell_size;
    h.capacity    = static_cast<uint32_t>(kPayloadSize / cell_size);
    h.bump_cursor = 0;
    h.free_count  = 0;
    h.cell_size_magic = static_cast<uint32_t>(
        ((static_cast<uint64_t>(1) << 32) + cell_size - 1) / cell_size);
    h.cell_kind   = kind;
    h.segment     = segment;
    // A recycled region arrives with whatever the last block left here.
    h.in_dirty_list = false;
    h.no_reuse = false;
    h.pure_origin = false;
    h.impure = false;
    h.lab_open = false;
    h.any_marked = false;
    std::memset(h.bm, 0, sizeof(h.bm));
    std::memset(h.remembered_bitmap, 0, sizeof(h.remembered_bitmap));
    std::memset(h.impure_bitmap, 0, sizeof(h.impure_bitmap));
    return block;
}

void* HeapBlock::try_allocate() {
    size_t idx;
    if (h_.free_count && !h_.no_reuse) {
        // Picked from the bitmap instead of a list threaded through the dead cells: popping a list
        // reads the next link out of the cell about to be handed out, a load that waits on memory
        // the sweep touched long ago, where the constructor's first store to a cold line costs nothing.
        uint32_t w = h_.scan_word;
        uint64_t free_bits;
        while (!(free_bits = ~h_.bm[w].alloc)) w++;
        idx = static_cast<size_t>(w) * 64 + static_cast<size_t>(__builtin_ctzll(free_bits));
        assert(idx < h_.bump_cursor && "free_count promised a free slot below the bump cursor");
        h_.scan_word = w;
        h_.free_count--;
        h_.bm[idx / 64].alloc |= (1ULL << (idx % 64));
        char* p = payload_start() + idx * h_.cell_size;
        // The free slots after this one in the bitmap are the next ones handed out (not the cells next to it, which can be live): the second and third of
        // them are asked for now, so the stores that fill them do not wait on memory when their turn comes.
        static const int ahead = [] { const char* e = std::getenv("QUANTA_ALLOC_AHEAD"); return e ? std::atoi(e) : 2; }();
        uint64_t rest = free_bits & (free_bits - 1);
        for (int k = 0; k < ahead + 1 && rest; k++) {
            if (k >= 1) __builtin_prefetch(payload_start() + (static_cast<size_t>(w) * 64 + static_cast<size_t>(__builtin_ctzll(rest))) * h_.cell_size, 1, 3);
            rest &= rest - 1;
        }
        return p;
    } else if (h_.bump_cursor < h_.capacity) {
        idx = h_.bump_cursor++;
    } else {
        return nullptr;
    }
    h_.bm[idx / 64].alloc |= (1ULL << (idx % 64));
    char* p = payload_start() + idx * h_.cell_size;
    // The cells after this one are the next ones handed out: their lines are asked for now, so the stores that fill them do not wait on memory.
    __builtin_prefetch(p + 256, 1, 3);
    return p;
}

void HeapBlock::close_open_lab() {
    if (h_.lab_open) h_.heap->close_lab_of(this);
}

void HeapBlock::flush_open_lab() {
    if (h_.lab_open) h_.heap->flush_lab_of(this);
}

bool HeapBlock::carve_run(uint32_t max, uint32_t& s, uint32_t& e) {
    if (max == 0) max = 1;
    if (h_.free_count && !h_.no_reuse) {
        uint32_t w = h_.scan_word;
        uint64_t free_bits;
        while (!(free_bits = ~h_.bm[w].alloc)) w++;
        h_.scan_word = w;
        s = w * 64 + static_cast<uint32_t>(__builtin_ctzll(free_bits));
        // The run goes on while the slots are free: below the bump cursor by their bits, and from it, to the end of the block.
        uint32_t end = s + 1;
        const uint32_t cap = s + max < h_.capacity ? s + max : h_.capacity;
        // (A word of the bitmap at a time: the next allocated slot after the run's start is where it ends.)
        const uint32_t lim = cap < h_.bump_cursor ? cap : h_.bump_cursor;
        while (end < lim) {
            const uint64_t alloc = h_.bm[end / 64].alloc >> (end % 64);
            if (alloc) { end += static_cast<uint32_t>(__builtin_ctzll(alloc)); if (end > lim) end = lim; break; }
            end = (end / 64 + 1) * 64;
            if (end > lim) end = lim;
        }
        if (end == h_.bump_cursor) end = cap;
        e = end;
        return true;
    }
    if (h_.bump_cursor < h_.capacity) {
        s = h_.bump_cursor;
        e = s + max < h_.capacity ? s + max : h_.capacity;
        return true;
    }
    return false;
}

void HeapBlock::commit_run(uint32_t s, uint32_t e) {
    if (s >= e) return;
    for (uint32_t i = s; i < e;) {
        const uint32_t w = i / 64, b = i % 64;
        const uint32_t n = (e - i) < (64 - b) ? (e - i) : (64 - b);
        const uint64_t bits = (n == 64 ? ~0ULL : ((1ULL << n) - 1)) << b;
        h_.bm[w].alloc |= bits;
        i += n;
    }
    const uint32_t old_bump = h_.bump_cursor;
    if (s < old_bump) h_.free_count -= (e < old_bump ? e : old_bump) - s;
    if (e > old_bump) h_.bump_cursor = e;
}

void HeapBlock::free_cell(void* p) {
    size_t idx = slot_index(p);
    assert(idx != SIZE_MAX && "free of pointer outside block payload");
    uint64_t bit = 1ULL << (idx % 64);
    assert((h_.bm[idx / 64].alloc & bit) && "double free of heap cell");
    h_.bm[idx / 64].alloc &= ~bit;
    // Marks are sticky across minor collections: a recycled slot must not
    // inherit the dead cell's old-generation status.
    h_.bm[idx / 64].mark &= ~bit;
    h_.remembered_bitmap[idx / 64] &= ~bit;
    h_.impure_bitmap[idx / 64] &= ~bit;
    if (idx / 64 < h_.scan_word) h_.scan_word = static_cast<uint32_t>(idx / 64);
    h_.free_count++;
}

uint32_t HeapBlock::free_dead_bits() {
    const uint32_t words = (h_.bump_cursor + 63) / 64;
    uint32_t freed = 0;
    for (uint32_t w = 0; w < words; w++) {
        const uint64_t dead = h_.bm[w].alloc & ~h_.bm[w].mark;
        if (!dead) continue;
        h_.bm[w].alloc &= ~dead;
        h_.remembered_bitmap[w] &= ~dead;
        h_.impure_bitmap[w] &= ~dead;
        freed += static_cast<uint32_t>(__builtin_popcountll(dead));
        if (w < h_.scan_word) h_.scan_word = w;
    }
    h_.free_count += freed;
    return freed;
}

void HeapBlock::retire_cell(void* p) {
    size_t idx = slot_index(p);
    assert(idx != SIZE_MAX);
    h_.no_reuse = true;
    uint64_t bit = 1ULL << (idx % 64);
    h_.bm[idx / 64].alloc &= ~bit;
    h_.bm[idx / 64].mark &= ~bit;
    h_.remembered_bitmap[idx / 64] &= ~bit;
    h_.impure_bitmap[idx / 64] &= ~bit;
    h_.free_count++;
}


bool HeapBlock::is_allocated(const void* p) const {
    size_t idx = slot_index(p);
    if (idx == SIZE_MAX) return false;
    return (h_.bm[idx / 64].alloc >> (idx % 64)) & 1;
}

void* HeapBlock::cell_containing(const void* p) {
    if (__builtin_expect(h_.lab_open, 0)) flush_open_lab();
    size_t idx = slot_index(p);
    if (idx == SIZE_MAX) return nullptr;
    if (!((h_.bm[idx / 64].alloc >> (idx % 64)) & 1)) return nullptr;
    return payload_start() + idx * h_.cell_size;
}



void HeapBlock::set_mark(const void* p) {
    size_t idx = slot_index(p);
    if (idx == SIZE_MAX) return;
    h_.bm[idx / 64].mark |= (1ULL << (idx % 64));
    h_.any_marked = true;
}

void HeapBlock::clear_marks() {
    for (auto& b : h_.bm) b.mark = 0;
    h_.any_marked = false;
}

bool HeapBlock::test_and_set_remembered(const void* p) {
    size_t idx = slot_index(p);
    if (idx == SIZE_MAX) return true;
    uint64_t bit = 1ULL << (idx % 64);
    bool was = (h_.remembered_bitmap[idx / 64] & bit) != 0;
    h_.remembered_bitmap[idx / 64] |= bit;
    return was;
}


}
