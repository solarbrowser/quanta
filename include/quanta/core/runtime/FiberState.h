/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_FIBERSTATE_H
#define QUANTA_FIBERSTATE_H

#include "quanta/core/runtime/StackFloor.h"
#include "minicoro.h"
#include "quanta/core/runtime/FiberStackPool.h"
#include <vector>

namespace Quanta {

struct FiberState;
class ExecContextScope;
class Engine;

// What a suspended fiber's frames had put on the thread's root lists, taken off them while it is suspended (see
// FiberState::owner_traced) and put back before it runs again.
struct FiberHeldRoots {
    std::vector<const void*> value_vectors;
    std::vector<const void*> value_arrays;
    struct Scopes { Engine* engine; ExecContextScope* head; ExecContextScope* tail; };
    std::vector<Scopes> scopes;
};
void fiber_roots_enter(FiberState& fs, struct FiberRootMark& mark);
void fiber_roots_leave(FiberState& fs, const struct FiberRootMark& mark);
// Before a fiber is destroyed while suspended: what its frames had registered goes with it.
void fiber_roots_forget(FiberState& fs);
struct FiberRootMark {
    size_t value_vectors = 0;
    size_t value_arrays = 0;
    // The top of each engine's scope chain; a thread has one engine as a rule, which is not worth an allocation per resume.
    ExecContextScope* first_scope_top = nullptr;
    std::vector<ExecContextScope*> more_scope_tops;
};

// A fiber's minicoro handle, kept out of the owning GC cell: mco_coro's
// control block + saved-register area would bloat Generator/AsyncGenerator
// cells into a larger size class. Plain-malloc backing store, owned via
// unique_ptr. co->stack_base/stack_size is the fiber's own stack (scanned
// directly by FiberRegistry); the control block/register area pointed to by
// `co` itself is a separate scanned range -- see FiberRegistry::Record.
struct FiberState {
    mco_coro* co = nullptr;
    // Stack pointer this fiber last suspended at; null while it is running.
    // The collector scans [suspend_sp, stack_hi] instead of the whole stack --
    // a fiber's stack is mostly untouched, and everything below where it
    // stopped is dead. Null reads as "unknown", which scans all of it, so a
    // suspend that does not go through quanta_fiber_yield is merely slower.
    const char* suspend_sp = nullptr;
    // Set by FiberRegistry::abandon_realm for a suspended fiber of a realm that was left: it is no longer a root, what its stack registered as roots is gone, and
    // whoever would resume it does nothing instead (its body will never run again).
    bool abandoned_ = false;
    // The fiber belongs to a cell that traces it (a generator): while suspended it is not a root, and its stack and the roots
    // its frames registered are marked only when the cell is. A fiber nothing resumes any more dies with its cell.
    bool owner_traced = false;
    // Whether owner_traced can ever be set: such a fiber's registered roots are taken off the thread's lists at every
    // suspension (one that is a root meanwhile has them marked from here).
    bool weak_capable = false;
    bool holds_roots = false;
    bool unstarted = false;       // made, never run: there is nothing on its stack to scan
    bool held_by_waker = false;   // (an async generator) what will resume it from the await it is at names its cell   // (kept beside the cell, not in it: the cell's size is fixed)
    bool suspended_in_owner() const { return owner_traced && co && (suspend_sp || unstarted); }
    bool abandoned() const { return abandoned_; }
    void abandon() { abandoned_ = true; }
};

// The only two ways to suspend or resume a fiber. Going through mco_yield or
// mco_resume directly leaves suspend_sp stale, which would have the collector
// start above live frames.
inline void quanta_fiber_yield(FiberState* fs) {
    char sp;
    fs->suspend_sp = &sp;
    mco_yield(fs->co);
    fs->suspend_sp = nullptr;
}
inline void quanta_fiber_resume(FiberState* fs) {
    fs->suspend_sp = nullptr;
    fs->unstarted = false;
    // The fiber runs on its own stack, which is a fraction of the thread's.
    // Anything that recurses over there -- a function body reached for the
    // first time gets parsed where it is called -- has to be bounded by that
    // stack, not by the one this call came from.
    StackFloorScope floor(static_cast<const char*>(fs->co->stack_base), fs->co->stack_size);
    if (!fs->weak_capable) {
        mco_resume(fs->co);
        return;
    }
    FiberRootMark mark;
    fiber_roots_enter(*fs, mark);
    mco_resume(fs->co);
    fiber_roots_leave(*fs, mark);
}

// mco_desc alloc_cb/dealloc_cb: routes minicoro's single combined allocation
// (control block + register area + stack) through the existing stack pool
// instead of plain malloc/free.
inline void* fiber_alloc_cb(size_t size, void*) {
    return FiberStackPool::acquire(size);
}
inline void fiber_dealloc_cb(void* ptr, size_t size, void*) {
    FiberStackPool::release(static_cast<char*>(ptr), size);
}

}

#endif
