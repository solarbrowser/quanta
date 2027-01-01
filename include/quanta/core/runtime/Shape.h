/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_RUNTIME_SHAPE_H
#define QUANTA_RUNTIME_SHAPE_H

#include "quanta/core/runtime/SmallMapPool.h"
#include <string_view>
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace Quanta {

// A shape describes the layout of an object's fast-path (default-attribute,
// data-property) storage: which keys exist, in what order, at what slot
// index. Objects that add the same keys in the same order share one Shape
// instance via the transition tree, so the layout itself is never
// duplicated per object -- only each object's own slot values are.
//
// Not a GC cell: shapes are thread-local and effectively immortal for the
// thread's lifetime (agents never share cells, so there is nothing to gain
// from sharing shapes either). Two independent caps bound the tree, and a
// refused transition means the caller falls back to dictionary-mode storage
// for that one object:
//  - kMaxTransitions bounds each node's child count (tree width), so a
//    pathological per-object-unique-key pattern can't fan the tree out.
//  - kMaxSlots bounds chain depth (properties per object). Every new shape
//    copies its parent's flattened slot table, so an uncapped chain costs
//    O(n^2) time and memory as one object keeps adding properties.
// 32-byte aligned so Object can tag ObjectType (5 bits) into a Shape*'s
// low bits -- see Object::kTypeTagMask. Cheap here since shapes are shared
// across every object with the same layout, not allocated per-object.
class alignas(128) Shape {
public:
    // Shapes come from a region low in the address space where the platform gives one (x86-64 Linux, MAP_32BIT): a shape word then fits a
    // sign-extended 32-bit immediate, and generated code compares an object's shape with one instruction instead of loading the word first.
    // Elsewhere, or once that region is full, from the ordinary heap (the code generator checks each word).
    static void* operator new(size_t size);
    static void* operator new(size_t size, std::align_val_t) { return operator new(size); }
    static void operator delete(void* p) noexcept;
    static void operator delete(void* p, std::align_val_t) noexcept { operator delete(p); }
    // The empty shape every plain object starts from.
    // Read from a plain thread_local pointer: this is asked for every object that is
    // created, and the function-local static it used to be costs a call and an
    // initialisation guard each time.
    static Shape* root() {
        Shape* r = root_instance_;
        return __builtin_expect(r != nullptr, 1) ? r : create_root();
    }

    // The child shape after adding `key`, memoized so any other object
    // adding the same key from this same shape gets the identical child.
    // Returns nullptr if either cap would be exceeded (kMaxTransitions
    // children and `key` is not one of them, or kMaxSlots properties
    // deep) -- the caller must fall back to dictionary-mode storage
    // rather than grow the tree further.
    Shape* transition(const std::string& key);

    // What every object that has had this shape has in common, for the optimizing tier (Object::note_shape_facts keeps it true): its prototype
    // (kFactHinted: proto_hint() is the one they have had, until kFactMixed says they have had different ones), and which per-object flags
    // none of them has had (kFactDesc: one had a descriptor map; kFactProto: one was somebody's prototype). A fact only ever turns on, and
    // code compiled on one being off checks that with a patched no-op (the optimizing tier's CheckEpoch kind 5), so that a shape guard
    // stands for the prototype and the flags as V8's map does.
    static constexpr uint8_t kFactDesc = 1, kFactProto = 2, kFactMixed = 4, kFactHinted = 8;
    uint8_t facts() const { return facts_; }
    const void* proto_hint() const { return proto_hint_; }
    const uint8_t* facts_addr() const { return &facts_; }
    void set_facts(uint8_t f, const void* hint) const { facts_ = f; proto_hint_ = hint; }

    // Like transition(), but reserves TWO consecutive slots (getter, then
    // setter) for `key` instead of one, and marks the slot accessor-kind --
    // see Object::add_accessor_shape_property_cached. Memoized in a
    // SEPARATE tree (accessor_transitions_) from transition()'s: the same
    // (parent shape, key) pair transitioning once as plain data and once as
    // an accessor must never collide on the same cached child.
    Shape* transition_accessor(const std::string& key);
    // A data property that is writable and configurable but not enumerable (a class's method, a builtin-like definition): a child of its own, so that
    // writes are as for any other slot and only what enumerates or reads attributes tells them apart.
    Shape* transition_hidden(const std::string& key);
    bool has_hidden() const { return has_any_hidden_; }
    bool is_enumerable_key(const std::string& key) const {
        if (!has_any_hidden_) return true;
        for (const Shape* s = this; s->parent_; s = s->parent_) {
            if (*s->added_key_ == key) return !s->is_hidden_added_;
        }
        return true;
    }

    // O(1): the slot index for `key` across this shape's full property set
    // (own key plus everything inherited from parent_), or -1 if absent.
    int32_t find_slot(const std::string& key) const;

    // True if `key` names an accessor-kind slot (its value at find_slot(key)
    // is a getter Value; the paired setter Value lives at find_slot(key)+1).
    bool is_accessor_slot(const std::string& key) const {
        return has_any_accessor_ && slots_.is_accessor(key, slot_count_);
    }
    // find_slot + is_accessor_slot from ONE probe: SlotMap keeps both in the
    // same entry, so asking separately hashes the key twice.
    int32_t find_data_slot(const std::string& key) const { return slots_.find_data(key, slot_count_); }

    uint32_t slot_count() const { return slot_count_; }
    // How many slots objects that had this shape went on to need, past the room they had (a constructor's objects given properties later; 0: none did): a
    // constructor whose objects end at such a shape makes them with that room. note_growth() tells the shape an object grew from and the ones above it.
    uint32_t grown_to() const { return grown_to_; }
    const Shape* parent_shape() const { return parent_; }
    void note_growth(uint32_t slots) const {
        const uint8_t to = static_cast<uint8_t>(slots < 0xFF ? slots : 0xFF);
        int n = 0;
        for (const Shape* s = this; s && s->grown_to_ < to && n < 16; s = s->parent_, n++) s->grown_to_ = to;
    }

    // Keys in insertion order (root-to-here), for Object.keys()/for-in over
    // a shape-mode object. O(slot_count) -- an enumeration op, not the
    // property get/set hot path. Flattened from properties_in_order() so an
    // accessor's second (setter) physical slot never surfaces as its own
    // blank/duplicate entry.
    std::vector<std::string> keys_in_order() const;

    // One entry per LOGICAL property (unlike keys_in_order()/slot_count(),
    // which are physical-slot-indexed) -- an accessor property still yields
    // exactly one PropertyInfo here even though it occupies two slots.
    // migrate_to_dictionary_mode() is the only consumer: it needs to know,
    // per key, where its value(s) live AND whether to read them as a plain
    // value or as a getter/setter pair.
    // The key is the interned pointer the shape already holds, not a copy of
    // it: enumerating an object copied every one of its key strings, which for
    // a spread or an Object.assign was most of the work.
    struct PropertyInfo { const std::string* key; uint32_t slot_index; bool is_accessor; bool enumerable = true; };
    std::vector<PropertyInfo> properties_in_order() const;

    // The same walk without the vector, for an enumeration that only passes
    // over the list once. The chain runs child-to-parent, so the recursion is
    // what puts the keys back in insertion order; its depth is the property
    // count, which the shape system caps at kMaxSlots.
    template <typename Fn>
    void for_each_property(Fn&& fn) const {
        // The chain is gathered and then walked from the root: a call per link would put a frame for each of the
        // properties on a stack that may be a fiber's, which is not a big one.
        // (A chain may be longer than kMaxSlots, up to kMaxChainSlots: the buffer on the frame takes what is usual, and a longer one is
        // gathered in a vector -- it used to stop at the last kMaxSlots + 1 links, and an object with more fields than that lost its
        // first ones from every enumeration.)
        const Shape* chain[kMaxSlots + 1];
        size_t n = 0;
        const Shape* s = this;
        for (; s->parent_ && n <= kMaxSlots; s = s->parent_) chain[n++] = s;
        if (s->parent_) {
            std::vector<const Shape*> longer(chain, chain + n);
            for (; s->parent_; s = s->parent_) longer.push_back(s);
            for (size_t at = longer.size(); at > 0;) {
                const Shape* link = longer[--at];
                const uint32_t width = link->is_accessor_added_ ? 2u : 1u;
                fn(PropertyInfo{link->added_key_, link->slot_count_ - width, link->is_accessor_added_, !link->is_hidden_added_});
            }
            return;
        }
        while (n > 0) {
            const Shape* link = chain[--n];
            const uint32_t width = link->is_accessor_added_ ? 2u : 1u;
            fn(PropertyInfo{link->added_key_, link->slot_count_ - width, link->is_accessor_added_, !link->is_hidden_added_});
        }
    }

    // Canonicalizes `key` to a stable address. Backed by a thread_local set
    // that, like Shape itself, is never erased from for the thread's
    // lifetime, so returned pointers stay valid for as long as the thread
    // runs. Public (beyond Shape's own use for its slot/transition tables)
    // because Context/Environment (Context.h) share this exact pool for
    // their own interned strings instead of standing up a parallel one --
    // see current_filename_ and Environment::SlotMap::InlineEntry::key.
    //
    // Only call this on a write/insert path, never a read/lookup one --
    // any hot get/set-style path should compare against an already-interned
    // pointee by value instead (see find_slot()/is_accessor_slot() above
    // for the pattern).
    static const std::string* intern(const std::string& key);
    // Same pool, lookup only: returns nullptr instead of inserting. A caller
    // holding an arbitrary, possibly-never-interned string uses this to ask
    // "could this name be a key at all" without growing the pool for good.
    static const std::string* intern_existing(const std::string& key);

    // The property count a shape tree is allowed to reach before an object
    // moves to dictionary mode. Public so an enumeration that walks a shape
    // can size a frame-local buffer to it instead of allocating.
    static constexpr uint32_t kMaxSlots = 128;
    // A chain may grow past kMaxSlots, up to this, for objects that really have that many named fields (a class with a few
    // hundred members): kMaxSlots objects' worth of properties live in shape slots and are cached like any other, instead of
    // the whole object falling to a hash table. Every shape past kMaxSlots copies a table of that depth, so the number of
    // them across the thread is bounded (kDeepShapeBudget), which keeps a program that fills many objects with computed
    // keys at the old behaviour once the budget is spent.
    static constexpr uint32_t kMaxChainSlots = 16384;
    static constexpr uint32_t kDeepShapeBudget = 65536;

private:
    static constinit thread_local Shape* root_instance_;
    static Shape* create_root();
    Shape() = default;
    Shape(Shape* parent, const std::string* key, uint32_t slot_index, bool is_accessor = false);

    static constexpr uint32_t kMaxTransitions = 128;
    bool take_deep_shape(uint32_t width) const;
    static bool take_wide_transition();
    static constexpr uint32_t kWideTransitionBudget = 65536;

    Shape* parent_ = nullptr;
    const std::string* added_key_ = nullptr;
    uint32_t slot_count_ = 0;
    // Packed into one byte (bit-fields, zero extra storage over a single
    // bool -- verified via mirror struct). True if THIS shape's own link
    // (added_key_) reserved two slots (getter then setter) instead of one
    // -- see transition_accessor().
    bool is_accessor_added_ : 1 = false;
    bool is_hidden_added_ : 1 = false;       // the property this link adds is not enumerable
    bool has_any_hidden_ : 1 = false;        // ... or one below it is
    // Discriminants for transitions_/accessor_transitions_ below: true
    // means the field points to a SingleTransition, false means it's
    // either null or a TransitionMap*. See those fields' own doc comment.
    bool transitions_is_single_ : 1 = false;
    bool accessor_transitions_is_single_ : 1 = false;
    // True if this shape or any ancestor added an accessor, i.e. whether
    // slots_ can hold an accessor entry at all. Almost no shape can, and
    // is_accessor_slot() is asked on every inline-cache hit (it is half of
    // has_descriptor_override's guard), so answering from a bit spares those
    // hits a keyed probe of the slot table.
    bool has_any_accessor_ : 1 = false;
    // An object of this shape, or of one below it, had to grow its slots to this many to take a property: see grown_to().
    mutable uint8_t grown_to_ = 0;
    mutable uint8_t facts_ = 0;             // (facts(): in the padding after the bits)

    // Slot table (key -> flattened slot index), same inline+overflow idiom
    // as HybridDescriptorMap (Object.h). No migration/erase needed --
    // find_slot always returns by value, no address-stability to protect.
    // Explicitly copyable (unlike HybridDescriptorMap's owning Object): the
    // constructor below copies a parent's whole table before appending its
    // own key.
    //
    // Inline entries store an interned key (8-byte pointer, see
    // Shape::intern), but find()/is_accessor() take a plain, possibly-
    // uninterned key and compare against the pointee by value -- they must
    // never force an intern() call. Only set() takes an already-interned
    // pointer (its caller, Shape's own constructor, always has one on
    // hand). Overflow stays keyed by plain std::string: it's just a
    // unique_ptr either way, so interning it wouldn't shrink Shape.
    struct SlotMap {
        static constexpr size_t kInlineCapacity = 4;
        // is_accessor: true if `value` is the FIRST of a 2-slot getter/setter
        // pair (see Shape's own is_accessor_added_ doc comment) rather than a
        // single plain-data slot index.
        struct Entry { const std::string* key = nullptr; uint32_t value = 0; bool in_use = false; bool is_accessor = false; };
        std::array<Entry, kInlineCapacity> inline_entries;
        // Keys past the inline entries, in a flat open-addressed table of
        // sixteen-byte slots. Every shape holds its parent's whole table plus
        // its own key, so a chain of n shapes holds about n^2/2 entries, and
        // as node-based map entries with a copy of the key string each they
        // came to 64 bytes apiece -- 68,000 of them, five megabytes, for a
        // bundle with 3,400 shapes. A slot is the interned key's address, the
        // low half of its hash (which is also what a rehash reuses) and the
        // slot index with the accessor bit.
        struct OverflowTable {
            struct Slot { uint32_t tag = 0; uint32_t packed = 0; const std::string* key = nullptr; };
            std::unique_ptr<Slot[]> slots;
            uint32_t capacity = 0;
            uint32_t count = 0;

            // The largest slot count of any shape that added its key here (see SlotMap::set).
            uint32_t extent = 0;

            OverflowTable() = default;
            // The entries whose slot is below `limit`: what a shape that branches off before the table's end can see.
            OverflowTable* copy_below(uint32_t limit) const {
                auto* copy = new OverflowTable();
                for (uint32_t i = 0; i < capacity; i++) {
                    const Slot& s = slots[i];
                    if (s.key && (s.packed >> 1) < limit) copy->set(s.key, s.packed >> 1, (s.packed & 1u) != 0);
                }
                return copy;
            }

            static uint32_t tag_of(const std::string& key) {
                return static_cast<uint32_t>(std::hash<std::string>{}(key));
            }
            const Slot* find(const std::string& key) const {
                if (!count) return nullptr;
                const uint32_t tag = tag_of(key);
                const uint32_t mask = capacity - 1;
                for (uint32_t i = tag & mask; slots[i].key; i = (i + 1) & mask) {
                    if (slots[i].tag == tag && *slots[i].key == key) return &slots[i];
                }
                return nullptr;
            }
            // `key` is interned. Overwrites an entry already holding it.
            void set(const std::string* key, uint32_t value, bool is_accessor) {
                const uint32_t packed = (value << 1) | (is_accessor ? 1u : 0u);
                if (const Slot* existing = find(*key)) {
                    const_cast<Slot*>(existing)->packed = packed;
                    return;
                }
                // Three quarters full at most, so a probe run stays short.
                if ((count + 1) * 4 > capacity * 3) grow();
                place(Slot{tag_of(*key), packed, key});
                count++;
            }
            void place(const Slot& slot) {
                const uint32_t mask = capacity - 1;
                uint32_t i = slot.tag & mask;
                while (slots[i].key) i = (i + 1) & mask;
                slots[i] = slot;
            }
            void grow() {
                std::unique_ptr<Slot[]> old = std::move(slots);
                const uint32_t old_capacity = capacity;
                capacity = capacity ? capacity * 2 : 8;
                slots = std::make_unique<Slot[]>(capacity);
                for (uint32_t i = 0; i < old_capacity; i++) {
                    if (old[i].key) place(old[i]);
                }
            }
        };
        // Shared by the shapes of one unbranched run of the chain: each shape that adds a key to the end appends it to the
        // table its parent has, and sees only the entries below its own slot count (the `limit` of a lookup). A shape that branches off
        // before the table's end copies the part it can see. Every shape used to hold a copy of its parent's whole table.
        // Tables are never freed: shapes are immortal, so is whatever they point at.
        OverflowTable* overflow = nullptr;
        // One bit per key held, from the length and the two end bytes. Four in
        // five of the lookups this map is asked to do are for a key it does
        // not hold, and each of those scanned the inline entries and then
        // hashed the string for the overflow table. A clear bit answers them
        // outright. The summary only over-claims -- every key present has its
        // bit set -- so a miss is exact and a hit still does the real search.
        uint64_t key_bits_ = 0;

        static uint64_t key_bit(const std::string& key) {
            const size_t n = key.size();
            if (n == 0) return 1ull;
            const unsigned char a = static_cast<unsigned char>(key[0]);
            const unsigned char b = static_cast<unsigned char>(key[n - 1]);
            return 1ull << ((n * 31u + a * 7u + b) & 63u);
        }

        SlotMap() = default;

        int32_t find(const std::string& key, uint32_t limit) const {
            if (!(key_bits_ & key_bit(key))) return -1;
            for (const auto& e : inline_entries) {
                if (e.in_use && *e.key == key) return static_cast<int32_t>(e.value);
            }
            if (overflow) {
                if (const auto* slot = overflow->find(key); slot && (slot->packed >> 1) < limit) return static_cast<int32_t>(slot->packed >> 1);
            }
            return -1;
        }
        // -1 when absent OR when the entry is an accessor pair, which the
        // callers that want a plain readable value must not treat as one.
        int32_t find_data(const std::string& key, uint32_t limit) const {
            if (!(key_bits_ & key_bit(key))) return -1;
            for (const auto& e : inline_entries) {
                if (e.in_use && *e.key == key) {
                    return e.is_accessor ? -1 : static_cast<int32_t>(e.value);
                }
            }
            if (overflow) {
                if (const auto* slot = overflow->find(key); slot && (slot->packed >> 1) < limit) {
                    return (slot->packed & 1u) ? -1 : static_cast<int32_t>(slot->packed >> 1);
                }
            }
            return -1;
        }
        bool is_accessor(const std::string& key, uint32_t limit) const {
            if (!(key_bits_ & key_bit(key))) return false;
            for (const auto& e : inline_entries) {
                if (e.in_use && *e.key == key) return e.is_accessor;
            }
            if (overflow) {
                if (const auto* slot = overflow->find(key); slot && (slot->packed >> 1) < limit) return (slot->packed & 1u) != 0;
            }
            return false;
        }
        // `key` must already be interned (see the struct's own doc comment).
        void set(const std::string* key, uint32_t value, bool is_accessor = false) {
            key_bits_ |= key_bit(*key);
            for (auto& e : inline_entries) {
                if (e.in_use && *e.key == *key) { e.value = value; e.is_accessor = is_accessor; return; }
            }
            for (auto& e : inline_entries) {
                if (!e.in_use) { e.key = key; e.value = value; e.in_use = true; e.is_accessor = is_accessor; return; }
            }
            const uint32_t end = value + (is_accessor ? 2u : 1u);
            if (!overflow) overflow = new OverflowTable();
            else if (overflow->extent != value) overflow = overflow->copy_below(value);
            overflow->set(key, value, is_accessor);
            overflow->extent = end;
        }
    };
    SlotMap slots_;

    // Transition table (key -> child Shape*) for shape nodes with 2+
    // children (see the 0/1/many split below -- this is the "many" tier).
    // Grows incrementally via std::vector's own amortized doubling instead
    // of jumping straight to a fixed-width array the moment a node gets
    // its 2nd child, so a node with e.g. 2-3 children isn't charged for
    // capacity it never uses. Few children are looked through in turn; a
    // node with many (the root has one for every name an object begins
    // with: thousands on a large page, and every such store looked at
    // hundreds of them) also keeps them by name.
    // Entries own their child unique_ptr<Shape>, never Shape by value:
    // Shape* is cached permanently elsewhere (FeedbackSlot, Object::shape_).
    struct TransitionMap {
        struct Entry { const std::string* key; std::unique_ptr<Shape> value; };
        static constexpr size_t kByNameFrom = 9;
        std::vector<Entry> entries;
        // (The names are the interned ones, which stay where they are.)
        std::unique_ptr<std::unordered_map<std::string_view, Shape*>> by_name;

        Shape* find(const std::string& key) const {
            if (by_name) {
                const auto found = by_name->find(key);
                return found == by_name->end() ? nullptr : found->second;
            }
            for (const auto& e : entries) {
                if (*e.key == key) return e.value.get();
            }
            return nullptr;
        }
        size_t size() const { return entries.size(); }
        // `key` must already be interned (see Shape::intern's own doc comment).
        Shape* insert(const std::string* key, std::unique_ptr<Shape> child) {
            Shape* raw = child.get();
            entries.push_back({key, std::move(child)});
            if (by_name) {
                by_name->emplace(*key, raw);
            } else if (entries.size() >= kByNameFrom) {
                by_name = std::make_unique<std::unordered_map<std::string_view, Shape*>>();
                for (const auto& e : entries) by_name->emplace(*e.key, e.value.get());
            }
            return raw;
        }
    };

    // The 0/1/many split below (same idea V8/JSC/SpiderMonkey use for their
    // own transition tables) exists because most shape nodes have exactly
    // one child, or none -- a single embedded {key, child} pair (16 bytes)
    // for that overwhelmingly common case, no vector/allocation at all
    // until a genuine 2nd child shows up (see TransitionMap above).
    struct SingleTransition { const std::string* key = nullptr; std::unique_ptr<Shape> child; };

    // Reads-by-value against `table`'s current state (null / single /
    // TransitionMap*, discriminated by `is_single`) -- never interns, same
    // hot-path-safety rule as TransitionMap::find() above.
    static Shape* transition_find(void* table, bool is_single, const std::string& key);
    static size_t transition_size(void* table, bool is_single);
    // `key` must already be interned. Promotes null->single->TransitionMap
    // as needed, updating `table` in place; returns the new child and the
    // new is_single state (the caller's is_single field is a bit-field, so
    // it can't be passed by reference -- assign the second element back).
    static std::pair<Shape*, bool> transition_insert(void*& table, bool is_single,
                                                       const std::string* key, std::unique_ptr<Shape> child);

    // Lazy: null until this shape's first child (most shapes -- the "fully
    // built object" terminal ones -- never get one). transition()/
    // transition_accessor() allocate on their own cache-miss path;
    // find_slot() never touches these at all, so this costs the get/set
    // hot path nothing either way. Tagged by transitions_is_single_/
    // accessor_transitions_is_single_ above: either a SingleTransition* or
    // a TransitionMap*, see transition_find/transition_insert.
    void* transitions_ = nullptr;
    // Separate memoization tree for transition_accessor() -- see its own
    // doc comment for why this must not share transitions_.
    void* accessor_transitions_ = nullptr;
    mutable const void* proto_hint_ = nullptr;     // (proto_hint(): the word left at the end of the 128 bytes)
};

}

#endif
