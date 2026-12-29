/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_GC_HEAPBLOCK_H
#define QUANTA_GC_HEAPBLOCK_H

#include "quanta/core/gc/CellKind.h"
#include <cstddef>
#include <cstdint>

namespace Quanta {

class Heap;

// 16 KB aligned block holding cells of a single (kind, size class).
// Cell address -> block: mask the low 14 bits. All GC metadata (alloc/mark
// bitmaps, kind, size) lives in the block header; cells stay headerless.
class HeapBlock {
public:
    static constexpr size_t kBlockSize   = 16 * 1024;
    static constexpr uintptr_t kBlockMask = ~(static_cast<uintptr_t>(kBlockSize) - 1);
    static constexpr size_t kMaxSlots    = 1024;   // 16B min cell over ~16KB payload
    static constexpr size_t kBitmapWords = kMaxSlots / 64;
    static constexpr size_t kCellAlign   = 16;

    static HeapBlock* from_cell(const void* p) {
        return reinterpret_cast<HeapBlock*>(reinterpret_cast<uintptr_t>(p) & kBlockMask);
    }

    // Constructs a block in place over a 16KB aligned region.
    static HeapBlock* init(void* region, Heap* heap, CellKind kind,
                           HeapSegment segment, uint32_t cell_size);

    void* try_allocate();          // nullptr when full
    void  free_cell(void* p);      // explicit delete path (unique_ptr interop)
    // Poison mode: drop the cell from the alloc bitmap WITHOUT recycling the
    // slot, so a use-after-free hits poisoned bytes instead of a fresh cell.
    void  retire_cell(void* p);

    bool  is_allocated(const void* p) const;
    // First payload byte of the cell containing p, or nullptr when p does not
    // point into a live cell. Interior pointers resolve to their cell base --
    // required by the conservative root scanner.
    void* cell_containing(const void* p);

    Heap*       heap() const        { return h_.heap; }
    CellKind    cell_kind() const   { return h_.cell_kind; }
    HeapSegment segment() const     { return h_.segment; }
    uint32_t    cell_size() const   { return h_.cell_size; }
    uint32_t    capacity() const    { return h_.capacity; }
    uint32_t    live_count() const  { return h_.bump_cursor - h_.free_count; }
    bool        is_empty() const    { return live_count() == 0; }

    // A block of "pure" cells: every cell was made by an allocation that says its destruction does nothing the sweep has to do (an ordinary object or an array whose
    // properties and elements live inside the cell). Such a block is swept by its bitmaps alone: no cell is looked at, no destructor run. A cell that gets something
    // to destroy after all (a butterfly of its own, a RareExtras) calls mark_impure(), and the block is swept cell by cell again until it is empty.
    void set_pure_origin()              { h_.pure_origin = true; }
    bool pure_origin() const            { return h_.pure_origin; }
    // Whether the sweep may free this block's dead cells by bitmap, after running the destructors of the ones that went impure (see impure_bitmap).
    bool fast_sweepable() const         { return h_.pure_origin && !h_.no_reuse; }
    bool has_impure_cells() const       { return h_.impure; }
    // The cell, not the block: only the cells that own something are looked at by the sweep, the rest of the block is still freed by its bitmaps.
    void mark_impure(const void* cell) {
        const size_t idx = slot_index(cell);
        if (idx == SIZE_MAX) return;
        h_.impure_bitmap[idx / 64] |= (1ULL << (idx % 64));
        h_.impure = true;
    }
    // The dead cells of a pure block that went impure: the only ones with a destructor to run.
    template <typename Fn>
    void for_each_dead_impure_cell(Fn&& fn) {
        const uint32_t word_count = (h_.bump_cursor + 63) / 64;
        for (uint32_t w = 0; w < word_count; w++) {
            uint64_t dead_bits = h_.bm[w].alloc & ~h_.bm[w].mark & h_.impure_bitmap[w];
            while (dead_bits) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(dead_bits));
                dead_bits &= dead_bits - 1;
                fn(payload_start() + static_cast<size_t>(w * 64 + bit) * h_.cell_size);
            }
        }
    }
    void clear_impure_if_empty()        { if (h_.impure && live_count() == 0) h_.impure = false; }
    // Frees every allocated cell that is not marked, looking at none of them; the number freed.
    uint32_t free_dead_bits();
    // Allocation buffers (Heap::Lab): a run of free slots handed to a lane to bump through. carve_run finds one, of at most `max` slots, and changes nothing;
    // commit_run makes the first slots of it allocated, as try_allocate would have one by one. Between the two the block's own state does not show the
    // cells handed out of the run, which is why a block with a buffer open says so (lab_open) and every reader of that state closes it first.
    bool carve_run(uint32_t max, uint32_t& s, uint32_t& e);
    void commit_run(uint32_t s, uint32_t e);
    // A buffer's run [s, e) made allocated and the next run of free slots below the bump cursor after it found in the same bitmap word (at most to the
    // word's end): the step a lane takes in a block whose free slots are scattered, without carve_run's search from the block's first free word. False, with
    // nothing changed, when that word has no free slot after the run, or the next one is at or past the bump cursor (the slow path finds the rest).
    bool commit_and_next(uint32_t s, uint32_t e, uint32_t max, uint32_t& ns, uint32_t& ne) {
        const uint32_t w = (e - 1) / 64;
        if (e - s > 64 || s / 64 != w || h_.no_reuse || e > h_.bump_cursor) return false;
        const uint64_t run = (e - s == 64 ? ~0ULL : ((1ULL << (e - s)) - 1)) << (s % 64);
        const uint64_t alloc = h_.bm[w].alloc | run;
        const uint32_t from = e % 64;
        if (!from) return false;
        const uint64_t free_after = ~alloc & (~0ULL << from);
        if (!free_after) return false;
        const uint32_t n0 = w * 64 + static_cast<uint32_t>(__builtin_ctzll(free_after));
        if (n0 >= h_.bump_cursor) return false;
        const uint64_t taken_after = alloc >> (n0 % 64);
        uint32_t n1 = taken_after ? n0 + static_cast<uint32_t>(__builtin_ctzll(taken_after)) : (w + 1) * 64;
        if (n1 > h_.bump_cursor) n1 = h_.bump_cursor;
        if (n1 > n0 + max) n1 = n0 + max;
        h_.bm[w].alloc = alloc;
        h_.free_count -= e - s;
        ns = n0; ne = n1;
        return true;
    }
    char* cell_at(uint32_t idx) { return payload_start() + static_cast<size_t>(idx) * h_.cell_size; }
    uint32_t index_at(const char* p) const { return static_cast<uint32_t>(slot_index(p)); }
    bool lab_open() const { return h_.lab_open; }
    // Closes the buffer open on this block (Heap::close_lab_of).
    [[gnu::noinline, gnu::cold]] void close_open_lab();
    // The cells handed out of the buffer open on this block made allocated in it, the buffer left open for the rest of its run (Heap::flush_lab_of): what a
    // mark from the mutator (an open major's barrier) or a probe needs, without the next allocation having to carve a new buffer.
    [[gnu::noinline, gnu::cold]] void flush_open_lab();
    void set_lab_open(bool v) { h_.lab_open = v; }
    bool        is_full() const     { return !h_.free_count && h_.bump_cursor == h_.capacity; }

    HeapBlock*  next() const           { return h_.next; }
    void        set_next(HeapBlock* n) { h_.next = n; }

    // Test-and-set for a cell reached from a trace edge. The probe / test /
    // set sequence resolved the same slot index three times over, once per
    // call, and the index costs a division because the size classes are not
    // powers of two; an edge already names a cell base, so one pass answers
    // all three questions.
    // Inline: every trace edge and every barrier asks one of these, and the
    // callers are in other translation units, so each question was a call for
    // a body that is a multiply, a shift and a bit test.
    size_t slot_index(const void* p) const {
        const char* base = payload_start();
        const char* cp = static_cast<const char*>(p);
        if (cp < base) return SIZE_MAX;
        const size_t offset = static_cast<size_t>(cp - base);
        const size_t idx = static_cast<size_t>(
            (static_cast<uint64_t>(offset) * h_.cell_size_magic) >> 32);
        return idx < h_.capacity ? idx : SIZE_MAX;
    }

    bool mark_if_unmarked(const void* p) {
        // (Marked from the mutator, by the barrier of an open major: the cells of an open allocation buffer are made allocated first, or the mark would not take.)
        if (__builtin_expect(h_.lab_open, 0)) flush_open_lab();
        const size_t idx = slot_index(p);
        if (idx == SIZE_MAX) return false;
        const size_t word = idx / 64;
        const uint64_t bit = static_cast<uint64_t>(1) << (idx % 64);
        if (!(h_.bm[word].alloc & bit)) return false;
        if (h_.bm[word].mark & bit) return false;
        h_.bm[word].mark |= bit;
        h_.any_marked = true;
        return true;
    }

    // The same, for several threads marking at once (the collector's helper threads, with the mutator stopped): the bit is set with one atomic or, and only the
    // thread whose or turned it on says it was unmarked. The allocated bits do not change while marking, so they are read as they are.
    bool mark_if_unmarked_atomic(const void* p) {
        // (Marked from the mutator, by the barrier of an open major: the cells of an open allocation buffer are made allocated first, or the mark would not take.)
        if (__builtin_expect(h_.lab_open, 0)) flush_open_lab();
        const size_t idx = slot_index(p);
        if (idx == SIZE_MAX) return false;
        const size_t word = idx / 64;
        const uint64_t bit = static_cast<uint64_t>(1) << (idx % 64);
        if (!(h_.bm[word].alloc & bit)) return false;
        if (__atomic_load_n(&h_.bm[word].mark, __ATOMIC_RELAXED) & bit) return false;
        if (!__atomic_load_n(&h_.any_marked, __ATOMIC_RELAXED)) __atomic_store_n(&h_.any_marked, true, __ATOMIC_RELAXED);
        return !(__atomic_fetch_or(&h_.bm[word].mark, bit, __ATOMIC_RELAXED) & bit);
    }
    void clear_remembered_atomic(const void* p) {
        const size_t idx = slot_index(p);
        if (idx == SIZE_MAX) return;
        // Read first: nearly every cell a major marks was never remembered, and a locked read-modify-write of the word for each
        // one (the parallel markers all doing it, on the same header lines) cost more than the marking around it.
        const uint64_t bit = 1ULL << (idx % 64);
        if (!(__atomic_load_n(&h_.remembered_bitmap[idx / 64], __ATOMIC_RELAXED) & bit)) return;
        __atomic_fetch_and(&h_.remembered_bitmap[idx / 64], ~bit, __ATOMIC_RELAXED);
    }

    bool any_marked() const { return h_.any_marked; }
    bool test_mark(const void* p) const {
        const size_t idx = slot_index(p);
        if (idx == SIZE_MAX) return false;
        return (h_.bm[idx / 64].mark >> (idx % 64)) & 1;
    }
    void set_mark(const void* p);
    void clear_marks();

    // Remembered set membership (write barrier dedup): returns the previous
    // state, setting the bit as a side effect.
    bool test_and_set_remembered(const void* p);
    bool test_remembered(const void* p) const {
        const size_t idx = slot_index(p);
        return idx != SIZE_MAX && ((h_.remembered_bitmap[idx / 64] >> (idx % 64)) & 1);
    }
    // Inline: the major collection's trace calls this for every cell it visits.
    void clear_remembered(const void* p) {
        const size_t idx = slot_index(p);
        if (idx == SIZE_MAX) return;
        uint64_t& w = h_.remembered_bitmap[idx / 64];
        const uint64_t bit = 1ULL << (idx % 64);
        if (w & bit) w &= ~bit;   // only written when set: the line stays clean for the many cells never remembered
    }

    // fn(cell_base, marked) for every allocated cell in this block.
    template <typename Fn>
    void for_each_cell(Fn&& fn) {
        for (uint32_t i = 0; i < h_.bump_cursor; i++) {
            if (!((h_.bm[i / 64].alloc >> (i % 64)) & 1)) continue;
            void* cell = payload_start() + static_cast<size_t>(i) * h_.cell_size;
            fn(cell, ((h_.bm[i / 64].mark >> (i % 64)) & 1) != 0);
        }
    }

    // fn(cell_base) for every allocated-but-unmarked (dead) cell -- sweep's
    // only interest. Scans a word (64 slots) at a time and skips it outright
    // when alloc & ~mark is zero (nothing dead there, the common case for a
    // block that survived a cycle mostly or entirely intact), so a fully-live
    // block costs one word-check each rather than one bit-check per slot.
    uint32_t accounted_live() const { return h_.accounted_live; }
    void set_accounted_live(uint32_t n) { h_.accounted_live = n; }
    bool in_dirty_list() const { return h_.in_dirty_list; }
    void set_in_dirty_list(bool v) { h_.in_dirty_list = v; }

    template <typename Fn>
    void for_each_dead_cell(Fn&& fn) {
        uint32_t word_count = (h_.bump_cursor + 63) / 64;
        for (uint32_t w = 0; w < word_count; w++) {
            uint64_t dead_bits = h_.bm[w].alloc & ~h_.bm[w].mark;
            while (dead_bits) {
                uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(dead_bits));
                dead_bits &= dead_bits - 1;
                uint32_t i = w * 64 + bit;
                if (i >= h_.bump_cursor) break;
                fn(payload_start() + static_cast<size_t>(i) * h_.cell_size);
            }
        }
    }

private:
    struct Header {
        // What a trace edge reads first, and nothing else it needs is further away: the slot index (a multiply by the magic and
        // a bound check against the capacity), then the allocated and marked bits of that slot's word, side by side. Marking a
        // cell of 64 bytes or more touches this one cache line; with the two bitmaps apart it took three.
        // ceil(2^32 / cell_size), so the slot index of a cell is a multiply and a shift instead of a divide. The size classes
        // are not powers of two, so the divide was a real one, and it sits on the path every traced edge and every mark bit
        // takes.
        uint32_t   cell_size_magic;
        uint32_t   capacity;
        struct Bits { uint64_t alloc; uint64_t mark; };
        Bits       bm[kBitmapWords];
        Heap*      heap;
        HeapBlock* next;
        // First bitmap word that may hold a free slot below bump_cursor.
        uint32_t   scan_word;
        // How many of its cells were live the last time the heap counted them (see Heap::update_allocation_candidates_after_minor): a minor
        // adds the change since, for the blocks it has touched, to the heap's running total instead of counting every block again.
        uint32_t   accounted_live;
        uint32_t   cell_size;
        uint32_t   bump_cursor;
        uint32_t   free_count;
        CellKind   cell_kind;
        HeapSegment segment;
        // Whether this block is on its heap's dirty list -- see Heap's
        // dirty_blocks_. Sits in padding the two enums already leave, so the
        // header does not grow.
        bool       in_dirty_list;
        // Set once a cell has been retired (poison mode): a freed slot of this block is never handed out
        // again, which is the point of retiring one.
        bool       no_reuse;
        // See set_pure_origin().
        bool       pure_origin;
        bool       impure;
        bool       lab_open;
        // Whether any cell of the block may be marked: set with every mark, cleared with all of them (clear_marks). A block whose cells nothing has
        // marked since holds no cell a barrier has to record a store into, which the optimizing tier's barrier filter asks first (one byte, not the
        // cell's slot and mark bit).
        bool       any_marked;
        uint64_t   remembered_bitmap[kBitmapWords];
        // The cells of a pure block that came to own something to destroy (mark_impure): their destructors are the sweep's work, nobody else's.
        uint64_t   impure_bitmap[kBitmapWords];
    };

public:
    static constexpr size_t kHeaderSize  = (sizeof(Header) + kCellAlign - 1) & ~(kCellAlign - 1);
    static constexpr size_t kPayloadSize = kBlockSize - kHeaderSize;
    // Where the optimizing tier's inline barrier filter finds what test_mark reads (the header is the block's only member, at its start).
    static constexpr size_t jit_magic_offset() { return offsetof(Header, cell_size_magic); }
    static constexpr size_t jit_capacity_offset() { return offsetof(Header, capacity); }
    static constexpr size_t jit_mark_word_offset() { return offsetof(Header, bm) + offsetof(Header::Bits, mark); }
    static constexpr size_t jit_remembered_offset() { return offsetof(Header, remembered_bitmap); }
    static constexpr size_t jit_bits_stride() { return sizeof(Header::Bits); }
    // And what its inline allocation (an object literal copied from its template) reads and writes: the same steps as try_allocate.
    static constexpr size_t jit_alloc_word_offset() { return offsetof(Header, bm) + offsetof(Header::Bits, alloc); }
    static constexpr size_t jit_scan_word_offset() { return offsetof(Header, scan_word); }
    static constexpr size_t jit_cell_size_offset() { return offsetof(Header, cell_size); }
    static constexpr size_t jit_bump_cursor_offset() { return offsetof(Header, bump_cursor); }
    static constexpr size_t jit_free_count_offset() { return offsetof(Header, free_count); }
    static constexpr size_t jit_no_reuse_offset() { return offsetof(Header, no_reuse); }
    static constexpr size_t jit_any_marked_offset() { return offsetof(Header, any_marked); }

private:
    char*  payload_start()            { return reinterpret_cast<char*>(this) + kHeaderSize; }
    const char* payload_start() const { return reinterpret_cast<const char*>(this) + kHeaderSize; }
    // Slot index of p, or SIZE_MAX when p lies outside the payload.

    Header h_;
};

static_assert(HeapBlock::kPayloadSize / 16 <= HeapBlock::kMaxSlots,
              "alloc/mark bitmaps must cover every 16-byte slot");

}

#endif
