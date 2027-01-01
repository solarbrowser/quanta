/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <chrono>
#include "quanta/core/gc/Heap.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/runtime/SmallMapPool.h"
#include "quanta/core/runtime/Value.h"
#include <algorithm>
#include <cstdlib>
#include <cassert>
#include <cstdio>
#include <mimalloc.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace Quanta {

constinit thread_local Heap* Heap::active_ = nullptr;
constinit thread_local Heap* Heap::retiring_ = nullptr;
constinit thread_local bool Heap::any_retired_ = false;
constinit thread_local bool Heap::gc_requested_ = false;
constinit thread_local uint32_t Heap::poll_word_ = 1;      // (armed until the first poll has looked)
constinit thread_local size_t Heap::bytes_since_major_ = 0;
constinit thread_local size_t Heap::live_after_major_ = 0;
constinit thread_local size_t Heap::offheap_since_major_ = 0;


namespace {

// Heaps this thread owns. A collection only ever touches the calling
// thread's own heaps -- agents never share GC-managed cells, so each
// thread's collector runs independently with no cross-thread locking.
std::vector<Heap*>& thread_heaps() {
    static thread_local std::vector<Heap*> heaps;
    return heaps;
}

// QUANTA_HEAP_STATS=1: dump every heap (any thread) at process exit. Heaps
// are immortal for now, so the raw pointers stay valid until the atexit
// handler runs. This list is process-wide by design (a diagnostic dump,
// not a collection root set), so it is the one registry here that still
// needs a lock.
std::mutex& all_heaps_mutex() {
    static std::mutex m;
    return m;
}
std::vector<Heap*>& all_heaps_for_stats() {
    static std::vector<Heap*> heaps;
    return heaps;
}

void dump_all_heap_stats() {

    static const char* kind_names[kNumCellKinds] = {"Object", "String", "Symbol", "BigInt", "Flat", "Env"};
    std::lock_guard<std::mutex> lock(all_heaps_mutex());
    int i = 0;
    for (Heap* heap : all_heaps_for_stats()) {
        Heap::Stats s = heap->stats();
        std::fprintf(stderr,
            "[heap %d] chunks=%zu blocks=%zu live_cells=%zu live_bytes=%zu large=%zu/%zuB\n",
            i++, s.chunk_count, s.block_count, s.live_cells, s.live_bytes,
            s.large_count, s.large_bytes);
        for (size_t k = 0; k < kNumCellKinds; k++) {
            if (s.live_cells_by_kind[k])
                std::fprintf(stderr, "         %-6s %zu\n", kind_names[k], s.live_cells_by_kind[k]);
        }
    }
}

}

Heap::Heap() {
    thread_heaps().push_back(this);
    {
        std::lock_guard<std::mutex> lock(all_heaps_mutex());
        all_heaps_for_stats().push_back(this);
    }
    static bool stats_hook = [] {
        if (std::getenv("QUANTA_HEAP_STATS")) std::atexit(dump_all_heap_stats);
        return true;
    }();
    (void)stats_hook;
    // (The young budget of the thread starts at the lean floor when that is the way: until the first major it is the floor.)
    if (lean()) set_lean(true);
}

Heap::~Heap() {
    // Nothing is finalized or freed here yet. Chunks and large cells
    // outlive the heap on purpose -- static destructors delete cells after
    // the owning engine dies (see ~BlockAllocator). Process exit reclaims.
}

namespace {

// (size+15)/16 -> class index, one byte per 16B step up to the Tier-1 cap.
struct SizeClassTable {
    uint8_t index[Heap::kMaxTier1Size / 16 + 1];
    constexpr SizeClassTable() : index() {
        size_t cls = 0;
        for (size_t step = 0; step <= Heap::kMaxTier1Size / 16; step++) {
            size_t size = step * 16;
            while (cls < Heap::kNumSizeClasses && size > Heap::kSizeClasses[cls]) cls++;
            index[step] = static_cast<uint8_t>(cls);
        }
    }
};
constexpr SizeClassTable kSizeClassTable;

}

size_t Heap::size_class_index(size_t size) {
    if (size > kMaxTier1Size) return kNumSizeClasses;  // large object
    return kSizeClassTable.index[(size + 15) / 16];
}

HeapBlock* Heap::fresh_block(CellKind kind, HeapSegment segment, size_t cls, bool pure) {
    void* region = block_allocator_.allocate_block_region();
    HeapBlock* block = HeapBlock::init(region, this, kind, segment, kSizeClasses[cls]);
    if (pure) block->set_pure_origin();
    size_t k = static_cast<size_t>(kind);
    const size_t lane = cls + (pure ? kNumSizeClasses : 0);
    block->set_next(all_blocks_[k][lane]);
    all_blocks_[k][lane] = block;
    block_count_++;
    return block;
}

namespace {
// ~4MB of accounted bytes between collections; the interpreter safepoint
// consumes the request (never collect mid-allocation). Shared between
// allocate() (ordinary cells) and note_extra_bytes() (memory the cell
// heap can't see directly, e.g. a pinned survivor Context -- see its own
// doc comment) so both contribute to the same, already-tuned cadence
// instead of survivor growth needing its own separate threshold.
constinit thread_local size_t g_bytes_since_gc = 0;
// How many bytes may be allocated before the next collection. A fixed number
// asks the wrong question: it makes collection frequency a function of how
// big the program's objects happen to be, so shrinking a hot type silently
// collects less often and RSS climbs, and a few bytes added to one reshuffles
// which collections land on the periodic major. What the cost of a collection
// actually tracks is the live set -- marking it is the work -- so the budget
// is a share of that, and the overhead it allows is proportional rather than
// absolute. Clamped at both ends: a small heap still collects on a floor
// rather than continuously, and a large one does not let garbage grow
// without bound between collections.
// 8 MB: at 1 MB a program with a few MB live (a term rewriter, a parser's state sets) ran a minor every megabyte and a third of what it had just made was
// still in use each time, so most of the collector's time went into marking cells that would have died a little later (EarleyBoyer: 1244 minors and
// 0.64 s of them at 1 MB, 192 and 0.43 s at 8 MB). The young garbage it lets pile up is a few MB more at most; code_beautiful's peak is unchanged.
// 16 MB: a minor's cost is marking what is still young and alive, and that is about the same whether it runs after 8 MB or after 16, so
// at 8 EarleyBoyer spent 246 ms of 282 minors marking and at 16 it spends 135 ms (its instructions -5 %); code_beautiful's peak goes
// from 203 to 216 MB.
// 24 MB (and the cap with it): EarleyBoyer -3% and Splay -3% of instructions against 16, code_beautiful's peak 230 -> 246 MB, Splay's 316 -> 363 MB.
constexpr size_t kGcBudgetFloor = 24 * 1024 * 1024;
// 16 MB: with 8 a heap past 64 MB live ran a minor every 8 MB, and in a program that keeps most of what it allocates (a
// growing tree) each of those marked and promoted nearly everything young anyway; at 16 the splay workload runs 12 % faster
// for 8 % more peak RSS. Below 128 MB live the cap is not reached and nothing changes.
constexpr size_t kGcBudgetCap = 24 * 1024 * 1024;
constexpr size_t kLiveShareDivisor = 8;
// The lean way (Embed::SetMemoryMode): its floor for the young budget, which is otherwise what is live divided by kLiveShareDivisor.
constexpr size_t kLeanBudgetFloor = 8 * 1024 * 1024;
std::atomic<int> g_lean_asked{0};  // 0 not asked, 1 speed, 2 lean
bool lean_now() {
    static const int env = [] {
        const char* e = std::getenv("QUANTA_MEMORY");
        if (!e) return 0;
        return std::strcmp(e, "lean") == 0 ? 2 : std::strcmp(e, "speed") == 0 ? 1 : 0;
    }();
    return (env ? env : g_lean_asked.load(std::memory_order_relaxed)) == 2;
}
thread_local size_t g_gc_budget = kGcBudgetFloor;
constexpr size_t kMinorTarget = 100000;
constexpr size_t kMinorBudgetMin = 8 * 1024 * 1024;
thread_local size_t g_minor_cap = kGcBudgetCap;      // (Heap::note_minor_marked)

size_t gc_budget() { return g_gc_budget; }



// The bytes since the last major are not counted twice per allocation: what the budget counter held is folded into them each time
// it starts over (Heap::bytes_since_major adds what it holds now), so the allocation paths, the generated code's included, keep one counter.
void account_bytes(size_t size) {
    g_bytes_since_gc += size;
    if (g_bytes_since_gc >= gc_budget()) {
        Heap::note_bytes_since_major(g_bytes_since_gc);
        g_bytes_since_gc = 0;
        Heap::request_gc();
    }
}
}

size_t Heap::bytes_since_major() { return bytes_since_major_ + g_bytes_since_gc; }

void Heap::note_major_done(size_t live_bytes) {
    // (what the budget counter holds now was allocated before this point: it is taken off, to be added back when it is folded in)
    bytes_since_major_ = 0 - g_bytes_since_gc;
    live_after_major_ = live_bytes;
    offheap_since_major_ = 0;
}

void Heap::retune_budget(size_t live_bytes, size_t root_scan_bytes) {
    // The live share bounds how much floating garbage may pile up, so it is a
    // fraction of the live set. The root scan is different: it costs the same
    // whether the next collection comes early or late, so collecting more
    // often only multiplies it. The budget must therefore cover it -- letting
    // the budget fall below the scan means spending more on collecting than
    // the program spends allocating.
    size_t want = live_bytes / kLiveShareDivisor;
    if (want < root_scan_bytes) want = root_scan_bytes;
    if (want < kGcBudgetFloor) want = kGcBudgetFloor;
    static const size_t cap = [] {
        if (const char* e = std::getenv("QUANTA_GC_BUDGET_CAP_KB")) { const long kb = std::atol(e); if (kb > 0) return static_cast<size_t>(kb) << 10; }
        return kGcBudgetCap;
    }();
    static const size_t div = [] {
        if (const char* e = std::getenv("QUANTA_GC_BUDGET_DIV")) { const long d = std::atol(e); if (d > 0) return static_cast<size_t>(d); }
        return kLiveShareDivisor;
    }();
    static const size_t floor = [] {
        if (const char* e = std::getenv("QUANTA_GC_BUDGET_FLOOR_KB")) { const long kb = std::atol(e); if (kb > 0) return static_cast<size_t>(kb) << 10; }
        return kGcBudgetFloor;
    }();
    want = live_bytes / div;
    if (want < root_scan_bytes) want = root_scan_bytes;
    const size_t lean_floor = std::min(floor, kLeanBudgetFloor);
    if (want < (lean_now() ? lean_floor : floor)) want = lean_now() ? lean_floor : floor;
    if (want > cap) want = cap;
    if (want > g_minor_cap) want = g_minor_cap;
    g_gc_budget = want;
}

// A minor's pause is marking what is young and still alive. A program that keeps most of what it makes (a growing tree: Splay) marked 300 thousand cells
// in each minor at 24 MB, eight milliseconds of pause every time, and marks the same cells in all whether they come in one minor or in three: for such a
// program the next minor comes after as much as makes about kMinorTarget of them, not before kMinorBudgetMin. A program whose young cells mostly die
// (EarleyBoyer marks 20 thousand a minor, code_beautiful 74 thousand) is never near it and keeps the full budget, whose fixed cost per minor (the
// roots) it would otherwise pay more often. QUANTA_GC_MINOR_TARGET=n sets the target, 0 turns this off.
void Heap::note_minor_marked(size_t marked_cells) {
    static const size_t target = [] {
        if (const char* e = std::getenv("QUANTA_GC_MINOR_TARGET")) return static_cast<size_t>(std::atoll(e));
        return kMinorTarget;
    }();
    if (target == 0) return;
    const size_t budget = g_gc_budget ? g_gc_budget : kGcBudgetFloor;
    // (the rate is per byte of the budget this minor ran after; a high rate asks for a shorter budget, a low one gives the full one back)
    const double per_byte = static_cast<double>(marked_cells) / static_cast<double>(budget);
    size_t next = per_byte > 0 ? static_cast<size_t>(static_cast<double>(target) / per_byte) : kGcBudgetCap;
    if (next < kMinorBudgetMin) next = kMinorBudgetMin;
    if (next > kGcBudgetCap) next = kGcBudgetCap;
    g_minor_cap = next;
}

void Heap::note_bytes_since_major(size_t bytes) { bytes_since_major_ += bytes; }

void Heap::note_extra_bytes(size_t bytes) {
    account_bytes(bytes);
}

namespace {
// How much invisible payload has to pile up before a collection is asked for.
// Well above the cell budget's cap: this is not a cadence, it is a backstop
// for the case the cadence cannot see at all -- a few hundred multi-megabyte
// strings that look to it like a few hundred 48-byte cells.
constexpr size_t kOffheapMajorTrigger = 32 * 1024 * 1024;
constexpr size_t kOffheapLiveShareDivisor = 4;
}

void Heap::note_offheap_bytes(size_t bytes) {
    note_bytes_since_major(bytes);
    offheap_since_major_ += bytes;
    // Proportional above the floor, for the same reason the cell budget is:
    // a program holding little should pay for a collection almost at once,
    // and one holding a lot should not be asked to mark all of it every time
    // another few megabytes of text go by.
    size_t trigger = live_after_major_ / kOffheapLiveShareDivisor;
    if (trigger < kOffheapMajorTrigger) trigger = kOffheapMajorTrigger;
    if (offheap_since_major_ >= trigger) {
        offheap_since_major_ = 0;
        // Only asks for a collection; whether it is a minor or a major stays
        // with the ordinary rule. A string that has just been made is young,
        // and a minor reclaims it -- forcing a major here marked the whole
        // live set for garbage a minor could have taken, which on a large heap
        // cost more than the memory it saved.
        request_gc();
    }
}

void* Heap::allocate(size_t size, CellKind kind, HeapSegment segment) {
    return allocate_in_lane(size, kind, segment, false);
}

namespace {
// Poison mode wants every freed cell recycled by nobody and filled with a pattern, which needs the cell-by-cell sweep. QUANTA_NO_PURE=1 does the same for hunting
// a cell that was made pure and should not have been (something it owns that nobody freed).
bool pure_cells_off() {
    static const bool poison = std::getenv("QUANTA_GC_POISON") != nullptr || std::getenv("QUANTA_NO_PURE") != nullptr;
    return poison;
}
}

void* Heap::allocate_pure(size_t size, CellKind kind) {
    return allocate_in_lane(size, kind, HeapSegment::Core, !pure_cells_off());
}

bool Heap::jit_pure_alloc(size_t size, CellKind kind, JitAlloc& out) {
    if (pure_cells_off() || size == 0) return false;
    const size_t cls = size_class_index(size);
    if (cls == kNumSizeClasses) return false;
    out.active = &active_;
    out.bytes_since_gc = &g_bytes_since_gc;
    out.gc_budget = &g_gc_budget;
    out.bytes_since_major = &bytes_since_major_;
    out.active_block_offset = offsetof(Heap, active_block_) +
        (static_cast<size_t>(kind) * kLanes + cls + kNumSizeClasses) * sizeof(HeapBlock*);
    out.lab_offset = offsetof(Heap, labs_) +
        (static_cast<size_t>(kind) * kLanes + cls + kNumSizeClasses) * sizeof(Lab);
    out.cell_size = kSizeClasses[cls];
    return true;
}

void Heap::jit_alloc_base(JitAlloc& out) {
    out.active = &active_;
    out.bytes_since_gc = &g_bytes_since_gc;
    out.gc_budget = &g_gc_budget;
    out.bytes_since_major = &bytes_since_major_;
    out.active_block_offset = 0;
}

bool Heap::jit_pure_alloc(size_t size, CellKind kind, JitAlloc& out, const JitAlloc* base) {
    if (!base) return jit_pure_alloc(size, kind, out);
    if (pure_cells_off() || size == 0 || !base->active) return false;
    const size_t cls = size_class_index(size);
    if (cls == kNumSizeClasses) return false;
    out = *base;
    out.active_block_offset = offsetof(Heap, active_block_) +
        (static_cast<size_t>(kind) * kLanes + cls + kNumSizeClasses) * sizeof(HeapBlock*);
    out.lab_offset = offsetof(Heap, labs_) +
        (static_cast<size_t>(kind) * kLanes + cls + kNumSizeClasses) * sizeof(Lab);
    out.cell_size = kSizeClasses[cls];
    return true;
}

bool Heap::jit_impure_alloc(size_t size, CellKind kind, JitAlloc& out, const JitAlloc* base) {
    if (!base || size == 0 || !base->active) return false;
    const size_t cls = size_class_index(size);
    if (cls == kNumSizeClasses) return false;
    out = *base;
    out.active_block_offset = offsetof(Heap, active_block_) + (static_cast<size_t>(kind) * kLanes + cls) * sizeof(HeapBlock*);
    out.lab_offset = offsetof(Heap, labs_) + (static_cast<size_t>(kind) * kLanes + cls) * sizeof(Lab);
    out.cell_size = kSizeClasses[cls];
    return true;
}

void Heap::note_impure(const void* cell) {
    if (cell && BlockAllocator::owns_address(cell)) HeapBlock::from_cell(cell)->mark_impure(cell);
}

bool Heap::survives_sweep(const void* cell) {
    if (!cell) return true;
    if (BlockAllocator::owns_address(cell)) {
        HeapBlock* block = HeapBlock::from_cell(cell);
        if (!owns_heap_on_this_thread(block->heap())) return true;
        return block->test_mark(cell);
    }
    // A large cell is told by its header; anything else is not ours to judge.
    const auto* lc = reinterpret_cast<const LargeCell*>(static_cast<const char*>(cell) - kLargeHeaderSize);
    if (!any_large_cell().load(std::memory_order_relaxed)) return true;
    for (Heap* heap : thread_heaps()) {
        for (const LargeCell* l = heap->large_cells_; l; l = l->next) {
            if (l == lc) return l->marked;
        }
    }
    return true;
}

namespace {
// What a cell of this kind counts for against the budget. An environment is a scope's worth of bindings that nearly always dies young, and a minor frees it for the
// price of a bit in a bitmap: charged in full it would make collections come several times as often as for the same program with the scopes left to their owners.
// An environment is charged as one of 208 bytes at the least, what every environment was before they carried only the entries they are given (Context.h,
// SlotMap): the collections come when they came before. What the scopes' young garbage leaves behind it outside the cells (an object's slots and elements, a
// string's text) is not charged as it is made, and charging less for the scopes alone made the minors fewer and that garbage more: 8 MB more at the peak of a
// page of 22 thousand elements, for 0.5 MB less of cells.
constexpr size_t kEnvironmentChargeMin = 208;
inline size_t charged_bytes(CellKind kind, size_t bytes, size_t cs) {
    if (kind != CellKind::Environment) return bytes;
    return cs >= kEnvironmentChargeMin ? (bytes + 3) / 4 : (bytes / cs * kEnvironmentChargeMin + 3) / 4;
}
}

// Everything but a bump in the open buffer: a large cell, the next run of the buffer's block, a new buffer. Out of line, so that the bump saves no registers.
[[gnu::noinline]] void* Heap::allocate_in_lane_slow(size_t size, CellKind kind, HeapSegment segment, bool pure) {
    if (size == 0) size = 1;
    size_t cls = size_class_index(size);
    if (cls == kNumSizeClasses) {
        account_bytes(size);
        return allocate_large(size, kind);
    }
    const size_t lane = cls + (pure ? kNumSizeClasses : 0);
    Lab& l = labs_[static_cast<size_t>(kind)][lane];
    if (void* p = lab_step(l, kind, cls)) return p;
    return refill_lab(kind, segment, cls, lane, pure);
}

void* Heap::allocate_in_lane(size_t size, CellKind kind, HeapSegment segment, bool pure) {
    if (size == 0) size = 1;
    if (__builtin_expect(size <= kSizeClasses[kNumSizeClasses - 1], 1)) {
        const size_t cls = size_class_index(size);
        const size_t lane = cls + (pure ? kNumSizeClasses : 0);
        Lab& l = labs_[static_cast<size_t>(kind)][lane];
        const uintptr_t top = reinterpret_cast<uintptr_t>(l.top);
        if (top + kSizeClasses[cls] <= reinterpret_cast<uintptr_t>(l.limit)) {
            l.top = reinterpret_cast<char*>(top + kSizeClasses[cls]);
            // The cells after this one are the next ones handed out: their lines are asked for now, so the stores that fill them do not wait on memory.
            __builtin_prefetch(reinterpret_cast<char*>(top) + 256, 1, 3);
            return reinterpret_cast<void*>(top);
        }
    }
    return allocate_in_lane_slow(size, kind, segment, pure);
}

// A run used up in a block whose free slots are scattered (what a minor leaves where young cells alternate with ones that died): the next run is taken from the
// same bitmap word, after this one, while the budget has room for it, without closing the buffer (refill_lab's work). The block is on the dirty list already (it
// was put there when the run was carved, and only a collection, which closes every buffer, empties that list). Null when there is no such run: refill_lab then.
// Out of line and small, so the common case in allocate_in_lane saves nothing for it. QUANTA_LAB_STEP=0 turns it off.
[[gnu::noinline]] void* Heap::lab_step(Lab& l, CellKind kind, size_t cls) {
    static const bool on = [] { const char* e = std::getenv("QUANTA_LAB_STEP"); return !e || std::atoi(e) != 0; }();
    HeapBlock* b = l.block;
    if (!on || !b || l.top != l.limit || l.end_idx <= l.start_idx) return nullptr;
    const size_t cs = kSizeClasses[cls];
    const size_t charge = charged_bytes(kind, cs, cs) ? charged_bytes(kind, cs, cs) : 1;
    const size_t used = charged_bytes(kind, (l.end_idx - l.start_idx) * cs, cs);
    // (room for the run just used, charged now, and for a whole word's worth after it: otherwise refill_lab holds the next run to the budget)
    if (g_bytes_since_gc + used + 64 * charge >= gc_budget()) return nullptr;
    uint32_t ns, ne;
    if (!b->commit_and_next(l.start_idx, l.end_idx, HeapBlock::kMaxSlots, ns, ne)) return nullptr;
    g_bytes_since_gc += used;
    l.start = b->cell_at(ns);
    l.limit = b->cell_at(ne);
    l.top = l.start + cs;
    l.start_idx = ns;
    l.end_idx = ne;
    return l.start;
}

// The cells handed out of the buffer made allocated in its block, and charged: the buffer is empty again.
void Heap::close_lab(Lab& l, CellKind kind) {
    HeapBlock* b = l.block;
    if (!b) return;
    const size_t cs = b->cell_size();
    const size_t used = static_cast<size_t>(l.top - l.start) / cs;
    if (used) {
        const uint32_t s = b->index_at(l.start);
        b->commit_run(s, s + static_cast<uint32_t>(used));
        account_bytes(charged_bytes(kind, used * cs, cs));
    }
    b->set_lab_open(false);
    l = Lab{};
}

void Heap::close_labs() {
    for (size_t k = 0; k < kNumCellKinds; k++) {
        for (size_t c = 0; c < kLanes; c++) {
            if (labs_[k][c].block) close_lab(labs_[k][c], static_cast<CellKind>(k));
        }
    }
}

void Heap::close_all_labs() {
    for (Heap* heap : thread_heaps()) heap->close_labs();
}

void Heap::flush_lab_of(HeapBlock* block) {
    if (!block->lab_open()) return;
    const size_t k = static_cast<size_t>(block->cell_kind());
    const size_t cls = size_class_index(block->cell_size());
    const size_t first = cls < kNumSizeClasses ? cls + (block->pure_origin() ? kNumSizeClasses : 0) : 0;
    for (size_t c = first; c < kLanes; c++) {
        Lab& l = labs_[k][c];
        if (l.block != block) continue;
        const size_t cs = block->cell_size();
        const size_t used = static_cast<size_t>(l.top - l.start) / cs;
        if (used) {
            const uint32_t s = block->index_at(l.start);
            block->commit_run(s, s + static_cast<uint32_t>(used));
            account_bytes(charged_bytes(static_cast<CellKind>(k), used * cs, cs));
            l.start = l.top;
            l.start_idx = s + static_cast<uint32_t>(used);
        }
        return;
    }
}

void Heap::close_lab_of(HeapBlock* block) {
    if (!block->lab_open()) return;
    const size_t k = static_cast<size_t>(block->cell_kind());
    const size_t cls = size_class_index(block->cell_size());
    const size_t lane = cls + (block->pure_origin() ? kNumSizeClasses : 0);
    if (cls < kNumSizeClasses && labs_[k][lane].block == block) {
        close_lab(labs_[k][lane], block->cell_kind());
        return;
    }
    for (size_t c = 0; c < kLanes; c++) {
        if (labs_[k][c].block == block) close_lab(labs_[k][c], block->cell_kind());
    }
}

// The lane's buffer is used up: it is closed, and a new one is carved from the lane's active block, another partial block, or a fresh one. Its length is held to
// what is left of the budget, so that the cell that crosses it is the one whose closing asks for the collection, as when every cell was charged by itself.
// Out of line so the common case above does not save the registers this needs.
[[gnu::noinline]] void* Heap::refill_lab(CellKind kind, HeapSegment segment, size_t cls, size_t lane, bool pure) {
    const size_t k = static_cast<size_t>(kind);
    Lab& l = labs_[k][lane];
    close_lab(l, kind);
    if (Collector::major_in_progress_) poll_word_ = 1;      // (its next slice may have come due: refresh_poll)
    const size_t cs = kSizeClasses[cls];
    const size_t charge = charged_bytes(kind, cs, cs) ? charged_bytes(kind, cs, cs) : 1;
    const size_t budget = gc_budget();
    const size_t left = budget > g_bytes_since_gc ? budget - g_bytes_since_gc : 0;
    // QUANTA_LAB_MAX: the most cells a buffer holds (1: every cell is placed in its block as it is handed out).
    static const size_t lab_max = [] { const char* e = std::getenv("QUANTA_LAB_MAX"); return e ? static_cast<size_t>(std::atoi(e)) : size_t(HeapBlock::kMaxSlots); }();
    const uint32_t max_cells = static_cast<uint32_t>(std::clamp<size_t>(left / charge, 1, std::max<size_t>(lab_max, 1)));
    uint32_t s = 0, e = 0;
    HeapBlock* block = active_block_[k][lane];
    if (!block || !block->carve_run(max_cells, s, e)) {
        block = nullptr;
        auto& partial = partial_blocks_[k][lane];
        while (!partial.empty()) {
            HeapBlock* b = partial.back();
            partial.pop_back();
            if (b->carve_run(max_cells, s, e)) {
                block = b;
                break;
            }
        }
        if (!block) {
            block = fresh_block(kind, segment, cls, pure);
            const bool ok = block->carve_run(max_cells, s, e);
            assert(ok && "fresh block must have room");
            (void)ok;
        }
        active_block_[k][lane] = block;
    }
    note_dirty(block);
    // QUANTA_LAB_EAGER=1: no buffer is left open; each cell is placed in its block as it is handed out (what allocation did before buffers), to tell a fault of the
    // buffers from anything else.
    static const bool eager = std::getenv("QUANTA_LAB_EAGER") != nullptr;
    if (eager) {
        block->commit_run(s, s + 1);
        account_bytes(charged_bytes(kind, cs, cs));
        return block->cell_at(s);
    }
    block->set_lab_open(true);
    l.block = block;
    l.start = block->cell_at(s);
    l.limit = block->cell_at(e);
    l.top = l.start + cs;
    l.start_idx = s; l.end_idx = e;
    // The first lines of the run, which the store that fills its first cell would wait for, and the header of the block the lane moves to after this one (a
    // block of 16KB is used up every couple of hundred cells, and its bitmaps are the first thing read of it).
    __builtin_prefetch(l.start, 1, 3);
    __builtin_prefetch(l.start + 64, 1, 3);
    __builtin_prefetch(l.start + 128, 1, 3);
    __builtin_prefetch(l.start + 192, 1, 3);
    __builtin_prefetch(l.start + 256, 1, 3);
    if (const auto& partial = partial_blocks_[k][lane]; !partial.empty()) {
        const char* const next = reinterpret_cast<const char*>(partial.back());
        __builtin_prefetch(next, 1, 3);
        __builtin_prefetch(next + 64, 1, 3);
        __builtin_prefetch(next + 128, 1, 3);
    }
    return l.start;
}

// Whether any cell has ever been placed outside the blocks. Marking uses it
// to decide whether a traced edge can be resolved from its block alone; see
// mark_exact. Every cell kind that participates in tracing has a fixed and
// small size today, so this stays false and the question never has to be
// asked per edge -- but it is the allocator that says so, not an assumption.
// Engine-wide, not per thread: a thread must not take the shortcut because
// its own allocations happen to all be small.

void* Heap::allocate_large(size_t size, CellKind kind) {
    any_large_cell().store(true, std::memory_order_relaxed);
    size_t total = kLargeHeaderSize + ((size + 15) & ~size_t(15));
    auto* lc = static_cast<LargeCell*>(std::malloc(total));
    if (!lc) std::abort();
    lc->magic = kLargeMagic;
    lc->heap = this;
    lc->prev = nullptr;
    lc->next = large_cells_;
    lc->size = size;
    lc->kind = kind;
    lc->marked = false;
    lc->remembered = false;
    if (large_cells_) large_cells_->prev = lc;
    large_cells_ = lc;
    return reinterpret_cast<char*>(lc) + kLargeHeaderSize;
}

void Heap::free_large(void* p) {
    auto* lc = reinterpret_cast<LargeCell*>(static_cast<char*>(p) - kLargeHeaderSize);
    assert(lc->magic == kLargeMagic && "free_large on non-large cell");
    Heap* heap = lc->heap;
    if (lc->prev) lc->prev->next = lc->next;
    else heap->large_cells_ = lc->next;
    if (lc->next) lc->next->prev = lc->prev;
    std::free(lc);
}

void Heap::cell_free(void* p) {
    if (!p) return;
    if (BlockAllocator::owns_address(p)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (block->lab_open()) block->heap()->close_lab_of(block);
        block->free_cell(p);
    } else {
        free_large(p);
    }
}

bool Heap::contains(const void* p) const {
    return find_cell(p) != nullptr;
}

void* Heap::find_cell(const void* p) const {
    if (!p) return nullptr;
    if (BlockAllocator::owns_address(p)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (block->heap() != this) return nullptr;
        return block->cell_containing(p);
    }
    // Large cells: exact payload pointers only. Interior pointers into large
    // cells are not resolvable without a per-heap range index; whether the
    // conservative scanner needs one is an open question (expected: large
    // cells are few, a small sorted vector suffices).
    for (LargeCell* lc = large_cells_; lc; lc = lc->next) {
        if (reinterpret_cast<char*>(lc) + kLargeHeaderSize == p) return const_cast<void*>(p);
    }
    return nullptr;
}

namespace {

bool owned_by_this_thread(const Heap* heap) {
    // Almost every cell reached from a barrier or a trace edge belongs to the
    // heap this thread is running on, and asking that is a compare where the
    // list below is a walk.
    if (heap == Heap::active_or_null()) return true;
    for (Heap* h : thread_heaps()) {
        if (h == heap) return true;
    }
    return false;
}

// Exact or interior pointer -> live cell of a heap this thread owns.
// owns_address() spans every thread's chunks, so a stale stack word aiming
// into a foreign heap must be rejected here: marking or tracing it would
// touch cells another thread is mutating.
Heap::ProbeResult probe_pointer(void* p) {
    Heap::ProbeResult r;
    if (!p) return r;
    if (BlockAllocator::owns_address(p)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (!owned_by_this_thread(block->heap())) return r;
        if (void* base = block->cell_containing(p)) {
            r.cell = base;
            r.kind = block->cell_kind();
        }
        return r;
    }
    for (Heap* heap : thread_heaps()) {
        for (auto* lc = heap->large_cells_head(); lc; lc = lc->next) {
            char* payload = reinterpret_cast<char*>(lc) + Heap::kLargeHeaderSize;
            if (p >= payload && p < payload + lc->size) {
                r.cell = payload;
                r.kind = lc->kind;
                r.is_large = true;
                return r;
            }
        }
    }
    return r;
}

}

Heap::ProbeResult Heap::probe_word(uint64_t word) {
    ProbeResult r = probe_pointer(reinterpret_cast<void*>(word));
    if (!r.cell) {
        if (void* boxed = Value::gc_payload_of_bits(word)) r = probe_pointer(boxed);
    }
    if (r.cell && any_retired_) {
        const Heap* owner = r.is_large
            ? reinterpret_cast<const LargeCell*>(static_cast<const char*>(r.cell) - kLargeHeaderSize)->heap
            : HeapBlock::from_cell(r.cell)->heap();
        if (owner->retired_) return ProbeResult{};
    }
    return r;
}

Heap::ProbeResult Heap::exact_cell(const void* p) {
    return probe_pointer(const_cast<void*>(p));
}


Heap::ProbeResult Heap::exact_cell_base_foreign(const void* p) {
    return probe_pointer(const_cast<void*>(p));
}

bool Heap::owns_heap_on_this_thread(const Heap* heap) {
    return owned_by_this_thread(heap);
}

Heap::ProbeResult Heap::mark_exact(const void* p, CellKind kind) {
    ProbeResult r;
    if (!p) return r;
    // With every cell in a block, the block is wherever the pointer's own
    // alignment says it is, so asking the allocator which region owns the
    // address answers a question that only has one answer.
    if (!any_large_cell().load(std::memory_order_relaxed)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (!owned_by_this_thread(block->heap())) return r;
        if (!block->mark_if_unmarked(p)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = kind;
        return r;
    }
    if (BlockAllocator::owns_address(p)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (!owned_by_this_thread(block->heap())) return r;
        if (!block->mark_if_unmarked(p)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = kind;
        return r;
    }
    // Large cells live outside the blocks and have to be found by range.
    ProbeResult large = probe_pointer(const_cast<void*>(p));
    if (!large.cell || test_mark(large)) return r;
    set_mark(large);
    return large;
}

Heap::ProbeResult Heap::mark_string_edge(const void* p) {
    ProbeResult r;
    if (!p) return r;
    if (!any_large_cell().load(std::memory_order_relaxed)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (!owned_by_this_thread(block->heap())) return r;
        if (!block->mark_if_unmarked(p)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = block->cell_kind();
        return r;
    }
    r = mark_exact(p, CellKind::String);
    if (r.cell && !r.is_large) r.kind = HeapBlock::from_cell(r.cell)->cell_kind();
    return r;
}

Heap::ProbeResult Heap::mark_exact_par(const void* p, CellKind kind) {
    ProbeResult r;
    if (!p) return r;
    if (!any_large_cell().load(std::memory_order_relaxed) || BlockAllocator::owns_address(p)) {
        HeapBlock* block = HeapBlock::from_cell(p);
        if (!owned_by_this_thread(block->heap())) return r;
        if (!block->mark_if_unmarked_atomic(p)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = kind;
        return r;
    }
    ProbeResult large = probe_pointer(const_cast<void*>(p));
    if (!large.cell) return r;
    auto* lc = reinterpret_cast<LargeCell*>(static_cast<char*>(large.cell) - kLargeHeaderSize);
    if (__atomic_exchange_n(&lc->marked, true, __ATOMIC_RELAXED)) return r;
    return large;
}

Heap::ProbeResult Heap::mark_string_edge_par(const void* p) {
    if (!p) return ProbeResult{};
    ProbeResult r = mark_exact_par(p, CellKind::String);
    if (r.cell && !r.is_large) r.kind = HeapBlock::from_cell(r.cell)->cell_kind();
    return r;
}

void Heap::clear_remembered_par(const ProbeResult& p) {
    if (!p.cell) return;
    if (p.is_large) {
        reinterpret_cast<LargeCell*>(static_cast<char*>(p.cell) - kLargeHeaderSize)->remembered = false;
        return;
    }
    HeapBlock::from_cell(p.cell)->clear_remembered_atomic(p.cell);
}

std::vector<Heap*> Heap::heaps_of_this_thread() { return thread_heaps(); }

void Heap::adopt_heaps(const std::vector<Heap*>& heaps, Heap* active) {
    thread_heaps() = heaps;
    active_ = active;
}

bool Heap::large_cell_marked(const void* cell) {
    auto* lc = reinterpret_cast<LargeCell*>(const_cast<char*>(static_cast<const char*>(cell)) - kLargeHeaderSize);
    return lc->marked;
}

void Heap::set_mark(const ProbeResult& p) {
    if (!p.cell) return;
    if (p.is_large) {
        auto* lc = reinterpret_cast<LargeCell*>(static_cast<char*>(p.cell) - kLargeHeaderSize);
        lc->marked = true;
        return;
    }
    HeapBlock::from_cell(p.cell)->set_mark(p.cell);
}

bool Heap::test_and_set_remembered(const ProbeResult& p) {
    if (!p.cell) return true;
    if (p.is_large) {
        auto* lc = reinterpret_cast<LargeCell*>(static_cast<char*>(p.cell) - kLargeHeaderSize);
        bool was = lc->remembered;
        lc->remembered = true;
        return was;
    }
    return HeapBlock::from_cell(p.cell)->test_and_set_remembered(p.cell);
}

void Heap::clear_remembered(const ProbeResult& p) {
    if (!p.cell) return;
    if (p.is_large) {
        auto* lc = reinterpret_cast<LargeCell*>(static_cast<char*>(p.cell) - kLargeHeaderSize);
        lc->remembered = false;
        return;
    }
    HeapBlock::from_cell(p.cell)->clear_remembered(p.cell);
}

// What one thread of collect_dead_cells_parallel hands over: the chains of kept blocks it linked lane by lane (in address order), the blocks of those with room,
// the empty ones, and the blocks it left for the rebuild.
constexpr size_t kParallelSweepMinBlocks = 512;

struct Heap::ParSweep {
    struct Part {
        struct Chain { HeapBlock* head = nullptr; HeapBlock* tail = nullptr; };
        Chain chain[kNumCellKinds][kLanes];
        std::vector<HeapBlock*> partial[kNumCellKinds][kLanes];
        std::vector<HeapBlock*> empty;
        std::vector<HeapBlock*> deferred;
        std::vector<DeadCell> dead;
        std::vector<HeapBlock*> pure;
        size_t live = 0;
        size_t freed = 0;
        void reset() {
            for (size_t k = 0; k < kNumCellKinds; k++) for (size_t c = 0; c < kLanes; c++) { chain[k][c] = Chain{}; partial[k][c].clear(); }
            empty.clear(); deferred.clear(); dead.clear(); pure.clear();
            live = 0; freed = 0;
        }
    };
    std::vector<std::unique_ptr<Part>> parts;
    int used = 0;
};

size_t Heap::rebuild_allocation_candidates() {
    // Only the active heap's, matching what the pacing used to ask stats()
    // for -- stats() is a member, and the collector called it on that heap.
    Heap* counted = &Heap::active();
    size_t live_bytes = 0;
    for (Heap* heap : thread_heaps()) {
        size_t heap_block_live = 0;
        if (heap->par_sweep_ && heap->par_sweep_->used > 0) {
            // collect_dead_cells_parallel has done this for every block it could finish; what is left is to join its chains, take its lists, give back its empty
            // blocks, and do the same for the blocks it left (they had destructors to run first).
            ParSweep& ps = *heap->par_sweep_;
            static thread_local HeapBlock* head[kNumCellKinds][kLanes];
            static thread_local HeapBlock* tail[kNumCellKinds][kLanes];
            for (size_t k = 0; k < kNumCellKinds; k++) {
                for (size_t c = 0; c < kLanes; c++) {
                    head[k][c] = tail[k][c] = nullptr;
                    auto& partial = heap->partial_blocks_[k][c];
                    partial.clear();
                    for (int i = 0; i < ps.used; i++) {
                        ParSweep::Part& part = *ps.parts[static_cast<size_t>(i)];
                        const ParSweep::Part::Chain& ch = part.chain[k][c];
                        if (ch.head) {
                            if (tail[k][c]) tail[k][c]->set_next(ch.head);
                            else head[k][c] = ch.head;
                            tail[k][c] = ch.tail;
                        }
                        partial.insert(partial.end(), part.partial[k][c].begin(), part.partial[k][c].end());
                    }
                }
            }
            for (int i = 0; i < ps.used; i++) {
                ParSweep::Part& part = *ps.parts[static_cast<size_t>(i)];
                heap_block_live += part.live;
                for (HeapBlock* b : part.deferred) {
                    b->clear_impure_if_empty();
                    const size_t k = static_cast<size_t>(b->cell_kind());
                    const size_t lane = size_class_index(b->cell_size()) + (b->pure_origin() ? kNumSizeClasses : 0);
                    const bool active = b == heap->active_block_[k][lane];
                    if (!active && b->is_empty()) { part.empty.push_back(b); continue; }
                    if (!active && !b->is_full()) heap->partial_blocks_[k][lane].push_back(b);
                    heap_block_live += static_cast<size_t>(b->live_count()) * b->cell_size();
                    b->set_accounted_live(b->live_count());
                    if (tail[k][lane]) tail[k][lane]->set_next(b);
                    else head[k][lane] = b;
                    tail[k][lane] = b;
                }
                for (HeapBlock* b : part.empty) {
                    heap->block_count_--;
                    heap->block_allocator_.release_block_region(b);
                }
                part.reset();
            }
            for (size_t k = 0; k < kNumCellKinds; k++) {
                for (size_t c = 0; c < kLanes; c++) {
                    if (tail[k][c]) tail[k][c]->set_next(nullptr);
                    heap->all_blocks_[k][c] = head[k][c];
                }
            }
            ps.used = 0;
        } else
        for (size_t k = 0; k < kNumCellKinds; k++) {
            for (size_t c = 0; c < kLanes; c++) {
                auto& partial = heap->partial_blocks_[k][c];
                partial.clear();
                HeapBlock* prev = nullptr;
                HeapBlock* b = heap->all_blocks_[k][c];
                while (b) {
                    HeapBlock* next = b->next();
                    b->clear_impure_if_empty();
                    if (b != heap->active_block_[k][c] && b->is_empty()) {
                        // Fully-dead block: unlink and return its raw 16KB region to
                        // the allocator's pool, so a future block of ANY (kind, size
                        // class) can reuse it -- otherwise memory stays permanently
                        // pinned to whatever pairing first claimed it, even once
                        // nothing of that kind is left.
                        if (prev) prev->set_next(next);
                        else heap->all_blocks_[k][c] = next;
                        heap->block_count_--;
                        heap->block_allocator_.release_block_region(b);
                    } else {
                        if (b != heap->active_block_[k][c] && !b->is_full()) {
                            partial.push_back(b);
                        }
                        heap_block_live += static_cast<size_t>(b->live_count()) * b->cell_size();
                        b->set_accounted_live(b->live_count());
                        prev = b;
                    }
                    b = next;
                }
            }
        }
        heap->block_live_bytes_ = heap_block_live;
        if (heap == counted) {
            live_bytes += heap_block_live;
            for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) live_bytes += lc->size;
        }
    }
    return live_bytes;
}

size_t Heap::update_allocation_candidates_after_minor() {
    Heap* counted = &Heap::active();
    size_t live_bytes = 0;
    for (Heap* heap : thread_heaps()) {
        for (HeapBlock* b : heap->dirty_blocks_) {
            const size_t k = static_cast<size_t>(b->cell_kind());
            const size_t cls = size_class_index(b->cell_size());
            const std::ptrdiff_t change = static_cast<std::ptrdiff_t>(b->live_count()) - static_cast<std::ptrdiff_t>(b->accounted_live());
            heap->block_live_bytes_ = static_cast<size_t>(static_cast<std::ptrdiff_t>(heap->block_live_bytes_) + change * static_cast<std::ptrdiff_t>(b->cell_size()));
            b->set_accounted_live(b->live_count());
            b->clear_impure_if_empty();
            const size_t lane = cls + (b->pure_origin() ? kNumSizeClasses : 0);
            if (cls < kNumSizeClasses && b != heap->active_block_[k][lane] && !b->is_full()) heap->partial_blocks_[k][lane].push_back(b);
        }
        if (heap == counted) {
            live_bytes += heap->block_live_bytes_;
            for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) live_bytes += lc->size;
        }
    }
    return live_bytes;
}

namespace {
using TrimClock = std::chrono::steady_clock;
// The part of giving memory back that costs the most (the allocators asked to return every idle page they have: up to 14 ms on a heap that has just shrunk) is not
// done in the pause that ends a major collection: it is asked for here, and done when the host has a moment (Heap::run_deferred_trim), or at the end of a major
// once it has waited three seconds, as a program that is never quiet still gets its memory back.
thread_local bool g_trim_due = false;
thread_local TrimClock::time_point g_trim_due_since{};
thread_local TrimClock::time_point g_last_forced_trim{};

void do_forced_trim() {
    static const bool prof = std::getenv("QUANTA_GC_PROFILE") != nullptr;
    const auto t0 = TrimClock::now();
    g_trim_due = false;
    g_last_forced_trim = t0;
#ifdef __GLIBC__
    malloc_trim(0);
#endif
    const auto t1 = TrimClock::now();
    mi_collect(true);
    if (prof) {
        const auto t2 = TrimClock::now();
        auto us = [](auto a, auto b) { return static_cast<long>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count()); };
        std::fprintf(stderr, "[gc-prof] trim malloc_trim=%ldus mi_collect=%ldus\n", us(t0, t1), us(t1, t2));
    }
}
}  // namespace

bool Heap::run_deferred_trim() {
    if (!g_trim_due) return false;
    do_forced_trim();
    return true;
}

void Heap::set_lean(bool lean) {
    g_lean_asked.store(lean ? 2 : 1, std::memory_order_relaxed);
    // (The budget before the first major is the floor: the thread that asks starts with the lean one.)
    if (lean_now() && g_gc_budget > kLeanBudgetFloor) g_gc_budget = kLeanBudgetFloor;
}

bool Heap::lean() { return lean_now(); }

void Heap::lean_thread_trim() {
    if (lean_now()) mi_collect(true);
}

void Heap::decommit_idle_memory() {
    for (Heap* heap : thread_heaps()) {
        heap->block_allocator_.decommit_idle_chunks();
        if (lean_now()) heap->block_allocator_.decommit_free_blocks();
    }
    // GC-managed cells are only part of the footprint: property storage
    // (shape_slots_/sparse_overflow_/descriptors_), array elements_, and
    // rope/string internals all go through operator new, which mimalloc
    // owns now (see MiMalloc.cpp) rather than glibc's arena -- mi_collect
    // is what actually gives those idle pages back to the OS today.
    // malloc_trim still earns its keep for the handful of sites that call
    // the C allocator directly (ArrayBuffer's detachable storage, this
    // file's own LargeCell path).
    // At most once a second. Forcing mimalloc to hand its idle pages back walks every one of its
    // heaps, and a program that allocates steadily has none to give: its major collections come
    // many a second and each found the same footprint, so the walk was about a twelfth of a
    // tree-building benchmark's time for ten megabytes of peak footprint. A program whose heap
    // really shrinks still returns the memory within the second.
    const auto now = TrimClock::now();
    if (!g_trim_due && now - g_last_forced_trim >= std::chrono::seconds(1)) {
        g_trim_due = true;
        g_trim_due_since = now;
    }
    if (g_trim_due && now - g_trim_due_since >= std::chrono::seconds(3)) do_forced_trim();
    // Same idle-capacity problem as the block allocator above, for the
    // small-map/vector free lists SmallMapAllocator-backed containers
    // (Environment/Shape/Object overflow maps, per-instance lookup caches)
    // pool by size class: give()/take() never shrink one on their own, so a
    // program's busiest moment -- typically parsing, when the shape tree is
    // still being discovered -- sets a floor every class holds onto for the
    // rest of the run otherwise.
    SmallMapPool::trim();
}

const Heap* Heap::heap_of(const void* cell) {
    if (!any_large_cell().load(std::memory_order_relaxed) || BlockAllocator::owns_address(cell)) return HeapBlock::from_cell(cell)->heap();
    return reinterpret_cast<const LargeCell*>(static_cast<const char*>(cell) - kLargeHeaderSize)->heap;
}

void Heap::clear_all_marks() {
    for (Heap* heap : thread_heaps()) {
        for (size_t k = 0; k < kNumCellKinds; k++) {
            for (size_t c = 0; c < kLanes; c++) {
                for (HeapBlock* b = heap->all_blocks_[k][c]; b; b = b->next()) {
                    b->clear_marks();
                }
            }
        }
        for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) lc->marked = false;
    }
}

void Heap::clear_all_marks_parallel(const ParallelRunner& run) {
    for (Heap* heap : thread_heaps()) {
        const size_t chunks = heap->block_allocator_.chunk_count();
        const ParallelTask task = [&](int id, int n) {
            const size_t from = chunks * static_cast<size_t>(id) / static_cast<size_t>(n);
            const size_t to = chunks * static_cast<size_t>(id + 1) / static_cast<size_t>(n);
            for (size_t ci = from; ci < to; ci++) {
                char* base = heap->block_allocator_.chunk_base(ci);
                const auto& used = heap->block_allocator_.used_bits(ci);
                for (size_t w = 0; w < BlockAllocator::kUsedWords; w++) {
                    uint64_t bits = used[w];
                    while (bits) {
                        const size_t r = w * 64 + static_cast<size_t>(__builtin_ctzll(bits));
                        bits &= bits - 1;
                        if (bits) __builtin_prefetch(base + (w * 64 + static_cast<size_t>(__builtin_ctzll(bits))) * HeapBlock::kBlockSize, 1, 3);
                        reinterpret_cast<HeapBlock*>(base + r * HeapBlock::kBlockSize)->clear_marks();
                    }
                }
            }
        };
        // (a small heap is swept on this thread: waking the helpers costs more than its blocks)
        if (heap->block_count_ >= kParallelSweepMinBlocks) run(task);
        else task(0, 1);
        for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) lc->marked = false;
    }
}

void Heap::for_each_cell(const std::function<void(void*, CellKind, bool)>& fn) {
    for (Heap* heap : thread_heaps()) {
        for (size_t k = 0; k < kNumCellKinds; k++) {
            for (size_t c = 0; c < kLanes; c++) {
                for (HeapBlock* b = heap->all_blocks_[k][c]; b; b = b->next()) {
                    CellKind kind = b->cell_kind();
                    b->for_each_cell([&](void* cell, bool marked) { fn(cell, kind, marked); });
                }
            }
        }
        for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) {
            fn(reinterpret_cast<char*>(lc) + kLargeHeaderSize, lc->kind, lc->marked);
        }
    }
}

void Heap::collect_dead_cells(std::vector<DeadCell>& out, std::vector<HeapBlock*>& pure_blocks, bool minor_only, size_t* freed_now) {
    for (Heap* heap : thread_heaps()) {
        auto sweep_block = [&out, &pure_blocks, freed_now](HeapBlock* b) {
            // A block of pure cells is freed by its bitmaps after the destructors have run: not one of its cells is read.
            // Only what went impure has a destructor to run; every other dead cell is freed with the rest by bitmap.
            // (One with nothing to destroy is freed now: what runs before the destructors asks a cell's mark, which this leaves as it is, and nothing is allocated
            // until the sweep is over.)
            if (freed_now && b->fast_sweepable() && !b->has_impure_cells()) {
                *freed_now += b->free_dead_bits();
                return;
            }
            if (b->fast_sweepable()) {
                pure_blocks.push_back(b);
                if (b->has_impure_cells()) {
                    const CellKind kind = b->cell_kind();
                    b->for_each_dead_impure_cell([&](void* cell) { out.push_back({cell, kind}); });
                }
                return;
            }
            const CellKind kind = b->cell_kind();
            b->for_each_dead_cell([&](void* cell) { out.push_back({cell, kind}); });
        };
        if (minor_only) {
            for (HeapBlock* b : heap->dirty_blocks_) sweep_block(b);
        } else {
            for (size_t k = 0; k < kNumCellKinds; k++) {
                for (size_t c = 0; c < kLanes; c++) {
                    for (HeapBlock* b = heap->all_blocks_[k][c]; b; b = b->next()) sweep_block(b);
                }
            }
        }
        // Large cells are few and are not blocks; both kinds of sweep take
        // the whole list.
        for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) {
            if (!lc->marked) {
                out.push_back({reinterpret_cast<char*>(lc) + kLargeHeaderSize, lc->kind, true});
            }
        }
    }
}

void Heap::collect_dead_cells_parallel(std::vector<DeadCell>& out, std::vector<HeapBlock*>& pure_blocks, size_t& freed_now, const ParallelRunner& run) {
    for (Heap* heap : thread_heaps()) {
        if (!heap->par_sweep_) heap->par_sweep_ = new ParSweep();
        ParSweep& ps = *heap->par_sweep_;
        const size_t chunks = heap->block_allocator_.chunk_count();
        // (one part for each thread a runner can have: the collector's and at most 15 helpers)
        while (ps.parts.size() < 16) ps.parts.push_back(std::make_unique<ParSweep::Part>());
        ps.used = 0;
        const ParallelTask task = [&](int id, int n) {
            if (id == 0) ps.used = n;
            ParSweep::Part& part = *ps.parts[static_cast<size_t>(id)];
            part.reset();
            const size_t from = chunks * static_cast<size_t>(id) / static_cast<size_t>(n);
            const size_t to = chunks * static_cast<size_t>(id + 1) / static_cast<size_t>(n);
            for (size_t ci = from; ci < to; ci++) {
                char* base = heap->block_allocator_.chunk_base(ci);
                const auto& used = heap->block_allocator_.used_bits(ci);
                for (size_t w = 0; w < BlockAllocator::kUsedWords; w++) {
                    uint64_t bits = used[w];
                    while (bits) {
                        const size_t r = w * 64 + static_cast<size_t>(__builtin_ctzll(bits));
                        bits &= bits - 1;
                        // The next block's header is fetched while this one is worked on: the blocks are 16KB apart, so the hardware does not see the pattern.
                        if (bits) __builtin_prefetch(base + (w * 64 + static_cast<size_t>(__builtin_ctzll(bits))) * HeapBlock::kBlockSize, 1, 3);
                        HeapBlock* b = reinterpret_cast<HeapBlock*>(base + r * HeapBlock::kBlockSize);
                        if (!(b->fast_sweepable() && !b->has_impure_cells())) {
                            if (b->fast_sweepable()) {
                                part.pure.push_back(b);
                                if (b->has_impure_cells()) {
                                    const CellKind kind = b->cell_kind();
                                    b->for_each_dead_impure_cell([&](void* cell) { part.dead.push_back({cell, kind}); });
                                }
                            } else {
                                const CellKind kind = b->cell_kind();
                                b->for_each_dead_cell([&](void* cell) { part.dead.push_back({cell, kind}); });
                            }
                            part.deferred.push_back(b);
                            continue;
                        }
                        part.freed += b->free_dead_bits();
                        const size_t k = static_cast<size_t>(b->cell_kind());
                        const size_t lane = size_class_index(b->cell_size()) + (b->pure_origin() ? kNumSizeClasses : 0);
                        const bool active = b == heap->active_block_[k][lane];
                        if (!active && b->is_empty()) { part.empty.push_back(b); continue; }
                        if (!active && !b->is_full()) part.partial[k][lane].push_back(b);
                        part.live += static_cast<size_t>(b->live_count()) * b->cell_size();
                        b->set_accounted_live(b->live_count());
                        ParSweep::Part::Chain& ch = part.chain[k][lane];
                        if (ch.tail) ch.tail->set_next(b);
                        else ch.head = b;
                        ch.tail = b;
                    }
                }
            }
            for (size_t k = 0; k < kNumCellKinds; k++)
                for (size_t c = 0; c < kLanes; c++)
                    if (part.chain[k][c].tail) part.chain[k][c].tail->set_next(nullptr);
        };
        // (a small heap is swept on this thread: waking the helpers costs more than its blocks)
        if (heap->block_count_ >= kParallelSweepMinBlocks) run(task);
        else task(0, 1);
        for (int i = 0; i < ps.used; i++) {
            ParSweep::Part& part = *ps.parts[static_cast<size_t>(i)];
            out.insert(out.end(), part.dead.begin(), part.dead.end());
            pure_blocks.insert(pure_blocks.end(), part.pure.begin(), part.pure.end());
            freed_now += part.freed;
        }
        for (LargeCell* lc = heap->large_cells_; lc; lc = lc->next) {
            if (!lc->marked) out.push_back({reinterpret_cast<char*>(lc) + kLargeHeaderSize, lc->kind, true});
        }
    }
}

size_t Heap::free_pure_dead(const std::vector<HeapBlock*>& pure_blocks) {
    size_t freed = 0;
    for (HeapBlock* b : pure_blocks) freed += b->free_dead_bits();
    return freed;
}

void Heap::reset_dirty_blocks() {
    for (Heap* heap : thread_heaps()) {
        for (HeapBlock* b : heap->dirty_blocks_) b->set_in_dirty_list(false);
        heap->dirty_blocks_.clear();
        // Whatever allocation is currently pointed at will take the next cell
        // handed out, so it starts the new cycle dirty.
        for (size_t k = 0; k < kNumCellKinds; k++) {
            for (size_t c = 0; c < kLanes; c++) {
                if (HeapBlock* b = heap->active_block_[k][c]) heap->note_dirty(b);
            }
        }
    }
}

void Heap::print_block_profile() const {
    static const char* const kKindNames[] = {"Object", "String", "Symbol", "BigInt", "FlatString", "Environment"};
    size_t total_blocks = 0, total_slots = 0, total_live = 0, slack_bytes = 0, live_bytes = 0, free_bytes = 0, empty_blocks = 0, pure_blocks = 0;
    struct Row { size_t blocks = 0, slots = 0, live = 0; };
    Row by_class[kNumSizeClasses];
    for (size_t k = 0; k < kNumCellKinds; k++) {
        Row kind_row;
        for (size_t c = 0; c < kLanes; c++) {
            for (HeapBlock* b = all_blocks_[k][c]; b; b = b->next()) {
                kind_row.blocks++;
                kind_row.slots += b->capacity();
                kind_row.live += b->live_count();
                total_blocks++;
                total_slots += b->capacity();
                total_live += b->live_count();
                live_bytes += static_cast<size_t>(b->live_count()) * b->cell_size();
                free_bytes += static_cast<size_t>(b->capacity() - b->live_count()) * b->cell_size();
                slack_bytes += HeapBlock::kPayloadSize - static_cast<size_t>(b->capacity()) * b->cell_size();
                if (b->is_empty()) empty_blocks++;
                if (b->pure_origin()) pure_blocks++;
                Row& r = by_class[c % kNumSizeClasses];
                r.blocks++; r.slots += b->capacity(); r.live += b->live_count();
            }
        }
        if (kind_row.blocks) std::fprintf(stderr, "[gc-prof] heap kind=%s blocks=%zu (%zu KB) slots=%zu live=%zu fill=%zu%%\n", kKindNames[k], kind_row.blocks, kind_row.blocks * HeapBlock::kBlockSize / 1024,
                                          kind_row.slots, kind_row.live, kind_row.slots ? kind_row.live * 100 / kind_row.slots : 0);
    }
    const size_t header_bytes = total_blocks * HeapBlock::kHeaderSize;
    size_t large_bytes = 0, large_count = 0;
    for (LargeCell* lc = large_cells_; lc; lc = lc->next) { large_count++; large_bytes += lc->size; }
    std::fprintf(stderr, "[gc-prof] heap blocks=%zu (%zu KB) = headers %zu KB + live %zu KB + free slots %zu KB + end-of-block slack %zu KB; empty blocks %zu, pure blocks %zu; large cells %zu (%zu KB)\n",
                 total_blocks, total_blocks * HeapBlock::kBlockSize / 1024, header_bytes / 1024, live_bytes / 1024, free_bytes / 1024, slack_bytes / 1024, empty_blocks, pure_blocks, large_count, large_bytes / 1024);
    for (size_t c = 0; c < kNumSizeClasses; c++) {
        if (by_class[c].blocks * HeapBlock::kBlockSize < 1024 * 1024) continue;
        std::fprintf(stderr, "[gc-prof] heap class=%u blocks=%zu (%zu KB) live=%zu/%zu fill=%zu%%\n", kSizeClasses[c], by_class[c].blocks, by_class[c].blocks * HeapBlock::kBlockSize / 1024, by_class[c].live,
                     by_class[c].slots, by_class[c].slots ? by_class[c].live * 100 / by_class[c].slots : 0);
    }
    (void)total_slots; (void)total_live;
}

Heap::Stats Heap::stats() const {
    Stats s;
    s.chunk_count = block_allocator_.chunk_count();
    s.block_count = block_count_;
    for (size_t k = 0; k < kNumCellKinds; k++) {
        for (size_t c = 0; c < kLanes; c++) {
            for (HeapBlock* b = all_blocks_[k][c]; b; b = b->next()) {
                s.live_cells += b->live_count();
                s.live_bytes += static_cast<size_t>(b->live_count()) * b->cell_size();
                s.live_cells_by_kind[k] += b->live_count();
            }
        }
    }
    for (LargeCell* lc = large_cells_; lc; lc = lc->next) {
        s.large_count++;
        s.large_bytes += lc->size;
        s.live_cells_by_kind[static_cast<size_t>(lc->kind)]++;
    }
    return s;
}

}
