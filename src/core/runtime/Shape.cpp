/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/runtime/Shape.h"
#include <unordered_set>
#include <cstdlib>
#include <mutex>
#include <new>
#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace Quanta {

#if defined(__GLIBCXX__)
static_assert(sizeof(Shape) == 128);
#else
static_assert(sizeof(Shape) <= 256);
#endif

namespace {
// The low region shapes are carved from (Shape::operator new): reserved once, touched as it is used, shared by every thread under a lock.
// Freed shapes go on a list and are handed out again (they are all one size).
struct LowShapeArena {
    std::mutex lock;
    uint8_t* next = nullptr;
    uint8_t* end = nullptr;
    void* free_list = nullptr;
    bool tried = false;
    static constexpr size_t kReserve = size_t(256) << 20;
    bool owns(const void* p) const { return base && p >= base && p < base + kReserve; }
    uint8_t* base = nullptr;
};
LowShapeArena& low_shape_arena() {
    static LowShapeArena* a = new LowShapeArena();      // (never destroyed: shapes outlive static destruction order)
    return *a;
}
}  // namespace

void* Shape::operator new(size_t size) {
    constexpr size_t kAlign = alignof(Shape);
    const size_t sz = (size + kAlign - 1) & ~(kAlign - 1);
#if defined(__linux__) && defined(__x86_64__) && defined(MAP_32BIT)
    // (Read once: each shape that was made looked it up in the environment, a seventieth of the instructions of setting up a realm.)
    static const bool no_low_shapes = std::getenv("QUANTA_NO_LOW_SHAPES") != nullptr;
    if (sz == sizeof(Shape) && !no_low_shapes) {
        LowShapeArena& a = low_shape_arena();
        std::lock_guard<std::mutex> g(a.lock);
        if (a.free_list) {
            void* p = a.free_list;
            a.free_list = *static_cast<void**>(p);
            return p;
        }
        if (!a.tried) {
            a.tried = true;
            void* m = ::mmap(nullptr, LowShapeArena::kReserve, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_32BIT, -1, 0);
            if (m != MAP_FAILED) {
                a.base = static_cast<uint8_t*>(m);
                a.next = a.base;
                a.end = a.base + LowShapeArena::kReserve;
            }
        }
        if (a.next && a.next + sz <= a.end) {
            void* p = a.next;
            a.next += sz;
            return p;
        }
    }
#endif
    return ::operator new(sz, std::align_val_t(kAlign));
}

void Shape::operator delete(void* p) noexcept {
    if (!p) return;
    LowShapeArena& a = low_shape_arena();
    if (a.owns(p)) {
        std::lock_guard<std::mutex> g(a.lock);
        *static_cast<void**>(p) = a.free_list;
        a.free_list = p;
        return;
    }
    ::operator delete(p, std::align_val_t(alignof(Shape)));
}

namespace {
// Never erased from, so returned pointers are stable for the thread's
// lifetime -- see the field's own doc comment in Shape.h.
std::unordered_set<std::string>& intern_table() {
    static thread_local std::unordered_set<std::string> table;
    return table;
}
}  // namespace

const std::string* Shape::intern(const std::string& key) {
    auto& table = intern_table();
    auto it = table.find(key);
    if (it == table.end()) it = table.insert(key).first;
    return &*it;
}

const std::string* Shape::intern_existing(const std::string& key) {
    auto& table = intern_table();
    auto it = table.find(key);
    return it == table.end() ? nullptr : &*it;
}

Shape::Shape(Shape* parent, const std::string* key, uint32_t slot_index, bool is_accessor)
    : parent_(parent), added_key_(key),
      slot_count_(slot_index + (is_accessor ? 2u : 1u)), is_accessor_added_(is_accessor),
      has_any_accessor_(is_accessor || (parent && parent->has_any_accessor_)),
      has_any_hidden_(parent && parent->has_any_hidden_) {
    if (parent_) slots_ = parent_->slots_;
    slots_.set(key, slot_index, is_accessor);
}

constinit thread_local Shape* Shape::root_instance_ = nullptr;

Shape* Shape::create_root() {
    // Heap-allocated (leaked, matching "immortal for the thread's lifetime"
    // above) rather than a plain `static thread_local Shape instance` --
    // thread-local storage doesn't reliably honor over-alignment (Shape is
    // alignas(32), Object.h's TaggedShapePtr tag bits), while `new` does
    // (C++17 over-aligned dynamic allocation).
    if (!root_instance_) {
        // (Nearly every array has this shape, and generated code tells an array by the low byte of its shape word: an address with that byte clear is the one it
        // asks for first, so another is taken when the first has bit 7 set.)
        root_instance_ = new Shape();
        if (reinterpret_cast<uintptr_t>(root_instance_) & 0x80) {
            Shape* const odd = root_instance_;
            root_instance_ = new Shape();
            delete odd;
        }
        // (Every object starts here, some before anything notes them: nothing is promised of the objects of the root.)
        root_instance_->set_facts(kFactDesc | kFactProto | kFactMixed | kFactHinted, nullptr);
    }
    return root_instance_;
}

Shape* Shape::transition_find(void* table, bool is_single, const std::string& key) {
    if (!table) return nullptr;
    if (is_single) {
        auto* single = static_cast<SingleTransition*>(table);
        return *single->key == key ? single->child.get() : nullptr;
    }
    return static_cast<TransitionMap*>(table)->find(key);
}

size_t Shape::transition_size(void* table, bool is_single) {
    if (!table) return 0;
    if (is_single) return 1;
    return static_cast<TransitionMap*>(table)->size();
}

std::pair<Shape*, bool> Shape::transition_insert(void*& table, bool is_single,
                                                   const std::string* key, std::unique_ptr<Shape> child) {
    Shape* raw = child.get();
    if (!table) {
        table = new SingleTransition{key, std::move(child)};
        return {raw, true};
    }
    if (is_single) {
        auto* single = static_cast<SingleTransition*>(table);
        auto* map = new TransitionMap();
        map->entries.reserve(2);
        map->insert(single->key, std::move(single->child));
        delete single;
        map->insert(key, std::move(child));
        table = map;
        return {raw, false};
    }
    static_cast<TransitionMap*>(table)->insert(key, std::move(child));
    return {raw, false};
}

// Whether a shape `width` slots past the soft cap may be made: the chain is not at its hard cap and the thread still has
// budget for shapes this deep.
bool Shape::take_deep_shape(uint32_t width) const {
    static thread_local uint32_t budget = kDeepShapeBudget;
    if (slot_count_ + width > kMaxChainSlots || budget == 0) return false;
    budget--;
    return true;
}

// A node may have more than kMaxTransitions children while the thread has budget for them. The root is the node that needs
// it: every object starts there, and a program whose objects begin with a few hundred different first properties (a
// library of classes, each with its own first field) would otherwise find the root full and see every object made after
// that go to a hash table, for good. The budget is what keeps one-key-per-object patterns bounded.
bool Shape::take_wide_transition() {
    static thread_local uint32_t budget = kWideTransitionBudget;
    if (budget == 0) return false;
    budget--;
    return true;
}

Shape* Shape::transition(const std::string& key) {
    // transition_find() compares by value, no interning needed for the
    // (common) case this child already exists -- only intern() on an
    // actual cache miss, i.e. once per (this, key) edge ever, not once
    // per call. transitions_ itself is lazy (null until this shape's
    // first child), so a leaf shape (the common terminal case) never
    // allocates anything at all.
    if (Shape* existing = transition_find(transitions_, transitions_is_single_, key)) return existing;
    if (slot_count_ >= kMaxSlots && !take_deep_shape(1)) return nullptr;
    if (transition_size(transitions_, transitions_is_single_) >= kMaxTransitions && !take_wide_transition()) return nullptr;
    const std::string* ikey = intern(key);
    auto child = std::unique_ptr<Shape>(new Shape(this, ikey, slot_count_));
    auto [result, new_is_single] = transition_insert(transitions_, transitions_is_single_, ikey, std::move(child));
    transitions_is_single_ = new_is_single;
    return result;
}

Shape* Shape::transition_accessor(const std::string& key) {
    if (Shape* existing = transition_find(accessor_transitions_, accessor_transitions_is_single_, key)) return existing;
    if (slot_count_ + 2 > kMaxSlots && !take_deep_shape(2)) return nullptr;
    if (transition_size(accessor_transitions_, accessor_transitions_is_single_) >= kMaxTransitions && !take_wide_transition()) return nullptr;
    const std::string* ikey = intern(key);
    auto child = std::unique_ptr<Shape>(new Shape(this, ikey, slot_count_, /*is_accessor=*/true));
    auto [result, new_is_single] = transition_insert(accessor_transitions_, accessor_transitions_is_single_, ikey, std::move(child));
    accessor_transitions_is_single_ = new_is_single;
    return result;
}

Shape* Shape::transition_hidden(const std::string& key) {
    // (Few shapes ever take one, so their children are kept here rather than in a table of each shape's own. Shapes live as long as the thread.)
    static thread_local std::unordered_map<const Shape*, std::unordered_map<std::string, Shape*>> children;
    auto& of_this = children[this];
    if (auto it = of_this.find(key); it != of_this.end()) return it->second;
    if (slot_count_ >= kMaxSlots) return nullptr;
    Shape* child = new Shape(this, intern(key), slot_count_);
    child->is_hidden_added_ = true;
    child->has_any_hidden_ = true;
    of_this.emplace(key, child);
    return child;
}

int32_t Shape::find_slot(const std::string& key) const {
    return slots_.find(key, slot_count_);
}

std::vector<Shape::PropertyInfo> Shape::properties_in_order() const {
    std::vector<PropertyInfo> props;
    for (const Shape* s = this; s->parent_; s = s->parent_) {
        uint32_t width = s->is_accessor_added_ ? 2u : 1u;
        props.push_back({s->added_key_, s->slot_count_ - width, s->is_accessor_added_, !s->is_hidden_added_});
    }
    std::reverse(props.begin(), props.end());
    return props;
}

std::vector<std::string> Shape::keys_in_order() const {
    std::vector<std::string> keys;
    keys.reserve(slot_count_);
    for (const auto& p : properties_in_order()) {
        keys.push_back(*p.key);
    }
    return keys;
}

}
