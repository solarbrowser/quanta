/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_GC_HEAP_H
#define QUANTA_GC_HEAP_H

#include "quanta/core/gc/BlockAllocator.h"
#include "quanta/core/gc/CellKind.h"
#include "quanta/core/gc/HeapBlock.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace Quanta {

// One Heap per Engine (each trust domain gets its own heap). Single-writer:
// all allocation happens on the main thread, so the fast path takes no locks.
class Heap {
public:
    static constexpr uint32_t kSizeClasses[] = {
        16, 24, 32, 48, 64, 80, 88, 96, 112, 128, 160, 192, 208, 224, 232, 240, 256,
        320, 384, 448, 512, 640, 768, 1024, 1280, 1536,
        2048, 2560, 3072, 4096
    };
    static constexpr size_t kNumSizeClasses =
        sizeof(kSizeClasses) / sizeof(kSizeClasses[0]);
    static constexpr size_t kMaxTier1Size = 4096;

    struct Stats {
        size_t chunk_count = 0;
        size_t block_count = 0;
        size_t live_cells = 0;
        size_t live_bytes = 0;          // cell_size * live cells
        size_t large_count = 0;
        size_t large_bytes = 0;
        size_t live_cells_by_kind[kNumCellKinds] = {};
    };

    Heap();
    ~Heap();
    // Collector::retire_heap has been run on it: everything in it is dead.
    [[nodiscard]] bool retired() const { return retired_; }
    // A number no other heap of the process has had (from 1), for what has to say which heap it was made in without holding a pointer.
    [[nodiscard]] uint32_t id() const { return id_; }
    // The heap a cell (a cell's base, of a block or a large one) was allocated in.
    static const Heap* heap_of(const void* cell);

    Heap(const Heap&) = delete;
    Heap& operator=(const Heap&) = delete;

    // Active heap of this thread; set by Engine init (HeapScope), read by
    // the cell operator new hooks.
    static Heap* active_or_null() { return active_; }
    // Where this thread's active heap is named, for generated code that compares it.
    static Heap* const* active_addr() { return &active_; }
    // Inline: every cell allocation asks for it. (An engine installs a HeapScope before
    // any cell is created, so it is never null here.)
    static Heap& active() { return *active_; }
    static void  set_active(Heap* heap) { active_ = heap; }
    // Where the optimizing tier's inline allocation of a pure cell of `size` bytes finds what allocate_in_lane reads (this thread's): false when that allocation
    // does not go to a block lane at all (a large cell, or pure cells turned off).
    struct JitAlloc {
        Heap* const* active = nullptr;
        size_t* bytes_since_gc = nullptr;
        const size_t* gc_budget = nullptr;
        size_t* bytes_since_major = nullptr;
        size_t active_block_offset = 0;     // of the lane's active block pointer, in a Heap
        size_t lab_offset = 0;              // of the lane's allocation buffer (Lab), in a Heap
        uint32_t cell_size = 0;             // what the buffer's top moves by for each cell
    };
    // A lane's allocation buffer: a run of free slots of one block, carved out by refill_lab and handed out by moving `top` up to `limit` (V8's linear
    // allocation area). The block learns of the cells taken from it when the buffer is closed (close_lab): every collection closes them all first, and so does
    // anything else that reads a block's allocation state. Empty (all null) when closed, so that the test top + size <= limit fails.
    struct Lab {
        char* top = nullptr;
        char* limit = nullptr;
        char* start = nullptr;
        HeapBlock* block = nullptr;
        uint32_t start_idx = 0, end_idx = 0;   // the run's slots in its block
    };
    static constexpr size_t jit_lab_top_offset() { return offsetof(Lab, top); }
    static constexpr size_t jit_lab_limit_offset() { return offsetof(Lab, limit); }
    // Every buffer of every heap of this thread closed: what a collection does before it looks at a block.
    static void close_all_labs();
    // The buffer open on `block`, if one is, closed.
    void close_lab_of(HeapBlock* block);
    // The cells the buffer open on `block` has handed out made allocated, the buffer left open on the rest of its run.
    void flush_lab_of(HeapBlock* block);
    static bool jit_pure_alloc(size_t size, CellKind kind, JitAlloc& out);
    // The same for code made on another thread than the one it allocates on: `base` holds the allocating thread's words (jit_alloc_base, taken on that thread).
    static void jit_alloc_base(JitAlloc& out);
    static bool jit_pure_alloc(size_t size, CellKind kind, JitAlloc& out, const JitAlloc* base);
    // The same for a cell whose destructor the sweep runs (the lane Heap::allocate hands out of): a function the optimizing tier makes in place.
    static bool jit_impure_alloc(size_t size, CellKind kind, JitAlloc& out, const JitAlloc* base);

    void* allocate(size_t size, CellKind kind,
                   HeapSegment segment = HeapSegment::Core);
    // The same, for a cell whose destruction needs nothing from the sweep (see HeapBlock::set_pure_origin): it is placed in a block of its own kind of cells, which
    // the sweep frees by bitmap. A cell made this way that comes to own something must call note_impure() on itself.
    void* allocate_pure(size_t size, CellKind kind);
    static void note_impure(const void* cell);
    // Whether the sweep about to run keeps this cell: it is marked, or it is not a cell of a heap this thread collects (nothing here can say it is dead).
    static bool survives_sweep(const void* cell);

    // Constructs a T (a DOMObject subclass) in a cell of the active heap.
    // Defined in DOMObject.h, which is what knows what a DOMObject is.
    //
    // A collection never runs inside this call: allocation only requests one,
    // and the request is honoured at the interpreter's next safepoint. So T's
    // constructor can allocate other cells without any of them being swept
    // from under it, and the returned pointer is safe wherever it sits on the
    // stack or in a register -- the conservative scan reads both.
    template <class T, class... A>
    static T* Allocate(A&&... args);

    struct ProbeResult {
        void* cell = nullptr;
        CellKind kind = CellKind::Object;
        bool is_large = false;
    };
    // Conservative word probe across ALL heaps: raw pointer or NaN-boxed
    // Value bits -> live cell base, or nullptr. Interior pointers resolve
    // for block cells; large cells match on their payload range.
    static ProbeResult probe_word(uint64_t word);
    // From the moment a heap is being retired (Collector::retire_heap) a stale word that
    // resolves into it is not a root: its owner is gone, and tracing what it
    // names would follow pointers into contexts that were freed with it. Only
    // the precise roots still reach it. For good, not for that collection alone: the
    // cells stay where they are, and a word left on the stack can name one at any
    // later collection of another heap.
    static void set_retiring(Heap* heap) {
        retiring_ = heap;
        if (heap) { heap->retired_ = true; any_retired_ = true; }
    }
    // True while a heap is being retired: everything in it is dying, so nothing may keep it alive.
    static bool is_retiring() { return retiring_ != nullptr; }

    static bool test_mark(const ProbeResult& p) {
        if (!p.cell) return true;  // non-cell: nothing to mark
        if (p.is_large) return large_cell_marked(p.cell);
        return HeapBlock::from_cell(p.cell)->test_mark(p.cell);
    }
    static bool large_cell_marked(const void* cell);
    static void set_mark(const ProbeResult& p);
    // Exact, known-live cell (from a trace edge, not a guess).
    static ProbeResult exact_cell(const void* p);
    // Marks a cell named by a trace edge, where the pointer is a cell base
    // and the kind is known from the edge itself. Returns the cell when this
    // call is the one that marked it, and nothing when it was already marked
    // or does not belong to this thread. Unlike exact_cell it never resolves
    // an interior pointer or reads the kind back out of the block, neither of
    // which an edge needs.
    static ProbeResult mark_exact(const void* p, CellKind kind);
    // The same two edges for the collector's helper threads: the mark is set atomically (see HeapBlock::mark_if_unmarked_atomic), and large cells are told by an
    // atomic exchange. A helper first takes over the heaps of the thread that is collecting (adopt_heaps).
    static ProbeResult mark_exact_par(const void* p, CellKind kind);
    static ProbeResult mark_string_edge_par(const void* p);
    static void clear_remembered_par(const ProbeResult& p);
    static std::vector<Heap*> heaps_of_this_thread();
    static void adopt_heaps(const std::vector<Heap*>& heaps, Heap* active);
    // mark_exact for an edge that names a string: the result's kind is the cell's own, because
    // a string may be a leaf (CellKind::FlatString, nothing to trace) or a link (String), and
    // the block header, which marking reads anyway, says which.
    static ProbeResult mark_string_edge(const void* p);
    // The same two, inline, for the mark loop that asks them once per edge: a branch on the
    // two rare cases (a large cell exists; the block belongs to another heap) and the block's
    // own bit test otherwise.
    static ProbeResult mark_exact_fast(const void* p, CellKind kind) {
        ProbeResult r;
        if (!p) return r;
        if (__builtin_expect(any_large_cell().load(std::memory_order_relaxed), 0)) return mark_exact(p, kind);
        HeapBlock* block = HeapBlock::from_cell(p);
        const Heap* owner = block->heap();
        if (__builtin_expect(owner != active_or_null() && !owns_heap_on_this_thread(owner), 0)) return r;
        if (!block->mark_if_unmarked(p)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = kind;
        return r;
    }
    static ProbeResult mark_string_edge_fast(const void* p) {
        ProbeResult r;
        if (!p) return r;
        if (__builtin_expect(any_large_cell().load(std::memory_order_relaxed), 0)) return mark_string_edge(p);
        HeapBlock* block = HeapBlock::from_cell(p);
        const Heap* owner = block->heap();
        if (__builtin_expect(owner != active_or_null() && !owns_heap_on_this_thread(owner), 0)) return r;
        if (!block->mark_if_unmarked(p)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = block->cell_kind();
        return r;
    }
    static void clear_remembered_fast(const ProbeResult& p) {
        if (__builtin_expect(p.is_large, 0)) { clear_remembered(p); return; }
        HeapBlock::from_cell(p.cell)->clear_remembered(p.cell);
    }
    // The cell a pointer names, where the pointer is known to be a cell base
    // -- the write barrier's container, not a guessed stack word. Skips the
    // interior-pointer resolution the conservative probe has to do; the kind
    // still comes from the block, since the barrier's callers do not carry it.
    // True once any large cell has ever been allocated. Read on the barrier's
    // hot path, so it is here rather than behind a call.
    static inline std::atomic<bool> any_large_cell_flag_{false};
    static std::atomic<bool>& any_large_cell() { return any_large_cell_flag_; }
    // Slow forms, for the cases the inline ones below hand off: a heap this
    // thread owns but is not running on, and the interior-pointer walk a large
    // cell needs.
    static ProbeResult exact_cell_base_foreign(const void* p);
    static bool owns_heap_on_this_thread(const Heap* heap);

    // The caller's own cell base. Every caller hands its own `this`, so there
    // is nothing to resolve -- which makes this a mask, a compare and two
    // loads, and worth not paying a cross-unit call for. The barrier asks it
    // millions of times a run.
    static ProbeResult exact_cell_base(const void* p) {
        ProbeResult r;
        if (!p) return r;
        if (any_large_cell().load(std::memory_order_relaxed)) return exact_cell_base_foreign(p);
        HeapBlock* block = HeapBlock::from_cell(p);
        const Heap* owner = block->heap();
        if (owner != active_or_null() && !owns_heap_on_this_thread(owner)) return r;
        r.cell = const_cast<void*>(p);
        r.kind = block->cell_kind();
        return r;
    }

    // Write-barrier dedup bit: previous state, set as a side effect.
    static bool test_and_set_remembered(const ProbeResult& p);
    static void clear_remembered(const ProbeResult& p);

    static void clear_all_marks();   // every heap, every block, every large
    // Walks every live cell of every heap: fn(cell, kind, marked).
    static void for_each_cell(const std::function<void(void*, CellKind, bool)>& fn);
    // Sweep's fast path: every dead cell, appended to the caller's vector
    // (see HeapBlock::for_each_dead_cell for the word-level skip). It hands
    // back a list rather than calling per cell because the sweep wants the
    // whole list before it runs a single destructor, and because a callback
    // here is an indirect call per dead cell -- millions of them on a heap
    // that has just filled up.
    struct DeadCell {
        void* cell;
        CellKind kind;
        bool large = false;  // a large cell, not one of a block
    };
    // `minor_only` restricts the walk to blocks that have taken an allocation
    // since the last sweep. A minor collection can only free cells there: with
    // sticky marks every survivor of the previous cycle is still marked, and a
    // cell handed out by the allocator is unmarked, so an untouched block holds
    // nothing for a minor sweep to find. Walking all of them regardless made
    // every minor pass over the whole heap, which on a large live set is most
    // of what the collection costs. A major clears the marks first, so it has
    // to look everywhere.
    // The cells whose destruction has to be run (and freed one by one); the blocks of pure cells are handed over in `pure_blocks` instead, to be freed by
    // free_pure_dead() once the destructors are done.
    // `freed_now`, when given: a pure block with no cell to destroy has its dead cells freed by bitmap here, as it is passed (its header read once), and the count
    // added there; only the blocks with destructors to run first go to `pure_blocks`.
    static void collect_dead_cells(std::vector<DeadCell>& out, std::vector<HeapBlock*>& pure_blocks, bool minor_only, size_t* freed_now = nullptr);
    static size_t free_pure_dead(const std::vector<HeapBlock*>& pure_blocks);
    // The major sweep's collect_dead_cells, spread over the threads `run` gives (run(task) calls task(id, n) on each of n threads, ids 0..n-1, and returns once all
    // are done): each takes a range of chunks and visits their blocks in address order, freeing the dead cells of a pure block with nothing to destroy there and
    // then, while its header is at hand, doing what rebuild_allocation_candidates would do with it. Every other block is left for that function, to see once the
    // destructors have run. What comes out is what collect_dead_cells(out, pure_blocks, false, &freed_now) gives, in another order, and the next
    // rebuild_allocation_candidates finishes the work instead of walking the blocks again. (QUANTA_GC_PAR_SWEEP=0: not used.)
    using ParallelTask = std::function<void(int, int)>;
    using ParallelRunner = std::function<void(const ParallelTask&)>;
    // clear_all_marks, the blocks spread over the threads `run` gives in the same way (the large cells on the calling thread).
    static void clear_all_marks_parallel(const ParallelRunner& run);
    static void collect_dead_cells_parallel(std::vector<DeadCell>& out, std::vector<HeapBlock*>& pure_blocks, size_t& freed_now, const ParallelRunner& run);
    // Empties the dirty list and re-seeds it with the blocks allocation is
    // currently pointed at. Must run before rebuild_allocation_candidates,
    // which is what releases blocks: a released block must not still be on it.
    static void reset_dirty_blocks();

    // Post-sweep: re-queue every block with free slots as an allocation
    // candidate, so reclaimed cells actually get reused. Returns the active
    // heap's live bytes, counted on the way through: the pacing needs that
    // number right after a sweep, and this already touches every block to
    // find it -- asking stats() for it walked the whole heap a second time.
    static size_t rebuild_allocation_candidates();

    // The same after a minor, for the blocks the minor could have changed (the dirty list, which this has to run before reset_dirty_blocks for): a block
    // that has free slots and is not the one allocation is pointed at goes back on its list, and the live bytes are the heap's running total moved by what each
    // of those blocks gained or lost since it was last counted. A minor frees only cells allocated since the last collection, and those are in dirty blocks, so
    // nothing else has anything to add; the walk over every block is left to a major, which is also what returns empty blocks (unlinking one from the chain
    // needs the walk). Costs what the minor touched, not the size of the heap.
    static size_t update_allocation_candidates_after_minor();

    // Full idle-chunk scan (see BlockAllocator::decommit_idle_chunks) --
    // major-collection-only housekeeping, not part of the minor pause budget.
    static void decommit_idle_memory();
    // Embed::SetMemoryMode: the lean way (a young budget from what is live, 8 MB at the least, and freed blocks' pages given back). QUANTA_MEMORY overrides it.
    static void set_lean(bool lean);
    static bool lean();
    // In the lean way, the calling thread's allocator gives its idle pages back (a compile thread whose queue ran dry: what its passes used is otherwise held).
    static void lean_thread_trim();
    // What decommit_idle_memory put off for a moment when nothing is running (the allocators' forced return of every idle page): true if there was any. Call it on the
    // thread of the heap, between frames.
    static bool run_deferred_trim();

    // Allocation-triggered GC request; the interpreter's safepoint consumes it.
    static bool gc_requested() { return gc_requested_; }
    static void request_gc()   { gc_requested_ = true; poll_word_ = 1; }
    static void clear_gc_request() { gc_requested_ = false; refresh_poll(); }
    // Collector::safepoint_armed() as one word of the thread, which a loop's back edge in compiled code compares with zero in place. Every writer of the three
    // things it is made of says so here; a poll that finds it set asks safepoint_armed() itself, and refreshes it.
    static void refresh_poll();
    static const uint32_t* poll_word_addr() { return &poll_word_; }
    // Bytes allocated since the last major finished, and the live set it left
    // behind. A major is due once the heap has grown by a share of what was
    // live: that is the signal that old-generation garbage is piling up, and
    // it does not depend on how many contexts happened to survive.
    static size_t bytes_since_major();
    static void note_bytes_since_major(size_t bytes);
    static void note_major_done(size_t live_bytes);
    static size_t live_after_major() { return live_after_major_; }
    // Charges `bytes` toward gc_requested()'s budget for memory the cell heap
    // doesn't see directly (survivor Contexts). An ordinary charge: a minor
    // reclaims that pool now, so its growth no longer has to buy a major.
    static void note_extra_bytes(size_t bytes);
    // Charges bytes a cell owns OUTSIDE the cell heap -- a string's own
    // characters, which the collector never allocated and so never counted.
    // Not an ordinary charge: those bytes come back only when the cell that
    // owns them is swept, and a minor cannot sweep an old cell. Charging them
    // to the minor cadence therefore only ran more minors, and every extra
    // minor promoted more of a live, growing structure into the old
    // generation -- measured, that RAISED peak RSS. This asks for a major
    // instead, and only once enough of them have piled up to be worth one.
    static void note_offheap_bytes(size_t bytes);

    // Sets the allocation budget from what a collection just cost: the live
    // set it marked and the roots it had to scan, which are budgeted for
    // differently (see the definition).
    static void retune_budget(size_t live_bytes, size_t root_scan_bytes);
    // What the last minor collection marked (the young cells still alive): see the cap it sets on the next budget in Heap.cpp.
    static void note_minor_marked(size_t marked_cells);
    // Explicit-free path for `delete` (unique_ptr interop). Static: the
    // owning heap is recovered from the memory itself, so a cell created in
    // one realm and deleted while another realm's heap is active stays safe.
    static void cell_free(void* p);

    // True when p points into (or at) a live cell of THIS heap.
    bool contains(const void* p) const;
    // Cell base address for p (interior pointers OK), nullptr when not a
    // live cell of this heap -- the conservative root scanner's query.
    void* find_cell(const void* p) const;

    Stats stats() const;
    // QUANTA_GC_PROFILE: what the blocks of the active heap hold, by kind and by size class (blocks, slots, live cells), and what of their bytes the headers, the slack at the end of a block and the
    // free slots take, one line each on stderr. Walks every block.
    void print_block_profile() const;

    struct LargeCell {
        uint64_t   magic;
        Heap*      heap;
        LargeCell* prev;
        LargeCell* next;
        size_t     size;
        CellKind   kind;
        bool       marked;
        bool       remembered;
        // payload follows, 16B aligned
    };
    static constexpr size_t kLargeHeaderSize =
        (sizeof(LargeCell) + HeapBlock::kCellAlign - 1) & ~(HeapBlock::kCellAlign - 1);
    LargeCell* large_cells_head() const { return large_cells_; }

private:
    static constexpr uint64_t kLargeMagic = 0x514C41524745ULL;  // "QLARGE"

    static size_t size_class_index(size_t size);
    HeapBlock* fresh_block(CellKind kind, HeapSegment segment, size_t cls, bool pure);
    void* refill_lab(CellKind kind, HeapSegment segment, size_t cls, size_t lane, bool pure);
    void* lab_step(Lab& l, CellKind kind, size_t cls);
    void close_lab(Lab& l, CellKind kind);
    void close_labs();
    void* allocate_large(size_t size, CellKind kind);
    static void free_large(void* p);

    static constinit thread_local Heap* active_;
    static constinit thread_local Heap* retiring_;
    static constinit thread_local bool any_retired_;
    bool retired_ = false;
    static inline std::atomic<uint32_t> next_id_{1};
    uint32_t id_ = next_id_.fetch_add(1, std::memory_order_relaxed);
    static constinit thread_local bool gc_requested_;
    static constinit thread_local uint32_t poll_word_;
    static constinit thread_local size_t bytes_since_major_;
    static constinit thread_local size_t live_after_major_;
    static constinit thread_local size_t offheap_since_major_;

    BlockAllocator block_allocator_;
    // Current allocation target per (kind, class); full blocks rotate into
    // all_blocks_ chains and come back via partial_blocks_ after a sweep.
    // Two lanes of classes: [0, kNumSizeClasses) for ordinary cells, [kNumSizeClasses, kLanes) for the blocks of pure cells.
    static constexpr size_t kLanes = kNumSizeClasses * 2;
    HeapBlock* active_block_[kNumCellKinds][kLanes] = {};
    Lab labs_[kNumCellKinds][kLanes] = {};
    HeapBlock* all_blocks_[kNumCellKinds][kLanes] = {};
    // See collect_dead_cells: the blocks a minor sweep has any reason to look at.
    std::vector<HeapBlock*> dirty_blocks_;
    void note_dirty(HeapBlock* b) {
        if (b->in_dirty_list()) return;
        b->set_in_dirty_list(true);
        dirty_blocks_.push_back(b);
    }
    std::vector<HeapBlock*> partial_blocks_[kNumCellKinds][kLanes];
    void* allocate_in_lane(size_t size, CellKind kind, HeapSegment segment, bool pure);
    void* allocate_in_lane_slow(size_t size, CellKind kind, HeapSegment segment, bool pure);
    LargeCell* large_cells_ = nullptr;
    size_t block_count_ = 0;
    // The bytes of live cells in the blocks, as of the last time they were counted (rebuild_allocation_candidates counts them all; a minor moves it by the
    // change in the blocks it touched).
    size_t block_live_bytes_ = 0;
    // What collect_dead_cells_parallel leaves for rebuild_allocation_candidates (null when it was not used).
    struct ParSweep;
    ParSweep* par_sweep_ = nullptr;
};

// RAII: makes a heap the thread's active heap for its lifetime.
class HeapScope {
public:
    explicit HeapScope(Heap* heap) : previous_(Heap::active_or_null()) {
        Heap::set_active(heap);
    }
    ~HeapScope() { Heap::set_active(previous_); }

    HeapScope(const HeapScope&) = delete;
    HeapScope& operator=(const HeapScope&) = delete;

private:
    Heap* previous_;
};

}

#endif
