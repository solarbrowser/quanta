/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

// Its own translation unit because it is the only part of the runtime that
// asks the platform for memory directly, and <windows.h> cannot be let
// anywhere near the parser: it defines IN, CONST, DELETE and VOID as macros,
// and the AST names tokens after several of them. Nothing here includes an
// engine header beyond the pool's own.
#include "quanta/core/runtime/FiberStackPool.h"
#include "quanta/core/gc/Heap.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <algorithm>
#include <cstdlib>

namespace Quanta {

namespace {

// Straight from the OS, not from the C allocator. A fiber's stack is sized
// for the deepest recursion it must survive -- two megabytes -- while the
// work a fiber actually does touches a few kilobytes of it, so all but the
// first page or two is address space that is never read or written. An
// allocator that hands back memory it has already committed makes the engine
// pay for the whole reservation; mapped directly, the pages that are never
// touched never become resident, and what a fiber costs follows what it uses.
// Which allocator the process happens to run on stops being the thing that
// decides that.
char* map_stack(size_t size) {
#ifdef _WIN32
    void* p = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return static_cast<char*>(p);
#else
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<char*>(p);
#endif
}

void unmap_stack(char* p, size_t size) {
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

}

thread_local std::vector<FiberStackPool::Bucket> FiberStackPool::buckets_;

namespace {
constinit thread_local size_t g_mapped = 0;     // stacks mapped since a collection was last asked for
constinit thread_local size_t g_returned = 0;   // stacks given back since then
constinit thread_local size_t g_patience = 0;   // how many to map before asking again when none come back
constinit thread_local size_t g_in_use = 0;     // stacks that are out
constinit thread_local size_t g_survived = 0;   // the fewest that were out since a collection was last asked for
}

char* FiberStackPool::acquire(size_t size) {
    ++g_in_use;
    for (auto& b : buckets_) {
        if (b.size == size && !b.free.empty()) {
            char* p = b.free.back();
            b.free.pop_back();
            return p;
        }
    }
#ifndef _WIN32
    // None to hand out. The stacks of dropped generators come back only when their cells are collected, and a collection
    // for reasons of heap size alone comes thousands of them apart, giving back far more than is kept. So one is asked for
    // here: at once if the last one brought stacks back (the program is dropping them), and otherwise (it is keeping them)
    // after a poolful has been mapped, twice as many each time that brings nothing.
    // And never sooner than the live fibers pay for: every collection walks the stack of each one that is left, so it
    // waits for as many new ones as survived the last.
    ++g_mapped;
    const bool dropping = g_returned >= kMaxPerBucket / 2;   // (a body that ran to its end gives its stack back too: one or two are not that)
    const size_t patience = g_patience ? g_patience : kMaxPerBucket;
    if (g_mapped >= (std::max)(dropping ? size_t(1) : patience, g_survived)) {
        g_patience = dropping ? kMaxPerBucket : std::min<size_t>(patience * 2, 64 * kMaxPerBucket);
        g_mapped = 0;
        g_returned = 0;
        g_survived = g_in_use;   // (and lower as the collection gives stacks back)
        Heap::request_gc();
    }
#endif
    char* p = map_stack(size);
    if (!p) std::abort();  // OOM on a stack map: no sane recovery path
    return p;
}

void FiberStackPool::release(char* p, size_t size) {
    ++g_returned;
    if (g_in_use) --g_in_use;
    g_survived = (std::min)(g_survived, g_in_use);
    for (auto& b : buckets_) {
        if (b.size == size) {
            if (b.free.size() >= kMaxPerBucket) { unmap_stack(p, size); return; }
            b.free.push_back(p);
            return;
        }
    }
    buckets_.push_back({size, {p}});
}

}
