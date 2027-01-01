/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_GC_COLLECTOR_H
#define QUANTA_GC_COLLECTOR_H

#include "quanta/core/gc/Heap.h"
#include "quanta/core/vm/FixedArray.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <vector>

namespace Quanta {

class Context;
class Environment;
class Visitor;
class Value;
class String;

// Per-thread mark(-sweep) collector. Runs only at interpreter safepoints,
// never inside allocation -- a half-constructed cell (vtable not yet
// written) is therefore never traced, only kept alive conservatively.
// A collection spans every heap the calling thread owns: cross-realm edges
// within one thread are ordinary edges, but two threads never scan each
// other's heaps, so no cross-thread coordination is needed.
class Collector {
public:
    // Environment knobs, read once:
    //   QUANTA_GC_STRESS=1   full collection at every safepoint
    //   QUANTA_GC_STRESS=2   minor collection at every safepoint (barrier soak)
    //   QUANTA_GC_VERIFY=1   after marking, check every marked cell's edges
    //   QUANTA_GC_LOG=1      one summary line per collection to stderr
    //   QUANTA_GC_MARK_ONLY=1  skip the sweep (marking soak-test mode)
    //   QUANTA_GC_PROFILE=1  per-phase timing breakdown to stderr (and what the marking helper threads did)
    //   QUANTA_GC_THREADS=n  helper threads that mark with the collecting thread (default: two where the machine has the cores; 0: none)
    //   QUANTA_GC_PAR_ALWAYS=1  use the helpers whenever there are two cells to trace (testing them on small heaps)
    //   QUANTA_NO_PURE=1     sweep every block cell by cell (see HeapBlock::set_pure_origin)

    // The interpreter's per-back-edge hook: collects when requested/stressed.
    //
    // The armed test is inline and the work is not. Out of line, the common
    // "nothing to do" case was still a call, and a call tells the compiler
    // every caller-saved register is clobbered -- which spilled the dispatch
    // loop's hot state to the stack once per loop iteration.
    //
    // Deliberately reads the same variables safepoint_slow() branches on
    // rather than a derived "armed" flag: a second copy of this state would
    // have to be updated at every site that arms or disarms one of them, and
    // an undercount there means a collection that silently never runs.
    static bool safepoint_armed() {
        return Heap::gc_requested() || major_in_progress_ || stress_mode_ != 0;
    }
    static void safepoint() {
        if (safepoint_armed()) {
            safepoint_slow();
        }
    }
    static void safepoint_slow();

    // True between an incremental major cycle's first slice and its last;
    // read directly by safepoint() above and by the barriers in Collector.cpp.
    static constinit thread_local bool major_in_progress_;
    // How many threads have a major cycle open: what the optimizing tier's inline barrier filter reads, since it cannot reach a thread-local flag. More than the
    // running thread's own state (another thread's cycle counts too), so it only sends a store to the full barrier, which asks the thread-local flag again.
    static inline std::atomic<uint32_t> majors_open_{0};
    // Containers a store into needs no barrier for until the next cycle opens or closes: one not marked (a minor trace reaches it from the roots), or one already
    // in the remembered set (the next minor traces it whole). Direct-mapped by address, filled by the optimizing tier's filter and helper, emptied by every cycle;
    // read only while no major cycle is open on any thread. (An entry is a fact about a cell of whichever heap holds it, so the table is shared.)
    static constexpr uint32_t kBarrierSeen = 256;
    static inline uint64_t barrier_seen_[kBarrierSeen] = {};
    static uint64_t* barrier_seen_addr() { return barrier_seen_; }
    static void clear_barrier_seen() { for (auto& e : barrier_seen_) __atomic_store_n(&e, 0, __ATOMIC_RELAXED); }
    static void note_barrier_seen(const void* cell) {
        const uint64_t a = reinterpret_cast<uint64_t>(cell);
        __atomic_store_n(&barrier_seen_[(a >> 4) & (kBarrierSeen - 1)], a, __ATOMIC_RELAXED);
    }

    // Counts the points at which cells may be freed: the start of every minor
    // collection, of every major's sweep, and of a heap's teardown. A cache that
    // keeps a raw pointer to a cell without keeping the cell alive (see the
    // megamorphic property cache in Interpreter.cpp) stamps its entries with this
    // and treats a different value as empty, because an address freed in between can
    // be handed to an unrelated object and match an entry that no longer describes it.
    static uint64_t sweep_generation() { return sweep_generation_; }
    // Asked where compiled code is entered in the middle of a loop, which may then run for long: the stack below is cleared, at
    // most once in 20 microseconds (the clearing takes a quarter of one). The frames the loop's calls make over and over in the same place have slots they never write,
    // and one that held a node of a tree taken apart since kept every node taken out after it (Splay after its set-up: 300 MB live in place of 72).
    static void clean_dead_stack();
    static constinit thread_local uint64_t sweep_generation_;
    // Set by a minor that found nearly everything young still alive (a program building a structure it keeps), cleared by the next major: until then no minor
    // runs, every collection is a major, and the barriers record nothing for a minor (an open major's shading still happens). QUANTA_GC_SKIP_MINORS=0: never set.
    static constinit thread_local bool minors_off_;
    static bool minors_off() { return minors_off_; }

    // QUANTA_GC_STRESS, resolved on the first safepoint_slow(). Starts at -1
    // ("not resolved yet"), which reads as armed, so the inline test above
    // can never skip a stress-mode collection before the value is known and
    // needs no function-local static guard of its own.
    static int stress_mode_;

    // Unconditional full collection: the engine's own teardown paths, which must finish an open major whatever the
    // host is doing. Anything that collects because a script or the host asked to goes through collect_or_defer().
    static void collect();
    // A fork (Embed::PrepareForFork): no collection is left half done and the helper threads are idle; in the child, a pool of helpers of its own.
    static void prepare_for_fork();
    static void after_fork_child();

    // A pause in collecting, for a host that is reading pointers to cells that must not be freed under it (a layout pass
    // over committed objects). Nests: the collector runs again when the outermost end_no_collect() has been reached.
    // Allocation goes on and so does the write barrier; only the freeing waits, and the safepoint, the explicit
    // collections and the incremental slices all stand down. Per thread, which is per Isolate.
    static void begin_no_collect() { ++no_collect_depth_; }
    static void end_no_collect() { if (no_collect_depth_ != 0) --no_collect_depth_; }
    static bool collection_paused() { return no_collect_depth_ != 0; }
    static constinit thread_local uint32_t no_collect_depth_;

    // A full collection now, or -- inside a pause -- at the first safepoint after the pause ends (or when the host
    // calls collect_if_pending()). True when it ran.
    static bool collect_or_defer();
    // Asks for a full collection at the next safepoint without running one here.
    static void request_full_collection();
    static bool full_collection_pending() { return full_pending_; }
    // Runs the full collection that was asked for while collecting was paused, if the pause is over.
    static bool collect_if_pending();
    static constinit thread_local bool full_pending_;

    // A heap whose engine is gone: one full collection that does not let a stale
    // stack word keep the heap's cells alive. What is left in it afterwards is
    // what thread-wide tables root on purpose (well-known symbols, interned
    // strings); everything else is swept, so no later collection can trace a cell
    // that points into the engine's freed contexts. Run after the engine is
    // destroyed.
    static void retire_heap(Heap* heap);

    // Sticky mark-bit minor collection: marks survive from previous cycles,
    // so only unmarked (young) cells are traced and swept; old cells mutated
    // since the last cycle re-enter the trace via the remembered sets.
    static void collect_minor();

    enum class SliceResult { Continuing, CycleComplete };

    // One bounded unit of the shared, cycle-lived MarkVisitor's work: drains
    // fully to quiescence if `budget` is negative, or stops and returns
    // Continuing once `budget` has elapsed. Never interrupts mid-Context/
    // Environment resolution, only between fully-quiesced points.
    static SliceResult mark_step(std::chrono::microseconds budget);

    // True between a major cycle's first slice and its last (quiescence).
    // No minor collection runs while true.
    static bool major_in_progress() { return major_in_progress_; }
    // A container that write_barrier_value would answer with nothing for any value: no major open (nothing to shade) and the cell is young (not marked),
    // which a minor reaches from the roots. Only for a cell base in a block of this thread's heap (an object just made).
    static bool young_container(const void* cell) {
        if (major_in_progress_ || Heap::any_large_cell().load(std::memory_order_relaxed)) return false;
        return !HeapBlock::from_cell(cell)->test_mark(cell);
    }
    // For a weak table that hands a string out during an incremental mark: marks it for that cycle.
    static void shade_string(String* s);
    // A number for the minor collection that is running, different for each, and 0 outside one. Nothing runs script or writes feedback while a minor traces, so
    // what has been traced once in it need not be traced again (a major's slices have the program between them, and get 0).
    static uint32_t atomic_trace_serial() { return atomic_trace_serial_; }
    static constinit thread_local uint32_t atomic_trace_serial_;
    static const std::atomic<uint32_t>* majors_open_addr() { return &majors_open_; }
    // Called at every entry into the collector from outside it (before anything is marked or freed): the optimizing tier waits there for the compiles it has
    // handed to its compile thread, which read the heap (see CompileJob in Opt.inc). Null when nothing needs it.
    static inline void (*quiesce_hook_)() = nullptr;

    // The collector's own major-generation counter (bumped, skipping 0, each
    // time a new major cycle opens). 0 is permanently reserved and never
    // returned, so a consumer using 0 as "never seen" sentinel (e.g.
    // FunctionExecutable::gc_traced_epoch_) always mismatches on a first
    // check. Exposed for exactly that kind of "have I been retraced this
    // major yet" comparison outside Collector.cpp -- see Context's own
    // gc_reached_since_major for the pattern this mirrors.
    static uint8_t current_major_epoch();

    // Records `cell` (base address of a live cell) as mutated. Needed on
    // every post-construction write of a traced field or property slot;
    // no-op for young cells since a minor trace reaches them anyway.
    // A container nothing has marked yet -- the usual case, an object made a moment ago -- needs
    // no record (a minor trace reaches it from the roots, and an open major will trace it after
    // the write), so that is settled here from the block's mark bit; only a marked one pays for
    // the call.
    static void write_barrier(const void* cell) {
        if (__builtin_expect(!cell, 0)) return;
        if (__builtin_expect(!Heap::any_large_cell().load(std::memory_order_relaxed), 1) &&
            (!HeapBlock::from_cell(cell)->any_marked() || !HeapBlock::from_cell(cell)->test_mark(cell))) {
            return;
        }
        write_barrier_slow(cell);
    }
    static void write_barrier_slow(const void* cell);
    // The same barrier, for a caller that knows which value it is storing.
    // Incremental marking needs the new edge not to be missed, and there are
    // two ways to get that: re-trace the container, or shade the target. The
    // first costs every edge the container holds, which for a large array is
    // its whole length -- and an array being filled hits it on every append.
    // The second is one edge. Callers that have the value in hand use this.
    static void write_barrier_value(const void* cell, const Value& value);
    // Same for environments (not cells; flag-deduped per cycle).
    static void write_barrier_env(Environment* env);
    // The barrier for a slot store, where the value decides whether there is
    // an edge at all: only a heap value can be one end of it, so a number or
    // a boolean has nothing for the remembered set to hold. Stated as a
    // whitelist -- a tag not named in it, including any added later, still
    // takes the barrier.
    static void write_barrier_env_for(Environment* env, const Value& value);
    // Frees a popped, unescaped block environment. Deferred, not immediate:
    // the remembered set may still reference it until the cycle's cleanup;
    // a size threshold flushes even on GC-quiet workloads.
    static void release_env(Environment* env);
    // Same, but never takes release_env's own immediate-delete fast path
    // (provably_unreachable()) -- see its definition for why a call sharing
    // its caller's Context needs this specifically: a Function's
    // closure_environment_/closure_context_ can reference an Environment
    // without ever incrementing its inner_count_, which is the one signal
    // that fast path trusts.

    struct CycleStats {
        size_t marked_cells = 0;
        size_t swept_cells = 0;
        size_t verify_violations = 0;
        bool minor = false;
    };
    static const CycleStats& last_cycle();

    // Live JS call frames. Contexts are not cells and only exist as raw
    // pointers on the C++ stack, which the conservative scanner cannot
    // trace through -- every running frame must register itself.
    // Pop by identity, not LIFO: a suspending fiber leaves its frames on the
    // stack while the host keeps pushing, so unwind order is not LIFO.

    // In-flight temporaries: argument lists and similar Value vectors live in
    // malloc'd std::vector storage that the conservative stack scan cannot
    // reach. A vector registered here is traced (its current data pointer is
    // re-read each collection, so reallocation during push_back is safe).
    // The interpreter's side stack of stackless-call registers (see VM::InlineArena): the
    // Values in [base, *top) are exact roots for as long as the range is registered. One range
    // per thread; pass nulls to unregister.
    static void set_value_stack(Value* base, Value* const* top);
    // The environments the stackless frames hold (their slots are malloc'd, so the stack scan cannot see them): called with the visitor at every root scan, so an environment that is a cell stays
    // alive exactly as long as a frame names it. One per thread; null unregisters.
    using FrameEnvScanner = void (*)(Visitor&);
    static void set_frame_env_scanner(FrameEnvScanner fn);
    static void push_value_vector(const std::vector<Value>* vec);
    static void pop_value_vector(const std::vector<Value>* vec);

    // Same idea, for a single Environment* slot that itself moves (block-scope
    // push/pop reassigning it) rather than a container of Values -- the
    // pointer-to-the-slot is what lets each collection re-read its CURRENT
    // target instead of rooting a stale one. Needed only by a call sharing its
    // caller's Context rather than owning a freshly acquired one of its own
    // (see Function.cpp's fast_no_closures path): everywhere else, whatever
    // Environment a call is using hangs off a Context that's already rooted
    // (ExecContextScope, an owning Context's own lexical_environment_/
    // variable_environment_), and env_saves/resolved_envs' own comment is why
    // that has always been enough before now -- "Environment objects are
    // already un-GC-managed, leaked with the Context" assumed a Context was
    // always the thing doing the rooting. A slot whose Context never points
    // at it needs this instead, for exactly as long as it's live.

    // Same idea, for a frozen BytecodeChunk::constants -- used where the
    // chunk itself isn't reachable via any owning GC object graph node at
    // the point it's used (VM::run_script's raw top-level chunk, which
    // isn't wrapped in a Function/FunctionExecutable the way every other
    // chunk is). Unlike push_value_vector's target, a FixedArray never
    // reallocates after BytecodeCompiler freezes it, but it's still
    // re-scanned each collection the same way, for symmetry/simplicity.
    static void push_value_array(const FixedArray<Value>* arr);
    // Forgets the roots registered from inside [lo, hi), the stack of a fiber that was abandoned.
    static void purge_stack_roots(const void* lo, const void* hi);
    // Marks what a suspended fiber of a traced owner holds: its stack, its saved registers and the roots its frames registered.
    static void trace_suspended_fiber(Visitor& v, const struct FiberState& fs);
    static void trace_held_fiber_roots(Visitor& v, const struct FiberState& fs);
    // Sets hit[i] when some word of this thread's stacks (the host stack and its fibers', registers included) lies in [ranges[i].first, ranges[i].second): machine code that has
    // a return address on a stack is still running, and must not be freed.
    static void stack_words_hit(const std::pair<uintptr_t, uintptr_t>* ranges, size_t n, bool* hit);
    static void push_chunk(const class BytecodeChunk* chunk);
    static void pop_chunk(const class BytecodeChunk* chunk);
    static void pop_value_array(const FixedArray<Value>* arr);
};

// RAII: keeps a Value vector reachable for the collector while it is built or
// held on the C++ stack (argument evaluation, etc.).
class ValueVectorRoot {
public:
    explicit ValueVectorRoot(const std::vector<Value>* vec) : vec_(vec) {
        Collector::push_value_vector(vec_);
    }
    ~ValueVectorRoot() { Collector::pop_value_vector(vec_); }
    ValueVectorRoot(const ValueVectorRoot&) = delete;
    ValueVectorRoot& operator=(const ValueVectorRoot&) = delete;

private:
    const std::vector<Value>* vec_;
};

// Roots one Environment pointer for as long as this object lives (see push_environment_root
// for why environments need it at all). The roots are chained through the objects themselves,
// which live in their owners' stack frames: registering one is two stores and dropping it one,
// where the vector this replaced cost a thread-local guard and a bounds check on each side of
// every call that has an environment of its own. Nearly always strictly nested; generator
// fibers can interleave, which unlink_slow handles.
class EnvironmentRoot {
public:
    explicit EnvironmentRoot(Environment* const*) {}
    EnvironmentRoot(const EnvironmentRoot&) = delete;
    EnvironmentRoot& operator=(const EnvironmentRoot&) = delete;
    static void purge(const void*, const void*) {}
};

// A chunk whose inline caches hold real cells -- a prototype, a holder, a
// cached getter -- with nothing else keeping them alive. A compiled function
// reaches its chunk through its executable, so its caches are traced for it;
// the top-level script's chunk belongs to no function, which is why its caches
// were left inert. Rooting it for as long as it runs is what lets them work.
class ChunkFeedbackRoot {
public:
    explicit ChunkFeedbackRoot(const class BytecodeChunk* chunk) : chunk_(chunk) {
        Collector::push_chunk(chunk_);
    }
    ~ChunkFeedbackRoot() { Collector::pop_chunk(chunk_); }
    ChunkFeedbackRoot(const ChunkFeedbackRoot&) = delete;
    ChunkFeedbackRoot& operator=(const ChunkFeedbackRoot&) = delete;

private:
    const class BytecodeChunk* chunk_;
};

// Same as ValueVectorRoot, for a FixedArray<Value> (BytecodeChunk::constants).
class ValueArrayRoot {
public:
    explicit ValueArrayRoot(const FixedArray<Value>* arr) : arr_(arr) {
        Collector::push_value_array(arr_);
    }
    ~ValueArrayRoot() { Collector::pop_value_array(arr_); }
    ValueArrayRoot(const ValueArrayRoot&) = delete;
    ValueArrayRoot& operator=(const ValueArrayRoot&) = delete;

private:
    const FixedArray<Value>* arr_;
};

}

#endif
