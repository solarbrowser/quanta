/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_OBJECT_H
#define QUANTA_OBJECT_H

#include "quanta/core/runtime/AtomTable.h"
#include "quanta/core/runtime/Value.h"
#include "quanta/core/runtime/Shape.h"
#include "quanta/core/runtime/SmallMapPool.h"
#include "quanta/core/vm/Bytecode.h"
#include "quanta/parser/FunctionExecutable.h"
#include <unordered_map>
#include <unordered_set>
#include <span>
#include <vector>
#include <array>
#include <string>
#include <memory>
#include <functional>
#include <chrono>

namespace Quanta {

class Realm;

class PropertyDescriptor;
class HybridDescriptorMap;
class ScriptUnit;
struct RareExtras;
struct InternalSlots;

// Object::butterfly_'s header, in two parts. The core sits immediately below
// the butterfly pointer and is always there; the extras sit below the core and
// only for the objects that need them. Both are at capacity-independent
// offsets, which is the whole reason the header hangs off that end.
// Never accessed as a Value, never GC-traced (plain counters + a raw,
// explicitly-owned RareExtras*: Object::free_butterfly() deletes it,
// Object::realloc_butterfly() transplants it to the new header instead --
// see both for why the distinction matters).
struct ButterflyCore {
    // Bit 31 carries dense_verified, bit 30 says the block is inline, bit 29
    // says the extras below it are present; the shape system caps a slot
    // count at kMaxSlots (128), so the rest of the word is permanently free.
    uint32_t shape_capacity = 0;
    // Also the discriminant for the elements: a block with capacity for none
    // has no element region and no elements_length to keep.
    uint32_t elements_capacity = 0;
};
static_assert(sizeof(ButterflyCore) == sizeof(Value), "core must be one Value-width");

// The rest of what a butterfly used to always carry, present only when
// ButterflyCore's bit 29 says so. Nine objects in ten have no elements, are
// not arrays and never reach for a RareExtras, and each of them was paying
// these sixteen bytes to hold three zeroes and a null.
struct ButterflyExtras {
    uint32_t elements_length = 0;
    // The array's JS length, which is NOT the element count: trailing holes
    // are exactly the indices between elements_length and this. It lives here
    // rather than in a descriptor because a descriptor map costs hundreds of
    // bytes and drops the object into dictionary mode, and every array used to
    // get one at birth just to hold this number.
    uint32_t array_length = 0;
    RareExtras* extras = nullptr;
};
static_assert(sizeof(ButterflyExtras) == 2 * sizeof(Value), "extras must be two Value-widths");

class Context;
class Environment;
class ASTNode;
class Parameter;
class ParamNames;
class Visitor;

class Object {
public:
    enum class ObjectType : uint8_t {
        Ordinary,
        Array,
        Arguments,
        Function,
        String,
        Number,
        Boolean,
        Date,
        RegExp,
        Error,
        Promise,
        Proxy,
        Map,
        Set,
        WeakMap,
        WeakSet,
        WeakRef,
        FinalizationRegistry,
        ArrayBuffer,
        TypedArray,
        DataView,
        Symbol,
        BigInt,
        Custom
    };

    // constinit so every translation unit knows the initializer is a constant:
    // without it a thread_local defined elsewhere is reached through a lazy
    // init wrapper, and the check plus its call land on the call path three
    // times per invocation.
    static constinit thread_local Context* current_context_;

    // Monotonic; bumped by set_prototype() and by property add/remove/
    // attribute-change on a used_as_prototype() object. SetNamed's
    // transition-cache trusts a cached "no [[Set]] blocker on this chain"
    // answer only while this hasn't moved since it was validated.
    static constinit thread_local uint64_t proto_epoch_;
public:
    static uint64_t proto_epoch() { return proto_epoch_; }
private:
    static void bump_proto_epoch() { ++proto_epoch_; if (epoch_moved_hook_) epoch_moved_hook_(); }
public:
    // Called after either epoch moves, when generated code has checks of them that were compiled away (the optimizing tier's patched epoch sites).
    static constinit thread_local void (*epoch_moved_hook_)();
    // Set before the hook runs when a shape's facts turned on (note_shape_facts_slow, note_shape_proto), so that it rechecks the sites on shape facts.
    static constinit thread_local bool shape_facts_moved_;
    // The optimizing tier's constant globals: a read of a slot of the global object (const_watch_) that nothing has changed since the watch began
    // is compiled as the value the slot holds. The watched object carries kUsedAsPrototype, so that every store into one of its slots reaches
    // note_slot_store (the tiers' own stores test that flag); const_epoch_ moves when a slot such a read was compiled from gets another value.
    // A property removed or redefined goes through the descriptor epoch, which the same reads check.
    static uint64_t const_epoch() { return const_epoch_; }
    static const uint64_t* const_epoch_addr() { return &const_epoch_; }
    // Whether slot `idx` of `obj` may be compiled as the value it holds now; when it may, the slot is watched from here on.
    static bool fold_global_slot(Object* obj, uint32_t idx);
    // The same for a slot of any other object (a constructor's static property), which is then treated as a prototype.
    static bool fold_slot(Object* obj, uint32_t idx);
    static void forget_const_watch(const Object* obj);
    // The slots' states (see Object.cpp), kConstSlots bytes made the first time this is asked: a store the optimizing tier makes inline into a slot of the
    // watched object goes to the runtime when its byte has kConstSlowStore.
    static constexpr uint32_t kConstSlots = 1u << 16;
    static constexpr uint8_t kConstSlowStore = 8;
    static constexpr uint8_t kConstFolded = 1;       // (the state's bit for a slot a unit was compiled from, see Object.cpp)
    static uint8_t* const_slot_table();
private:
    static constinit thread_local uint64_t const_epoch_;
    static constinit thread_local Object* const_watch_;
    static constinit thread_local bool const_watch_proto_;      // (the watched object is somebody's prototype as well)
    static void bump_const_epoch() { ++const_epoch_; if (epoch_moved_hook_) epoch_moved_hook_(); }
    // What moves proto_epoch_ for a change to an object flagged kUsedAsPrototype: the watched global carries the flag without being a prototype.
    void note_prototype_changed() const { if (__builtin_expect(this != const_watch_ || const_watch_proto_, 1)) bump_proto_epoch(); }
    void note_slot_store_slow(const Value* slot, const Value& v) const;
    void note_proto_slot_store(const Value* slot) const;
    static void note_const_watch_prototype();

    // Same idea as proto_epoch_ for a different question: has ANY object
    // anywhere gained a NEW descriptors_ entry (getter/setter install,
    // defineProperty, dictionary-mode migration)? get_named/set_named's
    // own-property cache trusts a learned "no descriptor override for this
    // key" answer only while this hasn't moved since it was validated --
    // descriptors_ is per-OBJECT, not per-shape, so two instances sharing a
    // shape can disagree; bumping globally on ANY object's change is always
    // safe (worst case, an unrelated object's change forces one extra real
    // check), just occasionally more conservative than a per-object signal
    // would be.
    static constinit thread_local uint64_t descriptor_epoch_;
public:
    static uint64_t descriptor_epoch() { return descriptor_epoch_; }

    // Same idea as the epochs above but one-way: a "protector" for array
    // spread's fast path. True while nothing has redefined how arrays
    // iterate, which lets a plain Array be bulk-copied instead of driven
    // through the iterator protocol (an iterator object plus a result object
    // and a next() call per element). See Object.cpp for what clears it.
    static bool array_iterator_protector_intact();
    // An Array of the running realm whose iteration is the one it was made with: the protector holds, and its prototype is the realm's
    // Array.prototype (one of a subclass, or of another realm, or given another prototype, may find another @@iterator).
    static bool array_iterates_plainly(const Object* a);
    // Whether closing an iterator that is this array does nothing: true when it is an Array of the running realm whose
    // `return` is nowhere to be found, neither on it nor on the chain an Array Iterator would look it up on.
    static bool array_close_is_noop(const Object* a);
    // Registered once per realm by Iterator's setup so a later write to its
    // %ArrayIteratorPrototype%.next can be recognised as invalidating.
    static void watch_array_iterator_prototype(Object* proto);
    // Whether a string may be iterated by index: the running realm's %StringIteratorPrototype% still has the `next` it was made with and no `return`,
    // its prototype is %IteratorPrototype%, and nothing on that chain has a `return` (so closing the iterator does nothing).
    static bool string_iteration_plain();
    // Registered once per realm by Iterator's setup, after it has installed `next`.
    static void watch_string_iterator_prototype(Object* proto);
    // Same idea for RegExp.prototype's exec and flags: true while neither has
    // been redefined or deleted, which is what lets [Symbol.replace] answer
    // without running exec and building a match object per match. Armed once
    // the two are installed; watch_regexp_prototype also records which object
    // to watch, since only that one's entries matter.
    static bool regexp_proto_protector_intact();
    static Object* watched_regexp_prototype();
    static void watch_regexp_prototype(Object* proto, Object* ctor = nullptr);
    // The method the watched prototype holds under Symbol.match (0), matchAll (1), replace (2), search (3) or split (4) -- valid while the protector holds; null if none.
    static Object* watched_regexp_symbol_method(int which);
    // Same idea for SpeciesConstructor(promise, %Promise%): true while
    // neither Promise.prototype.constructor nor Promise[Symbol.species] has
    // been redefined, which is what lets .then()/.catch()/.finally() skip
    // both property reads (the second an accessor call) for the ordinary,
    // unsubclassed case. Per-instance overrides (a specific promise's own
    // "constructor") are cheap enough to check directly instead -- a shape
    // probe on that one object, not a global watch -- so this only needs to
    // watch the two shared objects. Armed once, after both are installed.
    static bool promise_species_protector_intact();
    static Object* watched_promise_prototype();
    static Object* watched_promise_constructor();
    static void watch_promise_species(Object* promise_ctor, Object* promise_proto);
    static bool array_species_protector_intact();
    static void watch_array_species(Object* array_ctor);
    // Same idea for `instanceof`: true while nothing anywhere has its own
    // Symbol.hasInstance, which is what lets `instanceof` skip resolving and
    // calling Function.prototype[Symbol.hasInstance] and run its algorithm
    // (ordinary_has_instance) directly. Broad like the array-iterator
    // protector rather than target-specific like RegExp/Promise's, since
    // Symbol.hasInstance can be shadowed on any individual function, not just
    // redefined on the one shared prototype.
    static bool has_instance_protector_intact();
    // Whether any thread has ever had its protector above broken (it never goes back): what the optimizing tier's inline `instanceof` reads, a word that is
    // the same for every thread where the protector itself is per thread.
    static const bool* has_instance_broken_anywhere_addr();
    // (The byte after it says whether any thread has ever made a Proxy: set by Proxy's constructor, never cleared.)
    static void note_proxy_made();
    // Every property write asks whether its target is one a protector watches, and
    // answers from a small bit filter of the watched objects' addresses. Rebuilt
    // from the live realms when one is destroyed, so the dead ones' bits do not pile
    // up until everything takes the slow path.
    static void rebuild_protector_filter();

    // Standing up a realm's intrinsics writes @@iterator, @@hasInstance and the
    // watched properties itself, which is exactly what clears the protectors. For
    // the scope's duration those writes are not counted: the thread-wide flags are
    // put back as they were, so a realm made late does not re-arm a flag that an
    // earlier realm's script has already cleared.
    class ProtectorInitScope {
    public:
        ProtectorInitScope();
        ~ProtectorInitScope();
        ProtectorInitScope(const ProtectorInitScope&) = delete;
        ProtectorInitScope& operator=(const ProtectorInitScope&) = delete;
    private:
        bool array_iterator_intact_;
        bool has_instance_intact_;
    };
    // A direct shape-slot write (bypassing set_property's general
    // shape+descriptor sync) must still move this or a cached descriptor-side
    // read (own_desc_value/own_desc_epoch in h_GetNamedRest) can keep
    // answering the pre-write value.
    static void bump_descriptor_epoch() { if (!descriptor_epoch_holds_) { ++descriptor_epoch_; if (epoch_moved_hook_) epoch_moved_hook_(); } }
    // The objects scopes are made of (a global object, a `with` object): the global-variable caches answer from them under the descriptor epoch alone,
    // so a property defined on one moves it whatever else holds. Kept per thread, as the epoch is; one freed is never taken off (a cell later made at
    // its address only moves the epoch more often than it needs to).
    static void note_binding_object(const Object* o);
    static bool is_binding_object(const Object* o);
    // While one of these is alive, defining descriptors does not move the
    // epoch. Only for an object nothing else can have seen yet -- a cache
    // entry can only have gone stale for something it could already reach, and
    // an object still being built is reachable from no cache. An arguments
    // object is defined three descriptors deep on every call that makes one,
    // and each of those used to invalidate every global-variable cache in the
    // program. Nothing that runs script may be inside the scope.
    class DescriptorEpochHold {
    public:
        DescriptorEpochHold() { ++descriptor_epoch_holds_; }
        ~DescriptorEpochHold() { --descriptor_epoch_holds_; }
        DescriptorEpochHold(const DescriptorEpochHold&) = delete;
        DescriptorEpochHold& operator=(const DescriptorEpochHold&) = delete;
    };
private:
    static constinit thread_local uint32_t descriptor_epoch_holds_;

    // [[Prototype]] + 2 status bits (extensibility, "ever used as a
    // prototype"), tagged into the pointer's own low bits. GC heap cells are
    // at least 16-byte aligned (HeapBlock::kCellAlign), so bits 0-3 of any
    // real, non-null Object* are always zero. Transparent proxy for Object*:
    // every existing `proto_->x`, `if (proto_)`, `proto_ == y` call site
    // keeps compiling unchanged; only flag access needs the explicit
    // flag()/set_flag()/clear_flag() API, and assignment (`proto_ = ptr`)
    // preserves the existing flag bits rather than wiping them.
    class TaggedProto {
    public:
        TaggedProto() = default;
        TaggedProto(Object* p) : bits_(reinterpret_cast<uintptr_t>(p)) {}
        Object* get() const { return reinterpret_cast<Object*>(bits_ & ~kMask); }
        operator Object*() const { return get(); }
        Object* operator->() const { return get(); }
        TaggedProto& operator=(Object* p) {
            bits_ = (reinterpret_cast<uintptr_t>(p) & ~kMask) | (bits_ & kMask);
            return *this;
        }
        bool flag(uintptr_t m) const { return (bits_ & m) != 0; }
        void set_flag(uintptr_t m) { bits_ |= m; }
        void clear_flag(uintptr_t m) { bits_ &= ~m; }
        void clear_flags() { bits_ &= ~kMask; }
    private:
        // Objects are at least 16-byte aligned (HeapBlock::kCellAlign), so the
        // low four bits are always free.
        static constexpr uintptr_t kMask = 0xF;
        uintptr_t bits_ = 0;
    };
    TaggedProto proto_;

    // Named (non-index) fast-path properties: shape describes the layout
    // (which keys, in what slot), the positive side of butterfly_ holds
    // this instance's own values at those slots. Every plain object starts
    // at Shape::root() (no properties) and transitions as keys are added.
    // A property that needs non-default attributes, or any delete, moves
    // everything into descriptors_ and sets shape_ to nullptr -- see
    // migrate_to_dictionary_mode.
    //
    // ObjectType is ALSO tagged into shape_'s low 5 bits (Shape is
    // alignas(32), Shape.h) instead of its own header field -- same
    // transparent-proxy trick as TaggedProto above; `shape_->x`, `if
    // (shape_)`, `shape_ = next` all keep compiling unchanged.
    class TaggedShapePtr {
    public:
        TaggedShapePtr() = default;
        TaggedShapePtr(Shape* s) : bits_(reinterpret_cast<uintptr_t>(s)) {}
        Shape* get() const { return reinterpret_cast<Shape*>(bits_ & ~kMask); }
        operator Shape*() const { return get(); }
        Shape* operator->() const { return get(); }
        TaggedShapePtr& operator=(Shape* s) {
            bits_ = (reinterpret_cast<uintptr_t>(s) & ~kMask) | (bits_ & kMask);      // (the type stays, and where the slots are)
            return *this;
        }
        uint64_t raw() const { return bits_; }
        ObjectType type() const { return static_cast<ObjectType>(bits_ & kTypeMask); }
        void set_type(ObjectType t) { bits_ = (bits_ & ~kTypeMask) | static_cast<uintptr_t>(t); }
        void set_apart(bool on) { bits_ = on ? bits_ | kApart : bits_ & ~kApart; }
    private:
        static constexpr uintptr_t kTypeMask = 0x1F;
        // An ordinary object whose named slots are not right behind its header in its own cell (at sizeof(Object) + sizeof(ButterflyCore)): they are in a block
        // of their own, or behind a larger class's fields. Without the bit, code that has compared the word reads a slot from the object's address with
        // nothing more to ask. (Object::note_slots_place keeps it.)
        static constexpr uintptr_t kApart = 0x20;
        static constexpr uintptr_t kMask = kTypeMask | kApart;
        uintptr_t bits_ = 0;
    };
    TaggedShapePtr shape_ = Shape::root();
    // Shape.h hardcodes alignas(32) as a literal (deliberately standalone,
    // no Object.h dependency) -- this keeps the two files' coupling
    // compiler-enforced instead of just commented.
    static_assert(alignof(Shape) >= 128, "TaggedShapePtr needs 6 spare low bits from Shape's alignment, and generated code a seventh that is clear");
    void note_slots_place() {
        shape_.set_apart(get_type() == ObjectType::Ordinary && butterfly_ &&
                         reinterpret_cast<const char*>(butterfly_) != reinterpret_cast<const char*>(this) + sizeof(Object) + sizeof(ButterflyCore));
    }

    // is_extensible()/prevent_extensions()/reopen_extensible()'s bit in proto_.
    static constexpr uintptr_t kNotExtensible = 0x1;

    // Whether this object has ever been given a descriptor map. Asked on the
    // inline cache's own-property path, which is where nearly every property
    // read lands and where the stamp it would rather trust is stale most of
    // the time -- so the answer had better not be three dependent loads
    // (butterfly, its header's extras, that extras' map). Set once and never
    // cleared: ensure_descriptors is the only place a map is created, and
    // nothing takes one away.
    static constexpr uintptr_t kHasDescriptors = 0x8;

    // Single allocation backing both dense array elements and shape-slot
    // values, one pointer instead of two std::vectors' own ptr+size+capacity
    // (the shape-slot count is already available from the shared `shape_`).
    // Layout, low to high address:
    //   [element[cap-1]]...[element[0]] [ButterflyExtras] [ButterflyCore] [shape slot 0]...
    //                                                                       ^ butterfly_
    // `butterfly_[i]` is shape slot i. The core is always at `butterfly_[-1]`;
    // the extras, when the core says they are there, are the two slots below
    // it, and element i is then `butterfly_[-4-i]`. An object with no elements
    // and nothing rare has no extras at all, which is most of them.
    // nullptr until the object needs any of: array elements, shape-mode
    // properties, or RareExtras.
    Value* butterfly_ = nullptr;

    // butterfly_ helpers. Trivial ones inline; growth/free in Object.cpp.
    ButterflyCore* butterfly_core() const {
        return reinterpret_cast<ButterflyCore*>(butterfly_) - 1;
    }
    // Only meaningful once has_butterfly_extras() has said yes.
    ButterflyExtras* butterfly_extras() const {
        return reinterpret_cast<ButterflyExtras*>(butterfly_core()) - 1;
    }
    bool has_butterfly_extras() const {
        return butterfly_ && (butterfly_core()->shape_capacity & kButterflyExtrasBit);
    }
    uint32_t elements_capacity() const { return butterfly_ ? butterfly_core()->elements_capacity : 0; }
    uint32_t elements_length() const { return has_butterfly_extras() ? butterfly_extras()->elements_length : 0; }
    // Caches the whole has_only_dense_elements() answer, not just its length
    // comparison: that check runs on every indexed access and every .length
    // read, and its holes/sparse/descriptor probes each chase
    // butterfly -> header -> RareExtras, which is a cache miss per array once
    // the working set is large.
    // It lives in the butterfly header's spare word, not in Object, which
    // sits on a Heap size class shared by every object type -- the header is
    // already there for any object with elements, at a fixed negative offset.
    // Staleness can only cost speed, never correctness: a cleared flag just
    // re-runs the full check. Every way an array can stop being dense funnels
    // through one function, and each clears it -- bump_array_length,
    // ArraySetLength and resize_elements for the length, ensure_deleted_elements
    // before a hole, ensure_sparse_overflow before a spill, and
    // note_descriptor_key when an index first gets attributes. Clearing on the
    // ensure_ accessors is deliberately early: a clear with no insert behind it
    // costs one re-check, a missed clear answers wrongly.
    static constexpr uint32_t kDenseVerifiedBit = 1u << 31;
    // The butterfly sits in the object's own cell rather than in a block of
    // its own. A shape caps its slot count at kMaxSlots (128), so these two
    // bits of the capacity word are free and cost the object nothing.
    static constexpr uint32_t kInlineButterflyBit = 1u << 30;
    // Says the two Values below the core are there to be read.
    static constexpr uint32_t kButterflyExtrasBit = 1u << 29;
    // An array dense up to elements_length() with only holes after it, up to its length (V8's holey kind for an array being filled front to back:
    // `new Array(n)` and then a[0], a[1], ... in order). The same facts as kDenseVerifiedBit but for the length: no index descriptor, no hole
    // recorded, nothing sparse. Cleared wherever that bit is (invalidate_dense), which is everywhere those facts can stop holding, and set only
    // where they were just checked. Generated code stores into such an array below elements_length() and appends at it while it has room.
    static constexpr uint32_t kDensePrefixBit = 1u << 28;
    static constexpr uint32_t kButterflyFlagBits =
        kDenseVerifiedBit | kInlineButterflyBit | kButterflyExtrasBit | kDensePrefixBit;
    bool dense_verified() const {
        return butterfly_ && (butterfly_core()->shape_capacity & kDenseVerifiedBit);
    }
    void mark_dense_verified() const {
        // (Only with the extras, where the counts are: generated code asks for this bit alone. Nothing takes the extras off again.)
        if (butterfly_ && has_butterfly_extras()) butterfly_core()->shape_capacity |= kDenseVerifiedBit;
    }
    void mark_dense_prefix() const {
        if (butterfly_ && has_butterfly_extras()) butterfly_core()->shape_capacity |= kDensePrefixBit;
    }
    void invalidate_dense() {
        if (butterfly_) butterfly_core()->shape_capacity &= ~(kDenseVerifiedBit | kDensePrefixBit);
    }
    uint32_t shape_capacity() const {
        return butterfly_ ? (butterfly_core()->shape_capacity & ~kButterflyFlagBits) : 0;
    }
    // An array's JS length. Zero without a butterfly, which is right: an array
    // with no elements and no explicit length is empty.
    uint32_t array_length() const { return has_butterfly_extras() ? butterfly_extras()->array_length : 0; }
    Value* shape_slot_ptr(uint32_t i) const { return butterfly_ + i; }
    // An element region only ever exists on a butterfly that also carries the
    // extras (elements_length lives there), so the header above it is always
    // the full three Value-widths and this offset does not vary.
    static constexpr size_t kFullHeaderWidths =
        (sizeof(ButterflyCore) + sizeof(ButterflyExtras)) / sizeof(Value);
    Value* element_ptr(uint32_t i) const { return butterfly_ - kFullHeaderWidths - 1 - i; }
    // Amortized-doubling growth (like std::vector) so at least `needed`
    // shape slots resp. elements exist. New slots are NOT zero-initialized
    // -- callers must fill every newly-visible slot before it's traced or read.
    void ensure_shape_capacity(uint32_t needed);
    void ensure_elements_capacity(uint32_t needed);
    // std::vector<Value>::resize(new_length) equivalent.
    void resize_elements(uint32_t new_length);
    // Common core of both: allocates a new block sized for the given
    // capacities, copies both regions' existing contents across (at their
    // OLD capacities -- the caller has already established the new ones
    // are >=), frees the old block, and repoints butterfly_.
    // `want_extras` forces the extras region on for a caller that is about to
    // need it. It is otherwise implied -- by an element region, or by the block
    // already having one, since nothing ever takes it back off.
    void realloc_butterfly(uint32_t new_elements_capacity, uint32_t new_shape_capacity,
                           bool want_extras = false);
    // The extras region, materialized if this object does not have one yet.
    ButterflyExtras& ensure_butterfly_extras();
    // What SmallMapPool was handed for this butterfly, header included.
    size_t butterfly_block_bytes() const;
    void free_butterfly();
    // Shared tail of free_butterfly()/realloc_butterfly(): returns the block
    // to SmallMapPool without touching the extras' RareExtras* --
    // free_butterfly() deletes it first (real ownership release, object is
    // going away), realloc_butterfly() transplants it to the new header
    // first (still owned, just relocated to a bigger/smaller block).
    void release_butterfly_block();

public:
    // GC cell protocol: every Object (and subclass) lives in the active
    // Heap's block space. `delete` is an explicit free back to the block
    // free-list, which keeps existing unique_ptr ownership correct while
    // release()'d cells wait for the collector.
    static void* operator new(size_t size);
    // The cell is asked for room past the object itself, where its first
    // butterfly goes instead of into a block of its own. Freed by the ordinary
    // single-argument delete: the heap knows the cell's size from its block.
    static void* operator new(size_t size, size_t trailing_bytes);
    static void  operator delete(void* p, size_t trailing_bytes) noexcept;
    // An ordinary object or an array made by the factory: nothing to destroy but a butterfly of its own, which it does not have yet. Its cell goes in a block of such
    // cells (HeapBlock::set_pure_origin), which the sweep frees by bitmap; growing a butterfly of its own, or reaching for a RareExtras, tells the heap (Heap::note_impure).
    struct PureTag {};
    static void* operator new(size_t size, size_t trailing_bytes, PureTag);
    static void* operator new(size_t size, PureTag);
    static void  operator delete(void* p, size_t trailing_bytes, PureTag) noexcept;
    static void  operator delete(void* p, PureTag) noexcept;
    bool butterfly_is_inline() const {
        return butterfly_ && (butterfly_core()->shape_capacity & kInlineButterflyBit);
    }
    // How many trailing bytes a cell needs to carry its own first butterfly.
    // The most named slots a constructor's object is given in its own cell (Function::new_construct_object). Past it the slots were a block of
    // their own, a second allocation of the same size with its own header: TypeScript's syntax nodes (thirteen fields and more) held 42 MB that way.
    static constexpr uint32_t kInlineCtorSlots = 24;
    static constexpr size_t inline_butterfly_bytes(uint32_t slots) {
        return sizeof(ButterflyCore) + static_cast<size_t>(slots) * sizeof(Value);
    }
    // Points butterfly_ at the trailing space the cell was given. `object_bytes`
    // is where that space starts, which is the size of the concrete type.
    void adopt_inline_butterfly(size_t object_bytes, uint32_t slots);
    // The cell is a byte copy of one that had an inline butterfly: only the pointer to it is the new cell's own.
    void adopt_copied_inline_butterfly(size_t object_bytes) {
        butterfly_ = reinterpret_cast<Value*>(reinterpret_cast<char*>(this) + object_bytes + sizeof(ButterflyCore));
        note_slots_place();
    }
    // The same for a byte copy of an array whose first butterfly was the cell's own (adopt_inline_array_butterfly with `capacity`).
    void adopt_copied_inline_array_butterfly(size_t object_bytes, uint32_t capacity) {
        butterfly_ = reinterpret_cast<Value*>(reinterpret_cast<char*>(this) + object_bytes) + capacity + kFullHeaderWidths;
    }
    // The bytes a copy of this object needs to be made from (the object, the core, the slots): 0 when its butterfly is not the cell's own, or is too big for `room` bytes.
    uint32_t shape_capacity_now() const { return shape_capacity(); }
    size_t inline_cell_bytes(size_t room) const {
        if (!butterfly_is_inline()) return 0;
        const size_t n = sizeof(Object) + sizeof(ButterflyCore) + static_cast<size_t>(shape_capacity()) * sizeof(Value);
        return n <= room ? n : 0;
    }
    // An array's first butterfly in the cell: room for `capacity` elements, the
    // extras an element region needs, and no shape slots.
    static constexpr size_t inline_array_bytes(uint32_t capacity) {
        return static_cast<size_t>(capacity) * sizeof(Value) +
               sizeof(ButterflyCore) + sizeof(ButterflyExtras);
    }
    void adopt_inline_array_butterfly(size_t object_bytes, uint32_t capacity, uint32_t shape_slots = 0);

    static void  operator delete(void* p) noexcept;
    static void* operator new[](size_t) = delete;
    static void  operator delete[](void*) = delete;

    Object(ObjectType type = ObjectType::Ordinary);
    // An array that will be handed its storage by adopt_inline_array_butterfly,
    // so the constructor does not allocate the block it would only replace.
    struct StorageAdoptedTag {};
    Object(ObjectType type, StorageAdoptedTag) { set_type(type); }
    explicit Object(Object* prototype, ObjectType type = ObjectType::Ordinary);
    // Non-virtual: Object carries no vtable at all. The GC sweep
    // (Collector.cpp run_sweep(), CellKind::Object case) switches on
    // get_type() and destroys through the correct concrete type instead --
    // Function/TypedArrayBase/CustomObjectBase keep their own small vtables
    // so THEIR subclasses still destruct correctly via ordinary virtual
    // dispatch from that one cast.
    ~Object();

    // Reports every cell reference this object holds to the collector.
    // Non-virtual: switch on get_type() dispatches to Function/TypedArray/
    // Custom (their own small vtables reach further subclasses) or directly
    // to the ~7 leaf classes with extra cell references (Map/Set/WeakMap/
    // WeakSet/WeakRef/FinalizationRegistry/Promise/Proxy/DataView);
    // trace_default() above is the plain-Object body, also the fallback
    // every override chains to instead of calling this (which would
    // re-enter the switch and recurse). Values captured only inside
    // std::function lambdas are invisible here -- such state must also
    // live in a property or traced field (the existing pin-property
    // discipline).
    void trace(Visitor& v);
    // Whether trace() is nothing but trace_default(): true of everything except the types
    // that hold references of their own (functions, typed arrays, hosts, collections,
    // promises, proxies...). The mark loop uses it to take the inlined walk below.
    bool traces_by_default() const {
        switch (get_type()) {
            case ObjectType::Function: case ObjectType::TypedArray: case ObjectType::Custom:
            case ObjectType::Map: case ObjectType::Set: case ObjectType::WeakMap:
            case ObjectType::WeakSet: case ObjectType::WeakRef: case ObjectType::FinalizationRegistry:
            case ObjectType::DataView: case ObjectType::Promise: case ObjectType::Proxy:
                return false;
            default:
                return true;
        }
    }
    // trace_default() for a collector that wants its visits inlined: V supplies edge_object
    // and edge_value, which the mark loop makes plain member functions of a final class
    // instead of virtual calls. Defined in ObjectTrace.h. The rare storage (sparse
    // overflow, private fields, internal slots, descriptors) stays behind trace_extras().
    template <class V> void trace_fast(V& v);
    void trace_extras(Visitor& v);

    // Where this object's traced storage lives, for the collector's mark
    // pipeline to request the cache line ahead of time (Collector.cpp,
    // MarkVisitor::step). Everything trace() walks -- elements, shape slots,
    // the butterfly header -- sits in that block, reached by a load out of
    // this cell, so the miss on it is dependent on the miss on the cell and
    // cannot be hidden by prefetching the cell alone. Returned as an opaque
    // address on purpose: it is a prefetch hint and is never dereferenced
    // through this accessor.
    const void* gc_storage_hint() const { return butterfly_; }

    friend class Function;
    // The baseline JIT (Jit.inc) emits loads of shape_/proto_/butterfly_ directly.
    friend struct JitObjectLayout;
    Object(const Object& other) = delete;
    Object& operator=(const Object& other) = delete;
    // Never actually invoked (every Object lives behind a GC pointer) --
    // deleted rather than defaulted now that butterfly_ is a raw owned
    // pointer a default move would shallow-copy (double-free risk).
    Object(Object&& other) = delete;
    Object& operator=(Object&& other) = delete;

    ObjectType get_type() const { return shape_.type(); }
    void set_type(ObjectType type) { shape_.set_type(type); note_slots_place(); }
    bool is_array() const { return get_type() == ObjectType::Array; }
    // Few enough elements and properties that tracing all of them costs next to nothing (see Collector::write_barrier_value).
    bool holds_few() const;
    bool is_function() const { return get_type() == ObjectType::Function; }
    bool is_primitive_wrapper() const {
        return get_type() == ObjectType::String ||
               get_type() == ObjectType::Number ||
               get_type() == ObjectType::Boolean;
    }

    bool is_array_buffer() const { return get_type() == ObjectType::ArrayBuffer; }
    bool is_typed_array() const { return get_type() == ObjectType::TypedArray; }
    bool is_data_view() const { return get_type() == ObjectType::DataView; }
    // ArrayBuffer and SharedArrayBuffer share ObjectType::ArrayBuffer (no
    // separate tag) -- out-of-line in Object.cpp, which already includes
    // ArrayBuffer.h, so it can check ArrayBuffer::is_shared() directly.
    bool is_shared_array_buffer() const;

    // Only Proxy overrides this (getPrototypeOf trap) -- out-of-line in
    // Object.cpp, which already includes ProxyReflect.h.
    Object* get_prototype() const;
    // Non-virtual: reads the internal [[Prototype]] slot directly, bypassing Proxy's getPrototypeOf trap.
    // For internal bookkeeping (e.g. checking whether a freshly-constructed object already has a prototype) where invoking a user trap would be observably wrong.
    Object* get_prototype_raw() const { return proto_; }
    void set_prototype(Object* prototype);
    // set_prototype for an object that has not been handed to JS yet: no site
    // can have cached a lookup through a chain no one has seen, so this skips
    // the proto_epoch bump. Only call it before the object escapes.
    void initialize_prototype(Object* prototype);
    // The same, for an object that has only just been allocated and has not
    // been handed to anything yet, so the insertion barrier has nothing to do:
    // a cell comes off the allocator unmarked (free_cell and retire_cell both
    // clear the bit, a new block starts zeroed), and only a collection marks
    // one, which runs at an interpreter safepoint and so cannot have run
    // between that allocation and this. Looking the cell up to learn that is
    // most of what installing a prototype costs.
    void initialize_prototype_of_new(Object* prototype) {
        proto_ = prototype;
        if (prototype) prototype->mark_used_as_prototype();
        note_shape_facts();
    }
    bool has_prototype(Object* prototype) const;
    
    // Non-virtual: switch on get_type() dispatches to TypedArray/Proxy/Custom
    // (CustomObjectBase); *_default() below is the plain-Object body, also
    // the fallback every override chains to instead of calling these two
    // (which would re-enter the switch and recurse).
    bool has_property(const std::string& key) const;
    bool has_own_property(const std::string& key) const;
    bool has_private_slot(const std::string& key) const;
    std::string find_private_slot_key(const std::string& prefix) const;
    Value get_private_slot_value(const std::string& key) const;
    // Direct storage pointer for a plain private data field, or nullptr (absent,
    // or descriptor-based: accessors/statics need the full path). Backbone of the
    // VM's private inline cache. The pointer is only used immediately, never
    // stored: adding another private field can move the storage. `hint` is
    // where the caller last found this key and is updated to where it is now.
    Value* private_field_slot(const PrivateKey& key, uint32_t& hint);
    bool get_private_slot_descriptor(const std::string& key, PropertyDescriptor& out) const;
    void set_private_slot_value(const std::string& key, const Value& value);
    void add_private_field(const std::string& key, const Value& value = Value());
    void add_private_field(const PrivateKey& key, const Value& value);
    // Room for `count` private fields, for an instance about to receive that many.
    void reserve_private_fields(uint32_t count);
    // "#x@<brand>" spelled out, and back: what the string-keyed entry points
    // above and the brand machinery still speak. A string that is not of that
    // form (a brand slot, a bare name) is an opaque name with no holder.
    static PrivateKey private_key_from_string(const std::string& spelled);
    static std::string private_key_to_string(const PrivateKey& key);

    // Non-virtual, see has_property()'s comment above for the pattern.
    Value get_property(const std::string& key) const;
    Value get_property(const Value& key) const;
    Value get_own_property(const std::string& key) const;

    bool set_property(const std::string& key, const Value& value, PropertyAttributes attrs = PropertyAttributes::Default);
    bool set_property(const Value& key, const Value& value, PropertyAttributes attrs = PropertyAttributes::Default);
    // Engine bookkeeping parked on an object: writable and configurable like an
    // ordinary property, but never enumerable. for-in and JSON.stringify visit
    // only enumerable own keys, so this is what keeps them out of both without
    // anyone filtering by name -- a filter that also swallowed every user key
    // that happened to start with two underscores.
    bool set_internal_property(const std::string& key, const Value& value) {
        return set_property(key, value,
            static_cast<PropertyAttributes>(PropertyAttributes::Writable |
                                            PropertyAttributes::Configurable));
    }
    // What the spec calls an internal slot: state a builtin keeps on an
    // object, with no key in any shape, no attributes, and no way to reach
    // it from script -- getOwnPropertyNames, Object.keys, defineProperty and
    // delete all behave as if it were not there, and script cannot forge one
    // to impersonate the object a builtin expects. set_internal_property
    // above only takes bookkeeping out of *enumeration*; this takes it off
    // the property table entirely, and is where bookkeeping belongs unless
    // something outside the engine genuinely has to see it.
    void set_internal_slot(const std::string& key, const Value& value);
    Value get_internal_slot(const std::string& key) const;
    bool has_internal_slot(const std::string& key) const;
    void delete_internal_slot(const std::string& key);
    // learned_holder/learned_setter: optional, both null by default. When an
    // inherited accessor's setter is what actually ran (the walk below),
    // written to report which object holds it and which function it is --
    // a caller with a feedback slot (see Interpreter.cpp's set_named) uses
    // this to cache the walk's answer instead of repeating it on every
    // future write. Every other caller (ArrayBuiltin.cpp's push, etc.)
    // passes neither and pays nothing for them.
    bool ordinary_set(const std::string& key, const Value& value,
                       Object** learned_holder = nullptr, Function** learned_setter = nullptr);
    // CreateDataProperty (spec 7.3.5): installs an own, Default-attrs data
    // property WITHOUT consulting the prototype chain -- unlike set_property()
    // (which implements [[Set]] semantics: inherited accessors, Proxy traps,
    // non-writable checks), CreateDataProperty never looks at the prototype
    // chain at all. Caller must already know `key` has no own property on
    // `this` (true by construction right after Op::CreateObject).
    bool create_own_data_property(const std::string& key, const Value& value);
    bool delete_property(const std::string& key);
    void remove_own_property(const std::string& key); // force-remove ignoring configurable
    
    // Only Proxy overrides this -- out-of-line in Object.cpp.
    Value get_element(uint32_t index) const;

    // fp: unchecked array access
    inline Value get_element_unchecked(uint32_t index) const {
        return *element_ptr(index);
    }
    // has_only_dense_elements()'s cached answer and nothing else: no call, no
    // walk. False means "not known", not "not dense" -- a caller that gets it
    // hands the question to the full check.
    bool is_verified_dense_array() const { return get_type() == ObjectType::Array && dense_verified(); }
    // Overwrites an element that is already there with a finite number. The
    // caller has established is_verified_dense_array() and that index is inside
    // element_count(). A number is no cell and holds nothing the collector could
    // lose, so the write needs no barrier -- which is what keeps this a store
    // rather than a call.
    inline void overwrite_dense_number(uint32_t index, const Value& number) {
        *element_ptr(index) = number;
    }

    // Moves `count` elements from index `src` to index `dst` within the dense
    // store, overlapping ranges included. Callers must have established
    // has_only_dense_elements() and that both ranges lie inside
    // element_count(); nothing here checks, which is the whole point -- the
    // keyed form of the same move builds an index string per element and looks
    // it up, and that is what a shift or an unshift actually costs.
    void move_elements(uint32_t dst, uint32_t src, uint32_t count);

    // Copies a run out of another array's dense store, growing this one's to
    // fit. The source must have passed has_only_dense_elements() with the run
    // inside its element_count(); this side is meant to be an array the caller
    // just created, which nothing else can observe yet.
    //
    // One write barrier covers the whole run. That is the point of both of
    // these: set_element pays a barrier, a receiver-type test and a
    // per-index descriptor probe on every single element, and on a bulk copy
    // the first two are loop invariant while the third is exactly what the
    // dense gate already answered.
    void copy_elements_from(const Object& src, uint32_t src_i, uint32_t dst_i, uint32_t count);
    // Same, in reverse order, which is a loop rather than a block move.
    void copy_elements_reversed_from(const Object& src, uint32_t count);

    // True when every index this object claims to have really is in the dense
    // element vector: a genuine Array, no per-index attributes, no holes,
    // nothing spilled to sparse storage, and length matching the storage. Only
    // then may get_element_unchecked stand in for a keyed read -- a hole has to
    // resolve against the prototype, and an index with a descriptor is not
    // where the raw slot says it is.
    // Inline on purpose: this gates every indexed access and every .length
    // read, and out of line in Object.cpp it was a real call from
    // Interpreter.cpp on each one (no LTO). The verified case is two loads and
    // a branch; everything that has to look at holes, sparse storage or the
    // length stays behind the out-of-line half below.
    // (For the runtime helpers of the optimizing tier: see kDensePrefixBit.)
    void note_dense_prefix() const { mark_dense_prefix(); }
    bool is_dense_verified() const { return dense_verified(); }
    bool has_only_dense_elements() const {
        if (get_type() != ObjectType::Array) return false;
        if (dense_verified()) return true;
        return dense_check_slow();
    }

    // True when nothing on this object's prototype chain carries an index
    // property. [[Set]] on an index the receiver does not own consults that
    // chain -- an inherited setter has to run, an inherited non-writable data
    // property has to block -- so a direct element write may only stand in for
    // it while the chain is clear.
    // has_only_dense_elements()'s uncached half; sets the flag when it passes.
    bool dense_check_slow() const;
    // An array that is dense up to elements_length() and whose length runs past
    // it: `new Array(n)` before it is filled in, or a literal still being built.
    // Every index below the storage is a real element and every one above it a
    // hole, which is all a keyed store to the end of the storage needs to know.
    // Not cached: dense_verified() says the length matches the storage.
    bool is_dense_with_trailing_holes() const;

    bool proto_chain_has_no_indices() const;
    // Whether some element is kept by number outside the elements (an index far past the others).
    bool has_sparse_elements() const;
    // Where this thread keeps proto_chain_has_no_indices()'s one-entry memo (the chain's head, the epoch it was asked at, the answer as a byte), for
    // generated code that asks the same question without the call: the optimizing tier's inline Array.prototype.push.
    static void chain_memo_addresses(const void*& head, const void*& epoch, const void*& answer);
    // Whether no object on the chain that starts at `head` (itself included) has an index of its own, a proxy, or an index descriptor: what
    // proto_chain_has_no_indices() answers for an object whose prototype is `head`.
    static bool chain_has_no_indices_from(const Object* head);
private:
    bool walk_proto_chain_for_indices() const;
public:

    bool set_element(uint32_t index, const Value& value);
    bool delete_element(uint32_t index);
    
    std::vector<std::string> get_own_property_keys() const;
    // The same without the integer indices: a host that shows an array's elements on its own and the rest of its keys (a console) does not make a string of
    // each of ten million elements to throw them away.
    std::vector<std::string> get_own_named_property_keys() const;
    std::vector<std::string> get_enumerable_keys() const;
    // Only Function overrides this -- out-of-line in Object.cpp.
    std::vector<std::string> get_internal_property_keys() const;
    std::vector<std::string> get_own_property_keys_unfiltered() const;
    std::vector<uint32_t> get_element_indices() const;

    PropertyDescriptor get_property_descriptor(const std::string& key) const;
    bool set_property_descriptor(const std::string& key, const PropertyDescriptor& desc);
    // CreateDataPropertyOrThrow of an ordinary writable, enumerable, configurable
    // property for the case where that is only an add: an Ordinary, extensible
    // object that has no such key. Returns false, having changed nothing, for
    // anything else, and the caller defines it the general way.
    bool add_default_data_property(const std::string& key, const Value& value);
    // A RegExp's lastIndex is defined {writable} only, which no shape slot can
    // say, so it would take a descriptor map -- most of the memory of an
    // instance -- on every regex a program creates, nearly all of which never
    // have their lastIndex looked at as anything but a number. The instance
    // starts with the shape slot alone, holding the value, and no descriptor.
    // Reads and writes of the value work as they are; what a slot cannot
    // answer is the attributes, so anything that asks for them (a descriptor
    // query or definition, a delete, an own-keys enumeration) first has this
    // write the descriptor out, and from then on the object is exactly what
    // it always was.
    void init_regexp_last_index(const Value& value);
    void materialize_regexp_last_index() const;
    
    // Called by everything that reads or changes attributes, before it does: see
    // init_regexp_last_index.
    void note_attributes_observed(const std::string& key) const {
        if (get_type() == ObjectType::RegExp && key.size() == 9 && key == "lastIndex") {
            materialize_regexp_last_index();
        }
    }
    bool is_extensible() const { return !proto_.flag(kNotExtensible); }
    void prevent_extensions();
    void reopen_extensible();
    void seal();
    void freeze();
    bool is_sealed() const;
    bool is_frozen() const;

    // Set once (never cleared) the first time set_prototype() installs this
    // object as someone's [[Prototype]] -- gates whether this object's own
    // mutations need to bump proto_epoch(), so ordinary objects never pay it.
    static constexpr uintptr_t kUsedAsPrototype = 0x02;
    bool used_as_prototype() const { return proto_.flag(kUsedAsPrototype); }

    // Bumps the epoch on the transition, not just on changes to an object
    // already in a chain: a cache keyed on a prototype POINTER would
    // otherwise never notice a fresh object taking the address a dead
    // prototype used to have, and answering for the dead one.
    // The address question is answered at the other end now: a prototype's cell is one the sweep looks at (note_became_prototype makes it impure), and
    // the sweep moves the epoch when one dies, before its address can be handed out again. Moving it here retired every compiled prototype-chain read on
    // the page at each class's first `new`.
    void mark_used_as_prototype() {
        if (used_as_prototype()) {
            if (__builtin_expect(this == const_watch_ && !const_watch_proto_, 0)) { note_const_watch_prototype(); note_became_prototype(); }
            return;
        }
        proto_.set_flag(kUsedAsPrototype);
        note_became_prototype();
        note_shape_facts();
    }
    void note_became_prototype();
    // Keeps what the object's shape says of every object of it (Shape::facts) true of this one: after the shape, the prototype or a flag changes.
    [[gnu::always_inline]] void note_shape_facts() const {
        const Shape* s = shape_.get();
        if (!s) return;
        const uint8_t f = s->facts();
        const uint8_t need = (proto_.flag(kHasDescriptors) ? Shape::kFactDesc : 0) | (proto_.flag(kUsedAsPrototype) ? Shape::kFactProto : 0);
        if (__builtin_expect((need & ~f) == 0 && ((f & Shape::kFactMixed) || ((f & Shape::kFactHinted) && s->proto_hint() == proto_.get())), 1)) return;
        note_shape_facts_slow();
    }
    void note_shape_facts_slow() const;
    // The same for objects the optimizing tier makes or moves to a shape itself (a transition it compiled), with this prototype and no flags.
    static void note_shape_proto(const Shape* s, const Object* proto);
    // The sweep found a dead object that had been someone's prototype: caches keyed on its address must not answer for whatever takes that address next.
    static void note_prototype_died() { bump_proto_epoch(); }

    // Sticky: set the first time any descriptors_ entry is made under an index
    // key. Without it every element read and write has to build the index's
    // string form just to ask whether such an entry exists -- and it almost
    // never does, while `length` keeps descriptors_ itself non-empty on every
    // array. Only ever set, never cleared except by clear_properties, so a
    // stale true costs one redundant probe rather than a wrong answer.
    static constexpr uintptr_t kHasIndexDescriptor = 0x04;
    bool has_index_descriptor() const { return proto_.flag(kHasIndexDescriptor); }
    void note_descriptor_key(const std::string& key) {
        if (!proto_.flag(kHasIndexDescriptor) && is_array_index(key)) {
            proto_.set_flag(kHasIndexDescriptor);
            invalidate_dense();  // an index's value no longer lives where the vector says
        }
    }
    
    // Only Proxy overrides this -- out-of-line in Object.cpp.
    uint32_t get_length() const;
    void set_length(uint32_t length);
    bool set_array_length_coerced(uint32_t new_length);
    // True when this array's length is the ordinary header-backed one, with no
    // attribute recorded for it by defineProperty. Only then is a direct store
    // what a keyed write would have done: a length made non-writable has to
    // refuse, and the keyed path is what knows to refuse.
    bool has_plain_array_length() const;
    // The store the VM's dense-element check has already cleared the way for.
    // has_only_dense_elements answered for index descriptors, holes, sparse
    // overflow and length == element count; an append was additionally checked
    // for extensibility and for a prototype chain carrying no index, so none of
    // that is asked again here. Returns false without touching anything when
    // the one remaining refusal is possible -- an array whose length carries a
    // recorded attribute -- leaving that case to the general path. An array
    // literal is the one caller whose length is already ahead of its elements;
    // the append leaves that length alone.
    bool store_dense_element(uint32_t index, const Value& value);
    // The elements of an array that has just been made with room for them (ObjectFactory::create_array_with_room, then set_length and reserve_elements of the
    // same count): all `count` of them at once, with the length and the element count moved a single time, where store_dense_element does both for each.
    void fill_new_array(const Value* values, uint32_t count);
    // For a builtin that makes many arrays of one kind (a match result): the bytes of this array, new and filled, whose cell holds `capacity` elements
    // and its shape slots, copied to `out` with every value in them cleared; 0 (nothing written) when the cell is laid out otherwise or more than `room`.
    size_t save_array_image(uint64_t* out, size_t room, uint32_t capacity) const;
    // A new array as a copy of such an image (its shape, prototype, length and room); its values are then set with fill_copied_array.
    static Object* copy_array_image(const uint64_t* image, size_t bytes, uint32_t capacity);
    // Sets the `count` elements and the first `nslots` shape slots of an array copy_array_image just made.
    void fill_copied_array(const Value* values, uint32_t count, const Value* slots, uint32_t nslots);
    // The in-place half of a splice of a dense array (has_only_dense_elements, so its length is its element count) whose length carries no attribute: `del`
    // elements from `start` are replaced with the `ins` items, the tail moved once, and the array stays known dense. The caller has checked, for growth,
    // that the array may grow (extensible, no index on its prototype chain). Returns false, having touched nothing, when the array is not such an array.
    bool splice_dense(uint32_t start, uint32_t del, const Value* items, uint32_t ins);
    // Room for `count` elements without giving any of them a value, for a
    // caller about to append that many one at a time.
    void reserve_elements(uint32_t count) { ensure_elements_capacity(count); }
    // For a caller that is about to fill every one of `count` indices with a
    // real value right away (Object.keys/values/entries' own result array,
    // for instance): reserves and zero-initializes elements_ up front, so
    // the fill loop's own set_element calls each land inside existing
    // capacity instead of growing by exactly one index at a time -- which,
    // unlike create_array(count)'s own length (a header field only, with no
    // backing capacity behind it), is what set_element actually checks.
    void reserve_dense_elements(uint32_t count) { resize_elements(count); }
    void push(const Value& value);
    Value pop();
    void unshift(const Value& value);
    Value shift();
    
    std::unique_ptr<Object> map(Function* callback, Context& ctx, const Value& thisArg = Value());
    std::unique_ptr<Object> filter(Function* callback, Context& ctx, const Value& thisArg = Value());
    void forEach(Function* callback, Context& ctx, const Value& thisArg = Value());
    Value reduce(Function* callback, const Value& initial_value, Context& ctx);
    Value reduceRight(Function* callback, const Value& initial_value, Context& ctx);
    std::unique_ptr<Object> flat(uint32_t depth = 1);
    std::unique_ptr<Object> flatMap(Function* callback, Context& ctx, const Value& thisArg = Value());
    Object* copyWithin(int32_t target, int32_t start, int32_t end = -1);
    Value findLast(Function* callback, Context& ctx, const Value& thisArg = Value());
    Value findLastIndex(Function* callback, Context& ctx, const Value& thisArg = Value());
    std::unique_ptr<Object> toSpliced(uint32_t start, uint32_t deleteCount, const std::vector<Value>& items);
    Object* fill(const Value& value, int32_t start = 0, int32_t end = -1);
    std::unique_ptr<Object> toSorted(Function* compareFn, Context& ctx);
    std::unique_ptr<Object> with_method(uint32_t index, const Value& value);
    Value at(int32_t index);
    std::unique_ptr<Object> toReversed();

    Value groupBy(Function* callback, Context& ctx);
    
    // ToPrimitive. The exception from an abrupt conversion lands on the context
    // passed in; the argument-less form uses whichever context is current,
    // which is not always the one a native function was handed.
    Value to_primitive(Context& ctx, const std::string& hint = "") const;
    // OrdinaryToPrimitive: valueOf/toString in the hint's order, WITHOUT
    // consulting @@toPrimitive. A @@toPrimitive method that wants the ordinary
    // behaviour -- Date's does -- calls this, since going through to_primitive
    // would call it back.
    Value ordinary_to_primitive(Context& ctx, const std::string& hint) const;
    Value to_primitive(const std::string& hint = "") const;
    // NOT ToString. This imitates the answer -- it joins arrays, formats errors
    // as "name: message" -- without running the object's own toString, and it
    // never throws. It exists for diagnostics, where running JS is not an
    // option. Everything else wants Value::to_string, which asks the object.
    std::string describe() const;
    double to_number() const;
    bool to_boolean() const;
    
    size_t element_count() const { return elements_length(); }
    // True when an index below the element count is recorded as absent (deleted, or skipped by a write past the end).
    bool element_is_hole(uint32_t index) const { auto* holes = deleted_elements(); return holes && !holes->empty() && holes->count(index) > 0; }
    bool has_element_holes() const { auto* holes = deleted_elements(); return holes && !holes->empty(); }

    // VM inline-cache fast path. A shape match alone doesn't prove "plain
    // data slot, no override" -- defineProperty can attach non-default
    // attributes to an existing shape-mode key without changing the shape.
    // Callers must also check has_descriptor_override(key) before trusting
    // the slot value.
    Shape* get_shape() const { return shape_.get(); }
    // The shape pointer together with the object-type bits, as stored: one compare of this
    // against a cached word checks shape and type at once (FeedbackBody::Entry).
    uint64_t raw_shape_word() const { return shape_.raw(); }
    // A store into a slot this object already has, over the value in it. A prototype's method is a constant to the
    // optimizing tier (held_method), which is guarded by proto_epoch() alone: a different value over a function there moves it.
    // Every path that writes a known slot past set_property calls this first; anything else is the same as before.
    [[gnu::always_inline]] void note_slot_store(const Value* slot, const Value& v) const {
        if (__builtin_expect(proto_.flag(kUsedAsPrototype), 0)) note_slot_store_slow(slot, v);
    }
    // Whether a for-in reaching this object would report anything of its own.
    // A prototype that would not contributes nothing to the objects below it,
    // and answering that cheaply is what lets an ordinary for-in skip the
    // chain entirely -- see ForInStatement::collect_keys.
    bool any_own_enumerable() const;
    // Own enumerable keys of a plain object in insertion order, or false when
    // this object is not one of the shapes this can answer for.
    bool for_in_own_keys_fast(std::vector<std::string>& out) const;
    bool for_in_dictionary_keys_fast(const RareExtras& extras, std::vector<std::string>& out) const;
    // Whether `k` is one of the names the property table carries but no
    // enumeration may surface: an internal "[[...]]" slot, a private field or
    // brand, or a symbol key.
    static bool is_hidden_key(const std::string& k);
    // The same minus the symbol case, for the enumerations that do carry
    // symbol keys through -- object spread and rest destructuring.
    static bool is_internal_key(const std::string& k);
    // The two flags the engine keeps as ordinary properties on its own objects (an Error, an ArrayBuffer): hidden from key lists by
    // exact name, so a script's own `_isMounted` is a property like any other.
    static bool is_marker_key(const std::string& k) { return k == "_isError" || k == "_isArrayBuffer"; }
    // The same walk for_in_own_keys_fast does, handing each own enumerable
    // key to `fn` as the interned string the shape already holds plus the
    // slot it lives in, so a caller wanting the values too does not go back
    // through a name lookup. False (with `fn` never called) when this object
    // needs the general path. Sound because a shape-resident property carries
    // the default attributes -- enumerable among them -- unless a descriptor
    // overrides it, and a descriptor means extras, which this rejects.
    template <typename Fn>
    bool for_each_own_enumerable_fast(Fn&& fn, bool include_symbols = false) const {
        if (get_type() != ObjectType::Ordinary) return false;
        if (elements_length() > 0) return false;
        if (peek_extras()) return false;
        Shape* sh = get_shape();
        if (!sh) return true;
        sh->for_each_property([&](const Shape::PropertyInfo& p) {
            if (!p.enumerable || (include_symbols ? is_internal_key(*p.key) : is_hidden_key(*p.key))) return;
            fn(*p.key, p.slot_index, p.is_accessor);
        });
        return true;
    }
    // The shape a for-in key list may be remembered under, or null when this
    // object's own key order is not the shape's alone -- the same three
    // conditions for_in_own_keys_fast answers by. Every object sharing a
    // shape enumerates the same names in the same order, so one remembered
    // list serves all of them, and a property added or deleted moves the
    // object to another shape (or to dictionary mode) rather than editing
    // this one. Says nothing about the prototype chain: a caller that
    // enumerates inherited names has to establish that separately.
    Shape* for_in_cache_shape() const {
        if (get_type() != ObjectType::Ordinary) return nullptr;
        if (elements_length() > 0) return nullptr;
        if (peek_extras()) return nullptr;
        return get_shape();
    }
    // The slot a cached (shape, index) names, with no capacity test: a receiver whose shape
    // matched the one the index was found on has that slot, the same fact Object::trace_fast
    // relies on to walk the butterfly without checks.
    Value* shape_slot_for_cached_index(uint32_t index) const { return butterfly_ + index; }
    const Value* get_shape_slot_unchecked(uint32_t index) const {
        return index < shape_capacity() ? shape_slot_ptr(index) : nullptr;
    }
    Value* get_shape_slot_unchecked(uint32_t index) {
        return index < shape_capacity() ? shape_slot_ptr(index) : nullptr;
    }
    // Out-of-line: descriptors_'s value type (PropertyDescriptor) is only
    // forward-declared this early in the header.
    bool has_descriptor_override(const std::string& key) const;
    // Whether ANY key on this object could have an override. False is the
    // strong answer the inline cache wants: no map, so no override, for any
    // key, right now -- a per-object fact, unlike the global epoch, which only
    // records that no object had one at the moment an entry was learned.
    bool has_any_descriptor_override() const { return proto_.flag(kHasDescriptors); }
    // One shape probe for "is `key` a plain own data property of this ordinary
    // object, readable straight from its slot?". Answers false for anything
    // that needs the general path -- an accessor, a descriptor override, a
    // non-ordinary object -- so a false is never a claim that the key is
    // absent, only that this shortcut cannot serve it.
    bool try_read_own_data_slot(const std::string& key, Value& out) const;
    // The same for a function: an own data property kept in its shape (a constructor's static method, `String.fromCharCode`), never one a function
    // answers itself (prototype, name, length).
    bool try_read_function_own_data_slot(const std::string& key, Value& out) const;
    // For an ordinary object and a plain name (not an index, not a private one): 1 with the value when `key` is an own data property,
    // 0 when it has no own property of that name at all. -1 for anything else (an accessor, an object of another kind): the general lookup's.
    int read_plain_own(const std::string& key, Value& out) const;
    // try_read_own_data_slot's slot index, for a caller that wants to cache it.
    // `writable`, when asked for, says whether a plain data write through the
    // slot is allowed: false for a property defined non-writable.
    const PropertyDescriptor* cacheable_dictionary_data(const std::string& key, bool* writable = nullptr) const;
    // An accessor of a dictionary-mode ordinary object (a window's document) whose descriptor node stays where it is until the key is erased,
    // which moves descriptor_epoch: what LdaLookup's KGetter form reads through. Null for anything else.
    const PropertyDescriptor* cacheable_dictionary_getter(const std::string& key) const;
    bool cacheable_data_slot(const std::string& key, uint32_t& slot_index,
                             bool* writable = nullptr) const;
    // Single descriptors_ lookup shared by get_named's cacheable-gate and
    // accessor branch -- calling has_descriptor_override() then
    // get_property_descriptor() back to back re-scans the same map for the
    // same key with no mutation in between.
    PropertyDescriptor* find_descriptor_override(const std::string& key) const;
    // The version of this object's descriptor map (0: it has none), which moves whenever a key is added to it.
    uint64_t descriptor_map_version() const;
    // A new plain data property on a dictionary-mode ordinary object that nothing on its (ordinary) prototype chain names: added
    // the way an assignment would add it, with one lookup per object. False, with nothing done, for anything else.
    bool try_add_dictionary_data(const std::string& key, const Value& value);
    // The value a property keeps in a shape slot, or null. For a reader that took
    // a descriptor straight from the map: when the property has a slot the slot's
    // value is the current one, and the descriptor's copy may be behind.
    const Value* find_slot_value(const std::string& key) const { return find_shape_slot(key); }
    // Called by a cache that is about to hold a copy of this key's descriptor
    // value. Marks the descriptor so later writes to the property move the
    // descriptor epoch, and refreshes its copy from the slot first (the store
    // paths that write only the slot leave it behind). Moves the epoch itself
    // when it marks, so that a store cache made while the descriptor was
    // unmarked, which skips that bump, is dropped.
    // False when the property is one that moves (see PropertyDescriptor::value_volatile): no cache is to hold a copy of it.
    bool note_descriptor_value_cached(const std::string& key);

    // SetNamed's transition-cache fast path: adds `key` using an
    // already-resolved destination shape, skipping both Shape::transition(key)'s
    // hash lookup and the prototype-chain walk. Caller guarantees every
    // precondition store_in_overflow's "new property" branch would have
    // checked (Ordinary, extensible, no descriptor override, shape lacks key).
    // Inline because the store handlers call it for every property a constructor
    // or a literal adds, and the work is a shape swap and one slot write; the
    // butterfly only grows (out of line) when the slot is not already there.
    // The same without any call: false (and nothing touched) when the butterfly has no room.
    [[gnu::always_inline]] bool add_shape_property_in_place(const Value& value, Shape* to_shape) {
        const uint32_t new_count = to_shape->slot_count();
        if (new_count > shape_capacity()) return false;
        shape_ = to_shape;
        *shape_slot_ptr(new_count - 1) = value;
        note_shape_facts();
        if (used_as_prototype()) note_prototype_changed();
        return true;
    }
    // A fresh object that takes a literal's final shape before any of its values exist (Op::CreateObjectT).
    // Its `n` slots are made valid now, since the shape says they are there and a collection may trace them
    // before the literal has stored them; a block reserved for them is not initialized by the reserve.
    void adopt_literal_shape(Shape* s, uint32_t n) {
        shape_ = s;
        note_shape_facts();
        for (uint32_t i = 0; i < n; i++) *shape_slot_ptr(i) = Value();
    }
    [[gnu::always_inline]] void add_shape_property_cached(std::string_view, const Value& value, Shape* to_shape) {      // (the key only names the call: a literal makes no string)
        shape_ = to_shape;
        note_shape_facts();
        const uint32_t new_count = to_shape->slot_count();
        if (new_count > shape_capacity()) ensure_shape_capacity(new_count);
        *shape_slot_ptr(new_count - 1) = value;
        // This object may itself be used as another chain's prototype.
        if (used_as_prototype()) note_prototype_changed();
    }

    // Accessor sibling of add_shape_property_cached: `to_shape` must come
    // from Shape::transition_accessor(key), reserving two consecutive
    // shape_slots_ entries (getter, then setter -- either may be Value(),
    // an absent half). Never touches descriptors_ at all -- this is the
    // whole point (see get_property_descriptor's shape-accessor-slot
    // branch for the read side). Caller guarantees key has no existing own
    // property and this object is Ordinary/extensible.
    void add_accessor_shape_property_cached(const std::string& key, const Value& getter,
                                             const Value& setter, Shape* to_shape);

protected:
    // Plain-Object bodies of the switch-dispatched methods above -- every
    // override (TypedArrayBase, Proxy, Function, CustomObjectBase's own
    // Custom-family defaults, ModuleNamespaceObject/DeferredNamespaceObject)
    // chains to these instead of the public switch-dispatched names, or it
    // would recurse straight back into its own case.
    bool has_property_default(const std::string& key) const;
    bool has_own_property_default(const std::string& key) const;
    Value get_property_default(const std::string& key) const;
    bool set_property_default(const std::string& key, const Value& value, PropertyAttributes attrs = PropertyAttributes::Default);
    bool delete_property_default(const std::string& key);
    std::vector<std::string> get_own_property_keys_default(bool with_indices = true) const;
    std::vector<std::string> get_enumerable_keys_default() const;
    PropertyDescriptor get_property_descriptor_default(const std::string& key) const;
    bool set_property_descriptor_default(const std::string& key, const PropertyDescriptor& desc);
    // Base trace body (prototype + element/shape-slot/overflow/descriptor
    // storage); every override chains to this instead of trace() (which would
    // re-enter the switch and recurse).
    void trace_default(Visitor& v);

    void ensure_element_capacity(uint32_t capacity);
    void compact_elements();

public:
    // A property of an object that was just made and has none of this name: nothing to validate against, no cache that could hold it.
    void define_fresh_property(const std::string& key, const PropertyDescriptor& desc);
    // All the properties of `from` (made with define_fresh_property, a few of them) on an object that was just made, in one go. The value of the
    // `at`th is then this object's own to set.
    void copy_fresh_properties(const Object& from);
    void set_fresh_value(size_t at, const Value& value);
    // The elements of an array that was just made and holds none yet: written straight into its dense store, with one barrier
    // for the run, instead of a set_element per value (which tests the receiver, probes a descriptor and bumps the length each time).
    void fill_fresh_elements(const Value* values, uint32_t count);
    // No descriptor and no named key on record: what a fresh array still is after fill_fresh_elements.
    bool has_own_descriptors_or_order() const;
private:
    bool store_in_overflow(const std::string& key, const Value& value);

    // Shape-mode fast-path helpers (named, non-index keys only -- see
    // shape_/shape_slots_). Every one is a no-op/miss once shape_ is
    // nullptr (object already migrated to dictionary mode).
    Value* find_shape_slot(const std::string& key);
    const Value* find_shape_slot(const std::string& key) const;
    // Adds or updates `key`. False means a NEW key would exceed the shape's
    // transition cap -- caller must migrate_to_dictionary_mode() and store
    // it there instead.
    bool set_shape_slot(const std::string& key, const Value& value);
    bool has_shape_slot(const std::string& key) const;
    // Moves every shape-mode property into descriptors_ (default attributes,
    // unless the key already has a descriptor entry -- then only the data
    // value is synced, so real attributes and accessors survive) and clears
    // shape_/shape_slots_. One-way: an object that migrates never re-enters
    // shape mode. Triggered by delete or a shape-cap miss.
    void migrate_to_dictionary_mode();
    // ArraySetLength side-effect helper: bumps the stored "length" value in
    // place (shape slot or, post-migration, descriptors_) iff candidate is larger.
    void bump_array_length(double candidate);

public:
    void clear_properties();
    // Pre-sizes shape-mode slot storage when the property count is known at
    // creation (object literals, class field lists) so the first N adds
    // don't reallocate. Capacity only -- the shape chain itself still grows
    // one transition per property.
    void reserve_property_slots(size_t count);

    // Public because callers outside Object need to know, ahead of a write,
    // whether a key would take the element-storage path (create_own_data_
    // property, set_property, set_element all route an array-index-shaped
    // key there) -- notably a spread/rest target, which is never an Array
    // and so needs to route such a key around that storage instead (see
    // rest_create_own_data_property/spread_create_own_data_property).
    bool is_array_index(const std::string& key, uint32_t* index = nullptr) const;

private:

    static thread_local std::unordered_map<std::string, std::string> interned_keys_;
    static const std::string& intern_key(const std::string& key);

    PropertyDescriptor create_data_descriptor(const Value& value, PropertyAttributes attrs) const;

    // Would growing the dense elements_ region to cover `index` (from the
    // current `old_size`) allocate something wildly out of proportion to
    // what's actually being stored? Either the absolute index is huge, or --
    // the more common trap -- this ONE write would create a huge gap of
    // holes relative to what's already there (e.g. writing index 999999 on
    // an otherwise-empty object: one assignment, megabytes of dense storage
    // for a single value). Both are the same waste/DoS vector; callers fall
    // back to store_in_overflow (sparse_overflow_) instead of resizing.
    static bool sparse_growth_too_costly(uint32_t index, uint32_t old_size);

    // RareExtras lives in the butterfly's extras (ButterflyExtras::extras)
    // instead of its own Object field -- peek_extras() mirrors the old bare
    // `if (extras_)` check (nullptr if no butterfly, or a butterfly with no
    // RareExtras yet); ensure_extras() allocates a header-only butterfly
    // first if needed, then the RareExtras itself on first use.
    RareExtras* peek_extras() const { return has_butterfly_extras() ? butterfly_extras()->extras : nullptr; }
    RareExtras& ensure_extras();

    // RareExtras accessors: "peek" forms return nullptr without allocating
    // (mirrors the old field's bare `if (sparse_overflow_)` check); "ensure"
    // forms allocate (and the specific sub-member) on first use, matching
    // the old `if (!sparse_overflow_) sparse_overflow_ =
    // std::make_unique<...>();` pattern.
    std::unordered_map<uint32_t, Value>* sparse_overflow() const;     // keyed by array index
    std::unordered_map<uint32_t, Value>& ensure_sparse_overflow();
    std::unordered_set<uint32_t>* deleted_elements() const;
    std::unordered_set<uint32_t>& ensure_deleted_elements();
    HybridDescriptorMap* descriptors() const;
    HybridDescriptorMap& ensure_descriptors();
    InternalSlots* internals() const;
    InternalSlots& ensure_internals();
    // Enumeration order for extras-resident (sparse/dictionary-mode)
    // properties only -- shape-resident property order comes from
    // Shape::properties_in_order() instead, see get_own_property_keys.
    void push_extra_property_order(const std::string& key);
    void erase_extra_property_order(const std::string& key);
    // Shared by get_own_property_keys/get_own_property_keys_unfiltered:
    // merges shape-resident and extras-resident property order by logical-
    // clock snapshot, since a plain concatenation can misorder the two.
    // Named (non-index) keys only; numeric/element keys are handled
    // separately by both callers.
    void collect_named_keys_in_order(std::vector<std::string>& out) const;
};

// Common base for every ObjectType::Custom-tagged class (Generator,
// AsyncGenerator, AsyncIterator, Iterator + its 4 subclasses,
// ModuleNamespaceObject, DeferredNamespaceObject) -- ObjectType::Custom alone
// can't tell these apart (ModuleNamespaceObject isn't even Iterator-derived),
// so the GC sweep destroys every Custom-tagged cell through THIS class's
// virtual destructor instead: one static_cast + virtual call here correctly
// reaches whichever concrete type it actually is, without Object itself
// needing a vtable. Existing dynamic_cast<Generator*> etc. call sites are
// unaffected (Generator is still, transitively, a CustomObjectBase).
class CustomObjectBase : public Object {
public:
    // Distinguishes the concrete type sharing ObjectType::Custom, without a
    // vtable: trace()/destructor/the 9 property-access methods all switch
    // on this instead of virtual dispatch (a vtable here would misalign the
    // Object subobject, same reasoning as Object.h's own note on why Object
    // itself carries no vtable). ModuleNamespace/DeferredNamespace are
    // otherwise .cpp-local classes (ModuleLoader.cpp/language.cpp) --
    // moved into ModuleLoader.h so this switch (defined in Object.cpp) can
    // name them directly.
    enum class CustomKind : uint8_t {
        Generator, AsyncGenerator, AsyncIterator,
        ArrayIterator, StringIterator, MapIterator, SetIterator,
        ModuleNamespace, DeferredNamespace, ImportBinding,
        // What holds a suspended async function (AsyncHold).
        AsyncHold,
        // An embedder-defined native object (DOMObject): the concrete type is
        // open-ended, so trace/destroy dispatch through a per-type table
        // instead of one more case here per class.
        Host
    };

private:
    CustomKind custom_kind_ = CustomKind::Generator;
protected:
    void set_custom_kind(CustomKind kind) { custom_kind_ = kind; }
public:
    CustomKind get_custom_kind() const { return custom_kind_; }

    using Object::Object;
    // Non-virtual: the GC sweep (Collector.cpp) reads get_custom_kind() and
    // destructs through the correct concrete type itself, same pattern as
    // Object's own destructor dispatch.
    ~CustomObjectBase() = default;

    // Non-virtual: switches on get_custom_kind() to reach Generator/
    // AsyncGenerator/ArrayIterator/MapIterator/SetIterator's own extra cell
    // references (AsyncIterator/StringIterator/ModuleNamespace/
    // DeferredNamespace hold none and use trace_default() as-is).
    void trace(Visitor& v);

    // Property-access hooks for this subtree specifically -- Object's own
    // switch dispatches ObjectType::Custom here, then this switches again
    // on get_custom_kind(). Only ModuleNamespaceObject/DeferredNamespaceObject
    // actually override any of these nine (Generator/AsyncGenerator/
    // AsyncIterator/Iterator's own subclasses don't need to) -- every other
    // kind falls through to the plain-Object *_default() body.
    bool has_property(const std::string& key) const;
    bool has_own_property(const std::string& key) const;
    Value get_property(const std::string& key) const;
    bool set_property(const std::string& key, const Value& value, PropertyAttributes attrs = PropertyAttributes::Default);
    bool delete_property(const std::string& key);
    std::vector<std::string> get_own_property_keys() const;
    std::vector<std::string> get_enumerable_keys() const;
    PropertyDescriptor get_property_descriptor(const std::string& key) const;
    bool set_property_descriptor(const std::string& key, const PropertyDescriptor& desc);
};

/**
 * Property descriptor for defineProperty operations
 */
class PropertyDescriptor {
    friend struct JitObjectLayout;      // the optimizing tier reads a dictionary global's value directly
public:
    enum Type : uint8_t {
        Data,
        Accessor,
        Generic
    };

private:
    Type type_;
    PropertyAttributes attributes_;
    bool has_value_ : 1;
    bool has_getter_ : 1;
    bool has_setter_ : 1;
    bool has_writable_ : 1;
    bool has_enumerable_ : 1;
    bool has_configurable_ : 1;
    // Set once an inline cache has copied this descriptor's value. A property
    // with a shape slot keeps its value there and the descriptor only a copy,
    // so a write to it needs to move the descriptor epoch only if some cache
    // is holding the copy -- see Object::note_descriptor_value_cached.
    mutable bool value_cached_ : 1 = false;
    // A value that was written after a cache copied it is one no cache is to copy again: it moves, and each write to a cached one has to retire every cache of the page
    // (the fields of a big object that a script keeps assigning, as a graphics engine's state is).
    mutable bool value_volatile_ : 1 = false;
    // A value, or a getter and a setter: nothing stored holds both (a data property has no accessors and the other way
    // round), so they share the storage and a descriptor is 24 bytes and not 40 (a descriptor sits in every entry of an
    // object's descriptor map, and a page has a hundred thousand of those maps). The has_* bits say which one is live;
    // a descriptor built from a JS object with both `value` and `get` is refused before anything reads it.
    union {
        Value value_;
        struct { Object* getter_; Object* setter_; };
    };

public:
    bool value_cached() const { return value_cached_; }
    void mark_value_cached() const { value_cached_ = true; }
    bool value_volatile() const { return value_volatile_; }
    // The write that found a copy held: the caches are retired by the epoch, and nothing is to hold a copy of this value again.
    void retire_value_cached() const { value_cached_ = false; value_volatile_ = true; }
    PropertyDescriptor();
    explicit PropertyDescriptor(const Value& value, PropertyAttributes attrs = PropertyAttributes::Default);
    PropertyDescriptor(Object* getter, Object* setter, PropertyAttributes attrs = PropertyAttributes::Default);

    Type get_type() const { return type_; }
    bool is_data_descriptor() const { return type_ == Data; }
    bool is_accessor_descriptor() const { return type_ == Accessor; }
    bool is_generic_descriptor() const { return type_ == Generic; }

    const Value& get_value() const { return has_value_ ? value_ : undefined_value(); }
    static const Value& undefined_value() { static const Value u; return u; }
    void set_value(const Value& value);
    
    Object* get_getter() const { return has_getter_ || has_setter_ ? getter_ : nullptr; }
    void set_getter(Object* getter);
    
    Object* get_setter() const { return has_getter_ || has_setter_ ? setter_ : nullptr; }
    void set_setter(Object* setter);

    PropertyAttributes get_attributes() const { return attributes_; }
    bool is_writable() const { return attributes_ & PropertyAttributes::Writable; }
    bool is_enumerable() const { return attributes_ & PropertyAttributes::Enumerable; }
    bool is_configurable() const { return attributes_ & PropertyAttributes::Configurable; }
    
    void set_writable(bool writable);
    void set_enumerable(bool enumerable);
    void set_configurable(bool configurable);

    bool has_value() const { return has_value_; }
    bool has_getter() const { return has_getter_; }
    bool has_setter() const { return has_setter_; }
    bool has_writable() const { return has_writable_; }
    bool has_enumerable() const { return has_enumerable_; }
    bool has_configurable() const { return has_configurable_; }

    bool is_complete() const;
    void complete_with_defaults();
    PropertyDescriptor merge_with(const PropertyDescriptor& other) const;

    std::string to_string() const;
};

// Replaces Object::descriptors_'s old unordered_map<string, PropertyDescriptor>.
// Most objects that ever need this store 1-2 entries (a single accessor from
// an object-literal getter, or a non-default-attribute override) -- paying
// for a real hashtable (bucket-array malloc + per-node allocs + hashing the
// same key on every op) for that common case dominated a real profile
// (tests/benchmark/object_literals.js). kInlineCapacity entries are stored
// inline (linear-scanned, no allocation beyond the map object itself);
// exceeding that spills ALL entries into a heap unordered_map (this is also
// where migrate_to_dictionary_mode() lands -- a real dictionary-mode object
// can hold many entries, so the spilled path must stay hashtable-fast).
//
// Weaker guarantee than unordered_map: erase() may relocate OTHER, unerased
// inline entries (compaction), and operator[]'s spillover relocates every
// inline entry into the new heap map. No PropertyDescriptor*/& obtained from
// this class may be held across another call into it, or across any call
// that could run arbitrary JS (Function::call) -- Object.cpp's callers were
// specifically audited for this (see the capture-before-call/re-find-after
// pattern in get_property_descriptor/set_property_descriptor).
class HybridDescriptorMap {
public:
    static constexpr size_t kInlineCapacity = 4;

    // Pooled: fixed sizeof (no virtuals, no variable-length tail), never
    // GC-managed (always reached via Object::descriptors_'s unique_ptr on
    // the plain C++ heap) -- a single, permanent SmallMapPool size class.
    static void* operator new(std::size_t sz) { return SmallMapPool::take(sz); }
    static void operator delete(void* p, std::size_t sz) noexcept { SmallMapPool::give(sz, p); }

    // Pooled allocator (SmallMapPool): every consumer of overflow_ (find/
    // find_if/Object::trace's GC loop) either returns a fresh copy or uses
    // the pointer within the same call, never caches it across calls, so
    // swapping the allocator carries none of the pointer-caching risk
    // Environment::slots_ had to be checked for.
    using OverflowMap = std::unordered_map<String*, PropertyDescriptor, AtomHash, AtomEqual,
                                            SmallMapAllocator<std::pair<String* const, PropertyDescriptor>>>;

    // A summary of the keys present, one bit each. Two thirds of the lookups
    // this map is asked to do are for a key it does not hold, and answering
    // those took a full string hash and a probe; the summary answers them
    // from the length and the two end bytes. It can only ever say "maybe" --
    // a key that is present always has its bit set -- so a hit still does the
    // real lookup and a miss is exact.
    // Only for a map that has not spilled over its inline entries.
    void copy_inline(const HybridDescriptorMap& from) {
        for (uint8_t i = 0; i < from.inline_count_; i++) inline_[i] = from.inline_[i];
        inline_count_ = from.inline_count_;
        for (int i = 0; i < 2; i++) key_bits_[i] = from.key_bits_[i];
        version_ = ++s_version_tick;
    }
    PropertyDescriptor& inline_at(size_t i) { return inline_[i].desc; }
    // Two bits of 128 from the length and three of the bytes (the ends and the middle): a map of a prototype or a global, with dozens of keys, had all
    // 64 bits of a one-bit summary set, and every miss on it hashed the whole key.
    static uint32_t key_mix(const std::string& key) {
        const size_t n = key.size();
        if (n == 0) return 0;
        const uint32_t a = static_cast<unsigned char>(key[0]), b = static_cast<unsigned char>(key[n - 1]), m = static_cast<unsigned char>(key[n >> 1]);
        uint32_t h = static_cast<uint32_t>(n) * 0x9E3779B1u ^ a * 0x85EBCA77u ^ b * 0xC2B2AE3Du ^ m * 0x27D4EB2Fu;
        h ^= h >> 15;
        h *= 0x2C1B3C6Du;
        h ^= h >> 12;
        return h;
    }
    bool may_hold(const std::string& key) const {
        const uint32_t h = key_mix(key), b1 = h & 127u, b2 = (h >> 8) & 127u;
        return (key_bits_[b1 >> 6] >> (b1 & 63u) & 1u) && (key_bits_[b2 >> 6] >> (b2 & 63u) & 1u);
    }
    void note_key(const std::string& key) {
        const uint32_t h = key_mix(key), b1 = h & 127u, b2 = (h >> 8) & 127u;
        key_bits_[b1 >> 6] |= 1ull << (b1 & 63u);
        key_bits_[b2 >> 6] |= 1ull << (b2 & 63u);
    }

    PropertyDescriptor* find(const std::string& key) {
        if (!may_hold(key)) return nullptr;
        for (size_t i = 0; i < inline_count_; i++) {
            if (inline_[i].key->str() == key) return &inline_[i].desc;
        }
        if (overflow_) {
            auto it = overflow_->find(std::string_view(key));
            if (it != overflow_->end()) return &it->second;
        }
        return nullptr;
    }
    const PropertyDescriptor* find(const std::string& key) const {
        return const_cast<HybridDescriptorMap*>(this)->find(key);
    }
    bool count(const std::string& key) const { return find(key) != nullptr; }
    // Whether inserting a new key leaves every present entry where it is: true unless the insert is the one that spills the
    // inline entries into the overflow map (an overflow node never moves, and an inline insert appends).
    bool insert_keeps_addresses() const { return overflow_ || inline_count_ < kInlineCapacity; }

    // Asked once per prototype per for-in, where the answer for every
    // built-in prototype is "no" -- so it must not allocate or build keys.
    bool any_enumerable() const {
        for (size_t i = 0; i < inline_count_; i++) {
            if (inline_[i].desc.is_enumerable()) return true;
        }
        if (overflow_) {
            for (const auto& kv : *overflow_) if (kv.second.is_enumerable()) return true;
        }
        return false;
    }

    PropertyDescriptor& operator[](const std::string& key) {
        if (PropertyDescriptor* existing = find(key)) return *existing;
        note_key(key);
        version_ = ++s_version_tick;
        if (!overflow_ && inline_count_ < kInlineCapacity) {
            inline_[inline_count_].key = AtomTable::intern(key);
            return inline_[inline_count_++].desc;
        }
        if (!overflow_) {
            // Spillover: move every inline entry into a fresh heap map, then
            // fall through to insert the new key there too.
            overflow_ = std::make_unique<OverflowMap>();
            for (size_t i = 0; i < inline_count_; i++) {
                (*overflow_)[inline_[i].key] = inline_[i].desc;
            }
            inline_count_ = 0;
        }
        return (*overflow_)[AtomTable::intern(key)];
    }

    // erase leaves the bit set. The summary is allowed to claim a key that is
    // gone -- that only costs a lookup which then fails -- but never to deny
    // one that is present.
    bool erase(const std::string& key) {
        for (size_t i = 0; i < inline_count_; i++) {
            if (inline_[i].key->str() == key) {
                // Swap-with-last to compact -- relocates the last entry's
                // address if it isn't the one being erased.
                inline_[i] = std::move(inline_[inline_count_ - 1]);
                inline_count_--;
                return true;
            }
        }
        if (overflow_) {
            auto it = overflow_->find(std::string_view(key));
            if (it != overflow_->end()) {
                overflow_->erase(it);
                return true;
            }
        }
        return false;
    }

    // Early-exits when pred returns true, writing the matching key to
    // *out_key. For scans that only need the first match (e.g. a prefix
    // search walked once per object up a prototype chain), avoiding a full
    // scan matters -- unlike GC tracing, which always visits every entry.
    bool find_if(const std::function<bool(const std::string&, const PropertyDescriptor&)>& pred,
                 std::string* out_key) const {
        for (size_t i = 0; i < inline_count_; i++) {
            if (pred(inline_[i].key->str(), inline_[i].desc)) {
                if (out_key) *out_key = inline_[i].key->str();
                return true;
            }
        }
        if (overflow_) {
            for (const auto& kv : *overflow_) {
                if (pred(kv.first->str(), kv.second)) {
                    if (out_key) *out_key = kv.first->str();
                    return true;
                }
            }
        }
        return false;
    }

    void clear() {
        inline_count_ = 0;
        overflow_.reset();
        version_ = ++s_version_tick;
    }
    // Moves (to a value no map of the thread has had) whenever a key is added: what a site learned about the keys this map lacks holds while it stands.
    uint32_t version() const { return version_; }

    // Plain accessors for Object::trace's GC-hot loop -- a direct span +
    // overflow-map walk, no lambda/callback indirection in that path.
    size_t inline_size() const { return inline_count_; }
    const std::string& inline_key(size_t i) const { return inline_[i].key->str(); }
    String* inline_atom(size_t i) const { return inline_[i].key; }
    const PropertyDescriptor& inline_value(size_t i) const { return inline_[i].desc; }
    const OverflowMap* overflow() const { return overflow_.get(); }
    // Only an overflow node has an address that survives other keys coming and
    // going; an inline entry is relocated by a neighbour's erase.
    const PropertyDescriptor* find_stable(const std::string& key) const {
        if (!overflow_) return nullptr;
        auto it = overflow_->find(std::string_view(key));
        return it == overflow_->end() ? nullptr : &it->second;
    }

private:
    // A key is an atom: one cell however many maps have it, traced by the object that owns this map (Object::trace_extras, after the barrier
    // ensure_descriptors makes). find()/erase() take a plain text, which need not be an atom, and compare by content.
    struct Entry {
        String* key = nullptr;
        PropertyDescriptor desc;
    };
    std::array<Entry, kInlineCapacity> inline_;
    uint8_t inline_count_ = 0;
    uint32_t version_ = ++s_version_tick;      // (in the padding after the count)
    static inline thread_local uint32_t s_version_tick = 0;
    std::unique_ptr<OverflowMap> overflow_;
    uint64_t key_bits_[2] = {};
};
static_assert(sizeof(PropertyDescriptor) == 24, "a property descriptor is 24 bytes");
static_assert(sizeof(HybridDescriptorMap) == 160, "an object's descriptor map is 160 bytes (the 160 size class)");

// Internal engine slots parked on an object outside the property table (see
// Object::set_internal_slot): Date's own [[DateValue]], a class's private-
// field brand check, an arrow's __arrow_new_target__/__in_cfi__/
// __contains_eval__ markers. An object that ever reaches for one almost
// always carries just one or two for its whole life, so a couple of inline
// (key, value) pairs -- string-compared, not hashed -- answer every read a
// Date getter makes without ever touching a map; overflow exists only for
// whatever rarer case needs more than that.
struct InternalSlots {
    static constexpr int kInline = 2;
    struct Entry { std::string key; Value value; };
    Entry slots[kInline];
    int count = 0;
    std::unique_ptr<std::unordered_map<std::string, Value>> overflow;

    Value* find(const std::string& key) {
        for (int i = 0; i < count; i++) {
            if (slots[i].key == key) return &slots[i].value;
        }
        if (overflow) {
            auto it = overflow->find(key);
            if (it != overflow->end()) return &it->second;
        }
        return nullptr;
    }
    void set(const std::string& key, const Value& value) {
        if (Value* v = find(key)) { *v = value; return; }
        if (count < kInline) {
            slots[count].key = key;
            slots[count].value = value;
            count++;
            return;
        }
        if (!overflow) overflow = std::make_unique<std::unordered_map<std::string, Value>>();
        (*overflow)[key] = value;
    }
    bool count_key(const std::string& key) { return find(key) != nullptr; }
    void erase(const std::string& key) {
        for (int i = 0; i < count; i++) {
            if (slots[i].key == key) {
                slots[i] = std::move(slots[count - 1]);
                count--;
                return;
            }
        }
        if (overflow) overflow->erase(key);
    }
};

// Everything an object needs only rarely: sparse array-index overflow,
// deleted-element tombstones, non-default-attribute/accessor descriptors,
// and the enumeration order of whichever of those a given object actually
// has (shape-resident properties order via Shape::properties_in_order()
// instead). Bundled behind one ButterflyExtras::extras pointer (see
// Object::peek_extras/ensure_extras) instead of four separate fields.
// One private field of an object. Kept apart from the property tables: a private
// name is not a property, no reflective operation may see it, and an instance
// that has some should not look "sparse" to everything that asks.
struct PrivateEntry {
    PrivateKey key;
    Value value;
};

struct RareExtras {
    std::unique_ptr<std::unordered_map<uint32_t, Value>> sparse_overflow;
    std::vector<PrivateEntry> private_fields;
    std::unique_ptr<std::unordered_set<uint32_t>> deleted_elements;
    std::unique_ptr<HybridDescriptorMap> descriptors;
    // (key, logical-insertion-clock) for extras-resident properties.
    // defineProperty can add one of these while the object is still
    // shape-mode for everything else, so plain concatenation would get
    // chronological order wrong; the clock (shape_->slot_count() at
    // insertion time, or next_order_snapshot once fully dictionary-mode)
    // lets get_own_property_keys interleave the two correctly.
    std::vector<std::pair<String*, uint32_t>> extra_property_order;     // atoms, traced with the object
    uint32_t next_order_snapshot = 0;
    // Engine bookkeeping a builtin parked on this object -- see
    // Object::set_internal_slot. Deliberately outside the property table
    // (and outside extra_property_order), so no reflective surface can
    // reach it and no enumeration has to skip it.
    std::unique_ptr<InternalSlots> internals;
};

// Defined here rather than in the .cpp because the inline caches ask them on
// nearly every property access, and reaching a two-line body through a call
// costs more than the body. RareExtras has to be complete first, which is why
// they sit below it instead of in the class.
inline Value* Object::private_field_slot(const PrivateKey& key, uint32_t& hint) {
    RareExtras* e = peek_extras();
    if (!e) return nullptr;
    auto& fields = e->private_fields;
    if (hint < fields.size() && fields[hint].key == key) return &fields[hint].value;
    for (uint32_t i = 0; i < fields.size(); i++) {
        if (fields[i].key == key) { hint = i; return &fields[i].value; }
    }
    return nullptr;
}

inline bool Object::holds_few() const {
    constexpr uint32_t kFew = 64;
    if (is_array()) return elements_length() <= kFew;
    const Shape* shape = get_shape();
    return shape && shape->slot_count() <= kFew && elements_length() <= kFew;
}

inline HybridDescriptorMap* Object::descriptors() const {
    RareExtras* e = peek_extras();
    return e ? e->descriptors.get() : nullptr;
}

inline uint64_t Object::descriptor_map_version() const {
    const HybridDescriptorMap* d = descriptors();
    return d ? (static_cast<uint64_t>(d->version()) << 1) | 1 : 0;
}

inline PropertyDescriptor* Object::find_descriptor_override(const std::string& key) const {
    HybridDescriptorMap* d = descriptors();
    return d ? d->find(key) : nullptr;
}

inline bool Object::has_descriptor_override(const std::string& key) const {
    // An accessor living in shape_slots_ (see add_accessor_shape_property_cached)
    // has no descriptors_ entry at all, but every IC fast path across the VM
    // (get_keyed/set_keyed/define_own_cached/SetNamed's transition caches,
    // etc.) already treats "has_descriptor_override -> take the slow/general
    // path" as its ONE guard for "don't trust a raw shape-slot value" --
    // folding the shape-accessor check in here makes all of those sites
    // correct for free, with no changes to any of them.
    //
    // The bit answers "is there a map at all" without walking to it, so an
    // object that never had one goes straight to the shape question.
    if (proto_.flag(kHasDescriptors)) {
        HybridDescriptorMap* d = descriptors();
        if (d && d->count(key) > 0) return true;
    }
    return shape_ && shape_->is_accessor_slot(key);
}


/**
 * JavaScript Function object implementation
 */
class Function;
// What a bound function calls, so that a call can go to the target itself. The values are kept alive by the bound function's own properties.
struct BoundInfo {
    Function* target = nullptr;
    Value this_value;
    std::vector<Value> args;
    // What the optimizing tier's calls through the runtime (helper_call_fn) found this to be, the first time: `Function.prototype.call.bind(native)` of a
    // native it answers without a call (its intrinsic number), or 0 for anything else; 0xFF until asked. Nothing it depends on can change after bind().
    mutable uint8_t call_shortcut = 0xFF;
};

class Function : public Object {
public:
    enum class CallType {
        Normal,
        Constructor,
        Method
    };

    // Distinguishes AsyncFunction/GeneratorFunction/AsyncGeneratorFunction
    // from plain Function and from each other, without a vtable: call()/
    // trace()/the GC sweep's destructor dispatch all switch on this instead
    // of virtual dispatch (a Function-level vtable would misalign the
    // Object subobject, same reasoning as Object.h's own note on why Object
    // itself carries no vtable).
    enum class FunctionKind : uint8_t { Plain, Async, Generator, AsyncGenerator };

protected:
    void set_function_kind(FunctionKind kind) { function_kind_ = kind; }
public:
    FunctionKind get_function_kind() const { return function_kind_; }

private:
    // The optimizing tier (Opt.inc) compares a callee's executable pointer in generated code.
    friend struct JitCallLayout;
    friend struct JitObjectLayout;
    // Shared, decl-site-scoped data (AST body/params, compiled bytecode,
    // decl-site-invariant caches) -- see FunctionExecutable's own doc
    // comment. Null only for native functions (no AST/decl site at all).
    ExecutableRef<const FunctionExecutable> executable_;
    class Context* closure_context_;
    class Environment* closure_environment_;  // lexical environment captured at creation time
    mutable Object* prototype_;  // Mutable to allow lazy initialization in get_property
    Value arrow_this_;   // see arrow_this(); fits the padding this class already had

    // Every single-bit/tag field on Function, packed into one 16-bit word
    // (13 bits used) instead of 12 separate byte-sized members scattered
    // across the class -- pure storage change, every existing accessor and
    // every direct internal read/write (is_arrow_ = true, if (is_strict_),
    // etc.) keeps compiling unchanged, since bit-field member access is
    // syntactically identical to a plain data member and none of these are
    // ever address-taken or bound to a reference. Declared consecutively
    // (no non-bitfield member in between) so the compiler packs them into
    // shared storage; this also removes the ~14 bytes of alignment padding
    // these used to force by being split across two separate byte clusters.
    FunctionKind function_kind_ : 2 = FunctionKind::Plain;
    bool is_native_ : 1 = false;
    // Whether calling this native could make the CALLER's context outlive the
    // call. Natives run on the caller's context rather than one of their own,
    // so one that stores it (queueMicrotask, a timer, a promise reaction)
    // leaves it reachable after the call returns. Conservative by default:
    // only a native proven to keep nothing clears it.
    bool native_captures_ctx_ : 1 = true;
    // A native that, given only plain primitives (no object, symbol or BigInt) as
    // arguments and an acceptable receiver, cannot run script, throw, or look at
    // the call stack. Such a call needs none of what call_native builds around a
    // native: the stack frame (which is there for stack traces and the recursion
    // bound, and nothing here can show up in one), the depth probes, the
    // new.target scrub. pure_native_string_receiver_ says the receiver matters
    // and must itself be a string (a String method reading it in place);
    // otherwise the receiver is ignored (Math.*).
    uint8_t native_intrinsic_ = 0;
    bool pure_native_ : 1 = false;
    bool pure_native_string_receiver_ : 1 = false;
    bool is_constructor_ : 1 = false;  // Whether this function has [[Construct]] internal method
    bool is_arrow_ : 1 = false;        // Arrow functions have lexical this binding
    bool is_class_constructor_ : 1 = false;  // Class constructors must be called with new
    bool is_strict_ : 1 = false;       // Function runs in strict mode (e.g. class methods)
    bool is_param_default_ : 1 = false;  // Created as a default param expression; uses param scope as outer env
    // "this function should have a .prototype, and it has not been built yet"
    // -- distinct from prototype_ == nullptr, which means it never has one
    // (arrows, methods, accessors). Mutable for the same reason prototype_ is.
    mutable bool prototype_pending_ : 1 = false;
    // Set ONLY by setup_mapped_arguments() on the getter/setter closures it
    // creates -- a C++-only trust bit (no public setter) so Object.cpp's
    // mapped-arguments fast paths can never be fooled by a JS-settable
    // property of the same name into invoking an attacker-authored Function.
    bool is_mapped_arguments_accessor_ : 1 = false;
    // Direct eval is the only caller that ever needs the receiver its caller
    // had, so only eval's own invocation has to preserve it. Every other
    // native call used to create and then delete a binding for it.
    bool is_eval_native_ : 1 = false;
    // Set only by the construct_fn-taking native constructor below: this
    // instance's NativeFunctionData::construct_fn is populated instead of
    // fn, so call_native must dispatch to it and hand is_construct/new_target
    // in explicitly rather than leaving the native to read them off ctx.
    bool has_construct_native_ : 1 = false;
    // "name"/"length" are lazy: no real descriptor/shape-slot is installed at
    // construction (see get_property/get_property_descriptor/has_own_property
    // overrides below) -- these track whether each has been explicitly
    // deleted, since a never-installed and a deleted property must be told
    // apart (the former still virtually reads as present, the latter must
    // not).
    bool name_deleted_ : 1 = false;
    bool length_deleted_ : 1 = false;
    // This instance's name is the empty string, whatever the declaration site
    // it shares says. A method keyed by a description-less symbol is named ""
    // by SetFunctionName, and so is a literal instantiated in NamedEvaluation
    // position before the name arrives; both used to record it as a
    // per-instance override, which meant allocating an instance data block per
    // closure to hold nothing. A bit here says the same thing for free.
    bool name_is_empty_ : 1 = false;
    // An arrow's captured `this` used to be stored as a property named
    // __arrow_this__, which every call had to look up by that string twice
    // and which `in` and hasOwnProperty could both see -- Node reports
    // neither. It lives in arrow_this_ below instead; this says it was
    // captured at all.
    bool has_arrow_this_ : 1 = false;
    // The getter (or setter) of a property a host put in place of one it defines when it is first used (Embed::MarkLazyStub): what a script
    // asks about the property itself rather than its value (its descriptor, a redefinition, freeze, seal) is about the real one, which running
    // the getter makes. See materialize_lazy_stub.
    bool is_lazy_stub_ : 1 = false;
    static inline bool any_lazy_stub_ = false;
    // Set eagerly the moment a genuine (non-const-marker) __closure_ property
    // is installed (see Function::set_property) -- has_closure_props()
    // becomes an O(1) check instead of scanning every own property key on
    // demand, which used to run on EVERY first call to EVERY function: fresh,
    // single-use closures never benefit from executable_'s closure_props_state
    // cache (there's no second call to pay it off). Monotonic: only ever
    // flips false->true, never reset -- if the property is later deleted
    // (astronomically unlikely for this mangled internal name), the flag
    // stays stale-true, which only costs one redundant scan in
    // Function::call's own install-check below, not a correctness issue.
    bool has_closure_props_hint_ : 1 = false;
    // It holds its executable without a reference of its own (FunctionExecutable::pin_for_closures).
    bool executable_uncounted_ : 1 = false;
    // How many named slots the objects this very function constructed have ended up with (0: none finished yet). The executable keeps the most any closure of
    // the literal made: a library whose classes are all closures of one wrapper (Prototype's Class.create) gave every small object the room of its largest.
    uint8_t own_slot_hint_ = 0;
    // Per-instance IC state, used in place of BytecodeChunk::lookup_cache/
    // private_feedback when the executable's bytecode_chunk is shared --
    // instances differ in captured environment/declaring brand, so a
    // chunk-level cache would serve stale results across sibling instances
    // (see lookup_cache_data/private_feedback_data in Interpreter.cpp).
    // Bundled behind one pointer (mirrors V8's own JSFunction::feedback_cell,
    // a single per-closure IC vector covering every kind of inline cache) --
    // an unused vector inside costs only its own empty 24-byte header (no
    // heap allocation for elements until actually resized), so a function
    // needing only one of the two pays a small, fixed cost for the other's
    // header rather than a full separate allocation. Null until first call;
    // each vector keeps using the pooled allocator (see Interpreter.cpp's
    // lookup_cache_data comment) once allocated, resized exactly once per
    // instance.
    struct InstanceFeedback {
        std::vector<BytecodeChunk::LookupCacheEntry,
            SmallMapAllocator<BytecodeChunk::LookupCacheEntry>> lookup_cache;
        std::vector<PrivateFeedback, SmallMapAllocator<PrivateFeedback>> private_feedback;
    };
    // Per-instance overrides for get_source_text()/get_name(): the common
    // case (decl-site defaults, identical for every instance sharing one
    // executable) lives on executable_->source_text/name instead -- see
    // set_source_text()/assign_decl_site_name(). Bundled together because
    // both represent the exact same kind of rare event -- a genuine
    // per-instance deviation from the shared decl-site default -- so
    // whichever one fires, the other was already about equally likely to;
    // has_source_text/has_name distinguish "never overridden" from
    // "overridden to an empty string"
    // (the pointer's own null-ness only means "neither override has ever
    // been needed on this instance").
    struct InstanceOverrides {
        std::string source_text;
        bool has_source_text = false;
        std::string name;
        bool has_name = false;
    };
    // Bundles native-only per-instance state: all three fields only exist
    // for native functions (is_native_, no executable_ to derive a decl-site
    // default from -- natives never share, so there's no sharing benefit to
    // a separate override).
    struct NativeFunctionData {
        std::function<Value(Context&, std::span<const Value>, Value)> fn;
        // Populated instead of fn, only for a construct-aware native (see
        // has_construct_native_): is_construct mirrors what the caller would
        // otherwise have read via ctx.is_in_constructor_call(), new_target
        // mirrors ctx.get_new_target() (Value() when is_construct is false).
        // One shared signature rather than a separate boolean-only variant --
        // see call_native's dispatch for why.
        std::function<Value(Context&, std::span<const Value>, Value,
                             bool is_construct, Value new_target)> construct_fn;
        size_t declared_length = 0;
        std::string name;
        std::unique_ptr<struct BoundInfo> bound;     // set for a function bind() made
    };
    // InstanceOverrides/InstanceFeedback above only exist for non-native
    // functions (need executable_ to have a decl-site default to deviate
    // from / share a chunk with); NativeFunctionData above only exists for
    // native ones (is_native_, no executable_ at all). is_native_ never
    // changes after construction, so these two shapes are truly mutually
    // exclusive for the whole lifetime of any one instance -- one tagged
    // pointer covers both, discriminated by the is_native_ bit the class
    // already carries (no separate tag needed, unlike e.g. std::variant,
    // which would cost an extra word for its own discriminant and erase
    // this saving entirely). Manual new/delete instead of unique_ptr: the
    // pointee's static type depends on a runtime flag, not a compile-time
    // one, so ~Function() below does the delete by hand instead.
public:
    // The spec's internal slots for a method or class constructor. These used
    // to be string properties on the function object, which also left
    // `"__super_constructor__" in C` answering true where V8 says false.
    struct ClassSlots {
        Object* home_object = nullptr;      // [[HomeObject]]
        Function* super_ctor = nullptr;     // the parent constructor super() calls
        Object* private_brands = nullptr;
        // The class's instance fields, as key/initializer pairs: the key at an
        // even index, the function computing its value (or undefined for a
        // field written without one) at the odd index after it. Held here
        // rather than folded into the constructor's body, which is what used
        // to make a class inside a called function rewrite that body on every
        // evaluation.
        Object* field_inits = nullptr;
        // What each field of field_inits is stored under, worked out the first
        // time an instance is built and thrown away when a field is added.
        // Public fields hold an invalid key.
        std::vector<PrivateKey> field_keys;
        uint32_t private_field_count = 0;
        bool field_keys_ready = false;
        // A class whose fields are all public and written with a literal: the shapes an instance goes through,
        // learned from the first one built (from the shape it had then), so the next ones skip the keyed lookups.
        int8_t const_fields_state = 0;      // 0 not learned yet, 1 learned, -1 not such a class
        Shape* const_fields_from = nullptr;
        std::vector<Shape*> const_fields_to;
        std::string pm_brand_slot;
        bool is_default_ctor = false;
        bool super_is_null = false;         // `extends null`: derived, but super() cannot succeed
        bool is_static_method = false;
        // A class field's initializer. Its own frame is field-initializer
        // code, which a direct eval written inside it has to know: `arguments`
        // is an early error there.
        bool is_field_init = false;
    };
private:
    // Only `feedback` is held inline. The other two are for rare events (a
    // per-instance name/source override, and the class-related slots a plain
    // function has none of), and carry a std::string each, so keeping them
    // inline made every instance that merely caches a name lookup pay for
    // both. They are allocated when something actually writes one.
    struct NonNativeInstanceData {
        InstanceFeedback feedback;
        std::unique_ptr<InstanceOverrides> overrides;
        std::unique_ptr<ClassSlots> class_slots;
    };
    mutable void* instance_data_ = nullptr;
    static inline bool any_private_brands_ = false;
    // Every one of these four checks is_native_ itself (not just
    // instance_data_'s null-ness) before casting -- the whole point of a
    // tagged union is that a wrong cast is silent type-confusion, not a
    // compile error, so the safety has to live in these four call sites
    // instead. ensure_native_data() must only ever be called when
    // is_native_ is already known true by the caller (the two native
    // constructors); ensure_instance_data() only when executable_ is
    // non-null (which already implies !is_native_, see the class-header
    // comment on executable_).
    void note_owns_data() const;      // (its cell may be one the sweep frees unseen: Heap::note_impure)
    NativeFunctionData& ensure_native_data() const {
        if (!instance_data_) { instance_data_ = new NativeFunctionData(); note_owns_data(); }
        return *static_cast<NativeFunctionData*>(instance_data_);
    }
    NativeFunctionData* native_data() const {
        return (is_native_ && instance_data_) ? static_cast<NativeFunctionData*>(instance_data_) : nullptr;
    }
    NonNativeInstanceData& ensure_instance_data() const {
        if (!instance_data_) { instance_data_ = new NonNativeInstanceData(); note_owns_data(); }
        return *static_cast<NonNativeInstanceData*>(instance_data_);
    }
    NonNativeInstanceData* instance_data() const {
        return (!is_native_ && instance_data_) ? static_cast<NonNativeInstanceData*>(instance_data_) : nullptr;
    }
    InstanceOverrides& ensure_overrides() const {
        NonNativeInstanceData& d = ensure_instance_data();
        if (!d.overrides) d.overrides = std::make_unique<InstanceOverrides>();
        return *d.overrides;
    }


    // Detection-only half of the __closure_* scan in Function::call (no
    // Context needed) -- used to resolve executable_'s closure_props_state
    // before a Context exists; the call-site scan still runs separately to
    // apply the bindings when this returns true.
    bool has_closure_props() const;

public:
    Function(const std::string& name,
             const std::vector<std::string>& params,
             std::unique_ptr<class ASTNode> body,
             class Context* closure_context,
             bool create_prototype = true);

    Function(const std::string& name,
             std::vector<std::unique_ptr<class Parameter>> params,
             std::unique_ptr<class ASTNode> body,
             class Context* closure_context,
             bool create_prototype = true);

    // Shares an already-built FunctionExecutable instead of wrapping a fresh
    // one -- every instance from the same decl site (e.g. a closure
    // recreated on each call of an enclosing function) takes this
    // constructor and reuses the identical body/params/compiled-chunk
    // instead of re-cloning the AST and recompiling.
    // `capture_free` says the compiler proved this literal names nothing
    // outside itself, so the scope it was created in need not be held. Only
    // passed where that answer really was computed -- see
    // closure_needs_outer_environment and instantiate_closure.
    // `context_free` is the other, smaller answer: the scope is held, but
    // `closure_context` is only the Context the literal happened to run on and
    // is not kept -- see instantiate_closure.
    Function(const std::string& name,
             ExecutableRef<const FunctionExecutable> executable,
             class Context* closure_context,
             bool create_prototype = true,
             bool capture_free = false,
             bool context_free = false);

    // The closure most code makes: a plain function expression or declaration with no name of its own to bind, no direct eval
    // and no private names around it. What instantiate_closure makes of it, from the environment it closes over and the
    // context's strictness, with no trip through the context's lexical environment. Null when the template is of another
    // kind (or its name disagrees with the declaration site's), and the caller takes the general path.
    // ClosureTemplate::jit_image's length, and where the generated code finds the two bits of a closure it sets for itself (bit-fields have no offset).
    static constexpr size_t kClosureImageWords = 11;
    static void jit_closure_bits(size_t& strict_byte, uint8_t& strict_mask, size_t& empty_byte, uint8_t& empty_mask);
    // Where an arrow keeps the `this` of the code that made it, for the optimizing tier's copy of an arrow image.
    static size_t jit_arrow_this_offset();
    static const bool* jit_private_brands_addr() { return &any_private_brands_; }
    // Where a function's own private names are, for generated code: its instance data, that data's class slots, and their private names (each a pointer,
    // null when there is none).
    static void jit_private_brands_path(size_t& data_off, size_t& slots_off, size_t& brands_off);
    // `inlined_this`: the closure is made by a callee the optimizing tier inlined, called plainly with this receiver, which the context does not hold.
    static Function* make_plain_closure(class Context& ctx, const struct ClosureTemplate& tpl, class Environment* env,
                                        bool ctx_is_borrowed, const Value* inlined_this = nullptr);
    static bool maker_has_private_brands();
    static Function* make_self_named_closure(class Context& ctx, const struct ClosureTemplate& tpl, class Environment* env, bool ctx_is_borrowed);
    static Function* make_plain_arrow(class Context& ctx, const struct ClosureTemplate& tpl, class Environment* env, bool ctx_is_borrowed,
                                      const Value* inlined_this);
    // Whether any function has been given private names: until one has, no closure can inherit them from its maker.
    static bool any_private_brands() { return any_private_brands_; }
private:
    struct PlainClosureTag {};
    Function(PlainClosureTag, const FunctionExecutable* executable, class Context* closure_context,
             class Environment* closure_environment, bool create_prototype);
public:

    Function(const std::string& name,
             std::function<Value(Context&, std::span<const Value>, Value)> native_fn,
             bool create_prototype = false);

    Function(const std::string& name,
             std::function<Value(Context&, std::span<const Value>, Value)> native_fn,
             uint32_t arity,
             bool create_prototype = false);

    // Construct-aware native: is_construct/new_target are handed to fn
    // explicitly by call_native instead of it reading ctx.is_in_constructor_
    // call()/ctx.get_new_target() ambiently. Every current use is a
    // constructor (create_prototype = true), but the parameter is kept for
    // symmetry with the other native constructors rather than hard-coded.
    Function(const std::string& name,
             std::function<Value(Context&, std::span<const Value>, Value,
                                  bool is_construct, Value new_target)> construct_fn,
             uint32_t arity,
             bool create_prototype);

    // Non-virtual: the GC sweep (Collector.cpp) reads get_function_kind()
    // and destructs through the correct concrete type itself, same pattern
    // as Object's own destructor dispatch. Out-of-line (Function.cpp):
    // manually deletes instance_data_ through whichever type is_native_
    // says it actually is (see that field's own doc comment) -- this is
    // the one place that has to know both shapes.
    ~Function();

    // Non-virtual: switches on get_function_kind() to reach AsyncFunction/
    // GeneratorFunction/AsyncGeneratorFunction's own extra cell references;
    // trace_default() below is the plain-Function body, also the fallback
    // each of those three chains to instead of calling this (which would
    // re-enter the switch and recurse).
    void trace(Visitor& v);

    const std::string& get_name() const {
        static const std::string empty;
        if (name_is_empty_) return empty;
        if (auto* d = instance_data()) { if (d->overrides && d->overrides->has_name) return d->overrides->name; }
        if (executable_) return executable_->name;
        auto* nd = native_data();
        return nd ? nd->name : empty;
    }
    void set_name(const std::string& name);
    // Populates the decl-site default (executable_->name) the first time, or
    // allocates a per-instance override if the executable already holds a
    // DIFFERENT value -- shared by the constructors (a fresh name at
    // construction) and set_name() (a later NamedEvaluation rename). No-op
    // for native functions (native_data()->name is set directly by whichever
    // constructor built it, never shared).
    // SetFunctionName on a closure the optimizing tier just made (helper_rt_setfnname): set_name's work when the function has no descriptor map, which is
    // then all of it -- nothing runs and nothing is allocated on the heap. False when it has one (the runtime path rewrites the "name" entry there).
    // set_name_plain's answer when the executable's own declaration-site name is the one being given (the same site names its closures alike): only the bit
    // that said "empty" changes, and any per-instance override goes. False when the function is not that case.
    bool take_decl_site_name(const void* exe) {
        if (!executable_ || executable_.get() != exe || descriptors() || executable_->name.empty()) return false;
        name_is_empty_ = false;
        if (auto* d = instance_data(); d && d->overrides) { d->overrides->name.clear(); d->overrides->has_name = false; }
        return true;
    }
    bool set_name_plain(const std::string& name) {
        if (!executable_ || descriptors()) return false;
        assign_decl_site_name(name);
        return true;
    }
    void assign_decl_site_name(const std::string& name) {
        if (!executable_) return;
        // An empty name needs no storage of its own: the bit answers for it,
        // and it has to win over the declaration site, which a sibling
        // instance may already have filled in with a real name.
        if (name.empty()) {
            name_is_empty_ = true;
            if (executable_->name.empty()) return;
            if (auto* d = instance_data(); d && d->overrides) {
                d->overrides->name.clear();
                d->overrides->has_name = false;
            }
            return;
        }
        name_is_empty_ = false;
        if (executable_->name.empty()) { executable_->name = name; return; }
        if (executable_->name == name) {
            // Agrees with the shared decl-site value, so drop any override --
            // a later instantiation of a literal in NamedEvaluation position
            // is constructed anonymously and records an empty name here, which
            // would otherwise keep shadowing the shared one.
            if (auto* d = instance_data(); d && d->overrides) {
                d->overrides->name.clear();
                d->overrides->has_name = false;
            }
            return;
        }
        auto& overrides = ensure_overrides();
        overrides.name = name;
        overrides.has_name = true;
    }
    const ParamNames& get_parameters() const;
    // Out-of-line (Function.cpp): the static empty-vector fallback's
    // destructor needs Parameter complete, which this header can't provide
    // (only forward-declared here to avoid a runtime->parser header cycle).
    const std::vector<std::unique_ptr<class Parameter>>& get_parameter_objects() const;
    // A parameter that is only a name keeps no node; these answer for it.
    bool param_is_rest(size_t i) const;
    const ASTNode* get_body() const { return ast_body(); }
    size_t get_arity() const;
    // The node of parameter i when it has something to run (a default or a pattern), else null.
    const class Parameter* parameter_node(size_t i) const;
    bool is_native() const { return is_native_; }
    const BoundInfo* bound() const { const NativeFunctionData* d = is_native_ ? native_data() : nullptr; return d ? d->bound.get() : nullptr; }
    void set_bound(std::unique_ptr<BoundInfo> info) { if (NativeFunctionData* d = is_native_ ? native_data() : nullptr) d->bound = std::move(info); }
    // Whether this is a native function whose body is that plain function (a builtin a caller can do the work of itself).
    bool runs_native(Value (*body)(Context&, std::span<const Value>, Value)) const {
        const NativeFunctionData* data = native_data();
        if (!data || has_construct_native_) return false;
        const auto* target = data->fn.target<Value (*)(Context&, std::span<const Value>, Value)>();
        return target && *target == body;
    }
    bool native_captures_ctx() const { return native_captures_ctx_; }
    // For natives that read and compute only: no closure over the context, no
    // queued job, nothing stored anywhere the call does not own.
    void mark_native_context_safe() { native_captures_ctx_ = false; }
    bool is_pure_native() const { return pure_native_; }
    // A native the interpreter answers itself for the receivers and arguments it knows (0 none, 1 String.prototype.charCodeAt).
    uint8_t intrinsic() const { return native_intrinsic_; }
    void set_intrinsic(uint8_t id) { native_intrinsic_ = id; }
    // The whole of a pure native's call when it qualifies for the short path (see
    // pure_native_): false, with nothing done, when it does not. The caller has
    // already dealt with a construct invocation and a foreign realm.
    bool call_pure_native(Context& ctx, std::span<const Value> args, const Value& this_value, Value& out);
    // See pure_native_. Implies context-safe.
    void mark_pure_native(bool needs_string_receiver) {
        pure_native_ = true;
        pure_native_string_receiver_ = needs_string_receiver;
        native_captures_ctx_ = false;
    }
    bool is_constructor() const { return is_constructor_; }
    void set_is_constructor(bool value) { is_constructor_ = value; }
    bool is_arrow() const { return is_arrow_; }
    // Captured at arrow creation, immutable for the arrow's life. Traced:
    // it can be the only reference left to the object `this` named.
    const Value& arrow_this() const { return arrow_this_; }
    bool has_arrow_this() const { return has_arrow_this_; }
    void set_arrow_this(const Value& v) { arrow_this_ = v; has_arrow_this_ = true; }
    class Context* get_closure_context() const { return closure_context_; }
    class Environment* get_closure_environment() const { return closure_environment_; }
    void set_closure_environment(class Environment* env);
    // The constructor captures closure_environment_'s POINTER unconditionally
    // (Function::call's fallback chain needs it regardless) but no longer
    // marks it escaped by itself -- callers that can't prove the closure is
    // capture-free (see closure_needs_outer_environment) call this
    // explicitly, preserving today's behavior exactly. A missed call here
    // only risks the environment being freed while still referenced --
    // never called when in doubt, see every non-optimized creation site.
    void mark_closure_environment_escaped() const;
    void set_is_arrow(bool value) { is_arrow_ = value; }
    bool is_class_constructor() const { return is_class_constructor_; }
    void set_is_class_constructor(bool value) { is_class_constructor_ = value; }
    bool is_strict() const { return is_strict_; }
    void set_is_strict(bool value) { is_strict_ = value; }
    bool is_param_default() const { return is_param_default_; }
    void set_is_param_default(bool v) { is_param_default_ = v; }
    bool is_mapped_arguments_accessor() const { return is_mapped_arguments_accessor_; }
    bool is_lazy_stub() const { return is_lazy_stub_; }
    void set_lazy_stub() { is_lazy_stub_ = true; any_lazy_stub_ = true; }
    // Whether a host has made a stand-in at all: an engine without one (test262, a plain script) never looks for them.
    static bool any_lazy_stub() { return any_lazy_stub_; }
    // If `key` of `obj` is a host's stand-in (see is_lazy_stub_), runs its getter, which puts the real property there. False if that threw.
    static bool materialize_lazy_stub(Context& ctx, Object* obj, const std::string& key);
    // The same for every own property of `obj`.
    static bool materialize_lazy_stubs(Context& ctx, Object* obj);
    bool is_eval_native() const { return is_eval_native_; }
    void mark_eval_native() { is_eval_native_ = true; }
    bool has_construct_native() const { return has_construct_native_; }
    // Decl-site-invariant class field count -- see FunctionExecutable::
    // construct_slot_hint's own doc comment. No-op for native functions
    // (never class constructors with instance fields).
    void set_construct_slot_hint(uint32_t count) { if (executable_) executable_->construct_slot_hint = static_cast<uint16_t>(count < 0xFFFF ? count : 0xFFFF); }
    uint32_t get_construct_slot_hint() const { return own_slot_hint_ ? own_slot_hint_ : executable_ ? executable_->construct_slot_hint : 0; }
    uint32_t own_slot_hint() const { return own_slot_hint_; }
    // The slots a constructed object's cell is given room for, from the hint: rounded to even, with slack for a property or two added after the constructor
    // (a tree node's links, set by the code that inserts it) when objects this constructor made have had to grow, so that adding them does not move the
    // slots to a block of their own. An object nothing is added to stays as small as its fields.
    uint32_t construct_room(uint32_t hint) const;
    const std::string& get_source_text() const {
        if (auto* d = instance_data()) { if (d->overrides && d->overrides->has_source_text) return d->overrides->source_text; }
        static const std::string empty;
        return executable_ ? executable_->source_text() : empty;
    }
    // Decl-site-invariant source text populates the shared executable's own
    // copy directly (safe: every instance from the same site sets the exact
    // same value, same idiom as strict_directive_state_ etc). A call that
    // would actually change an already-different value falls back to a
    // per-instance override instead of corrupting every sibling sharing
    // that executable. Native functions have no override home for this (no
    // NativeFunctionData field for it) and never consult get_source_text()
    // themselves (to_string() special-cases is_native_ before ever reaching
    // it), so this is simply a no-op for them rather than risk writing
    // through instance_data_ as the wrong pointee type.
    void set_source_text(const std::string& s) {
        if (executable_) {
            // Asking materializes the declaration site's own text, which is
            // exactly what this has to compare against.
            if (executable_->source_text().empty()) { executable_->set_source_text(s); return; }
            if (executable_->source_text() == s) return;
        } else if (is_native_) {
            return;
        }
        auto& overrides = ensure_overrides();
        overrides.source_text = s;
        overrides.has_source_text = true;
    }

    // The same text, named as a range into the unit's source instead of handed
    // over as a string. For a caller that already holds the buffer the text is
    // written in, this is what set_source_text should be: nothing is copied
    // until toString() actually asks, and almost none of them are asked.
    // Only for a function still the sole owner of its executable -- the same
    // condition borrow_body_from() states -- since it writes the decl site
    // directly rather than going through the override path above.
    void set_source_range(uint32_t start, uint32_t end) {
        if (executable_) executable_->set_source_range(start, end);
    }

    // Lazily allocated + sized by the caller (Interpreter.cpp) to chunk.names.size().
    // Never called for native functions (they never reach Interpreter::run()).
    std::vector<BytecodeChunk::LookupCacheEntry,
        SmallMapAllocator<BytecodeChunk::LookupCacheEntry>>& instance_lookup_cache() const {
        return ensure_instance_data().feedback.lookup_cache;
    }

    // Lazily allocated + sized by the caller (Interpreter.cpp) to
    // chunk.ic_feedback->private_feedback.size() (0 if chunk.ic_feedback is null).
    // Never called for native functions (they never reach Interpreter::run()).
    std::vector<PrivateFeedback,
        SmallMapAllocator<PrivateFeedback>>& instance_private_feedback() const {
        return ensure_instance_data().feedback.private_feedback;
    }

    // The instance caches as a call finds them when they are already made and have the sizes the chunk asks for (the stackless call's fast road: no allocation, no
    // growth, no call). False for anything else, which is inline_instance_caches' to make.
    bool instance_caches_ready(size_t lookup_n, size_t private_n, BytecodeChunk::LookupCacheEntry*& lookup, PrivateFeedback*& priv) const {
        const NonNativeInstanceData* d = instance_data();
        if (!d) return false;
        const auto& lc = d->feedback.lookup_cache;
        const auto& pf = d->feedback.private_feedback;
        // (Pointer comparisons: size() divides by the size of an entry.)
        if (lc.data() + lookup_n > lc.data() + lc.size() || pf.data() + private_n > pf.data() + pf.size()) return false;
        if (lookup_n) lookup = const_cast<BytecodeChunk::LookupCacheEntry*>(lc.data());
        if (private_n) priv = const_cast<PrivateFeedback*>(pf.data());
        return true;
    }

    // The spec's internal slots (see ClassSlots). Reading never allocates: a
    // function that is neither a method nor a class constructor answers from
    // one shared empty instance, so the common call pays a null check.
    const ClassSlots& class_slots() const {
        static const ClassSlots kNone;
        NonNativeInstanceData* d = instance_data();
        return (d && d->class_slots) ? *d->class_slots : kNone;
    }
    ClassSlots& mutable_class_slots() {
        NonNativeInstanceData& d = ensure_instance_data();
        if (!d.class_slots) d.class_slots = std::make_unique<ClassSlots>();
        return *d.class_slots;
    }

    // Out of line: the three pointer slots need a write barrier, which would
    // pull the collector into this header.
    void set_home_object(Object* home);
    void set_super_constructor(Function* super_ctor);
    void set_private_brands(Object* brands);
    // Appends one field to what construction gives each instance, in the order
    // the class writes them.
    void add_field_initializer(const std::string& key, const Value& initializer,
                               uint32_t flags);
    Object* field_initializers() const { return class_slots().field_inits; }
    // Runs them against a freshly built instance: spec 7.3.32 DefineField, so
    // an own property each time, never a set through the prototype.
    void initialize_instance_fields(Context& ctx, Object* instance) const;
    bool init_const_fields_fast(Object* instance) const;
    void learn_const_fields(Shape* from, std::vector<Shape*>&& to) const;
    // InitializeInstanceElements for a base class: its private-method brand and
    // its fields, put on an object that already exists. [[Construct]] does this
    // for the class it builds; a base class run as some derived class's super
    // constructor is only called, so whoever calls it does it first.
    void initialize_base_instance(Context& ctx, Object* instance) const;
    void set_super_is_null() { mutable_class_slots().super_is_null = true; }
    void set_default_ctor() { mutable_class_slots().is_default_ctor = true; }
    void set_static_method() { mutable_class_slots().is_static_method = true; }
    void set_pm_brand_slot(const std::string& slot) { mutable_class_slots().pm_brand_slot = slot; }

    Object* home_object() const { return class_slots().home_object; }
    bool is_field_initializer() const { return class_slots().is_field_init; }
    void set_is_field_initializer() { mutable_class_slots().is_field_init = true; }
    Function* super_constructor() const { return class_slots().super_ctor; }
    Object* private_brands() const { return class_slots().private_brands; }
    const std::string& pm_brand_slot() const { return class_slots().pm_brand_slot; }
    bool is_default_ctor() const { return class_slots().is_default_ctor; }
    bool has_empty_default_body() const;
    bool super_is_null() const { return class_slots().super_is_null; }
    bool is_static_method() const { return class_slots().is_static_method; }
    // Derived in the spec sense: `extends <anything>`, `extends null` included.
    // A native written to receive new.target, which then reads new.target.prototype itself.
    bool takes_new_target() const { return has_construct_native_; }
    // Whether a class with a constructor of its own passes new.target straight to such a
    // native with its super() call, which then makes the object and reads new.target.prototype
    // there, and only there. (A default constructor does not: it relies on the prototype
    // read before it runs.)
    bool super_call_reads_new_target() const;
    bool is_derived_ctor() const { const ClassSlots& s = class_slots(); return s.super_ctor || s.super_is_null; }

    // GetPrototypeFromConstructor's read. get_property("prototype") answers
    // from prototype_ when it is set, but only after comparing the key against
    // "name" and "length" on the way in.
    // Whether `.prototype` is simply the field (built, or built on first demand), so that a read
    // of it can skip get_property's name checks and the descriptor walk.
    bool has_plain_prototype() const { return prototype_ || prototype_pending_; }
    // Whether a call must run in another realm than the caller's (a stackless call cannot).
    bool runs_in_foreign_realm() const;
    Value constructor_prototype() const {
        if (prototype_) return Value(prototype_);
        if (prototype_pending_) return Value(ensure_prototype());
        return get_property("prototype");
    }

    // Shared decl-site data (null only for native functions).
    const ExecutableRef<const FunctionExecutable>& get_executable() const { return executable_; }
    // Point this function's body at a tree owned by a unit instead of copying
    // it. For entry points that parse their own source (the Function
    // constructor family): construct with a null body, then call this. The
    // unit keeps the tree alive for as long as the executable needs it, and
    // the literals nested in that tree stay stamped, so they lend their own
    // bodies out too rather than each starting a fresh round of copying.
    void borrow_body_from(const ExecutableRef<ScriptUnit>& unit, class ASTNode* body);
    // Materializes a deferred body (FunctionExecutable::ensure_body): a leaf
    // body is dropped once its analyses are cached and re-parsed from the
    // unit's tokens the first time anything actually wants the tree. Every
    // consumer of the body reaches it through here, which is what keeps that
    // one-way transition invisible to them.
    class ASTNode* ast_body() const { return executable_ ? executable_->ensure_body() : nullptr; }
    // Where the body starts, without materializing it -- see
    // FunctionExecutable::body_start.
    Position body_start_position() const;
    // Whether this function has a body to run at all -- true for one that has
    // been handed back to its tokens as well as one still holding its tree, so
    // asking does not drag the tree back in just to find out.
    bool has_runnable_body() const {
        return executable_ && (executable_->has_body() || executable_->body_is_deferred());
    }

    // Non-virtual: switches on get_function_kind(), same reasoning as
    // trace() above. call_default() is the plain-Function body.
    Value call(Context& ctx, const std::vector<Value>& args, Value this_value = Value());
    // Arguments passed as a view instead of a fresh vector. Two things have to
    // hold of that view and neither holds for an arbitrary span, so a caller
    // has to establish both: the values are already GC roots, and the view
    // stays valid for the whole call. The caller's VM registers satisfy both
    // (a register bank is either on the C++ stack, which probe_word scans
    // through NaN-boxing, or in VM::run's rooted spill vector), and so does an
    // array a native builtin holds on its own C++ stack frame for the length
    // of the call -- which is why a comparator does not need a vector built
    // for every comparison.
    // Inline: the body is a kind test and a forward, but as its own symbol it
    // opened a frame on every call from the interpreter for that one test.
    Value call_register_args(Context& ctx, std::span<const Value> args, Value this_value) {
        // The three suspendable kinds keep the arguments past the call that
        // made them, so a view of the caller's registers cannot serve them.
        if (get_function_kind() != FunctionKind::Plain) {
            std::vector<Value> copy(args.begin(), args.end());
            return call(ctx, copy, this_value);
        }
        // A native has its own entry: call_default_impl's frame is built for a
        // JS body it would only walk past.
        if (is_native_) return call_native(ctx, args, this_value);
        // The general entry would run the same prologue and then hand a gated
        // callee to call_gated; a comparator or map callback is that callee.
        if (fast_callable()) return call_fast_gate(ctx, args, this_value);
        return call_default_impl(ctx, args, this_value, nullptr);
    }
    // Whether a call handler can go straight to call_fast_gate: a plain compiled
    // function with the register-mode gate open. Not a class constructor, which
    // has its own without-`new` check first, and not a suspendable kind or a
    // native, which keep their own entries.
    bool fast_callable() const {
        return executable_ && executable_->fast_gate && !is_native_ && !is_class_constructor_ &&
               get_function_kind() == FunctionKind::Plain;
    }
    // Whether a call can be run stackless as an environment-mode function (Interpreter.cpp,
    // inline_call_enter_env): the same plain compiled function, but one whose body needs an
    // environment of its own that nothing can capture (it makes no closures), and that
    // is not a method with a home object or private brands -- those bind more into the call
    // environment than the stackless entry builds.
    // The cheap part of the above, for the call handlers' screen: the executable's own bits.
    bool maybe_env_callable() const { return executable_ && executable_->fast_env_gate && !is_native_; }
    bool fast_env_callable() const {
        // A body that makes closures qualifies when none of them can hold the Context (fast_shared_ctx);
        // they keep the call's environment instead, which the frame's release hands to the survivors
        // when it has escaped.
        if (!executable_ || !executable_->fast_env_gate ||
            !(executable_->fast_no_closures || executable_->fast_shared_ctx) || is_native_ ||
            is_class_constructor_ || is_param_default_ || get_function_kind() != FunctionKind::Plain) {   // (an arrow is let in: inline_call_enter_env says what it does with one)
            return false;
        }
        const ClassSlots& slots = class_slots();
        return !slots.home_object && !slots.private_brands;
    }
    // Whether `ctx` is the context a native of another realm lent to a script function it is calling back (that call must not run on it).
    static bool is_borrowed_ctx(const Context* ctx);
    Value call_fast_gate(Context& ctx, std::span<const Value> args, Value this_value);
    // Arguments that live in the caller's VM registers, on the same terms
    // call_register_args states: already GC roots, and valid for the whole call.
    Value construct(Context& ctx, std::span<const Value> args);
    void learn_construct_slot_hint(const Object* built);
    bool construct_plain(Context& ctx, std::span<const Value> args, Value& out);
    // The stackless `new` (Interpreter.cpp, h_ConstructInlineGo) builds the object and runs the body
    // itself; these are the two questions it asks of the function. The first is construct()'s own gate
    // for construct_plain, the second is construct_plain's allocation, so the object is the one the
    // general road would have made.
    bool stackless_constructible() const {
        return is_constructor_ && !is_native_ && executable_ && executable_->fast_gate &&
               get_function_kind() == FunctionKind::Plain && !is_derived_ctor() && !is_default_ctor();
    }
    // A base class constructor with no fields and no private methods: its `new` is the `new` of a strict function
    // (InitializeInstanceElements has nothing to do), so the fast roads that take a plain constructor take it too.
    // A derived class constructor that runs on a stackless frame: a compiled body with no fields, no private methods, and above it only constructors
    // that do too (a native base builds its own object, which the general construction handles).
    bool derived_frame_ok() const;
    // The constructor whose body a `new` of this one runs: itself, or for `class B extends A {}` (no body, no fields) the nearest one above that has one.
    Function* construct_body();
    // Whether `new` of this class runs on stackless frames: its own body, or the one it stands in for.
    bool class_frame_constructible() { Function* body = construct_body(); return body == this ? derived_frame_ok() : body->super_frame_parent(); }
    // ... and one of those above it, entered for its super() call.
    bool super_frame_parent() const { return (is_class_constructor() ? plain_class_ctor() && executable_ && executable_->fast_gate : stackless_constructible()) || derived_frame_ok(); }
    bool plain_class_ctor() const { return is_class_constructor() && !is_derived_ctor() && pm_brand_slot().empty() && !field_initializers(); }
    // A base class constructor whose fields are all public literals, with the shapes they give an instance learned (init_const_fields_fast).
    bool const_fields_class() const {
        return is_class_constructor() && !is_derived_ctor() && pm_brand_slot().empty() && field_initializers() && class_slots().const_fields_state == 1;
    }
    Object* new_construct_object(Object* pending_proto);
    Value construct_general(Context& ctx, std::span<const Value> args);
    bool new_target_is_self_or_none(const Context& ctx) const;
    // For a caller that arrived with a vector: its storage is malloc'd and
    // invisible to the stack scan, so it is rooted for the duration.
    Value construct(Context& ctx, const std::vector<Value>& args);
    
    // None of these seven are virtual on Object anymore -- Object's own
    // get_property()/etc. switch on get_type() and dispatch here directly.
    Value get_property(const std::string& key) const;
    bool set_property(const std::string& key, const Value& value, PropertyAttributes attrs = PropertyAttributes::Default);
    std::vector<std::string> get_own_property_keys() const;
    std::vector<std::string> get_internal_property_keys() const;
    bool has_own_property(const std::string& key) const {
        if (key == "prototype" && (prototype_ != nullptr || prototype_pending_)) return true;
        // "name"/"length" are virtually present (own, just not materialized
        // into descriptors_/shape yet) unless explicitly deleted -- see the
        // lazy-installation comment on name_deleted_/length_deleted_ above.
        auto* d = descriptors();
        if (key == "name" && !name_deleted_ && !(d && d->count("name"))) return true;
        if (key == "length" && !length_deleted_ && !(d && d->count("length")) && !has_shape_slot("length")) return true;
        return Object::has_own_property_default(key);
    }
    PropertyDescriptor get_property_descriptor(const std::string& key) const;
    bool delete_property(const std::string& key);
    bool set_property_descriptor(const std::string& key, const PropertyDescriptor& desc);
    // Spec length (ES6: params before the first rest/default) -- decoupled
    // from get_parameters().size(), which includes every param. Decl-site-
    // invariant for non-native functions (a pure function of params), so it
    // lives on the shared executable; native functions have no executable,
    // so theirs lives in native_data() instead.
    void set_declared_length(size_t len) {
        if (executable_) executable_->declared_length = len;
        else if (auto* nd = native_data()) nd->declared_length = len;
    }
    size_t get_declared_length() const {
        if (executable_) return executable_->declared_length;
        auto* nd = native_data();
        return nd ? nd->declared_length : 0;
    }

    Object* get_function_prototype() const { return prototype_; }
    // Builds the deferred .prototype (and its "constructor") on first demand.
    Object* ensure_prototype() const;
    void set_function_prototype(Object* proto);

    static Function* create_function_prototype();

    std::string to_string() const;

    // The %ThrowTypeError% intrinsic, shared by Function.prototype.caller/.arguments and arguments.callee.


    // A fresh unmapped arguments object for `args`: elements, length, callee,
    // @@iterator. Bound to nothing. For a function whose `arguments` reads were
    // compiled to read the argument list directly, this is what a read that the
    // direct opcodes cannot answer (a name, a symbol, an index past the end)
    // is put to, so the answer is the object's own.
    // `plain_elements`: every element is the argument itself, none left for a parameter mapping to answer (the object of a body whose
    // `arguments` was elided has no mapping behind it: its parameters are never written, so each one is its argument).
    // The `arguments` object of a call whose environment is not the context's (a stackless frame).
    Value make_arguments_object(Context& fn_ctx, class Environment* call_env, std::span<const Value> args);
    std::unique_ptr<Object> build_arguments_object(Context& fn_ctx, std::span<const Value> args, bool plain_elements = false);

protected:
    void scan_for_var_declarations(class ASTNode* node, Context& ctx, class Environment* param_env = nullptr);
    // Every name this function's parameter list binds, destructuring patterns
    // expanded. A suspendable body is compiled without a parameter list, so
    // this is how it learns which names are already bound in the environment.
    std::vector<std::string> parameter_bound_names() const;
    // ES2015 9.4.4.7: wires live getter/setter accessors so arguments[i] aliases parameter i.
    void setup_mapped_arguments(Context& fn_ctx, std::span<const Value> args, class Object* arguments_obj, class Environment* call_env = nullptr);
    // build_arguments_object, mapped where the parameter list calls for it,
    // bound as "arguments" in fn_ctx.
    void create_arguments_object(Context& fn_ctx, std::span<const Value> args);
    // Base bodies -- see trace()/call()'s own doc comments above.
    void trace_default(Visitor& v);
    Value call_default(Context& ctx, const std::vector<Value>& args, Value this_value = Value());
    // own_context: the body must not run on the caller's Context, which the register-mode
    // paths do (a callee of another realm has to stand on one rooted in its own).
    Value call_default_impl(Context& ctx, std::span<const Value> args, Value this_value,
                            const std::vector<Value>* args_vec, bool own_context = false);
    Value call_tree_walker(Context& ctx, std::span<const Value> args, Value this_value);
    Value call_native(Context& ctx, std::span<const Value> args, Value this_value);
    Value call_native_rooted(Context& ctx, const std::vector<Value>& args_vec, Value this_value);
    Value call_default_impl_in_realm(Realm* realm, Context& ctx, std::span<const Value> args,
                                     Value this_value, const std::vector<Value>* args_vec);
    Value call_native_in_realm(Realm* realm, Context& ctx, std::span<const Value> args, Value this_value);
    // The realm this function belongs to when it is not the running one, else null.
    inline Realm* foreign_realm() const;
};

// get_type()-based replacement for dynamic_cast<Function*>: Object is no
// longer polymorphic, so RTTI-based downcasting from a plain Object* isn't
// available. nullptr in, nullptr out (mirrors dynamic_cast's own behavior).
inline Function* as_function(Object* obj) {
    return (obj && obj->get_type() == Object::ObjectType::Function) ? static_cast<Function*>(obj) : nullptr;
}
inline const Function* as_function(const Object* obj) {
    return (obj && obj->get_type() == Object::ObjectType::Function) ? static_cast<const Function*>(obj) : nullptr;
}

// Value(Object*) lives here rather than in Value.cpp so it can be inlined: it is
// a handful of instructions (a null test and the object's type bits) and sat
// behind a call at every site that wrapped an object, which is every allocation
// and every property read that returned one.
inline Value::Value(Object* obj) {
    if (!obj) {
        bits_ = QUIET_NAN | TAG_UNDEFINED;
        return;
    }
    const uint64_t masked_value = reinterpret_cast<uint64_t>(obj) & PAYLOAD_MASK;
    bits_ = QUIET_NAN | (obj->is_function() ? TAG_FUNCTION : TAG_OBJECT) | masked_value;
}

namespace ObjectFactory {
    void initialize_memory_pools();
    std::unique_ptr<Object> get_pooled_object();
    std::unique_ptr<Object> get_pooled_array();
    void return_to_pool(std::unique_ptr<Object> obj);
    
    std::unique_ptr<Object> create_object(Object* prototype = nullptr);
    // An object whose first butterfly rides in its own cell. For a creation
    // site that already knows how many properties are coming -- an object
    // literal, a constructor with a slot hint -- which is nearly all of them.
    std::unique_ptr<Object> create_object_with_slots(uint32_t slots);
    std::unique_ptr<Object> create_array(uint32_t length = 0);
    // An empty array whose cell already holds room for `capacity` elements, for
    // a literal that is about to store that many. Past kInlineArrayMax it is
    // create_array(0) and the elements get a block of their own.
    constexpr uint32_t kInlineArrayMax = 16;
    std::unique_ptr<Object> create_array_with_room(uint32_t capacity, uint32_t shape_slots = 0);   // (shape_slots: room in the cell for that many named properties too)
    // An array literal's array of `n` elements (holes until stored), as the interpreter's CreateArray makes it before the realm fixup: for n up to
    // kInlineArrayMax a byte copy of the first one made, which the optimizing tier copies in place as well (Opt.inc, emit_inline_array). An image is taken
    // only while one engine runs, and used only while its prototype is still the array prototype; `words` is 0 until it is taken.
    constexpr size_t kArrayLiteralImageWords = (sizeof(Object) + Object::inline_array_bytes(kInlineArrayMax) + 7) / 8;
    struct ArrayLiteralImage {
        uint64_t words = 0;
        Object* proto = nullptr;
        alignas(16) uint64_t image[kArrayLiteralImageWords] = {};
    };
    extern ArrayLiteralImage g_array_literal_images[kInlineArrayMax + 1];
    Object* new_array_literal(uint32_t n);
    std::unique_ptr<Object> create_function();
    
    void set_object_prototype(Object* prototype);
    Object* get_object_prototype();
    void set_array_prototype(Object* prototype);
    Object* get_array_prototype();
    void set_function_prototype(Object* prototype);
    Object* get_function_prototype();
    // The exact native Function object installed as Function.prototype.call
    // at startup. A call site that has proven (via the ordinary GetNamed
    // ProtoEntry cache) that a receiver's inherited "call" resolves to
    // exactly this pointer can skip invoking it and invoke the receiver
    // directly instead -- see h_gen_CallViaFunctionCall in Interpreter.cpp.
    // Reassigning or deleting Function.prototype.call moves the same global
    // descriptor epoch that ProtoEntry's from_descriptor entries already
    // check, so a stale comparison against this pointer cannot survive that.
    void set_pristine_function_call(class Function* fn);
    class Function* get_pristine_function_call();
    // Same idea as get_pristine_function_call, for Function.prototype.apply
    // -- see h_gen_CallViaFunctionApply.
    void set_pristine_function_apply(class Function* fn);
    class Function* get_pristine_function_apply();
    std::unique_ptr<Function> create_js_function(const std::string& name,
                                                 const std::vector<std::string>& params,
                                                 std::unique_ptr<class ASTNode> body,
                                                 class Context* closure_context,
                                                 bool create_prototype = true);
    std::unique_ptr<Function> create_js_function(const std::string& name,
                                                 std::vector<std::unique_ptr<class Parameter>> params,
                                                 std::unique_ptr<class ASTNode> body,
                                                 class Context* closure_context,
                                                 bool create_prototype = true);
    std::unique_ptr<Function> create_native_function(const std::string& name,
                                                     std::function<Value(Context&, std::span<const Value>, Value)> fn);
    std::unique_ptr<Function> create_native_function(const std::string& name,
                                                     std::function<Value(Context&, std::span<const Value>, Value)> fn,
                                                     uint32_t arity);
    std::unique_ptr<Function> create_native_constructor(const std::string& name,
                                                        std::function<Value(Context&, std::span<const Value>, Value)> fn,
                                                        uint32_t arity = 1);
    // Same as create_native_function, but fn receives is_construct/
    // new_target as explicit parameters instead of reading them off ctx.
    // For a native whose constructibility is a runtime property (e.g. a
    // bound function, constructible only when its target is) rather than
    // fixed at registration -- create_prototype stays false here; the caller
    // toggles set_is_constructor() itself, as bind_fn already does.
    std::unique_ptr<Function> create_native_function_with_new_target(
        const std::string& name,
        std::function<Value(Context&, std::span<const Value>, Value,
                             bool is_construct, Value new_target)> fn,
        uint32_t arity = 0);
    // Same as create_native_constructor, but fn receives is_construct/
    // new_target as explicit parameters instead of reading them off ctx --
    // see NativeFunctionData::construct_fn's own comment.
    std::unique_ptr<Function> create_native_constructor_with_new_target(
        const std::string& name,
        std::function<Value(Context&, std::span<const Value>, Value,
                             bool is_construct, Value new_target)> fn,
        uint32_t arity = 1);
    std::unique_ptr<Object> create_string(const std::string& value);
    std::unique_ptr<Object> create_number(double value);
    std::unique_ptr<Object> create_boolean(bool value);
    std::unique_ptr<Object> create_error(const std::string& message);
    std::unique_ptr<Object> create_promise(Context* ctx = nullptr);
    // ES5 10.4.3, extended to Symbol/BigInt: box a primitive `this` for a sloppy-mode call.
    // Returns this_value unchanged if it isn't a primitive needing boxing.
    Value box_primitive_this_sloppy(Context& ctx, const Value& this_value);
}

}

#endif
