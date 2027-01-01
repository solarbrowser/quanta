/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <optional>
#include <unordered_set>
#include <span>
#include "quanta/core/runtime/ShapeCaches.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/parser/NamePool.h"
#include <new>
#include <cstring>
#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Heap.h"
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/runtime/Value.h"
#include "quanta/core/runtime/String.h"
#include "quanta/core/runtime/Error.h"
#include "quanta/core/runtime/ArrayBuffer.h"
#include "quanta/core/runtime/DataView.h"
#include "quanta/core/runtime/MapSet.h"
#include "quanta/core/runtime/TypedArray.h"
#include "quanta/core/runtime/Promise.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/Async.h"
#include "quanta/core/runtime/Generator.h"
#include "quanta/core/runtime/Iterator.h"
#include "quanta/core/runtime/DOMObject.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/core/modules/ModuleLoader.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/parser/AST.h"
#include <algorithm>
#include <sstream>
#include <iostream>

namespace Quanta {

static_assert(sizeof(Object) == 24);
#if defined(__GLIBCXX__)
static_assert(sizeof(Function) == 80);
static_assert(sizeof(GeneratorFunction) == 80);
static_assert(sizeof(AsyncFunction) == 80);
static_assert(sizeof(AsyncGeneratorFunction) == 80);
#else
static_assert(sizeof(Function) <= 144);
static_assert(sizeof(GeneratorFunction) <= 144);
static_assert(sizeof(AsyncFunction) <= 144);
static_assert(sizeof(AsyncGeneratorFunction) <= 144);
#endif

constinit thread_local Context* Object::current_context_ = nullptr;

constinit thread_local uint64_t Object::proto_epoch_ = 0;
constinit thread_local uint64_t Object::descriptor_epoch_ = 0;
constinit thread_local void (*Object::epoch_moved_hook_)() = nullptr;
constinit thread_local bool Object::shape_facts_moved_ = false;
constinit thread_local uint32_t Object::descriptor_epoch_holds_ = 0;
constinit thread_local uint64_t Object::const_epoch_ = 0;
constinit thread_local Object* Object::const_watch_ = nullptr;
constinit thread_local bool Object::const_watch_proto_ = false;
// Each watched slot's state, by index: kFolded (a read was compiled as its value), kChanged (it got another value since the watch began: never compiled
// so again), kFilled (it went from undefined to a value once, which a `var` declaration's assignment does and which does not count as a change),
// kSlowStore (a store the optimizing tier makes inline into this slot goes to the runtime instead: a folded slot, or every slot of a watched object
// that is somebody's prototype as well). A table of its own per thread, never moved, which generated code reads (const_slot_table).
namespace {
constexpr uint8_t kFolded = 1, kChanged = 2, kFilled = 4, kSlowStore = 8;
constinit thread_local uint8_t* t_const_slots = nullptr;
// Any other object a unit read a constant from (a constructor's static property): its slots' states. Such an object is flagged as a prototype (it is
// treated as one throughout, so that nothing about prototypes changes), which also has the sweep tell forget_const_watch when it dies.
constinit thread_local std::unordered_map<const Object*, std::vector<uint8_t>>* t_watched = nullptr;
constexpr size_t kMaxWatched = 4096;
// A store of another value into watched slot `idx`, whose state is `st`.
inline bool const_slot_changed(uint8_t& st, bool was_undefined, bool keep_slow) {
    if (st & kFolded) { st = static_cast<uint8_t>((st & (kFilled | (keep_slow ? kSlowStore : 0))) | kChanged); return true; }
    if (was_undefined && !(st & kFilled)) st |= kFilled;
    else st |= kChanged;
    return false;
}
}

bool Object::fold_slot(Object* obj, uint32_t idx) {
    if (!obj || idx >= kConstSlots) return false;
    if (obj == const_watch_) return fold_global_slot(obj, idx);
    if (!t_watched) t_watched = new std::unordered_map<const Object*, std::vector<uint8_t>>();
    auto it = t_watched->find(obj);
    if (it == t_watched->end()) {
        // (a prototype already, whose slots nobody watches: left alone)
        if (obj->used_as_prototype() || t_watched->size() >= kMaxWatched) return false;
        it = t_watched->emplace(obj, std::vector<uint8_t>()).first;
        obj->mark_used_as_prototype();
    }
    std::vector<uint8_t>& v = it->second;
    if (v.size() <= idx) v.resize(static_cast<size_t>(idx) + 1, 0);
    if (v[idx] & kChanged) return false;
    v[idx] |= kFolded;
    return true;
}

void Object::forget_const_watch(const Object* obj) {
    if (obj == const_watch_) const_watch_ = nullptr;
    if (t_watched && !t_watched->empty()) t_watched->erase(obj);
}

uint8_t* Object::const_slot_table() {
    if (!t_const_slots) t_const_slots = static_cast<uint8_t*>(std::calloc(kConstSlots, 1));
    return t_const_slots;
}

bool Object::fold_global_slot(Object* obj, uint32_t idx) {
    if (!obj || idx >= kConstSlots) return false;
    uint8_t* t = const_slot_table();
    if (!t) return false;
    if (!const_watch_) {
        const_watch_ = obj;
        const_watch_proto_ = obj->used_as_prototype();
        obj->proto_.set_flag(kUsedAsPrototype);
        if (!const_watch_proto_) obj->note_became_prototype();      // (the sweep tells forget_const_watch when it dies)
        std::memset(t, const_watch_proto_ ? kSlowStore : 0, kConstSlots);
    }
    if (obj != const_watch_) return false;
    if (t[idx] & kChanged) return false;
    t[idx] |= kFolded | kSlowStore;
    return true;
}

void Object::note_const_watch_prototype() {
    const_watch_proto_ = true;
    if (t_const_slots) for (uint32_t i = 0; i < kConstSlots; i++) t_const_slots[i] |= kSlowStore;
}

void Object::note_slot_store_slow(const Value* slot, const Value& v) const {
    if (std::bit_cast<uint64_t>(*slot) == std::bit_cast<uint64_t>(v)) return;
    if (this == const_watch_) {
        if (shape_) {
            const Value* base = shape_slot_ptr(0);
            const size_t idx = static_cast<size_t>(slot - base);
            if (slot >= base && idx < shape_->slot_count()) {
                if (idx >= kConstSlots || !t_const_slots) return note_proto_slot_store(slot);
                if (const_slot_changed(t_const_slots[idx], slot->is_undefined(), const_watch_proto_)) bump_const_epoch();
            }
        }
    } else if (t_watched && !t_watched->empty() && shape_) {
        auto it = t_watched->find(this);
        const Value* base = shape_slot_ptr(0);
        const size_t idx = static_cast<size_t>(slot - base);
        if (it != t_watched->end() && slot >= base && idx < it->second.size() && const_slot_changed(it->second[idx], slot->is_undefined(), false)) bump_const_epoch();
    }
    note_proto_slot_store(slot);
}

void Object::note_proto_slot_store(const Value* slot) const {
    if (slot->is_function() && (this != const_watch_ || const_watch_proto_)) bump_proto_epoch();
}

thread_local std::unordered_map<std::string, std::string> Object::interned_keys_;

void* Object::operator new(size_t size) {
    return Heap::active().allocate(size, CellKind::Object);
}

void* Object::operator new(size_t size, size_t trailing_bytes) {
    return Heap::active().allocate(size + trailing_bytes, CellKind::Object);
}

void* Object::operator new(size_t size, size_t trailing_bytes, PureTag) {
    return Heap::active().allocate_pure(size + trailing_bytes, CellKind::Object);
}

void* Object::operator new(size_t size, PureTag) {
    return Heap::active().allocate_pure(size, CellKind::Object);
}

void Object::operator delete(void* p, size_t, PureTag) noexcept { Heap::cell_free(p); }
void Object::operator delete(void* p, PureTag) noexcept { Heap::cell_free(p); }

void Object::operator delete(void* p) noexcept {
    Heap::cell_free(p);
}

void Object::operator delete(void* p, size_t) noexcept {
    Heap::cell_free(p);
}

void Object::adopt_inline_butterfly(size_t object_bytes, uint32_t slots) {
    char* trailing = reinterpret_cast<char*>(this) + object_bytes;
    // Core only. A literal's object is born with property slots and nothing
    // else; if it ever gains an element or a RareExtras the block moves out of
    // the cell anyway, and the extras come with it there.
    ButterflyCore* core = reinterpret_cast<ButterflyCore*>(trailing);
    core->shape_capacity = slots | kInlineButterflyBit;
    core->elements_capacity = 0;
    Value* slot_base = reinterpret_cast<Value*>(core + 1);
    for (uint32_t i = 0; i < slots; i++) slot_base[i] = Value();
    butterfly_ = slot_base;
    note_slots_place();
}

void Object::adopt_inline_array_butterfly(size_t object_bytes, uint32_t capacity, uint32_t shape_slots) {
    char* trailing = reinterpret_cast<char*>(this) + object_bytes;
    // Low to high: elements (element i at butterfly_ - kFullHeaderWidths - 1 - i),
    // extras, core, then the shape slots asked for (undefined until a property takes one).
    Value* butterfly = reinterpret_cast<Value*>(trailing) + capacity + kFullHeaderWidths;
    ButterflyCore* core = reinterpret_cast<ButterflyCore*>(butterfly) - 1;
    // (Dense from birth: no element, no hole, nothing sparse, a length of nothing, no descriptor. Everything that can change one of those clears the bit,
    // as it must for one set by dense_check_slow; set here, a fresh array's first push or index is not sent the long way to learn it.)
    core->shape_capacity = kInlineButterflyBit | kButterflyExtrasBit | kDenseVerifiedBit | shape_slots;
    core->elements_capacity = capacity;
    butterfly_ = butterfly;
    for (uint32_t i = 0; i < shape_slots; i++) ::new (butterfly + i) Value();
    ::new (butterfly_extras()) ButterflyExtras();
}

void Object::trace(Visitor& v) {
    switch (get_type()) {
        case ObjectType::Function: static_cast<Function*>(this)->trace(v); return;
        case ObjectType::TypedArray: static_cast<TypedArrayBase*>(this)->trace(v); return;
        case ObjectType::Custom: static_cast<CustomObjectBase*>(this)->trace(v); return;
        case ObjectType::Map: static_cast<Map*>(this)->trace(v); return;
        case ObjectType::Set: static_cast<Set*>(this)->trace(v); return;
        case ObjectType::WeakMap: static_cast<WeakMap*>(this)->trace(v); return;
        case ObjectType::WeakSet: static_cast<WeakSet*>(this)->trace(v); return;
        case ObjectType::WeakRef: static_cast<WeakRef*>(this)->trace(v); return;
        case ObjectType::FinalizationRegistry: static_cast<FinalizationRegistry*>(this)->trace(v); return;
        case ObjectType::DataView: static_cast<DataView*>(this)->trace(v); return;
        case ObjectType::Promise: static_cast<Promise*>(this)->trace(v); return;
        case ObjectType::Proxy: static_cast<Proxy*>(this)->trace(v); return;
        default: trace_default(v); return;
    }
}

void Object::trace_default(Visitor& v) {
    v.visit_object(proto_);
    // Only the LOGICALLY valid extent of each region -- butterfly_'s
    // capacity beyond elements_length()/shape_->slot_count() is unused
    // slack (from amortized-doubling growth), never initialized, and must
    // never be interpreted as a Value.
    uint32_t elen = elements_length();
    for (uint32_t i = 0; i < elen; i++) v.visit(*element_ptr(i));
    if (shape_) {
        uint32_t scount = shape_->slot_count();
        for (uint32_t i = 0; i < scount; i++) v.visit(*shape_slot_ptr(i));
    }
    trace_extras(v);
}

void Object::trace_extras(Visitor& v) {
    // One walk to the extras, not three: all three of these live in the same
    // block, and an object that has none -- which is most of them -- used to
    // pay the trip to find that out once per question.
    RareExtras* extras = peek_extras();
    if (!extras) return;
    if (auto* so = extras->sparse_overflow.get()) {
        for (const auto& entry : *so) v.visit(entry.second);
    }
    for (const auto& entry : extras->extra_property_order) v.visit_string(entry.first);
    for (const PrivateEntry& p : extras->private_fields) v.visit(p.value);
    if (auto* in = extras->internals.get()) {
        for (int i = 0; i < in->count; i++) v.visit(in->slots[i].value);
        if (auto* ov = in->overflow.get()) {
            for (const auto& entry : *ov) v.visit(entry.second);
        }
    }
    if (auto* d = extras->descriptors.get()) {
        for (size_t i = 0; i < d->inline_size(); i++) {
            v.visit_string(d->inline_atom(i));
            const PropertyDescriptor& desc = d->inline_value(i);
            if (desc.has_value()) v.visit(desc.get_value());
            v.visit_object(desc.get_getter());
            v.visit_object(desc.get_setter());
        }
        if (const auto* ov = d->overflow()) {
            for (const auto& entry : *ov) {
                v.visit_string(entry.first);
                const PropertyDescriptor& desc = entry.second;
                if (desc.has_value()) v.visit(desc.get_value());
                v.visit_object(desc.get_getter());
                v.visit_object(desc.get_setter());
            }
        }
    }
}

Value* Object::find_shape_slot(const std::string& key) {
    if (!shape_) return nullptr;
    int32_t slot = shape_->find_slot(key);
    return slot >= 0 ? shape_slot_ptr(static_cast<uint32_t>(slot)) : nullptr;
}

const Value* Object::find_shape_slot(const std::string& key) const {
    if (!shape_) return nullptr;
    int32_t slot = shape_->find_slot(key);
    return slot >= 0 ? shape_slot_ptr(static_cast<uint32_t>(slot)) : nullptr;
}

int Object::read_plain_own(const std::string& key, Value& out) const {
    // (has_own_property_default's three places, for the names it can answer for: a private or index name is the general lookup's.)
    if (get_type() != ObjectType::Ordinary || key.empty() || key[0] == '#') return -1;
    uint32_t index;
    if (is_array_index(key, &index)) return -1;
    if (try_read_own_data_slot(key, out)) return 1;
    if (has_shape_slot(key)) return -1;
    if (auto* d = descriptors(); d && d->find(key)) return -1;
    return 0;
}

bool Object::has_shape_slot(const std::string& key) const {
    return shape_ && shape_->find_slot(key) >= 0;
}

ButterflyExtras& Object::ensure_butterfly_extras() {
    if (!has_butterfly_extras()) {
        realloc_butterfly(elements_capacity(), shape_capacity(), /*want_extras=*/true);
    }
    return *butterfly_extras();
}

void Object::note_shape_facts_slow() const {
    const Shape* s = shape_.get();
    uint8_t f = s->facts();
    const void* hint = s->proto_hint();
    bool moved = false;
    if (!(f & Shape::kFactHinted)) { f |= Shape::kFactHinted; hint = proto_.get(); }
    else if (!(f & Shape::kFactMixed) && hint != proto_.get()) { f |= Shape::kFactMixed; moved = true; }
    if (proto_.flag(kHasDescriptors) && !(f & Shape::kFactDesc)) { f |= Shape::kFactDesc; moved = true; }
    if (proto_.flag(kUsedAsPrototype) && !(f & Shape::kFactProto)) { f |= Shape::kFactProto; moved = true; }
    s->set_facts(f, hint);
    if (moved && epoch_moved_hook_) { shape_facts_moved_ = true; epoch_moved_hook_(); }
}

void Object::note_shape_proto(const Shape* s, const Object* proto) {
    if (!s) return;
    uint8_t f = s->facts();
    if (f & Shape::kFactMixed) return;
    if (!(f & Shape::kFactHinted)) { s->set_facts(f | Shape::kFactHinted, proto); return; }
    if (s->proto_hint() == proto) return;
    s->set_facts(f | Shape::kFactMixed, s->proto_hint());
    if (epoch_moved_hook_) { shape_facts_moved_ = true; epoch_moved_hook_(); }
}

void Object::note_became_prototype() {
    Heap::note_impure(this);
}

RareExtras& Object::ensure_extras() {
    ButterflyExtras& e = ensure_butterfly_extras();
    if (!e.extras) {
        e.extras = new RareExtras();
        Heap::note_impure(this);
    }
    return *e.extras;
}

std::unordered_map<uint32_t, Value>* Object::sparse_overflow() const {
    RareExtras* e = peek_extras();
    return e ? e->sparse_overflow.get() : nullptr;
}
std::unordered_map<uint32_t, Value>& Object::ensure_sparse_overflow() {
    invalidate_dense();
    RareExtras& e = ensure_extras();
    if (!e.sparse_overflow) e.sparse_overflow = std::make_unique<std::unordered_map<uint32_t, Value>>();
    return *e.sparse_overflow;
}
std::unordered_set<uint32_t>* Object::deleted_elements() const {
    RareExtras* e = peek_extras();
    return e ? e->deleted_elements.get() : nullptr;
}
std::unordered_set<uint32_t>& Object::ensure_deleted_elements() {
    invalidate_dense();
    RareExtras& e = ensure_extras();
    if (!e.deleted_elements) e.deleted_elements = std::make_unique<std::unordered_set<uint32_t>>();
    return *e.deleted_elements;
}
HybridDescriptorMap& Object::ensure_descriptors() {
    // Every path that mutates the map comes through here (reads take
    // descriptors(), which never creates one), so this is the one place that
    // can promise the epoch moves on an INSERT as well as on the attribute
    // changes and erases that already bumped it. A cache holding a
    // PropertyDescriptor* needs that promise: inserting can spill the inline
    // entries into the overflow map and move every one of their addresses.
    // Over-invalidating on a call that turns out not to insert is free next to
    // how rare defining a descriptor is.
    bump_descriptor_epoch();
    // The caller may add a key, an atom this object will have to be traced for.
    Collector::write_barrier(this);
    RareExtras& e = ensure_extras();
    if (!e.descriptors) e.descriptors = std::make_unique<HybridDescriptorMap>();
    // Set on every call, not just the one that creates the map: clearing an
    // object's properties empties the map and clears this bit while leaving
    // the map itself in place, and the next descriptor has to turn it back on.
    proto_.set_flag(kHasDescriptors);
    note_shape_facts();
    return *e.descriptors;
}
InternalSlots* Object::internals() const {
    RareExtras* e = peek_extras();
    return e ? e->internals.get() : nullptr;
}
InternalSlots& Object::ensure_internals() {
    RareExtras& e = ensure_extras();
    if (!e.internals) e.internals = std::make_unique<InternalSlots>();
    return *e.internals;
}

void Object::set_internal_slot(const std::string& key, const Value& value) {
    Collector::write_barrier(this);
    ensure_internals().set(key, value);
}
Value Object::get_internal_slot(const std::string& key) const {
    if (auto* in = internals()) {
        if (Value* v = in->find(key)) return *v;
    }
    return Value();
}
bool Object::has_internal_slot(const std::string& key) const {
    auto* in = internals();
    return in && in->count_key(key);
}
void Object::delete_internal_slot(const std::string& key) {
    if (auto* in = internals()) in->erase(key);
}
void Object::push_extra_property_order(const std::string& key) {
    RareExtras& e = ensure_extras();
    uint32_t snapshot = shape_ ? shape_->slot_count() : e.next_order_snapshot++;
    Collector::write_barrier(this);
    e.extra_property_order.push_back({AtomTable::intern(key), snapshot});
}
void Object::erase_extra_property_order(const std::string& key) {
    RareExtras* e = peek_extras();
    if (!e) return;
    auto& order = e->extra_property_order;
    order.erase(std::remove_if(order.begin(), order.end(),
        [&](const auto& p) { return p.first->str() == key; }), order.end());
}

bool Object::note_descriptor_value_cached(const std::string& key) {
    PropertyDescriptor* d = find_descriptor_override(key);
    if (!d || !d->is_data_descriptor()) return true;
    if (d->value_volatile()) return false;
    if (d->value_cached()) return true;
    if (const Value* slot = find_shape_slot(key)) d->set_value(*slot);
    // No epoch move: nothing can hold a copy of a value before this marks it (every cache that copies one comes through here first), and a write to a marked
    // one moves the epoch itself. Moving it here retired every guard on the page each time a builtin method was first cached.
    d->mark_value_cached();
    return true;
}

const PropertyDescriptor* Object::cacheable_dictionary_data(const std::string& key, bool* writable) const {
    if (get_type() != ObjectType::Ordinary || shape_) return nullptr;
    HybridDescriptorMap* d = descriptors();
    if (!d) return nullptr;
    const PropertyDescriptor* pd = d->find_stable(key);
    if (!pd || !pd->is_data_descriptor()) return nullptr;
    if (writable) *writable = pd->is_writable() && !pd->value_cached();
    return pd;
}

const PropertyDescriptor* Object::cacheable_dictionary_getter(const std::string& key) const {
    if (get_type() != ObjectType::Ordinary || shape_) return nullptr;
    HybridDescriptorMap* d = descriptors();
    if (!d) return nullptr;
    const PropertyDescriptor* pd = d->find_stable(key);
    if (!pd || !pd->is_accessor_descriptor() || !pd->get_getter() || !pd->get_getter()->is_function()) return nullptr;
    return pd;
}

bool Object::cacheable_data_slot(const std::string& key, uint32_t& slot_index,
                                 bool* writable) const {
    if (get_type() != ObjectType::Ordinary || !shape_) return false;
    int32_t idx = shape_->find_data_slot(key);
    if (idx < 0) return false;
    bool is_writable = true;
    if (HybridDescriptorMap* d = descriptors()) {
        const PropertyDescriptor* pd = d->find(key);
        if (pd && pd->is_accessor_descriptor()) return false;
        if (pd && pd->is_data_descriptor() && !pd->is_writable()) is_writable = false;
        // A write that goes only to the slot would leave a cached copy behind.
        if (pd && pd->value_cached()) is_writable = false;
    }
    if (!get_shape_slot_unchecked(static_cast<uint32_t>(idx))) return false;
    slot_index = static_cast<uint32_t>(idx);
    if (writable) *writable = is_writable;
    return true;
}

bool Object::try_read_own_data_slot(const std::string& key, Value& out) const {
    if (!shape_) return false;
    // (An embedder's object with no hooks keeps its own properties as a plain object does.)
    if (get_type() != ObjectType::Ordinary) {
        // An array answers `length` and its indices itself; any other name is kept in the shape as an ordinary object keeps it
        // (a match result's index and input, a matrix's rows and columns).
        if (get_type() == ObjectType::Array) {
            if (key.empty() || (key[0] >= '0' && key[0] <= '9') || key == "length") return false;
        } else {
            if (get_type() != ObjectType::Custom) return false;
            const CustomObjectBase* custom = static_cast<const CustomObjectBase*>(this);
            if (custom->get_custom_kind() != CustomObjectBase::CustomKind::Host || static_cast<const DOMObject*>(custom)->answers_with_hooks()) return false;
        }
    }
    int32_t idx = shape_->find_data_slot(key);
    if (idx < 0) return false;
    // Same rule get_own_property follows: for a data property the shape slot
    // holds the live value and any descriptors_ entry only carries attributes,
    // so only an accessor entry disqualifies the slot. This matters for the
    // global object in particular -- every `var` there is defined with explicit
    // attributes (non-configurable), so treating any entry as disqualifying
    // would give up on every global.
    if (HybridDescriptorMap* d = descriptors()) {
        const PropertyDescriptor* pd = d->find(key);
        if (pd && pd->is_accessor_descriptor()) return false;
    }
    const Value* slot = get_shape_slot_unchecked(static_cast<uint32_t>(idx));
    if (!slot) return false;
    out = *slot;
    return true;
}

bool Object::try_read_function_own_data_slot(const std::string& key, Value& out) const {
    if (!shape_ || get_type() != ObjectType::Function || key.empty()) return false;
    if (key == "prototype" || key == "name" || key == "length" || key == "caller" || key == "arguments") return false;
    const int32_t idx = shape_->find_data_slot(key);
    if (idx < 0) return false;
    if (HybridDescriptorMap* d = descriptors()) {
        const PropertyDescriptor* pd = d->find(key);
        if (pd && pd->is_accessor_descriptor()) return false;
    }
    const Value* slot = get_shape_slot_unchecked(static_cast<uint32_t>(idx));
    if (!slot) return false;
    out = *slot;
    return true;
}

void Object::add_accessor_shape_property_cached(const std::string& key, const Value& getter,
                                                 const Value& setter, Shape* to_shape) {
    shape_ = to_shape;
    note_shape_facts();
    uint32_t new_count = to_shape->slot_count();
    ensure_shape_capacity(new_count);
    *shape_slot_ptr(new_count - 2) = getter;
    *shape_slot_ptr(new_count - 1) = setter;
    // Mirrors add_shape_property_cached's own bump -- see its comment.
    if (used_as_prototype()) note_prototype_changed();
}

bool Object::set_shape_slot(const std::string& key, const Value& value) {
    if (!shape_) return false;
    // An accessor holds two slots and neither of them is a place to put a data
    // value; writing one there left the shape still calling the key an accessor
    // with the getter overwritten. Refusing sends the caller down the path that
    // replaces the property properly. The test leads with a flag the shape
    // keeps, so a shape with no accessor at all pays one bool.
    if (shape_->is_accessor_slot(key)) return false;
    if (Value* existing = find_shape_slot(key)) { note_slot_store(existing, value); *existing = value; return true; }
    Shape* next = shape_->transition(key);
    if (!next) return false;
    shape_ = next;
    note_shape_facts();
    uint32_t new_count = next->slot_count();
    ensure_shape_capacity(new_count);
    *shape_slot_ptr(new_count - 1) = value;
    return true;
}

namespace {
Object* as_object_like(const Value& v) {
    if (v.is_function()) return v.as_function();
    if (v.is_object()) return v.as_object();
    return nullptr;
}
}

void Object::migrate_to_dictionary_mode() {
    if (!shape_) return;
    if (shape_->slot_count() == 0) {
        // Nothing in the shape to carry over: the map is made, the order clock starts at zero, and that is all.
        ensure_descriptors();
        ensure_extras().next_order_snapshot = 0;
        shape_ = nullptr;
        return;
    }
    bump_descriptor_epoch();
    HybridDescriptorMap& descs = ensure_descriptors();
    for (const auto& prop : shape_->properties_in_order()) {
        if (prop.is_accessor) {
            // add_accessor_shape_property_cached never writes descriptors_,
            // so a real entry here can only mean something else (e.g. a
            // later attribute change) already migrated this exact key --
            // in which case that entry is authoritative and must not be
            // clobbered by the (now stale) shape-slot pair.
            if (!descs.find(*prop.key)) {
                Object* getter = as_object_like(*shape_slot_ptr(prop.slot_index));
                Object* setter = as_object_like(*shape_slot_ptr(prop.slot_index + 1));
                descs[*prop.key] = PropertyDescriptor(getter, setter);
            }
            continue;
        }
        auto* it = descs.find(*prop.key);
        if (it) {
            // Non-default attrs already live here; the shape slot was only
            // the value mirror. Overwriting would reset attributes.
            if (it->is_data_descriptor()) {
                it->set_value(*shape_slot_ptr(prop.slot_index));
            }
        } else {
            descs[*prop.key] = PropertyDescriptor(*shape_slot_ptr(prop.slot_index), prop.enumerable ? PropertyAttributes::Default : PropertyAttributes::BuiltinFunction);
        }
    }
    // RareExtras becomes the sole order authority once shape_ goes null
    // below; each property keeps its own slot_index as its clock (not the
    // current slot_count(), which would collapse them all to one snapshot).
    RareExtras& extras = ensure_extras();
    for (const auto& prop : shape_->properties_in_order()) {
        extras.extra_property_order.push_back({AtomTable::intern(*prop.key), prop.slot_index});
    }
    extras.next_order_snapshot = shape_->slot_count();
    // Leftover butterfly shape-slot capacity is left allocated (not shrunk,
    // unlike the old shape_slots_.clear()) -- shape_ == nullptr already
    // tells every real consumer not to trust it.
    shape_ = nullptr;
}

void Object::reserve_property_slots(size_t count) {
    // Exactly the count asked for, not the next power of two: the literal or
    // constructor that reserves knows how many properties are coming, and a
    // five-property record is by far the commonest case past the cell's own
    // room -- rounding it to eight put every one of them in an 80-byte block
    // for 48 bytes of slots. Growth past the hint still doubles.
    const uint32_t needed = static_cast<uint32_t>(count);
    if (needed <= shape_capacity()) return;
    realloc_butterfly(elements_capacity(), needed);
}

void Object::realloc_butterfly(uint32_t new_elements_capacity, uint32_t new_shape_capacity,
                               bool want_extras) {
    // An element region needs elements_length, which lives in the extras, so
    // asking for one asks for them too. And a block that has them keeps them:
    // an object that reached for a RareExtras or is an array with a length is
    // not going to stop being one, and taking the region away again would mean
    // moving the element region across the block on a path that has no reason
    // to.
    const bool with_extras = want_extras || new_elements_capacity > 0 ||
                             has_butterfly_extras();
    const size_t header_bytes = with_extras
        ? sizeof(ButterflyCore) + sizeof(ButterflyExtras)
        : sizeof(ButterflyCore);
    const size_t new_bytes = static_cast<size_t>(new_elements_capacity) * sizeof(Value) +
                              header_bytes +
                              static_cast<size_t>(new_shape_capacity) * sizeof(Value);
    // Pooled: doubling growth converges same-shaped objects onto a handful
    // of common byte sizes; plain new/delete here measurably regressed
    // object-literal-heavy workloads straight to malloc/free.
    // A butterfly is the object's own memory but it is not a cell, so the
    // collector cannot see it. For an ordinary object that does not matter:
    // the cell it hangs off was accounted for, and the two are the same order
    // of magnitude. For an array it matters entirely -- a million elements is
    // eight megabytes behind a twenty-four byte cell, and a program that
    // allocates nothing else runs to completion without ever collecting.
    // So the pressure is reported once a butterfly is past what any single
    // cell could have been, and it is the growth that is reported: the old
    // block is handed back below, so the difference is what is newly held.
    if (new_bytes >= Heap::kMaxTier1Size) {
        size_t old_bytes = 0;
        if (butterfly_) old_bytes = butterfly_block_bytes();
        if (new_bytes > old_bytes) Heap::note_extra_bytes(new_bytes - old_bytes);
    }

    // The butterfly is a block of its own now, and freeing it is the destructor's work: this cell's block is no longer swept by its bitmaps.
    Heap::note_impure(this);
    char* new_block = static_cast<char*>(SmallMapPool::take(new_bytes));
    Value* new_butterfly = reinterpret_cast<Value*>(new_block + new_elements_capacity * sizeof(Value) +
                                                      header_bytes);
    ButterflyCore* new_core = reinterpret_cast<ButterflyCore*>(new_butterfly) - 1;

    uint32_t old_elements_length = 0;
    uint32_t old_array_length = 0;
    RareExtras* old_extras = nullptr;
    if (butterfly_) {
        old_elements_length = elements_length();
        old_array_length = array_length();
        old_extras = peek_extras();
        uint32_t old_elements_cap = butterfly_core()->elements_capacity;
        uint32_t old_shape_cap = butterfly_core()->shape_capacity & ~kButterflyFlagBits;
        // Both regions' OLD capacities are <= their new ones (callers only
        // ever grow) -- copy each region's full old extent across at its
        // same per-slot index, just at new addresses either side of the
        // (possibly relocated) header.
        for (uint32_t i = 0; i < old_shape_cap; i++) {
            *(new_butterfly + i) = *shape_slot_ptr(i);
        }
        // The element region only exists alongside the extras, so both the
        // old and the new butterfly have the full header above it.
        for (uint32_t i = 0; i < old_elements_cap; i++) {
            *(new_butterfly - kFullHeaderWidths - 1 - i) = *element_ptr(i);
        }
        // Transplant, not delete: old_extras (if any) is still owned by this
        // object, just relocating to the new header below. release_butterfly_block
        // (unlike free_butterfly) returns the old block without touching it.
        release_butterfly_block();
    }

    new_core->elements_capacity = new_elements_capacity;
    // Relocating invalidates the dense answer, so that bit stays clear here.
    new_core->shape_capacity = new_shape_capacity | (with_extras ? kButterflyExtrasBit : 0u);
    if (with_extras) {
        ButterflyExtras* new_extras = reinterpret_cast<ButterflyExtras*>(new_core) - 1;
        new_extras->elements_length = old_elements_length;
        new_extras->array_length = old_array_length;
        new_extras->extras = old_extras;
    }
    butterfly_ = new_butterfly;
    note_slots_place();
}

void Object::free_butterfly() {
    if (!butterfly_) return;
    delete peek_extras();
    release_butterfly_block();
}

size_t Object::butterfly_block_bytes() const {
    const size_t header_bytes = has_butterfly_extras()
        ? sizeof(ButterflyCore) + sizeof(ButterflyExtras)
        : sizeof(ButterflyCore);
    return static_cast<size_t>(elements_capacity()) * sizeof(Value) + header_bytes +
           static_cast<size_t>(shape_capacity()) * sizeof(Value);
}

void Object::release_butterfly_block() {
    // An inline butterfly is part of the cell: it is freed when the cell is.
    if (butterfly_core()->shape_capacity & kInlineButterflyBit) {
        butterfly_ = nullptr;
        return;
    }
    const size_t header_bytes = has_butterfly_extras()
        ? sizeof(ButterflyCore) + sizeof(ButterflyExtras)
        : sizeof(ButterflyCore);
    const size_t bytes = butterfly_block_bytes();
    char* base = reinterpret_cast<char*>(butterfly_) - header_bytes -
                 static_cast<size_t>(elements_capacity()) * sizeof(Value);
    SmallMapPool::give(bytes, static_cast<void*>(base));
    butterfly_ = nullptr;
}

void Object::ensure_shape_capacity(uint32_t needed) {
    uint32_t cur = shape_capacity();
    if (needed <= cur) return;
    // (The object's shape is already the one it grows into: the one it had, and those above it, learn that their objects grow.)
    if (cur && shape_ && shape_->parent_shape()) shape_->parent_shape()->note_growth(needed);
    uint32_t new_cap = cur == 0 ? 4 : cur;
    while (new_cap < needed) new_cap *= 2;
    realloc_butterfly(elements_capacity(), new_cap);
}

void Object::ensure_elements_capacity(uint32_t needed) {
    uint32_t cur = elements_capacity();
    if (needed <= cur) return;
    uint32_t new_cap = cur == 0 ? 4 : cur;
    while (new_cap < needed) new_cap *= 2;
    realloc_butterfly(new_cap, shape_capacity());
}

void Object::resize_elements(uint32_t new_length) {
    invalidate_dense();
    uint32_t old_length = elements_length();
    if (new_length > old_length) {
        ensure_elements_capacity(new_length);
        for (uint32_t i = old_length; i < new_length; i++) {
            *element_ptr(i) = Value();
        }
    }
    // Growing went through ensure_elements_capacity, which gives the block its
    // extras; shrinking to nothing on a block that never had any leaves
    // elements_length() answering zero already.
    if (has_butterfly_extras()) butterfly_extras()->elements_length = new_length;
}

void Object::bump_array_length(double candidate) {
    invalidate_dense();
    if (get_type() == ObjectType::Array) {
        if (candidate <= static_cast<double>(array_length())) return;
        ensure_butterfly_extras().array_length = static_cast<uint32_t>(candidate);
        if (auto* d = descriptors()) {
            if (auto* dit = d->find("length")) dit->set_value(Value(candidate));
        }
        return;
    }
    if (Value* slot = find_shape_slot("length")) {
        if (candidate > slot->to_number()) {
            Value new_len(candidate);
            *slot = new_len;
            if (auto* d = descriptors()) {
                auto* dit = d->find("length");
                if (dit) dit->set_value(new_len);
            }
        }
        return;
    }
    if (auto* d = descriptors()) {
        auto* dit = d->find("length");
        if (dit && candidate > dit->get_value().to_number()) {
            dit->set_value(Value(candidate));
        }
    }
}

void Function::trace(Visitor& v) {
    switch (get_function_kind()) {
        case FunctionKind::Async: static_cast<AsyncFunction*>(this)->trace(v); return;
        case FunctionKind::Generator: static_cast<GeneratorFunction*>(this)->trace(v); return;
        case FunctionKind::AsyncGenerator: static_cast<AsyncGeneratorFunction*>(this)->trace(v); return;
        default: trace_default(v); return;
    }
}

void Function::set_home_object(Object* home) {
    Collector::write_barrier(this);
    mutable_class_slots().home_object = home;
}

void Function::set_super_constructor(Function* super_ctor) {
    Collector::write_barrier(this);
    mutable_class_slots().super_ctor = super_ctor;
}

void Function::set_private_brands(Object* brands) {
    Collector::write_barrier(this);
    if (brands) any_private_brands_ = true;
    mutable_class_slots().private_brands = brands;
}

void Function::add_field_initializer(const std::string& key, const Value& initializer,
                                     uint32_t flags) {
    Collector::write_barrier(this);
    ClassSlots& slots = mutable_class_slots();
    if (!slots.field_inits) {
        slots.field_inits = ObjectFactory::create_array().release();
    }
    uint32_t n = static_cast<uint32_t>(slots.field_inits->get_length());
    slots.field_inits->set_element(n, Value(key));
    slots.field_inits->set_element(n + 1, initializer);
    // Bit 0: the value it answers takes this field's name, which only a
    // function written anonymously in place does. Bit 1: the field is private.
    slots.field_inits->set_element(n + 2, Value(static_cast<double>(flags)));
    slots.field_keys_ready = false;
    slots.const_fields_state = 0;
    slots.const_fields_from = nullptr;
    slots.const_fields_to.clear();
    // What the instance is about to grow, so its storage is sized once.
    set_construct_slot_hint((n + 3) / 3);
}

void Function::initialize_instance_fields(Context& ctx, Object* instance) const {
    Object* fields = class_slots().field_inits;
    if (!fields || !instance) return;
    // Built by add_field_initializer one element at a time, so it is dense; the
    // reads below skip the per-element type dispatch when that still holds.
    const bool dense = fields->has_only_dense_elements();
    auto element = [&](uint32_t i) { return dense ? fields->get_element_unchecked(i) : fields->get_element(i); };
    uint32_t n = static_cast<uint32_t>(fields->get_length());
    // What each private field is stored under is a property of the class, not of
    // the instance: worked out for the first instance and kept.
    if (!class_slots().field_keys_ready) {
        ClassSlots& mut = const_cast<Function*>(this)->mutable_class_slots();
        mut.field_keys.assign(n / 3, PrivateKey{});
        mut.private_field_count = 0;
        Value brand = get_internal_slot("__private_class_brand__");
        Object* holder = brand.is_object() ? brand.as_object() : nullptr;
        for (uint32_t i = 0; i + 2 < n; i += 3) {
            const Value flags_value = element(i + 2);
            const uint32_t flags = flags_value.is_number() ? static_cast<uint32_t>(flags_value.as_number())
                                                            : static_cast<uint32_t>(flags_value.to_number());
            if (!(flags & 0x2)) continue;
            const Value key_value = element(i);
            mut.field_keys[i / 3] = PrivateKey{reinterpret_cast<uintptr_t>(holder),
                                                NamePool::intern(key_value.is_string() ? key_value.as_string()->str()
                                                                                       : key_value.to_string())};
            mut.private_field_count++;
        }
        mut.field_keys_ready = true;
    }
    const ClassSlots& cached = class_slots();
    if (cached.const_fields_state == 1 && init_const_fields_fast(instance)) return;
    instance->reserve_private_fields(cached.private_field_count);
    // Whether this instance can teach the shapes for the next ones (see const_fields_state).
    bool learning = cached.const_fields_state == 0 && dense && instance->get_type() == Object::ObjectType::Ordinary &&
                    instance->get_shape() && !instance->has_any_descriptor_override();
    Shape* learn_from = learning ? instance->get_shape() : nullptr;
    std::vector<Shape*> learn_to;
    for (uint32_t i = 0; i + 2 < n; i += 3) {
        const Value key_value = element(i);
        std::string key_copy;
        const std::string& key = key_value.is_string() ? key_value.as_string()->str()
                                                       : (key_copy = key_value.to_string());
        const Value init = element(i + 1);
        const Value flags_value = element(i + 2);
        const uint32_t flags = flags_value.is_number() ? static_cast<uint32_t>(flags_value.as_number())
                                                        : static_cast<uint32_t>(flags_value.to_number());
        const bool name_result = (flags & 0x1) != 0;
        // Written with a `#`, not merely spelled with one: a computed key can
        // come to "#m" and is an ordinary property all the same.
        const bool is_private = (flags & 0x2) != 0;
        // A field written with a literal initializer holds the value itself:
        // there is no function to run to find out what 0 or "a" comes to.
        const bool is_constant = (flags & 0x4) != 0;
        Value value;
        if (is_constant) {
            value = init;
        } else if (init.is_function()) {
            value = init.as_function()->call(ctx, {}, Value(instance));
            if (ctx.has_exception()) return;
            // NamedEvaluation: a function written anonymously as the
            // initializer takes the field's name; one that merely came out of
            // it keeps whatever name it has.
            if (name_result && value.is_function()) {
                Function* fn = value.as_function();
                if (fn->get_name().empty() || fn->get_name() == "<arrow>") fn->set_name(key);
            }
        }
        if (is_private) {
            // A private field is a slot of the instance's own, under the key
            // the name resolves to against the object that brands it.
            instance->add_private_field(cached.field_keys[i / 3], value);
            if (learning) { learning = false; const_cast<Function*>(this)->mutable_class_slots().const_fields_state = -1; }
            continue;
        }
        if (learning && (!is_constant || !key_value.is_string() || key.empty() || is_array_index(key))) {
            learning = false;
            const_cast<Function*>(this)->mutable_class_slots().const_fields_state = -1;
        }
        // CreateDataPropertyOrThrow: an earlier field's initializer can have
        // frozen the very object being built, and a derived class's parent can
        // have handed back a Proxy, whose trap has to see each field.
        if (instance->add_default_data_property(key, value)) {
            if (learning) {
                Shape* before = learn_to.empty() ? learn_from : learn_to.back();
                Shape* now = instance->get_shape();
                if (now && now != before && now->slot_count() == before->slot_count() + 1 && !instance->has_any_descriptor_override())
                    learn_to.push_back(now);
                else
                    learning = false;
            }
            continue;
        }
        learning = false;
        PropertyDescriptor d(value, static_cast<PropertyAttributes>(
            PropertyAttributes::Writable | PropertyAttributes::Enumerable |
            PropertyAttributes::Configurable));
        bool ok = (instance->get_type() == Object::ObjectType::Proxy)
                      ? static_cast<Proxy*>(instance)->define_property_trap(Value(key), d)
                      : instance->set_property_descriptor(key, d);
        if (ctx.has_exception()) return;
        if (!ok) {
            ctx.throw_type_error("Cannot define property " + key +
                                 ", object is not extensible");
            return;
        }
    }
    if (learning && learn_to.size() == n / 3) learn_const_fields(learn_from, std::move(learn_to));
}

void Function::initialize_base_instance(Context& ctx, Object* instance) const {
    if (is_derived_ctor() || !instance) return;
    const std::string& base_pm_slot = pm_brand_slot();
    if (!base_pm_slot.empty()) instance->add_private_field(base_pm_slot);
    if (field_initializers()) initialize_instance_fields(ctx, instance);
}

void Function::trace_default(Visitor& v) {
    Object::trace_default(v);
    v.visit_context(closure_context_);
    v.visit_environment(closure_environment_);
    if (has_arrow_this_) v.visit(arrow_this_);
    v.visit_object(prototype_);
    // executable_ is a plain (non-GC) shared_ptr -- ordinary refcounting keeps
    // its owned AST clone alive, no GC pinning needed. Only its compiled
    // chunk holds GC references (constants) that still need tracing.
    // trace_chunks_unconditional also covers suspendable_chunk and every
    // parameter's default/pattern chunk (see FunctionExecutable.h) -- the
    // Generator/Async subclasses' own trace() overrides used to retrace
    // suspendable_chunk again themselves; that line is gone now that this
    // covers it. Deliberately NOT trace_chunks_if_needed's epoch/dirty-gated
    // sibling: this call is already gated by the sticky mark bit on THIS
    // Function cell (trace_default only runs for a freshly-marked-or-
    // remembered instance), and sharing that other stamp with gc_trace_roots
    // was tried and reverted -- see trace_chunks_if_needed's own comment for
    // why (a burst of fresh closures sharing one executable, e.g. an arrow
    // literal re-created on every call of a hot recursive function, would
    // race to consume one shared stamp and starve each other's chance to
    // individually re-affirm reachability).
    if (executable_) {
        executable_->note_closure_reached();
        executable_->trace_chunks_unconditional(v);
    }
    if (NonNativeInstanceData* d = instance_data()) {
        // A cached name resolution points into the environment it was found in, and keeps it as long as the cache lives.
        for (const auto& e : d->feedback.lookup_cache) v.visit_environment(e.env);
        if (d->class_slots) {
            v.visit_object(d->class_slots->home_object);
            v.visit_object(d->class_slots->super_ctor);
            v.visit_object(d->class_slots->private_brands);
            v.visit_object(d->class_slots->field_inits);
        }
    }
}

static Value make_prop_key_value(const std::string& key) {
    if (Symbol::is_symbol_key(key)) {
        if (Symbol* sym = Symbol::find_by_property_key(key)) return Value(sym);
    }
    return Value(key);
}


Object::Object(ObjectType type) {
    set_type(type);

    if (type == ObjectType::Array) {
        // Four, not eight: measured on a 1.4M-cell heap, 115k arrays held an
        // average of 1.5 elements and 94% held three or fewer, so eight slots
        // left about 52 bytes of every block unused. One that grows past four
        // pays a single doubling.
        ensure_elements_capacity(4);
    }
}

Object::~Object() {
    free_butterfly();
}

Object::Object(Object* prototype, ObjectType type) : Object(type) {
    // Must go through one of the two setters, not a direct proto_ write -- they
    // mark `prototype` used_as_prototype(), which the transition-cache relies on
    // for every object ever installed as a prototype, including via this
    // constructor (Object.create(proto), Error-hierarchy bootstrap).
    if (prototype) initialize_prototype_of_new(prototype);
}

void Object::initialize_prototype(Object* prototype) {
    Collector::write_barrier(this);
    proto_ = prototype;
    if (prototype) prototype->mark_used_as_prototype();
    note_shape_facts();
}

void Object::set_prototype(Object* prototype) {
    // The engine's single [[Prototype]]-CHANGE choke point, so bumping here
    // covers every caller (setPrototypeOf, __proto__, class extends, ...).
    initialize_prototype(prototype);
    // Only what a chain passes through can change what a read of it finds: an object that is nobody's prototype has no cache of a read through it, and the caches of
    // reads OF it compare its prototype itself (a different one is a miss). Every other place that moves the epoch asks the same of the object it changes.
    if (used_as_prototype()) note_prototype_changed();
}

bool Object::has_prototype(Object* prototype) const {
    Object* current = proto_;
    while (current) {
        if (current == prototype) {
            return true;
        }
        current = current->get_prototype();
    }
    return false;
}

bool Object::has_property_default(const std::string& key) const {
    if (has_own_property(key)) {
        return true;
    }

    Object* current = proto_;
    while (current) {
        if (current->get_type() == ObjectType::Proxy) {
            // Invoke Proxy has trap for prototype chain traversal
            return static_cast<Proxy*>(current)->has_trap(Value(key));
        }
        if (current->has_own_property(key)) {
            return true;
        }
        current = current->get_prototype();
    }
    return false;
}

bool Object::has_property(const std::string& key) const {
    switch (get_type()) {
        case ObjectType::TypedArray: return static_cast<const TypedArrayBase*>(this)->has_property(key);
        case ObjectType::Proxy: return static_cast<const Proxy*>(this)->has_property(key);
        case ObjectType::Custom: return static_cast<const CustomObjectBase*>(this)->has_property(key);
        default: return has_property_default(key);
    }
}

PrivateKey Object::private_key_from_string(const std::string& spelled) {
    // "#name@<decimal holder>": the last '@' splits it, and only a canonical
    // decimal after it counts, so that turning the key back into a string gives
    // the same string.
    const size_t at = spelled.rfind('@');
    if (at != std::string::npos && at + 1 < spelled.size() && at > 0) {
        const char* digits = spelled.c_str() + at + 1;
        bool canonical = digits[0] != '0';
        for (const char* c = digits; canonical && *c; ++c) canonical = *c >= '0' && *c <= '9';
        if (canonical) {
            return PrivateKey{static_cast<uintptr_t>(std::strtoull(digits, nullptr, 10)),
                              NamePool::intern(std::string_view(spelled.data(), at))};
        }
    }
    return PrivateKey{0, NamePool::intern(spelled)};
}

std::string Object::private_key_to_string(const PrivateKey& key) {
    const std::string& name = NamePool::text(key.name);
    return key.holder ? name + "@" + std::to_string(key.holder) : name;
}

void Object::add_private_field(const std::string& key, const Value& value) {
    add_private_field(private_key_from_string(key), value);
}

void Object::reserve_private_fields(uint32_t count) {
    if (count) ensure_extras().private_fields.reserve(count);
}

void Object::add_private_field(const PrivateKey& key, const Value& value) {
    Collector::write_barrier(this);
    // PrivateFieldAdd: creates the private field slot on this instance.
    // Spec: if object is not extensible, throw TypeError.
    if (!is_extensible()) {
        if (current_context_) {
            current_context_->throw_type_error("Cannot add private field to a non-extensible object");
        }
        return;
    }
    auto& fields = ensure_extras().private_fields;
    for (const PrivateEntry& e : fields) {
        if (e.key == key) {
            // PrivateFieldAdd/PrivateMethodOrAccessorAdd: an existing entry is a TypeError
            // (e.g. the same instance re-entering construction via a return-override trick).
            if (current_context_) {
                current_context_->throw_type_error("Cannot initialize the same private element twice on an object");
            }
            return;
        }
    }
    fields.push_back(PrivateEntry{key, value});
}

std::string Object::find_private_slot_key(const std::string& prefix) const {
    // Raw prefix scan over private storage -- get_own_property_keys hides
    // qualified slots, so resumed-async private resolution can't use it.
    if (RareExtras* e = peek_extras()) {
        for (const PrivateEntry& p : e->private_fields) {
            std::string spelled = private_key_to_string(p.key);
            if (spelled.compare(0, prefix.size(), prefix) == 0) return spelled;
        }
    }
    if (auto* d = descriptors()) {
        std::string found;
        bool has_match = d->find_if(
            [&](const std::string& k, const PropertyDescriptor&) {
                return k.compare(0, prefix.size(), prefix) == 0;
            }, &found);
        if (has_match) return found;
    }
    return std::string();
}

bool Object::get_private_slot_descriptor(const std::string& key, PropertyDescriptor& out) const {
    // Raw descriptor read for a private slot (accessors included); never fires
    // Proxy traps or exotic overrides (e.g. deferred namespace evaluation).
    if (auto* d = descriptors()) {
        auto* it = d->find(key);
        if (it) { out = *it; return true; }
    }
    return false;
}

Value Object::get_private_slot_value(const std::string& key) const {
    // Raw read of a private slot (mirrors has_private_slot's storage order);
    // never fires Proxy traps or accessors.
    if (RareExtras* e = peek_extras(); e && !e->private_fields.empty()) {
        const PrivateKey pk = private_key_from_string(key);
        for (const PrivateEntry& p : e->private_fields) {
            if (p.key == pk) return p.value;
        }
    }
    if (auto* d = descriptors()) {
        auto* it = d->find(key);
        if (it && it->is_data_descriptor()) return it->get_value();
    }
    return Value();
}

void Object::set_private_slot_value(const std::string& key, const Value& value) {
    // Raw write of an EXISTING private slot; never fires Proxy traps.
    Collector::write_barrier(this);
    if (RareExtras* e = peek_extras(); e && !e->private_fields.empty()) {
        const PrivateKey pk = private_key_from_string(key);
        for (PrivateEntry& p : e->private_fields) {
            if (p.key == pk) { p.value = value; return; }
        }
    }
    if (auto* d = descriptors()) {
        auto* it = d->find(key);
        if (it && it->is_data_descriptor()) {
            it->set_value(value);
        }
    }
}

bool Object::has_private_slot(const std::string& key) const {
    // Check if object has a private field/method without the # filter
    if (auto* d = descriptors()) {
        if (d->find(key)) return true;
    }
    if (RareExtras* e = peek_extras(); e && !e->private_fields.empty()) {
        const PrivateKey pk = private_key_from_string(key);
        for (const PrivateEntry& p : e->private_fields) {
            if (p.key == pk) return true;
        }
    }
    return false;
}

bool Object::has_own_property_default(const std::string& key) const {
    // Private storage is never exposed as an own property (spec: private slot
    // semantics). All of it is internally shaped: qualified slots ("#x@ptr")
    // or brand slots ("#[[pm:ptr]]"). A bare "#x" own property can only come
    // from an ordinary computed key (e.g. `["#x"] = 1`) and stays observable.
    if (!key.empty() && key[0] == '#' &&
        (key.find('@') != std::string::npos || (key.size() > 2 && key[1] == '[' && key[2] == '['))) {
        return false;
    }

    if (this->get_type() == ObjectType::Proxy) {
        // with-statement scope lookups deliberately rely on this calling the "has" trap, not getOwnPropertyDescriptor.
        return const_cast<Proxy*>(static_cast<const Proxy*>(this))->has_trap(make_prop_key_value(key));
    }

    if (auto* d = descriptors()) {
        if (d->find(key)) {
            return true;
        }
    }

    uint32_t index;
    if (is_array_index(key, &index)) {
        auto* de = deleted_elements();
        if (index < elements_length() && !(de && de->count(index) > 0)) {
            return true;
        }
        // Not in elements_ (or a hole there) -- may still live in sparse_overflow_.
        auto* so = sparse_overflow();
        return so && so->count(index) > 0;
    }

    return has_shape_slot(key);
}

bool Object::has_own_property(const std::string& key) const {
    // Virtual, like a Function's name/length: real but never stored as a
    // property, so every reflective path has to answer for it explicitly.
    if (get_type() == ObjectType::Array && key == "length") return true;
    switch (get_type()) {
        case ObjectType::Function: return static_cast<const Function*>(this)->has_own_property(key);
        case ObjectType::TypedArray: return static_cast<const TypedArrayBase*>(this)->has_own_property(key);
        case ObjectType::Custom: return static_cast<const CustomObjectBase*>(this)->has_own_property(key);
        default: return has_own_property_default(key);
    }
}


Value Object::get_property(const std::string& key) const {
    switch (get_type()) {
        case ObjectType::Function: return static_cast<const Function*>(this)->get_property(key);
        case ObjectType::TypedArray: return static_cast<const TypedArrayBase*>(this)->get_property(key);
        case ObjectType::Proxy: return static_cast<const Proxy*>(this)->get_property(key);
        case ObjectType::ArrayBuffer: return static_cast<const ArrayBuffer*>(this)->get_property(key);
        case ObjectType::DataView: return static_cast<const DataView*>(this)->get_property(key);
        case ObjectType::Map: return static_cast<const Map*>(this)->get_property(key);
        case ObjectType::Set: return static_cast<const Set*>(this)->get_property(key);
        case ObjectType::Custom: return static_cast<const CustomObjectBase*>(this)->get_property(key);
        default: return get_property_default(key);
    }
}

Value Object::get_property_default(const std::string& key) const {
    if (this->get_type() == ObjectType::Proxy) {
        return const_cast<Proxy*>(static_cast<const Proxy*>(this))->get_trap(make_prop_key_value(key));
    }

    if (this->get_type() == ObjectType::Function) {
        const Function* func = static_cast<const Function*>(this);

        if (key == "name") {
            return Value(func->get_name());
        }
        if (key == "length") {
            PropertyDescriptor desc = get_property_descriptor(key);
            if (desc.has_value() && desc.is_data_descriptor()) {
                return desc.get_value();
            }
            if (has_own_property(key)) {
                return Value(static_cast<double>(func->get_arity()));
            }
            return Value();
        }

        // call, apply, bind are now handled via Function.prototype
        // No need for special handling here anymore

        if (has_own_property(key)) {
            return get_own_property(key);
        }
    }

    if (this->get_type() == ObjectType::ArrayBuffer) {
        const ArrayBuffer* buffer = static_cast<const ArrayBuffer*>(this);

        if (key == "byteLength") {
            return Value(static_cast<double>(buffer->byte_length()));
        }
        if (key == "maxByteLength") {
            return Value(static_cast<double>(buffer->max_byte_length()));
        }
        if (key == "resizable") {
            return Value(buffer->is_resizable());
        }
        if (key == "_isArrayBuffer") {
            return Value(true);
        }

        if (has_own_property(key)) {
            return get_own_property(key);
        }
    }
    
    if (this->get_type() == ObjectType::TypedArray) {
        const TypedArrayBase* typed_array = static_cast<const TypedArrayBase*>(this);
        
        // Only a canonical numeric index reaches the buffer. strtoul used to
        // stand in for that test and accepted everything it happens to parse,
        // so "01", " 1" and "+1" each read an element that the spec says is an
        // ordinary property lookup, answering undefined off the prototype.
        double num_idx;
        if (TypedArrayBase::canonical_numeric_index(key, num_idx)) {
            if (!typed_array->is_valid_integer_index(num_idx)) return Value();
            return typed_array->get_element(static_cast<size_t>(num_idx));
        }
        
        if (key == "length") {
            // defineProperty can shadow "length" with an own property; that wins.
            auto* d = descriptors();
            if (d && d->count(key)) return get_own_property(key);
            if (has_shape_slot(key)) return get_own_property(key);
            return Value(static_cast<double>(typed_array->length()));
        }
        if (key == "byteLength") {
            return Value(static_cast<double>(typed_array->byte_length()));
        }
        if (key == "byteOffset") {
            return Value(static_cast<double>(typed_array->byte_offset()));
        }
        if (key == "buffer") {
            return Value(typed_array->buffer());
        }
        if (key == "BYTES_PER_ELEMENT") {
            return Value(static_cast<double>(typed_array->bytes_per_element()));
        }
        
        // has_own_property avoids re-firing an own accessor that legitimately returns undefined.
        if (has_own_property(key)) {
            return get_own_property(key);
        }
    }

    if (this->get_type() == ObjectType::Array) {
        // Special case: length is always computed, not from prototype
        if (key == "length") {
            return Value(static_cast<double>(get_length()));
        }

        if (has_own_property(key)) {
            return get_own_property(key);
        }

        // Check prototype chain for overridden methods (e.g. a subclass's own "map").
        Object* current = proto_;
        while (current) {
            if (current->has_own_property(key)) {
                return current->get_own_property(key);
            }
            current = current->get_prototype();
        }

        // Already walked the whole chain above: don't fall through to the generic
        // walk below, which would re-invoke any inherited accessor a second time.
        return Value();
    }
    
    Value result = get_own_property(key);
    if (!result.is_undefined()) {
        return result;
    }
    // An own accessor property with no getter legitimately yields undefined --
    // that must NOT fall through to the prototype chain (spec [[Get]] stops at
    // the first own property, calling its getter or returning undefined if none).
    if (has_own_property(key)) {
        return Value();
    }

    const Object* original_receiver = this;
    Object* current = proto_;
    while (current) {
        // When prototype is a Proxy, invoke its get trap with the original receiver
        if (current->get_type() == ObjectType::Proxy) {
            Value receiver_val = original_receiver->is_function()
                ? Value(const_cast<Function*>(static_cast<const Function*>(original_receiver)))
                : Value(const_cast<Object*>(original_receiver));
            return static_cast<Proxy*>(current)->get_trap(Value(key), receiver_val);
        }
        // Inherited accessors must be called with the original receiver as `this`, not the prototype.
        if (auto* d = current->descriptors()) {
            auto* desc_it = d->find(key);
            if (desc_it) {
                const PropertyDescriptor& desc = *desc_it;
                if (desc.is_accessor_descriptor() && desc.has_getter()) {
                    Function* getter_fn = as_function(desc.get_getter());
                    if (getter_fn && current_context_) {
                        Value recv = original_receiver->is_function()
                            ? Value(const_cast<Function*>(static_cast<const Function*>(original_receiver)))
                            : Value(const_cast<Object*>(original_receiver));
                        return getter_fn->call(*current_context_, {}, recv);
                    }
                }
            }
        }
        // Same reasoning for an accessor living in current's shape_slots_
        // (add_accessor_shape_property_cached) instead of descriptors_ --
        // must still invoke with original_receiver, not current, as `this`.
        if (current->shape_ && current->shape_->is_accessor_slot(key)) {
            int32_t idx = current->shape_->find_slot(key);
            Object* getter = as_object_like(*current->shape_slot_ptr(idx));
            Function* getter_fn = getter ? as_function(getter) : nullptr;
            if (getter_fn && current_context_) {
                Value recv = original_receiver->is_function()
                    ? Value(const_cast<Function*>(static_cast<const Function*>(original_receiver)))
                    : Value(const_cast<Object*>(original_receiver));
                return getter_fn->call(*current_context_, {}, recv);
            }
            return Value(); // setter-only accessor: undefined, don't fall through to get_own_property
        }
        // A host object in the chain answers for its own properties (a named properties object's names), which
        // the plain own-property read does not know.
        if (current->get_type() == ObjectType::Custom && current->has_own_property(key)) {
            return current->get_property(key);
        }
        result = current->get_own_property(key);
        if (!result.is_undefined()) {
            return result;
        }
        current = current->get_prototype();
    }

    return Value();
}

Value Object::get_own_property(const std::string& key) const {
    // Virtual, so nothing below finds it -- and a prototype-chain read walks
    // through here, not through get_property_default's Array branch.
    if (get_type() == ObjectType::Array && key == "length") {
        return Value(static_cast<double>(get_length()));
    }
    uint32_t index;
    if (is_array_index(key, &index)) {
        // Check descriptors first (handles accessor properties like get "0"(){...})
        if (auto* d = descriptors()) {
            auto* desc_it = d->find(key);
            if (desc_it) {
                const PropertyDescriptor& desc = *desc_it;
                if (desc.is_accessor_descriptor()) {
                    if (desc.has_getter()) {
                        Object* getter = desc.get_getter();
                        if (getter && current_context_) {
                            Function* getter_fn = as_function(getter);
                            if (getter_fn) {
                                return getter_fn->call(*current_context_, {}, Value(const_cast<Object*>(this)));
                            }
                        }
                    }
                    return Value(); // setter-only accessor: undefined, don't walk prototype
                }
                if (desc.is_data_descriptor()) {
                    return desc.get_value();
                }
            }
        }
        // get_element()'s fallback walks the prototype chain, which breaks own-only
        // semantics here -- skip it except for TypedArray/Arguments, whose own-element
        // handling lives only in get_element().
        if (get_type() == ObjectType::TypedArray || get_type() == ObjectType::Arguments) {
            return get_element(index);
        }
        auto* de = deleted_elements();
        bool is_hole = de && de->count(index) > 0;
        if (index < elements_length() && !is_hole) {
            return (*element_ptr(index));
        }
        if (auto* so = sparse_overflow()) {
            auto it = so->find(index);
            if (it != so->end()) return it->second;
        }
        return Value();
    }


    // Check accessor descriptors BEFORE shape: shape stores Value() placeholder for them.
    // Data descriptors are checked AFTER shape since shape holds the live value for those.
    if (auto* d = descriptors()) {
        auto* desc_it = d->find(key);
        if (desc_it && desc_it->is_accessor_descriptor()) {
            const PropertyDescriptor& desc = *desc_it;
            if (desc.has_getter()) {
                if (key == "cookie") {
                    return Value(std::string(""));
                }
                Object* getter = desc.get_getter();
                if (getter) {
                    Function* getter_fn = as_function(getter);
                    if (getter_fn) {
                        if (current_context_) {
                            return getter_fn->call(*current_context_, {}, Value(const_cast<Object*>(this)));
                        }
                        if (this->is_function()) {
                            return Value(const_cast<Function*>(static_cast<const Function*>(this)));
                        }
                        return Value(const_cast<Object*>(this));
                    }
                }
            }
            return Value(); // accessor with no getter
        }
    }

    // An accessor installed via the object-literal/class fast path
    // (add_accessor_shape_property_cached) has no descriptors_ entry at
    // all -- its getter/setter Values live directly in this pair of shape
    // slots. Must be checked before find_shape_slot() below, which would
    // otherwise return the raw getter Value instead of its call result.
    if (shape_ && shape_->is_accessor_slot(key)) {
        int32_t idx = shape_->find_slot(key);
        Object* getter = as_object_like(*shape_slot_ptr(idx));
        if (getter && current_context_) {
            Function* getter_fn = as_function(getter);
            if (getter_fn) {
                return getter_fn->call(*current_context_, {}, Value(const_cast<Object*>(this)));
            }
        }
        return Value(); // setter-only accessor: undefined
    }

    if (const Value* slot = find_shape_slot(key)) {
        return *slot;
    }

    if (auto* d = descriptors()) {
        auto* desc_it = d->find(key);
        if (desc_it && desc_it->is_data_descriptor()) {
            return desc_it->get_value();
        }
    }

    // Overflow-stored own properties (has_own_property already reports them;
    // the array-index path above checks sparse_overflow_ too).
    if (auto* so = sparse_overflow()) {
        uint32_t overflow_index;
        if (is_array_index(key, &overflow_index)) {
            auto it = so->find(overflow_index);
            if (it != so->end()) return it->second;
        }
    }

    return Value();
}

Value Object::get_property(const Value& key) const {
    return get_property(key.to_property_key());
}

// ArraySetLength's ToUint32(value)/ToNumber(value) pair: two separate ToPrimitive
// conversions of the same value, mismatching (NaN, negative, non-integer, > 2^32-1)
// iff the length is invalid. Returns false (and leaves an exception set) on throw.
static bool array_set_length_coerce(Context* ctx, const Value& value, double& out_length) {
    double number_len = value.to_number();
    if (ctx && ctx->has_exception()) return false;
    double uint32_len = value.to_number();
    if (ctx && ctx->has_exception()) return false;
    if (std::isfinite(uint32_len)) {
        uint32_len = std::fmod(std::trunc(uint32_len), 4294967296.0);
        if (uint32_len < 0) uint32_len += 4294967296.0;
    } else {
        uint32_len = 0.0;
    }
    if (uint32_len != number_len) {
        if (ctx) ctx->throw_range_error("Invalid array length");
        return false;
    }
    out_length = uint32_len;
    return true;
}

namespace {
// "Protector" cell, V8's term for a one-way validity flag guarding a fast
// path that a rarely-used mutation would invalidate. Here: array spread may
// bulk-copy a plain Array (skipping the iterator protocol, which costs an
// iterator object plus a result object and a next() call PER ELEMENT) only
// while nothing has redefined how arrays iterate. Cleared forever the first
// time anything writes an @@iterator anywhere (covering both
// Array.prototype and per-instance shadowing) or patches any realm's
// %ArrayIteratorPrototype%.next. Real code never does either, so the fast
// path effectively always holds; when it does not, correctness wins.
//
// Two protectors are thread-wide (this one and instanceof's): their fast paths
// do not ask which realm an object came from, so a write in any realm has to
// clear them for all. The RegExp and Promise ones are per realm (see Realm):
// their fast paths compare the object's prototype with the running realm's
// watched one, so another realm's objects simply take the slow path.
constinit thread_local bool g_array_iterator_intact = true;
constinit thread_local bool g_has_instance_intact = true;
// (Beside it, in the same aligned pair: whether any Proxy was ever made, by any thread. The optimizing tier's inline `instanceof` reads both as one
// 16-bit word: with neither set, it walks a chain without asking at each object whether it is a proxy, whose [[GetPrototypeOf]] is a trap.)
struct alignas(2) InstanceofWords { std::atomic<bool> has_instance_broken{false}; std::atomic<bool> proxy_made{false}; };
InstanceofWords g_instanceof_words;
std::atomic<bool>& g_has_instance_broken_anywhere = g_instanceof_words.has_instance_broken;
constinit thread_local uint32_t g_protector_init_depth = 0;   // (inside a realm's setup, which defines Function.prototype[Symbol.hasInstance] itself)
// Nothing named "return" was written to a realm's return_watch objects since they were found without one.
constinit thread_local bool g_iter_return_intact = true;

// 1024 bits over the watched objects' addresses (a handful per realm), so that
// the check every property write makes costs one load, a shift and a mask. A false
// positive only means the slower comparison against each realm's watched pointers.
constinit thread_local uint64_t g_watch_filter[16] = {};
inline size_t watch_slot(const Object* p) { return (reinterpret_cast<uintptr_t>(p) >> 4) & 1023; }
inline void watch_filter_add(const Object* p) {
    if (!p) return;
    size_t slot = watch_slot(p);
    g_watch_filter[slot >> 6] |= uint64_t(1) << (slot & 63);
}
inline bool maybe_watched(const Object* p) {
    size_t slot = watch_slot(p);
    return (g_watch_filter[slot >> 6] >> (slot & 63)) & 1;
}

// A write to an object that may be one some realm watches.
void note_watched_write(const Object* target, const std::string& key) {
    for (Engine* engine : Engine::all_engines()) {
        Realm* realm = engine->realm();
        if (!realm) continue;
        if (g_iter_return_intact && key.size() == 6 && key == "return") {
            for (Object* w : realm->return_watch) if (w == target) g_iter_return_intact = false;
        }
        if (target == realm->watched_array_iterator_proto && key == "next") {
            g_array_iterator_intact = false;
        }
        // Array.prototype's own @@iterator, replaced or removed (see note_protector_write).
        if (target == realm->array_proto && key.size() == Symbol::ITERATOR.size() && key == Symbol::ITERATOR) {
            g_array_iterator_intact = false;
        }
        if (realm->string_iter_intact && target == realm->string_iterator_proto && (key == "next" || key == "return")) {
            realm->string_iter_intact = false;
        }
        // RegExp.prototype's exec, its flags getter, and the eight accessors that
        // getter reads. A replace that skips building a match object reads none of
        // them and asks the pattern itself instead, so it may only be taken while
        // every one still says what the general path would have read -- deleting
        // one counts too, since the general path then reads something else.
        if (realm->regexp_proto_intact && target == realm->watched_regexp_proto) {
            static const char* const kWatched[] = {
                "exec", "flags", "hasIndices", "global", "ignoreCase",
                "multiline", "dotAll", "unicode", "unicodeSets", "sticky",
                "\xFF" "Symbol.match", "\xFF" "Symbol.matchAll", "\xFF" "Symbol.replace", "\xFF" "Symbol.search", "\xFF" "Symbol.split", "constructor",
            };
            for (const char* w : kWatched) {
                if (key == w) { realm->regexp_proto_intact = false; break; }
            }
        }
        // %RegExp%[Symbol.species]: what split's SpeciesConstructor reads.
        if (realm->regexp_proto_intact && realm->watched_regexp_ctor && target == realm->watched_regexp_ctor && key == Symbol::SPECIES) realm->regexp_proto_intact = false;
        // Promise.prototype.constructor (species_constructor's first read) or
        // Promise[Symbol.species] (its second, an accessor call) redefined.
        if (realm->array_species_intact &&
            ((target == realm->array_proto && key == "constructor") ||
             (target == realm->watched_array_ctor && key == Symbol::SPECIES))) {
            realm->array_species_intact = false;
        }
        if (realm->promise_species_intact &&
            ((target == realm->watched_promise_proto && key == "constructor") ||
             (target == realm->watched_promise_ctor && key == Symbol::SPECIES))) {
            realm->promise_species_intact = false;
        }
    }
}

// Both checks lead with a length test so the common case costs a compare.
inline void note_protector_write(const Object* target, const std::string& key) {
    // What the iteration of an array can find for @@iterator, while it is one whose prototype is its realm's Array.prototype (the fast paths ask that
    // of it, see Object::array_iterates_plainly): an own one of its own, or Array.prototype's. So only a write of the name to an array, or to an
    // Array.prototype (a watched object, see note_watched_write), is one. A write of it anywhere else -- the @@iterator of a class of a page, or
    // of the bindings of an embedder (URLSearchParams.prototype), which every page has -- left every array of the thread on the slow path.
    if (g_array_iterator_intact && target->get_type() == Object::ObjectType::Array && key.size() == Symbol::ITERATOR.size() && key == Symbol::ITERATOR) {
        g_array_iterator_intact = false;
    }
    // Symbol.hasInstance written anywhere -- own a specific function
    // (per-instance shadowing) or Function.prototype itself.
    if (g_has_instance_intact && key.size() == Symbol::HAS_INSTANCE.size() &&
        key == Symbol::HAS_INSTANCE) {
        g_has_instance_intact = false;
        if (g_protector_init_depth == 0) g_has_instance_broken_anywhere.store(true, std::memory_order_relaxed);
    }
    if (maybe_watched(target)) note_watched_write(target, key);
}
}  // namespace

void Function::learn_const_fields(Shape* from, std::vector<Shape*>&& to) const {
    ClassSlots& slots = const_cast<Function*>(this)->mutable_class_slots();
    slots.const_fields_from = from;
    slots.const_fields_to = std::move(to);
    slots.const_fields_state = 1;
}

// The fields of a class that has only public, literal ones, for an instance that starts at the shape the first one
// started at: each is the same new data property add_default_data_property would add, in the shape it went to then.
bool Function::init_const_fields_fast(Object* instance) const {
    const ClassSlots& s = class_slots();
    Object* fields = s.field_inits;
    if (instance->get_type() != ObjectType::Ordinary || instance->get_shape() != s.const_fields_from ||
        instance->has_any_descriptor_override() || !instance->is_extensible() || !fields->has_only_dense_elements())
        return false;
    const uint32_t m = static_cast<uint32_t>(s.const_fields_to.size());
    if (static_cast<uint32_t>(fields->get_length()) != m * 3) return false;
    Collector::write_barrier(instance);
    for (uint32_t i = 0; i < m; i++) {
        const Value key_value = fields->get_element_unchecked(i * 3);
        const std::string& key = key_value.as_string()->str();
        note_protector_write(instance, key);
        instance->add_shape_property_cached(key, fields->get_element_unchecked(i * 3 + 1), s.const_fields_to[i]);
    }
    return true;
}

Object::ProtectorInitScope::ProtectorInitScope()
    : array_iterator_intact_(g_array_iterator_intact), has_instance_intact_(g_has_instance_intact) { g_protector_init_depth++; }

Object::ProtectorInitScope::~ProtectorInitScope() {
    g_array_iterator_intact = array_iterator_intact_;
    g_has_instance_intact = has_instance_intact_;
    g_protector_init_depth--;
    if (!g_has_instance_intact) g_has_instance_broken_anywhere.store(true, std::memory_order_relaxed);
}

bool Object::array_iterator_protector_intact() { return g_array_iterator_intact; }
bool Object::array_iterates_plainly(const Object* a) {
    if (!g_array_iterator_intact || a->get_type() != ObjectType::Array) return false;
    const Realm* realm = g_current_realm;
    return realm && realm->array_proto && a->get_prototype() == realm->array_proto;
}

// An array walked by index stands in for the Array Iterator that would have walked it, so closing it means looking `return`
// up on that iterator: %ArrayIteratorPrototype%, %IteratorPrototype%, Object.prototype. Where the array itself is the
// iterator a custom @@iterator made, it is looked up on the array: Array.prototype, Object.prototype. Neither finds one
// while none of the four has it and the chains are the ones they were made with, and the array has none of its own; the
// four are looked at once, then watched for a write of that name.
// The realm's return_watch, found once: false while it cannot be (setup not finished) or once something on it has a `return`.
static bool return_watch_ready(Realm& realm) {
    Object* aip = realm.watched_array_iterator_proto;
    if (!aip) return false;
    Object** w = realm.return_watch;
    if (!w[0]) {
        Object* ip = aip->get_prototype();
        Object* arp = ObjectFactory::get_array_prototype();
        Object* op = ObjectFactory::get_object_prototype();
        if (!ip || !arp || !op) return false;
        for (Object* o : {aip, ip, arp, op}) {
            if (o->get_type() == Object::ObjectType::Proxy || o->has_own_property("return")) { g_iter_return_intact = false; return false; }
        }
        w[0] = aip; w[1] = ip; w[2] = arp; w[3] = op;
        for (int i = 0; i < 4; i++) watch_filter_add(w[i]);
    }
    return true;
}

bool Object::string_iteration_plain() {
    if (!g_iter_return_intact) return false;
    Realm& realm = current_realm();
    if (!realm.string_iter_intact || !return_watch_ready(realm) || !g_iter_return_intact) return false;
    Object** w = realm.return_watch;
    const Object* sip = realm.string_iterator_proto;
    return sip && sip->get_prototype() == w[1] && w[1]->get_prototype() == w[3] && w[3]->get_prototype() == nullptr;
}

void Object::watch_string_iterator_prototype(Object* proto) {
    Realm& realm = current_realm();
    realm.string_iter_intact = proto && proto == realm.string_iterator_proto && proto->get_type() != ObjectType::Proxy && !proto->has_own_property("return");
    watch_filter_add(proto);
}

bool Object::array_close_is_noop(const Object* a) {
    if (!g_iter_return_intact || a->get_type() != ObjectType::Array) return false;
    Realm& realm = current_realm();
    Object* aip = realm.watched_array_iterator_proto;
    if (!return_watch_ready(realm)) return false;
    Object** w = realm.return_watch;
    if (w[0] != aip || a->get_prototype() != w[2]) return false;
    if (aip->get_prototype() != w[1] || w[1]->get_prototype() != w[3] || w[2]->get_prototype() != w[3] || w[3]->get_prototype() != nullptr) return false;
    // has_own_property for an Array, without building the key each time: "return" is no index and no "length".
    static const std::string kReturn("return");
    if (auto* d = a->descriptors(); d && d->find(kReturn)) return false;
    return !a->has_shape_slot(kReturn);
}
bool Object::regexp_proto_protector_intact() { return current_realm().regexp_proto_intact; }
Object* Object::watched_regexp_prototype() { return current_realm().watched_regexp_proto; }
void Object::watch_regexp_prototype(Object* proto, Object* ctor) {
    Realm& realm = current_realm();
    realm.watched_regexp_proto = proto;
    realm.watched_regexp_ctor = ctor;
    if (ctor) watch_filter_add(ctor);
    realm.regexp_proto_intact = proto != nullptr;
    watch_filter_add(proto);
    static const char* const kSymbols[5] = {"\xFF" "Symbol.match", "\xFF" "Symbol.matchAll", "\xFF" "Symbol.replace", "\xFF" "Symbol.search", "\xFF" "Symbol.split"};
    for (int i = 0; i < 5; i++) {
        Object* m = nullptr;
        if (proto) {
            const Value v = proto->get_property(kSymbols[i]);
            if (v.is_function()) m = v.as_function();
        }
        realm.regexp_symbol_methods[i] = m;
    }
}
Object* Object::watched_regexp_symbol_method(int which) { return current_realm().regexp_symbol_methods[which]; }
void Object::watch_array_iterator_prototype(Object* proto) {
    current_realm().watched_array_iterator_proto = proto;
    watch_filter_add(proto);
}

bool Object::has_instance_protector_intact() { return g_has_instance_intact; }
const bool* Object::has_instance_broken_anywhere_addr() {
    static_assert(sizeof(std::atomic<bool>) == 1 && std::atomic<bool>::is_always_lock_free);
    static_assert(offsetof(InstanceofWords, proxy_made) == 1 && sizeof(InstanceofWords) == 2);
    return reinterpret_cast<const bool*>(&g_instanceof_words.has_instance_broken);
}
void Object::note_proxy_made() { if (!g_instanceof_words.proxy_made.load(std::memory_order_relaxed)) g_instanceof_words.proxy_made.store(true, std::memory_order_relaxed); }

bool Object::promise_species_protector_intact() { return current_realm().promise_species_intact; }
Object* Object::watched_promise_prototype() { return current_realm().watched_promise_proto; }
Object* Object::watched_promise_constructor() { return current_realm().watched_promise_ctor; }
void Object::watch_promise_species(Object* promise_ctor, Object* promise_proto) {
    Realm& realm = current_realm();
    realm.watched_promise_ctor = promise_ctor;
    realm.watched_promise_proto = promise_proto;
    realm.promise_species_intact = promise_ctor != nullptr && promise_proto != nullptr;
    watch_filter_add(promise_ctor);
    watch_filter_add(promise_proto);
}

bool Object::array_species_protector_intact() { return current_realm().array_species_intact; }
void Object::watch_array_species(Object* array_ctor) {
    Realm& realm = current_realm();
    realm.watched_array_ctor = array_ctor;
    realm.array_species_intact = array_ctor != nullptr && realm.array_proto != nullptr;
    watch_filter_add(array_ctor);
    watch_filter_add(realm.array_proto);
}

void Object::rebuild_protector_filter() {
    for (uint64_t& word : g_watch_filter) word = 0;
    for (Engine* engine : Engine::all_engines()) {
        Realm* realm = engine->realm();
        if (!realm) continue;
        watch_filter_add(realm->watched_array_iterator_proto);
        for (Object* w : realm->return_watch) watch_filter_add(w);
        watch_filter_add(realm->watched_regexp_proto);
        watch_filter_add(realm->watched_promise_proto);
        watch_filter_add(realm->watched_promise_ctor);
        watch_filter_add(realm->watched_array_ctor);
        watch_filter_add(realm->array_proto);
    }
}

bool Object::set_property(const std::string& key, const Value& value, PropertyAttributes attrs) {
    note_protector_write(this, key);
    switch (get_type()) {
        case ObjectType::Function: return static_cast<Function*>(this)->set_property(key, value, attrs);
        case ObjectType::TypedArray: return static_cast<TypedArrayBase*>(this)->set_property(key, value, attrs);
        case ObjectType::Proxy: return static_cast<Proxy*>(this)->set_property(key, value, attrs);
        case ObjectType::Custom: return static_cast<CustomObjectBase*>(this)->set_property(key, value, attrs);
        default: return set_property_default(key, value, attrs);
    }
}

// ToPrimitive(this, hint). Declared for a long time and never defined, so the
// only callers were the ones that hand-rolled it. @@toPrimitive wins when
// present; otherwise the two ordinary orders are toString-then-valueOf for the
// string hint and valueOf-then-toString for the others.
Value Object::to_primitive(const std::string& hint) const {
    if (!current_context_) return Value(const_cast<Object*>(this));
    return to_primitive(*current_context_, hint);
}

Value Object::to_primitive(Context& ctx_ref, const std::string& hint) const {
    Context* ctx = &ctx_ref;
    Object* self = const_cast<Object*>(this);

    Symbol* to_prim_sym = Symbol::get_well_known(Symbol::TO_PRIMITIVE);
    if (to_prim_sym) {
        Value to_prim = self->get_property(to_prim_sym->to_property_key());
        if (ctx->has_exception()) return Value();
        if (to_prim.is_function()) {
            const std::string& h = hint.empty() ? std::string("default") : hint;
            Value r = to_prim.as_function()->call(*ctx, {Value(h)}, Value(self));
            if (ctx->has_exception()) return Value();
            if (!r.is_object() && !r.is_function()) return r;
            ctx->throw_type_error("Cannot convert object to primitive value");
            return Value();
        }
        if (!to_prim.is_undefined() && !to_prim.is_null()) {
            ctx->throw_type_error("Symbol.toPrimitive is not a function");
            return Value();
        }
    }

    return ordinary_to_primitive(*ctx, hint);
}

Value Object::ordinary_to_primitive(Context& ctx, const std::string& hint) const {
    Object* self = const_cast<Object*>(this);
    const char* order[2] = {"valueOf", "toString"};
    if (hint == "string") { order[0] = "toString"; order[1] = "valueOf"; }
    for (const char* name : order) {
        Value fn = self->get_property(name);
        if (ctx.has_exception()) return Value();
        if (!fn.is_function()) continue;
        Value r = fn.as_function()->call(ctx, {}, Value(self));
        if (ctx.has_exception()) return Value();
        if (!r.is_object() && !r.is_function()) return r;
    }
    ctx.throw_type_error("Cannot convert object to primitive value");
    return Value();
}

// Everything ArraySetLength does once the new length is a number. The
// caller owns the coercion, which is observable through valueOf and must
// run exactly once however the write was spelled.
bool Object::has_plain_array_length() const {
    if (get_type() != ObjectType::Array) return false;
    auto* d = descriptors();
    return !d || !d->find("length");
}

bool Object::set_array_length_coerced(uint32_t new_length) {

    uint32_t old_length = static_cast<uint32_t>(elements_length());

    if (new_length < old_length) {
        // ArraySetLength 10.4.2.4 step 16: elements go from the end down,
        // and the walk stops at the first one that refuses to be deleted --
        // length settles just above it rather than truncating past it.
        // Only an array that has per-index descriptors can refuse, so the
        // ordinary case skips the walk entirely.
        bool reached_target = true;
        if (has_index_descriptor()) {
            // Step 16 deletes the elements one at a time from the end, so an
            // index carrying a descriptor is really removed rather than just
            // truncated away, and the walk stops at the first refusal.
            for (uint32_t i = old_length; i-- > new_length; ) {
                if (!delete_property(std::to_string(i))) {
                    new_length = i + 1;
                    reached_target = false;
                    break;
                }
            }
            if (!reached_target) {
                // Partial progress still stands -- length settles just above
                // the element that refused -- but the operation reports
                // failure, which is what makes defineProperty throw.
                if (new_length < old_length) resize_elements(new_length);
                ensure_butterfly_extras().array_length = new_length;
                if (auto* d = descriptors()) {
                    if (auto* it = d->find("length")) it->set_value(Value(static_cast<double>(new_length)));
                }
                return false;
            }
        }
        resize_elements(new_length);
    }
    // (Elements far past the others are kept by number, outside the elements: the new length may cut them off while every element stays.)
    if (auto* so = sparse_overflow()) {
        for (auto it = so->begin(); it != so->end();) {
            if (it->first >= new_length) {
                erase_extra_property_order(std::to_string(it->first));
                it = so->erase(it);
            } else {
                ++it;
            }
        }
    }
    Value length_value(static_cast<double>(new_length));
    invalidate_dense();

    // The header is the store; a descriptor only exists when defineProperty
    // recorded an attribute the header cannot carry, and then it has to be
    // kept in step.
    ensure_butterfly_extras().array_length = new_length;
    if (auto* d = descriptors()) {
        if (auto* it = d->find("length")) it->set_value(length_value);
    }
    // get_property_descriptor() checks descriptors_ first -- keep it in sync or it
    // keeps reporting the pre-update length.
    if (auto* d = descriptors()) {
        auto* it = d->find("length");
        if (it) {
            it->set_value(length_value);
        }
    }
    return true;
    return true;
}

bool Object::set_property_default(const std::string& key, const Value& value, PropertyAttributes attrs) {
    Collector::write_barrier(this);
    if (get_type() == ObjectType::Array && key == "length") {
        // Coerce (can throw/run side effects) before the [[Writable]] check, not after.
        double length_double;
        if (!array_set_length_coerce(current_context_, value, length_double)) return false;

        if (auto* d = descriptors()) {
            auto* it = d->find("length");
            if (it && it->has_writable() && !it->is_writable()) {
                return false;
            }
        }

        return set_array_length_coerced(static_cast<uint32_t>(length_double));
    }

    uint32_t index;
    if (is_array_index(key, &index)) {
        // [[Set]] must check the prototype chain for an inherited accessor first. Scoped to
        // Array only: plain-object literals ({0: x, ...}) also reach set_property() for
        // CreateDataProperty-style init and must not trigger this.
        // Check if own property at this index is an accessor -- must call setter or return false.
        auto* d0 = descriptors();
        if (has_own_property(key) && d0 && d0->count(key)) {
            const PropertyDescriptor& own_pd = (*d0)[key];
            if (own_pd.is_accessor_descriptor()) {
                Object* setter = own_pd.get_setter();
                if (!setter) return false;
                if (current_context_) {
                    Function* setter_fn = as_function(setter);
                    if (setter_fn) setter_fn->call(*current_context_, {value}, Value(this));
                }
                return true;
            }
        }
        if (get_type() == ObjectType::Array && !has_own_property(key) && proto_) {
            Object* proto = proto_;
            while (proto) {
                if (proto->get_type() == ObjectType::Proxy) {
                    return static_cast<Proxy*>(proto)->set_trap(Value(key), Value(value), Value(this));
                }
                if (proto->has_own_property(key)) {
                    PropertyDescriptor pd = proto->get_property_descriptor(key);
                    if (pd.is_accessor_descriptor()) {
                        Object* setter = pd.get_setter();
                        if (!setter) return false; // no setter (incl. {set: undefined})
                        if (current_context_) {
                            Function* setter_fn = as_function(setter);
                            if (setter_fn) setter_fn->call(*current_context_, {value}, Value(this));
                        }
                        return true;
                    }
                    break; // own data property on prototype: normal shadowing write below
                }
                proto = proto->get_prototype();
            }
        }
        return set_element(index, value);
    }

    bool prop_exists = has_own_property(key);
    // If property does not exist on this object, check if a Proxy ancestor has a set trap
    if (!prop_exists) {
        Object* current = proto_;
        while (current) {
            if (current->get_type() == ObjectType::Proxy) {
                Value receiver_val = this->is_function()
                    ? Value(const_cast<Function*>(static_cast<const Function*>(this)))
                    : Value(const_cast<Object*>(this));
                static_cast<Proxy*>(current)->set_trap(Value(key), value, receiver_val);
                return true;
            }
            if (current->has_own_property(key)) break;
            current = current->get_prototype();
        }
    }
    // Check prototype chain for accessor descriptors (setter invocation)
    if (!prop_exists) {
        Object* cur = proto_;
        while (cur) {
            PropertyDescriptor inherited_desc = cur->get_property_descriptor(key);
            if (inherited_desc.is_accessor_descriptor()) {
                if (!inherited_desc.get_setter()) return false; // no setter (incl. {set: undefined})
                Object* setter = inherited_desc.get_setter();
                if (current_context_) {
                    Function* setter_fn = as_function(setter);
                    if (setter_fn) {
                        Value receiver = this->is_function()
                            ? Value(static_cast<Function*>(this))
                            : Value(this);
                        setter_fn->call(*current_context_, {value}, receiver);
                    }
                }
                return true;
            }
            if (cur->has_own_property(key)) break;
            cur = cur->get_prototype();
        }
    }

    if (prop_exists) {
        PropertyDescriptor desc = get_property_descriptor(key);
        if (desc.is_accessor_descriptor() && desc.has_setter() && desc.get_setter()) {
            Object* setter = desc.get_setter();
            if (current_context_) {
                Function* setter_fn = as_function(setter);
                if (setter_fn) {
                    Value receiver = this->is_function()
                        ? Value(static_cast<Function*>(this))
                        : Value(this);
                    setter_fn->call(*current_context_, {value}, receiver);
                }
            }
            return true;
        }
        // Accessor with no setter (including {set: undefined}, where has_setter() is
        // true but the setter pointer itself is null -- still "no setter" per spec).
        if (desc.is_accessor_descriptor()) {
            return false;
        }
        if (desc.is_data_descriptor() && !desc.is_writable()) {
            return false;
        }

        auto* d = descriptors();
        const bool in_slot = has_shape_slot(key);
        if (in_slot || (d && d->count(key))) {
            if (in_slot) {
                set_shape_slot(key, value);
            }
            if (d) {
                auto* dit = d->find(key);
                if (dit && dit->is_data_descriptor()) {
                    // A cached read holds this value directly when the property
                    // has no shape slot to point at (see FeedbackSlot::ProtoEntry),
                    // and every such cache marks the descriptor value_cached
                    // first. This is the one write that can change it without
                    // changing any attribute, so it is the one that has to move
                    // the epoch -- but only for a marked descriptor: bumping on
                    // every write retired every cache keyed on the epoch each
                    // time a script assigned a global `var`. A dictionary-mode
                    // global's own read cache reads the descriptor in place, so it
                    // needs no bump.
                    if (dit->value_cached()) { bump_descriptor_epoch(); dit->retire_value_cached(); }
                    dit->set_value(value);
                }
            }
            return true;
        }
    }

    if (!is_extensible()) {
        return false;
    }

    // store_in_overflow FIRST: it decides "is this key new?" from shape/descriptors
    // membership, so seeding descriptors_ before the call would make every
    // non-default-attrs property look pre-existing and skip insertion-order tracking.
    bool stored = store_in_overflow(key, value);

    // Non-default attrs overwrite the Default-attrs entry the dictionary-mode
    // fallback inside store_in_overflow may have just created.
    if (attrs != PropertyAttributes::Default) {
        bump_descriptor_epoch();
        note_descriptor_key(key);
        ensure_descriptors()[key] = PropertyDescriptor(value, attrs);
    }

    return stored;
}

bool Object::try_add_dictionary_data(const std::string& key, const Value& value) {
    if (get_type() != ObjectType::Ordinary || shape_ || !is_extensible()) return false;
    HybridDescriptorMap* d = descriptors();
    if (!d || key.empty() || key[0] == '#' || is_array_index(key) || d->find(key)) return false;
    // What ordinary_set and set_property_default ask of the chain before they add: an accessor, a read-only property or a
    // Proxy there changes what the assignment does. Any property of that name sends the add to them.
    for (Object* p = get_prototype(); p; p = p->get_prototype()) {
        if (p->get_type() != ObjectType::Ordinary || p->has_own_property(key)) return false;
    }
    Collector::write_barrier(this);
    // (As store_in_overflow: only the spill moves an address a cache can hold.)
    if (!d->insert_keeps_addresses()) bump_descriptor_epoch();
    proto_.set_flag(kHasDescriptors);
    note_shape_facts();
    (*d)[key] = PropertyDescriptor(value, PropertyAttributes::Default);
    push_extra_property_order(key);
    if (used_as_prototype()) note_prototype_changed();
    return true;
}

bool Object::create_own_data_property(const std::string& key, const Value& value) {
    Collector::write_barrier(this);
    uint32_t index;
    if (is_array_index(key, &index)) {
        return set_element(index, value);
    }
    if (!is_extensible()) return false;
    // An own accessor under this key is replaced by the data property, which is
    // a define and not a store -- the ordinary path below would only try to put
    // the value where the getter lives. Both tests lead with a flag, so an
    // object with no accessor and no descriptor of its own pays two bools.
    bool own_accessor = shape_ && shape_->is_accessor_slot(key);
    if (!own_accessor && has_any_descriptor_override()) {
        if (auto* d = descriptors()) {
            auto* it = d->find(key);
            own_accessor = it && it->is_accessor_descriptor();
        }
    }
    if (own_accessor) {
        PropertyDescriptor data_desc(value, PropertyAttributes::Default);
        return set_property_descriptor(key, data_desc);
    }
    return store_in_overflow(key, value);
}

bool Object::set_property(const Value& key, const Value& value, PropertyAttributes attrs) {
    return set_property(key.to_property_key(), value, attrs);
}

// OrdinarySet semantics: if prototype chain has non-writable data property, silently fail
bool Object::ordinary_set(const std::string& key, const Value& value,
                           Object** learned_holder, Function** learned_setter) {
    // A Proxy's [[Set]] is the trap itself, never OrdinarySet. Falling into the
    // own-property probe below would run the `has` trap, which the spec does not
    // call on an assignment at all.
    if (get_type() == ObjectType::Proxy) {
        return set_property(key, value);
    }
    // A namespace's [[Set]] is "always false" and looks at nothing. Falling
    // into the own-property probe below would ask a deferred namespace for a
    // property, which is exactly what makes its module evaluate.
    if (get_type() == ObjectType::Custom) {
        auto kind = static_cast<CustomObjectBase*>(this)->get_custom_kind();
        if (kind == CustomObjectBase::CustomKind::ModuleNamespace ||
            kind == CustomObjectBase::CustomKind::DeferredNamespace) {
            return false;
        }
    }
    if (!has_own_property(key)) {
        Object* cur = proto_;
        while (cur) {
            // A Proxy prototype means target.[[Set]](P, V, receiver=this) -- dispatch directly.
            if (cur->get_type() == ObjectType::Proxy) {
                return static_cast<Proxy*>(cur)->set_trap(Value(key), Value(value), Value(this));
            }
            // Integer-Indexed exotic [[Set]] (10.4.5.5): an invalid numeric
            // key on a TypedArray prototype is a no-op success, not a create.
            if (cur->is_typed_array()) {
                double num_idx;
                if (TypedArrayBase::canonical_numeric_index(key, num_idx) &&
                    !static_cast<TypedArrayBase*>(cur)->is_valid_integer_index(num_idx)) {
                    return true;
                }
            }
            if (cur->has_own_property(key)) {
                PropertyDescriptor desc = cur->get_property_descriptor(key);
                // OrdinarySetWithOwnDescriptor: an inherited accessor's setter
                // runs with this object as the receiver, and no own property is
                // created. set_property below reaches that on its own for a
                // named key, but its index branch answers straight out of the
                // element storage without asking the chain -- deliberately, as
                // object literals build themselves through the same call and
                // have to create rather than assign. This is the assignment
                // entry, so the question belongs here.
                if (desc.is_accessor_descriptor()) {
                    Object* setter = desc.get_setter();
                    if (!setter) return false;
                    Function* setter_fn = as_function(setter);
                    if (learned_holder && learned_setter && setter_fn) {
                        *learned_holder = cur;
                        *learned_setter = setter_fn;
                    }
                    if (current_context_) {
                        if (setter_fn) setter_fn->call(*current_context_, {value}, Value(this));
                    }
                    return true;
                }
                if (desc.is_data_descriptor() && !desc.is_writable()) {
                    return false;
                }
                break;
            }
            cur = cur->get_prototype();
        }
    }
    return set_property(key, value);
}

void Object::remove_own_property(const std::string& key) {
    // See proto_epoch()'s doc comment; bumped up front like
    // set_property_descriptor, not at each return point below.
    if (used_as_prototype()) note_prototype_changed();
    if (auto* d = descriptors()) { if (d->find(key)) bump_descriptor_epoch(); d->erase(key); }

    uint32_t index;
    if (is_array_index(key, &index)) {
        if (auto* so = sparse_overflow()) {
            so->erase(index);
            erase_extra_property_order(key);
        }
        return;
    }

    if (has_shape_slot(key)) {
        // A shape's slot layout is shared across every object with that shape --
        // a single object can't drop one slot without migrating to its own dictionary.
        migrate_to_dictionary_mode();
        bump_descriptor_epoch();
        ensure_descriptors().erase(key);
    }
    erase_extra_property_order(key);
}

bool Object::delete_property(const std::string& key) {
    note_attributes_observed(key);
    // Removing the hook is a redefinition like any other: `delete
    // Array.prototype[Symbol.iterator]` has to make array iteration stop
    // taking the shortcut, or a destructuring that must raise silently
    // succeeds instead.
    note_protector_write(this, key);
    if (get_type() == ObjectType::Array && key == "length") return false;
    switch (get_type()) {
        case ObjectType::Function: return static_cast<Function*>(this)->delete_property(key);
        case ObjectType::TypedArray: return static_cast<TypedArrayBase*>(this)->delete_property(key);
        case ObjectType::Proxy: return static_cast<Proxy*>(this)->delete_property(key);
        case ObjectType::Custom: return static_cast<CustomObjectBase*>(this)->delete_property(key);
        default: return delete_property_default(key);
    }
}

bool Object::delete_property_default(const std::string& key) {
    // Spec: deleting a non-existent property always returns true
    if (!has_own_property(key)) {
        return true;
    }

    PropertyDescriptor desc = get_property_descriptor(key);
    if (!desc.is_configurable()) {
        return false;
    }

    // Property genuinely exists and is configurable, so this call will
    // actually remove it -- see proto_epoch()'s doc comment.
    if (used_as_prototype()) note_prototype_changed();

    uint32_t index;
    if (is_array_index(key, &index)) {
        // Mapped arguments accessor: descriptor erase alone makes the property gone,
        // even if delete_element finds no physical elements_ slot to clear.
        auto* d0 = descriptors();
        if (d0 && d0->find(key)) bump_descriptor_epoch();
        bool had_descriptor = d0 && d0->erase(key) > 0;
        // The physical slot only: delete_element sends a host object's index back to its legacy delete, which comes here again (and so on, to a stack overflow).
        bool deleted = false;
        if (index < elements_length()) {
            (*element_ptr(index)) = Value();
            ensure_deleted_elements().insert(index);
            deleted = true;
        }
        // An index past the elements (an object used as a map by a big number, a chunk id) lives in the sparse overflow.
        if (auto* so = sparse_overflow()) {
            if (so->erase(index) > 0) {
                erase_extra_property_order(key);
                deleted = true;
            }
        }
        return deleted || had_descriptor;
    }

    if (has_shape_slot(key)) {
        // A shape's slot layout is shared across every object with that shape --
        // a single object can't drop one slot without migrating to its own dictionary.
        migrate_to_dictionary_mode();
        bump_descriptor_epoch();
        ensure_descriptors().erase(key);

        // Mirrors the push in store_in_overflow -- without this, a set/delete/set
        // cycle on the same key would grow property_insertion_order_ unboundedly.
        erase_extra_property_order(key);

        return true;
    }

    // Fallback: property may only exist in descriptors (e.g. Function "prototype" intercepted
    // by Function::set_property without storing in shape/overflow)
    if (auto* d = descriptors()) {
        if (d->find(key)) {
            // An inherited-read cache can be holding this value directly (see
            // FeedbackSlot::ProtoEntry), and removing it has to be visible to
            // that cache the same way changing it is.
            bump_descriptor_epoch();
            d->erase(key);
            erase_extra_property_order(key);
            return true;
        }
    }

    return false;
}

// One entry is enough for the shape this is asked in: a loop storing into the
// same array asks the same question about the same chain on every store, and
// walking it each time was most of what an append cost. proto_epoch_ moves on
// every change to any object in any chain, including one entering a chain, so
// a hit means the walk would reach the same objects and find them unchanged.
// UINT64_MAX is a value the epoch never takes, so the first call always misses
// rather than answering for the null chain a zeroed memo would describe.
namespace {
constinit thread_local Object* g_chain_memo_head = nullptr;
constinit thread_local uint64_t g_chain_memo_epoch = UINT64_MAX;
constinit thread_local bool g_chain_memo_answer = false;
}

void Object::chain_memo_addresses(const void*& head, const void*& epoch, const void*& answer) {
    static_assert(sizeof(bool) == 1, "the generated code reads the answer as a byte");
    head = &g_chain_memo_head;
    epoch = &g_chain_memo_epoch;
    answer = &g_chain_memo_answer;
}

bool Object::has_sparse_elements() const {
    auto* s = sparse_overflow();
    return s && !s->empty();
}

bool Object::proto_chain_has_no_indices() const {
    Object* head = proto_;
    const uint64_t epoch = proto_epoch_;
    if (head == g_chain_memo_head && epoch == g_chain_memo_epoch) {
        return g_chain_memo_answer;
    }
    const bool answer = walk_proto_chain_for_indices();
    g_chain_memo_head = head;
    g_chain_memo_epoch = epoch;
    g_chain_memo_answer = answer;
    return answer;
}

bool Object::chain_has_no_indices_from(const Object* head) {
    for (const Object* p = head; p; p = p->get_prototype()) {
        if (p->get_type() == ObjectType::Proxy) return false;
        if (p->elements_length() != 0) return false;
        if (p->has_index_descriptor()) return false;
        if (auto* sparse = p->sparse_overflow(); sparse && !sparse->empty()) return false;
    }
    return true;
}

bool Object::walk_proto_chain_for_indices() const {
    for (Object* p = proto_; p; p = p->get_prototype()) {
        if (p->get_type() == ObjectType::Proxy) return false;
        if (p->elements_length() != 0) return false;
        if (p->has_index_descriptor()) return false;
        if (auto* sparse = p->sparse_overflow(); sparse && !sparse->empty()) return false;
    }
    return true;
}

bool Object::dense_check_slow() const {
    // Every Array keeps `length` in descriptors_, so their mere presence says
    // nothing. Only an INDEX-keyed entry matters -- that index's value lives in
    // the descriptor, not where the dense vector puts it -- and the object
    // remembers whether it has ever had one.
    if (has_index_descriptor()) return false;
    if (auto* holes = deleted_elements(); holes && !holes->empty()) return false;
    if (auto* sparse = sparse_overflow(); sparse && !sparse->empty()) return false;
    if (get_length() != elements_length()) return false;
    mark_dense_verified();
    return true;
}

bool Object::is_dense_with_trailing_holes() const {
    if (get_type() != ObjectType::Array) return false;
    if (has_index_descriptor()) return false;
    if (auto* holes = deleted_elements(); holes && !holes->empty()) return false;
    if (auto* sparse = sparse_overflow(); sparse && !sparse->empty()) return false;
    return get_length() > elements_length();
}

Value Object::get_element(uint32_t index) const {
    if (get_type() == ObjectType::Proxy) {
        return static_cast<const Proxy*>(this)->get_element(index);
    }
    // A legacy platform object answers its indices itself.
    if (get_type() == ObjectType::Custom &&
        static_cast<const CustomObjectBase*>(this)->get_custom_kind() == CustomObjectBase::CustomKind::Host) {
        return static_cast<const DOMObject*>(this)->legacy_get_element(index);
    }
    // TypedArrayBase::get_element(size_t) is a different signature, not a virtual
    // override of this uint32_t one -- dispatch explicitly so generic Array.prototype
    // methods invoked via .call()/.apply() on a typed array read real backing-store data.
    if (get_type() == ObjectType::TypedArray) {
        return static_cast<const TypedArrayBase*>(this)->get_element(static_cast<size_t>(index));
    }
    // Arguments: check all descriptors (accessor AND data) since they hold live bindings.
    if (get_type() == ObjectType::Arguments) {
      if (auto* d = descriptors()) {
        auto* it = d->find(std::to_string(index));
        if (it) {
            if (it->is_accessor_descriptor() && it->has_getter()) {
                Object* getter = it->get_getter();
                if (getter && current_context_) {
                    Function* gfn = as_function(getter);
                    if (gfn) return gfn->call(*current_context_, {}, Value(const_cast<Object*>(this)));
                }
            }
            if (it->is_data_descriptor()) return it->get_value();
        }
      }
    }

    // For all other types: check descriptors_ for both accessor and data properties.
    // Data descriptor values are kept in sync by set_element, so prefer them over elements_.
    if (get_type() != ObjectType::Arguments) {
      if (auto* d = has_index_descriptor() ? descriptors() : nullptr) {
        auto* it = d->find(std::to_string(index));
        if (it) {
            if (it->is_accessor_descriptor()) {
                if (it->has_getter()) {
                    Object* getter = it->get_getter();
                    if (getter && current_context_) {
                        Function* gfn = as_function(getter);
                        if (gfn) return gfn->call(*current_context_, {}, Value(const_cast<Object*>(this)));
                    }
                }
                return Value(); // setter-only: own property shadows prototype
            }
            if (it->is_data_descriptor()) return it->get_value();
        }
      }
    }

    auto* de = deleted_elements();
    bool is_hole = de && de->count(index) > 0;
    if (index < elements_length() && !is_hole) {
        return (*element_ptr(index));
    }

    // For non-Arguments/TypedArray (includes Array holes/out-of-bounds): check
    // data descriptors, overflow, and walk the prototype chain.
    if (get_type() != ObjectType::Arguments && get_type() != ObjectType::TypedArray) {
        if (auto* d = descriptors()) {
            auto* it = d->find(std::to_string(index));
            if (it && it->is_data_descriptor())
                return it->get_value();
        }
        if (auto* so = sparse_overflow()) {
            auto it = so->find(index);
            if (it != so->end()) return it->second;
        }
        Object* proto = get_prototype();
        return proto ? proto->get_property(std::to_string(index)) : Value();
    }
    return Value();
}

void Object::move_elements(uint32_t dst, uint32_t src, uint32_t count) {
    if (!count || dst == src) return;
    Collector::write_barrier(this);
    // Elements run downward in memory (element_ptr subtracts the index), so a
    // run of `count` starting at `i` is the block whose lowest address is
    // element_ptr(i + count - 1).
    std::memmove(element_ptr(dst + count - 1), element_ptr(src + count - 1),
                 static_cast<size_t>(count) * sizeof(Value));
}

void Object::copy_elements_from(const Object& src, uint32_t src_i, uint32_t dst_i,
                               uint32_t count) {
    if (!count) return;
    if (dst_i + count > elements_length()) resize_elements(dst_i + count);
    Collector::write_barrier(this);
    // memmove, not memcpy: the source may be this same array.
    std::memmove(element_ptr(dst_i + count - 1), src.element_ptr(src_i + count - 1),
                 static_cast<size_t>(count) * sizeof(Value));
}

void Object::copy_elements_reversed_from(const Object& src, uint32_t count) {
    if (!count) return;
    if (count > elements_length()) resize_elements(count);
    Collector::write_barrier(this);
    for (uint32_t i = 0; i < count; i++) *element_ptr(i) = *src.element_ptr(count - 1 - i);
}

bool Object::set_element(uint32_t index, const Value& value) {
    Collector::write_barrier_value(this, value);
    if (get_type() == ObjectType::Custom &&
        static_cast<const CustomObjectBase*>(this)->get_custom_kind() == CustomObjectBase::CustomKind::Host &&
        static_cast<const DOMObject*>(this)->answers_with_hooks()) {
        return static_cast<DOMObject*>(this)->legacy_set_property(std::to_string(index), value, PropertyAttributes::Default);
    }
    // Same dispatch problem as get_element: TypedArrayBase::set_element(size_t) doesn't
    // override this uint32_t signature, so generic Array.prototype methods called via
    // .call()/.apply() on a typed array must be routed there explicitly.
    if (get_type() == ObjectType::TypedArray) {
        return const_cast<TypedArrayBase*>(static_cast<const TypedArrayBase*>(this))
            ->set_element(static_cast<size_t>(index), value);
    }
    // Check descriptors_ for all types: respect accessor setters and writable flags.
    // Skipped outright when no index has ever had one -- building the key's
    // string form to look it up is the single most expensive thing an element
    // write does, and `length` alone keeps descriptors_ non-empty on any array.
    if (auto* d = has_index_descriptor() ? descriptors() : nullptr) {
        auto* it = d->find(std::to_string(index));
        if (it) {
            if (it->is_accessor_descriptor()) {
                Object* setter = it->get_setter();
                if (!setter) return false; // no setter (incl. {set: undefined})
                if (current_context_) {
                    Function* setter_fn = as_function(setter);
                    if (setter_fn) setter_fn->call(*current_context_, {value}, Value(this));
                }
                return true;
            }
            if (it->is_data_descriptor()) {
                if (!it->is_writable()) return false;
                it->set_value(value); // keep descriptor in sync with elements_
            }
        }
    }
    auto* de0 = deleted_elements();
    bool is_new_element = index >= elements_length() ||
                          (de0 && de0->count(index) > 0);
    if (is_new_element && !is_extensible()) {
        return false;
    }
    // Growing past a non-writable "length" must fail, not silently grow --
    // the same rule set_property_descriptor applies to a defineProperty of
    // the same index (ArraySetLength, 10.4.2.1 step 3.f). Gated on
    // is_new_element, already in hand: an index the array still holds
    // densely cannot move length, and get_length() looks "length" up by
    // string, which is too much to spend on every in-bounds write.
    if (is_new_element && get_type() == ObjectType::Array &&
        !has_plain_array_length() &&
        static_cast<double>(index) >= static_cast<double>(get_length())) {
        // Only an array whose length carries a recorded attribute can refuse;
        // for the ordinary header-backed one the lookup was the whole cost of
        // an append.
        PropertyDescriptor length_desc = get_property_descriptor("length");
        if (length_desc.has_writable() && !length_desc.is_writable()) {
            return false;
        }
    }

    if (__builtin_expect(index >= elements_length(), 0)) {
        if (__builtin_expect(sparse_growth_too_costly(index, elements_length()), 0)) {
            // Too sparse to grow the dense elements_ vector -- store in sparse_overflow_
            // instead (get_element()/has_own_property() already fall back to it), still
            // bumping Array length per ArraySetLength side effect (15.4.5.1 step 4.e.ii).
            if (get_type() == ObjectType::Array) {
                bump_array_length(static_cast<double>(index) + 1);
            }
            return store_in_overflow(std::to_string(index), value);
        }
        size_t old_size = elements_length();
        size_t new_size = index + 1;
        resize_elements(static_cast<uint32_t>(new_size));
        // Mark intermediate positions as holes
        if (new_size > old_size + 1) {
            auto& de = ensure_deleted_elements();
            for (size_t i = old_size; i < index; ++i) {
                de.insert(static_cast<uint32_t>(i));
            }
        }

        if (__builtin_expect(get_type() == ObjectType::Array, 1)) {
            // never shrink length on a write within bounds
            bump_array_length(static_cast<double>(new_size));
        }
        // An index this object did not have before. On an ordinary object
        // that is nobody else's business, but on one somebody inherits from
        // it decides whether a store to an array's own end may skip the
        // chain -- see proto_chain_has_no_indices, which caches that answer
        // against this epoch. store_in_overflow bumps for its own branch.
        if (used_as_prototype()) note_prototype_changed();
    }

    (*element_ptr(index)) = value;
    if (auto* de = deleted_elements()) de->erase(index);
    return true;
}

bool Object::store_dense_element(uint32_t index, const Value& value) {
    // A finite number, the commonest thing stored, needs no barrier and is one
    // compare; anything else asks the collector.
    if (!value.is_finite_double()) Collector::write_barrier_value(this, value);
    if (index == elements_length()) {
        if (__builtin_expect(!has_plain_array_length(), 0)) return false;
        // The storage already has room: the append is the two counters and the
        // store. Elements exist only alongside the extras that hold them.
        const bool in_capacity = index < elements_capacity();
        const bool was_dense = dense_verified();
        // (Dense up to its element count with holes after it: the append keeps it so, and makes it dense when it fills the last hole.)
        const bool was_prefix = butterfly_ && (butterfly_core()->shape_capacity & kDensePrefixBit);
        if (!in_capacity) resize_elements(index + 1);
        ButterflyExtras& header = in_capacity ? *butterfly_extras() : ensure_butterfly_extras();
        if (in_capacity) header.elements_length = index + 1;
        // An array literal announces its final length before the first element
        // lands, so the write may fall short of it; length never shrinks here.
        if (header.array_length < index + 1) header.array_length = index + 1;
        // resize_elements clears the flag because a length change in general
        // can leave elements the vector no longer covers; growing by exactly
        // one and filling it cannot. That holds only for an array already known
        // dense: a literal still building has not been asked, and an earlier
        // hole in it would go unseen.
        if ((was_dense || was_prefix) && header.array_length == index + 1) mark_dense_verified();
        else if (was_dense || was_prefix) mark_dense_prefix();
        // An index this object did not have before -- see set_element's own
        // bump for why a prototype's new index has to move the epoch.
        if (__builtin_expect(used_as_prototype(), 0)) note_prototype_changed();
    }
    *element_ptr(index) = value;
    return true;
}

bool Object::splice_dense(uint32_t start, uint32_t del, const Value* items, uint32_t ins) {
    if (!has_only_dense_elements() || !has_plain_array_length()) return false;
    const uint32_t n = elements_length();
    if (start > n || del > n - start) return false;
    const uint32_t m = n - del + ins;
    const uint32_t tail = n - start - del;
    if (m > n) ensure_elements_capacity(m);
    if (__builtin_expect(used_as_prototype(), 0)) note_prototype_changed();   // (the indices it lends change)
    Collector::write_barrier(this);
    if (ins != del && tail)
        std::memmove(element_ptr(start + ins + tail - 1), element_ptr(start + del + tail - 1), static_cast<size_t>(tail) * sizeof(Value));
    for (uint32_t k = 0; k < ins; k++) *element_ptr(start + k) = items[k];
    if (m < n) for (uint32_t i = m; i < n; i++) *element_ptr(i) = Value();   // (what falls off the end holds nothing the collector should keep)
    ButterflyExtras& header = ensure_butterfly_extras();
    header.elements_length = m;
    header.array_length = m;
    mark_dense_verified();
    return true;
}

void Object::fill_new_array(const Value* values, uint32_t count) {
    // (Nothing is checked a second time: a new array has no index descriptors, no holes, no accessor on its length, and the room is there.)
    const bool was_dense = dense_verified();
    // A young array (no major open, the cell not marked) needs no record of what goes into it: asked once, not per element.
    const bool young = Collector::young_container(this);
    for (uint32_t i = 0; i < count; i++) {
        if (!young && !values[i].is_finite_double()) Collector::write_barrier_value(this, values[i]);
        *element_ptr(i) = values[i];
    }
    ButterflyExtras& header = *butterfly_extras();
    header.elements_length = count;
    if (header.array_length < count) header.array_length = count;
    if (was_dense && header.array_length == count) mark_dense_verified();
}

size_t Object::save_array_image(uint64_t* out, size_t room, uint32_t capacity) const {
    if (!butterfly_is_inline() || get_type() != ObjectType::Array) return 0;
    const char* base = reinterpret_cast<const char*>(this);
    const Value* expect = reinterpret_cast<const Value*>(base + sizeof(Object)) + capacity + kFullHeaderWidths;
    if (butterfly_ != expect || elements_capacity() != capacity) return 0;
    const uint32_t nslots = shape_capacity();
    const size_t bytes = sizeof(Object) + inline_array_bytes(capacity) + static_cast<size_t>(nslots) * sizeof(Value);
    if (bytes > room || bytes % 8) return 0;
    std::memcpy(out, this, bytes);
    char* image = reinterpret_cast<char*>(out);
    for (uint32_t i = 0; i < capacity; i++)
        ::new (image + (reinterpret_cast<const char*>(element_ptr(i)) - base)) Value();
    for (uint32_t i = 0; i < nslots; i++)
        ::new (image + (reinterpret_cast<const char*>(shape_slot_ptr(i)) - base)) Value();
    return bytes;
}

Object* Object::copy_array_image(const uint64_t* image, size_t bytes, uint32_t capacity) {
    void* cell = Object::operator new(sizeof(Object), bytes - sizeof(Object), Object::PureTag{});
    std::memcpy(cell, image, bytes);
    Object* copy = static_cast<Object*>(cell);
    copy->adopt_copied_inline_array_butterfly(sizeof(Object), capacity);
    return copy;
}

void Object::fill_copied_array(const Value* values, uint32_t count, const Value* slots, uint32_t nslots) {
    const bool young = Collector::young_container(this);
    for (uint32_t i = 0; i < count; i++) {
        if (!young && !values[i].is_finite_double()) Collector::write_barrier_value(this, values[i]);
        *element_ptr(i) = values[i];
    }
    for (uint32_t i = 0; i < nslots; i++) {
        if (!young && !slots[i].is_finite_double()) Collector::write_barrier_value(this, slots[i]);
        *shape_slot_ptr(i) = slots[i];
    }
}

bool Object::delete_element(uint32_t index) {
    if (get_type() == ObjectType::Custom &&
        static_cast<const CustomObjectBase*>(this)->get_custom_kind() == CustomObjectBase::CustomKind::Host) {
        return static_cast<DOMObject*>(this)->legacy_delete_property(std::to_string(index));
    }
    if (index < elements_length()) {
        (*element_ptr(index)) = Value();
        ensure_deleted_elements().insert(index);
        return true;
    }
    return false;
}

// Internal storage that must never surface as an own key: the "[[...]]"
// names that stand in for spec internal slots, the qualified private-field
// and brand slots, and symbol keys (which a for-in never reports).
static bool is_internal_own_key(const std::string& k) {
    if (k.size() >= 4 && k[0] == '[' && k[1] == '[') return true;
    if (!k.empty() && k[0] == '#' &&
        (k.find('@') != std::string::npos || (k.size() > 2 && k[1] == '[' && k[2] == '['))) return true;
    return false;
}

static bool is_hidden_own_key(const std::string& k) {
    if (is_internal_own_key(k)) return true;
    return Symbol::is_symbol_key(k) || k.rfind("Symbol(", 0) == 0;
}

bool Object::any_own_enumerable() const {
    // Whitelist: only the storage shapes answerable without building a key
    // list. Everything else says "yes", which costs the caller nothing but
    // its fast path.
    if (get_type() != ObjectType::Ordinary) return true;
    if (elements_length() > 0) return true;
    const RareExtras* extras = peek_extras();
    Shape* sh = get_shape();
    if (sh && sh->slot_count() > 0) {
        // A shape-resident property carries the default attributes unless a
        // descriptor overrides them, and the default is enumerable.
        if ((!extras || !extras->descriptors) && !sh->has_hidden()) return true;
        bool found = false;
        sh->for_each_property([&](const Shape::PropertyInfo& p) {
            if (found) return;
            const PropertyDescriptor* d = extras && extras->descriptors ? extras->descriptors->find(*p.key) : nullptr;
            if ((d ? d->is_enumerable() : p.enumerable) && !is_hidden_own_key(*p.key)) found = true;
        });
        if (found) return true;
    }
    if (!extras) return false;
    if (extras->sparse_overflow && !extras->sparse_overflow->empty()) return true;
    if (extras->descriptors && extras->descriptors->any_enumerable()) return true;
    return false;
}

namespace {
thread_local std::vector<const Object*> g_binding_objects;
}
void Object::note_binding_object(const Object* o) {
    for (const Object* b : g_binding_objects) if (b == o) return;
    g_binding_objects.push_back(o);
}
bool Object::is_binding_object(const Object* o) {
    for (const Object* b : g_binding_objects) if (b == o) return true;
    return false;
}

bool Object::is_hidden_key(const std::string& k) { return is_hidden_own_key(k); }

bool Object::is_internal_key(const std::string& k) { return is_internal_own_key(k); }

// The same for an object in dictionary mode (one used as a map): every own property is a descriptor, and the order is
// extra_property_order's. Each key is asked of the map once, for being there and being enumerable; the general path asked
// four questions of it and kept two sets of copies. Only the plain case: no shape, no sparse or deleted elements, and an
// order list that is exactly the map's keys (so there is nothing to deduplicate). Anything else is false, untouched.
bool Object::for_in_dictionary_keys_fast(const RareExtras& extras, std::vector<std::string>& out) const {
    if (shape_ || !extras.descriptors) return false;
    if (extras.sparse_overflow && !extras.sparse_overflow->empty()) return false;
    if (extras.deleted_elements && !extras.deleted_elements->empty()) return false;
    const HybridDescriptorMap& d = *extras.descriptors;
    const auto& order = extras.extra_property_order;
    const size_t map_size = d.inline_size() + (d.overflow() ? d.overflow()->size() : 0);
    if (order.size() != map_size) return false;
    for (size_t i = 1; i < order.size(); i++) {
        if (order[i].second < order[i - 1].second) return false;   // migration's batch out of clock order: the general path sorts
    }
    const size_t start = out.size();
    out.reserve(start + order.size());
    // Every order entry found in the map, with as many entries as the map has keys: that is the map's keys exactly once
    // each, unless an entry repeats -- which the descriptor addresses, sorted, would show.
    std::vector<const PropertyDescriptor*> seen;
    seen.reserve(order.size());
    for (const auto& [atom, snapshot] : order) {
        const std::string& key = atom->str();
        const PropertyDescriptor* pd = d.find(key);
        if (!pd || is_hidden_own_key(key) || Symbol::is_symbol_key(key) || is_array_index(key)) {
            out.resize(start);
            return false;
        }
        seen.push_back(pd);
        if (pd->is_enumerable()) out.push_back(key);
    }
    std::sort(seen.begin(), seen.end());
    if (std::adjacent_find(seen.begin(), seen.end()) != seen.end()) { out.resize(start); return false; }
    return true;
}

bool Object::for_in_own_keys_fast(std::vector<std::string>& out) const {
    if (get_type() != ObjectType::Ordinary) return false;
    if (elements_length() > 0) return false;
    // Extras mean descriptors, sparse elements or deletions, any of which can
    // change what the shape order alone would say.
    if (const RareExtras* extras = peek_extras()) return for_in_dictionary_keys_fast(*extras, out);
    Shape* sh = get_shape();
    if (!sh) return true;
    out.reserve(out.size() + sh->slot_count());
    sh->for_each_property([&](const Shape::PropertyInfo& p) {
        if (!p.enumerable || is_hidden_own_key(*p.key)) return;
        out.push_back(*p.key);
    });
    return true;
}

void Object::collect_named_keys_in_order(std::vector<std::string>& raw_keys) const {
    // Whoever enumerates goes on to ask each key's attributes.
    note_attributes_observed("lastIndex");
    // Merges shape-resident properties (Shape::properties_in_order()) with
    // extras-resident ones by logical-clock snapshot -- the two can
    // genuinely interleave chronologically, since set_property_descriptor
    // can add an extras-resident key while shape_ stays valid for the rest.
    std::vector<Shape::PropertyInfo> shape_props;
    if (shape_) shape_props = shape_->properties_in_order();
    size_t shape_idx = 0;
    // What has been emitted, for the duplicate check in the extras loop
    // below. That check used to walk everything emitted so far and compare
    // strings, which turned enumerating an object into work proportional to
    // the square of its property count -- a few thousand properties and the
    // scan is the whole cost of the enumeration. Only built when there are
    // extras to check against.
    std::unordered_set<std::string> emitted;
    const bool track_emitted = peek_extras() != nullptr;
    auto emit_shape_before = [&](uint32_t snapshot) {
        while (shape_idx < shape_props.size() && shape_props[shape_idx].slot_index < snapshot) {
            if (track_emitted) emitted.insert(*shape_props[shape_idx].key);
            raw_keys.push_back(*shape_props[shape_idx].key);
            shape_idx++;
        }
    };
    if (RareExtras* extras = peek_extras()) {
        auto* so = sparse_overflow();
        auto* d = descriptors();
        // Raw insertion order isn't always clock order: migration appends a
        // batch of migrated keys with possibly lower snapshots after
        // entries already present. Stable-sort a copy to restore it.
        std::vector<std::pair<String*, uint32_t>> sorted_extras = extras->extra_property_order;
        std::stable_sort(sorted_extras.begin(), sorted_extras.end(),
            [](const auto& a, const auto& b) { return a.second < b.second; });
        for (const auto& [atom, snapshot] : sorted_extras) {
            const std::string& key = atom->str();
            emit_shape_before(snapshot);
            uint32_t so_index;
            bool present = (so && is_array_index(key, &so_index) && so->count(so_index) > 0) || (d && d->count(key) > 0);
            if (!present) continue;
            if (emitted.insert(key).second) raw_keys.push_back(key);
        }
    }
    emit_shape_before(UINT32_MAX);
}

std::vector<std::string> Object::get_own_property_keys() const {
    switch (get_type()) {
        case ObjectType::Function: return static_cast<const Function*>(this)->get_own_property_keys();
        case ObjectType::TypedArray: return static_cast<const TypedArrayBase*>(this)->get_own_property_keys();
        case ObjectType::Custom: return static_cast<const CustomObjectBase*>(this)->get_own_property_keys();
        default: return get_own_property_keys_default();
    }
}

std::vector<std::string> Object::get_own_named_property_keys() const {
    switch (get_type()) {
        case ObjectType::Function: case ObjectType::TypedArray: case ObjectType::Custom: {
            std::vector<std::string> keys = get_own_property_keys();
            keys.erase(std::remove_if(keys.begin(), keys.end(), [this](const std::string& k) { uint32_t idx; return is_array_index(k, &idx); }), keys.end());
            return keys;
        }
        default: return get_own_property_keys_default(false);
    }
}

std::vector<std::string> Object::get_own_property_keys_default(bool with_indices) const {
    // ES6 [[OwnPropertyKeys]]: indices ascending, then strings, then symbols, each in creation order.
    // Step 1: Collect ALL keys in their original storage order (preserves insertion order)
    std::vector<std::string> raw_keys;
    collect_named_keys_in_order(raw_keys);
    // An array's length exists from the moment the array does, so insertion
    // order puts it ahead of every other string key. It is normally unstored
    // and so collected by nothing above; a defineProperty that materializes a
    // descriptor for it would otherwise place it wherever that happened.
    if (get_type() == ObjectType::Array) {
        raw_keys.erase(std::remove(raw_keys.begin(), raw_keys.end(), "length"), raw_keys.end());
        raw_keys.insert(raw_keys.begin(), "length");
    }

    // Elements (numeric array slots). An index may already be named by a descriptor or the sparse overflow:
    // those are looked up in a set, not rescanned for every element.
    std::unordered_set<uint32_t> named_indices;
    for (const auto& k : raw_keys) {
        uint32_t idx;
        if (is_array_index(k, &idx)) named_indices.insert(idx);
    }
    for (uint32_t i = 0; with_indices && i < elements_length(); ++i) {
        if (!(*element_ptr(i)).is_undefined() && !named_indices.count(i)) {
            raw_keys.push_back(std::to_string(i));
        }
    }

    // Step 2: Partition into integer indices, string keys, and symbol keys
    std::vector<std::pair<uint32_t, std::string>> index_keys;
    std::vector<std::string> string_keys;
    std::vector<std::string> symbol_keys;

    for (const auto& key : raw_keys) {
        uint32_t idx;
        if (is_array_index(key, &idx)) {
            index_keys.push_back({idx, key});
        } else if (Symbol::is_symbol_key(key)) {
            symbol_keys.push_back(key);
        } else {
            string_keys.push_back(key);
        }
    }

    // Step 3: Sort integer indices ascending
    std::sort(index_keys.begin(), index_keys.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });

    // Step 4: Build result - indices, then strings, then symbols, each in their own order
    std::vector<std::string> keys;
    keys.reserve(index_keys.size() + string_keys.size() + symbol_keys.size());
    for (const auto& ik : index_keys) {
        if (with_indices) keys.push_back(ik.second);
    }
    for (const auto& sk : string_keys) {
        // "[[...]]" names simulate spec internal slots via regular properties
        // (see box_primitive, WeakRef) -- they must never surface as observable own keys.
        if (sk.size() >= 4 && sk[0] == '[' && sk[1] == '[') continue;
        // Private storage: qualified field slots ("#x@ptr") and brand slots
        // ("#[[pm:ptr]]") are internal. A bare "#x" (ordinary computed-key
        // property) stays observable.
        if (!sk.empty() && sk[0] == '#' &&
            (sk.find('@') != std::string::npos || (sk.size() > 2 && sk[1] == '[' && sk[2] == '['))) continue;
        keys.push_back(sk);
    }
    for (const auto& sym_key : symbol_keys) {
        keys.push_back(sym_key);
    }

    return keys;
}

std::vector<std::string> Object::get_internal_property_keys() const {
    return get_own_property_keys();
}

std::vector<std::string> Object::get_own_property_keys_unfiltered() const {
    // Like get_own_property_keys but WITHOUT the observable-enumeration filters
    // ("[[...]]" internal slots, qualified/brand private storage). For engine
    // bookkeeping walks (class setup metadata propagation) only.
    std::vector<std::string> keys;
    collect_named_keys_in_order(keys);
    return keys;
}

std::vector<std::string> Object::get_enumerable_keys() const {
    if (get_type() == ObjectType::Custom) {
        return static_cast<const CustomObjectBase*>(this)->get_enumerable_keys();
    }
    return get_enumerable_keys_default();
}

std::vector<std::string> Object::get_enumerable_keys_default() const {
    std::vector<std::string> keys;
    // A shape-resident property of a plain object with no descriptor map
    // carries the shape's own default attributes -- enumerable among them --
    // so asking each one's descriptor back is asking a question the shape
    // already answered by construction. include_symbols=true to match this
    // function's own contract: Object.assign and CopyDataProperties both read
    // enumerable own SYMBOL properties through here too, filtered back out by
    // the few callers (Object.keys and friends) that must exclude them.
    if (for_each_own_enumerable_fast(
            [&](const std::string& k, uint32_t, bool) { keys.push_back(k); },
            /*include_symbols=*/true)) {
        return keys;
    }

    auto all_keys = get_own_property_keys();

    for (const auto& key : all_keys) {
        PropertyDescriptor desc = get_property_descriptor(key);
        if (desc.is_enumerable()) {
            keys.push_back(key);
        }
    }

    return keys;
}

std::vector<uint32_t> Object::get_element_indices() const {
    std::vector<uint32_t> indices;
    for (uint32_t i = 0; i < elements_length(); ++i) {
        if (!(*element_ptr(i)).is_undefined()) {
            indices.push_back(i);
        }
    }
    return indices;
}

PropertyDescriptor Object::get_property_descriptor(const std::string& key) const {
    note_attributes_observed(key);
    if (get_type() == ObjectType::Array && key == "length") {
        // Spec 10.4.2: writable, not enumerable, not configurable. A stored
        // descriptor only exists once defineProperty made length non-writable.
        if (auto* d = descriptors()) {
            if (auto* it = d->find("length")) return *it;
        }
        PropertyDescriptor desc(Value(static_cast<double>(get_length())),
                                PropertyAttributes::Writable);
        desc.set_enumerable(false);
        desc.set_configurable(false);
        return desc;
    }
    switch (get_type()) {
        case ObjectType::Function: return static_cast<const Function*>(this)->get_property_descriptor(key);
        case ObjectType::TypedArray: return static_cast<const TypedArrayBase*>(this)->get_property_descriptor(key);
        case ObjectType::Proxy: return static_cast<const Proxy*>(this)->get_property_descriptor(key);
        case ObjectType::Custom: return static_cast<const CustomObjectBase*>(this)->get_property_descriptor(key);
        default: return get_property_descriptor_default(key);
    }
}

PropertyDescriptor Object::get_property_descriptor_default(const std::string& key) const {
    // Check descriptor map first (takes precedence over shape attrs)
    if (auto* d = descriptors()) {
        auto* it = d->find(key);
        if (it) {
            // ES6 9.4.4: mapped arguments slots appear as DATA descriptors to callers.
            // Internally we use accessor descriptors for the param aliasing, but expose
            // {value, writable, enumerable, configurable} to [[GetOwnProperty]].
            if (get_type() == ObjectType::Arguments && it->is_accessor_descriptor()) {
                Function* gfn = it->get_getter()
                    ? as_function(it->get_getter()) : nullptr;
                if (gfn && gfn->is_mapped_arguments_accessor()) {
                    // Capture before the call: even though `gfn` is now provably
                    // the genuine internal closure (is_mapped_arguments_accessor()
                    // is a C++-only bit, never JS-settable), keep this
                    // defense-in-depth -- `it` would otherwise be read after a
                    // call, which is exactly the shape that was exploitable
                    // before this bit existed.
                    bool was_enumerable = it->is_enumerable();
                    bool was_configurable = it->is_configurable();
                    Value cur = current_context_
                        ? gfn->call(*current_context_, {}, Value(const_cast<Object*>(this)))
                        : Value();
                    PropertyDescriptor data(cur);
                    data.set_writable(true);
                    data.set_enumerable(was_enumerable);
                    data.set_configurable(was_configurable);
                    return data;
                }
            }
            // The value of a data property that also has a slot is the slot's:
            // the descriptor carries the attributes, and its own copy of the
            // value is only refreshed by the paths that write through it.
            if (it->is_data_descriptor()) {
                if (const Value* slot = find_shape_slot(key)) {
                    PropertyDescriptor current = *it;
                    current.set_value(*slot);
                    return current;
                }
            }
            return *it;
        }
    }

    // Not in descriptors_: a getter/setter installed via the object-literal/
    // class fast path (add_accessor_shape_property_cached) lives entirely
    // in shape_slots_ instead -- synthesize the descriptor from its pair of
    // slots. Default-attrs accessor by construction (that fast path is the
    // only writer, and it's only ever taken for the spec's own {enumerable:
    // true, configurable: true} accessor default).
    if (shape_ && shape_->is_accessor_slot(key)) {
        int32_t idx = shape_->find_slot(key);
        Object* getter = as_object_like(*shape_slot_ptr(idx));
        Object* setter = as_object_like(*shape_slot_ptr(idx + 1));
        return PropertyDescriptor(getter, setter);
    }

    // Property not in descriptor map but exists (e.g. array index or
    // sparse-overflow-stored data property, or a plain shape data slot):
    // default attrs. has_own_property() decides existence -- its own type
    // dispatch and private-key/array-index rules must run unconditionally,
    // so it is never skipped here even though the Ordinary+shape-slot case
    // below could answer that question by itself.
    if (has_own_property(key)) {
        // The is_accessor_slot() check above already ruled out an accessor,
        // so a shape hit here can only be a plain data slot -- read it
        // directly instead of paying get_own_property()'s own repeat of
        // is_array_index/descriptors_/is_accessor_slot/find_shape_slot to
        // re-derive the exact same slot has_own_property() just found.
        // Scoped to Ordinary (Function/TypedArray/Custom have their own
        // has_own_property()/get_own_property() semantics beyond shape_)
        // and to a non-array-index key (never shape-resident regardless).
        uint32_t array_index;
        if (get_type() == ObjectType::Ordinary && shape_ && !is_array_index(key, &array_index)) {
            int32_t idx = shape_->find_data_slot(key);
            if (idx >= 0) {
                return PropertyDescriptor(*shape_slot_ptr(static_cast<uint32_t>(idx)),
                                           shape_->is_enumerable_key(key) ? PropertyAttributes::Default : PropertyAttributes::BuiltinFunction);
            }
        }
        Value value = get_own_property(key);
        return PropertyDescriptor(value, PropertyAttributes::Default);
    }

    return PropertyDescriptor();
}

bool Object::add_default_data_property(const std::string& key, const Value& value) {
    if (get_type() != ObjectType::Ordinary || !is_extensible() || is_array_index(key) ||
        has_own_property(key)) {
        return false;
    }
    note_protector_write(this, key);
    // A brand-new plain property introduces no descriptor override, so the
    // descriptor epoch has nothing to retire; a prototype's new name is another
    // matter, as in set_property_descriptor_default.
    if (used_as_prototype()) note_prototype_changed();
    return store_in_overflow(key, value);
}

void Object::init_regexp_last_index(const Value& value) {
    Collector::write_barrier(this);
    // Every fresh RegExp goes through the same transition (from the shape a new one starts with to the one that holds lastIndex): remembered once, so the
    // later ones skip the hashed lookup of the key and the building of its name.
    static thread_local Shape* from = nullptr;
    static thread_local Shape* after = nullptr;
    static thread_local const bool registered = ShapeCaches::on_forget([] { from = after = nullptr; });
    if (from && after && shape_ == from) {
        add_shape_property_cached("lastIndex", value, after);
        return;
    }
    Shape* before = shape_;
    store_in_overflow("lastIndex", value);
    if (before && shape_ && shape_ != before && has_shape_slot("lastIndex") && !descriptors()) {
        from = before;
        after = shape_;
    }
}

void Object::materialize_regexp_last_index() const {
    Object* self = const_cast<Object*>(this);
    if (self->find_descriptor_override("lastIndex")) return;
    const Value* slot = self->find_slot_value("lastIndex");
    if (!slot) return;
    // A real introduction of a descriptor on an object the caches may know, so
    // the epoch moves, as it does for any defineProperty.
    const Value current = *slot;
    self->note_descriptor_key("lastIndex");
    self->ensure_descriptors()["lastIndex"] = PropertyDescriptor(current, PropertyAttributes::Writable);
}

bool Object::set_property_descriptor(const std::string& key, const PropertyDescriptor& desc) {
    note_attributes_observed(key);
    note_protector_write(this, key);   // defineProperty reaches the same slots
    switch (get_type()) {
        case ObjectType::Function: return static_cast<Function*>(this)->set_property_descriptor(key, desc);
        case ObjectType::TypedArray: return static_cast<TypedArrayBase*>(this)->set_property_descriptor(key, desc);
        case ObjectType::Custom: return static_cast<CustomObjectBase*>(this)->set_property_descriptor(key, desc);
        default: return set_property_descriptor_default(key, desc);
    }
}

bool Object::set_property_descriptor_default(const std::string& key, const PropertyDescriptor& desc) {
    Collector::write_barrier(this);
    // [[DefineOwnProperty]] on a Proxy is just its "defineProperty" trap.
    // The generic logic below would call has_own_property() first, firing the
    // unrelated "has" trap instead.
    if (get_type() == ObjectType::Proxy) {
        return static_cast<Proxy*>(this)->define_property_trap(make_prop_key_value(key), desc);
    }

    // Bumped up front rather than at each of this function's many return
    // points -- defineProperty can create/attach-accessor/change attributes,
    // any of which affects blocker status; a failed call bumping too is
    // safe, just an occasional over-invalidation.
    if (used_as_prototype()) note_prototype_changed();
    // A brand-new plain data property carrying exactly the default attributes is what an assignment creates: it goes into the shape, and no descriptor of any
    // object changes, so no cache that holds one has anything to be told (JSON.parse, spread and the arrays that map and filter make define every member this way:
    // each used to retire every cached getter and method of the page).
    if (get_type() == ObjectType::Ordinary && desc.is_data_descriptor() && desc.has_value() &&
        desc.has_writable() && desc.is_writable() && desc.has_enumerable() && desc.is_enumerable() &&
        desc.has_configurable() && desc.is_configurable() && !is_array_index(key) && !has_own_property(key)) {
        if (!is_extensible()) return false;
        store_in_overflow(key, desc.get_value());
        return true;
    }
    // Writable and configurable but not enumerable (a class's methods on its prototype): the shape carries that, no descriptor map is needed.
    if (get_type() == ObjectType::Ordinary && shape_ && !descriptors() && desc.is_data_descriptor() && desc.has_value() && desc.has_writable() && desc.is_writable() &&
        desc.has_configurable() && desc.is_configurable() && !(desc.has_enumerable() && desc.is_enumerable()) && !is_array_index(key) && !has_own_property(key) &&
        // (Private names, symbols and internal slots are looked for in the descriptor map.)
        !is_hidden_own_key(key) && !(!key.empty() && key[0] == '#')) {
        if (!is_extensible()) return false;
        if (Shape* next = shape_->transition_hidden(key)) {
            Collector::write_barrier(this);
            shape_ = next;
            note_shape_facts();
            const uint32_t count = next->slot_count();
            ensure_shape_capacity(count);
            *shape_slot_ptr(count - 1) = desc.get_value();
            return true;
        }
    }
    // Same reasoning for descriptor_epoch_: this function is the only place
    // an own defineProperty call can introduce a descriptors_ override,
    // rare enough in practice that bumping unconditionally here (rather
    // than at each of its several descriptors_ write sites) costs nothing
    // measurable.
    // Except for a key the object did not have, on an object that is nobody's prototype and no scope's: what any cache holds about such an
    // object's own properties is checked against the object's own descriptor flag or map when it is used (a cache of what its prototypes hold
    // is the prototypes' epoch's), and a key it did not have was in no cache of its values. pdf.js defines a property this way on a fresh object
    // for every lazily computed value, and each one retired every cached builtin method and getter of the page. (A map whose insert moves its
    // entries still moves the epoch: a dictionary object's cache points into it.)
    static const bool quiet_new_keys = [] { const char* e = std::getenv("QUANTA_QUIET_NEW_DESC"); return !(e && e[0] == '0'); }();
    const bool quiet = quiet_new_keys && (get_type() == ObjectType::Ordinary || get_type() == ObjectType::Function) && !used_as_prototype() &&
                       !is_array_index(key) && !(!key.empty() && key[0] == '#') && !is_binding_object(this) &&
                       (!descriptors() || descriptors()->insert_keeps_addresses()) && !has_own_property(key);
    // (Held to the end: ensure_descriptors moves it on every insert.)
    std::optional<DescriptorEpochHold> quiet_hold;
    if (quiet) quiet_hold.emplace();
    else bump_descriptor_epoch();

    // Runs before the configurability checks below: an out-of-range length throws
    // RangeError even when the descriptor also conflicts with length's non-configurability.
    if (get_type() == ObjectType::Array && key == "length") {
        // ValidateAndApplyPropertyDescriptor against the virtual length: it is
        // writable (until told otherwise), never enumerable and never
        // configurable, so any request to change those two is rejected and
        // whatever is left merges onto what the array already reports.
        if (desc.is_accessor_descriptor()) return false;
        // ArraySetLength 10.4.2.4 step 3: the new length is coerced before any
        // attribute is consulted, so an invalid one is a RangeError even when
        // the descriptor also asks for something the attributes would refuse.
        // The result is carried down rather than re-derived -- the coercion is
        // observable and the spec counts the calls.
        double coerced = 0;
        if (desc.has_value()) {
            if (!array_set_length_coerce(current_context_, desc.get_value(), coerced)) return false;
        }
        if (desc.has_enumerable() && desc.is_enumerable()) return false;
        if (desc.has_configurable() && desc.is_configurable()) return false;
        // Read after the coercion, not before: step 7 fetches the current
        // length descriptor at that point, and a valueOf is free to have made
        // it non-writable in the meantime.
        PropertyDescriptor cur = get_property_descriptor("length");
        bool cur_writable = !cur.has_writable() || cur.is_writable();
        if (!cur_writable) {
            // Frozen length: only a no-op redefinition is allowed.
            if (desc.has_writable() && desc.is_writable()) return false;
            // Compared against the already-coerced number: re-running
            // ToNumber here would be a third observable conversion of a value
            // the spec converts exactly twice.
            if (desc.has_value() &&
                coerced != static_cast<double>(get_length())) return false;
            return true;
        }
        // ArraySetLength 10.4.2.4 step 17: a length that could not shrink all
        // the way still reports failure, but the writable change it carried is
        // applied either way.
        bool applied = true;
        if (desc.has_value()) {
            if (!set_array_length_coerced(static_cast<uint32_t>(coerced))) applied = false;
        }
        if (desc.has_writable() && !desc.is_writable()) {
            // The one thing the header cannot record, so it takes a descriptor
            // -- filled in completely, since it replaces what every reader
            // would otherwise synthesize.
            PropertyDescriptor stored(Value(static_cast<double>(get_length())),
                                      PropertyAttributes::None);
            stored.set_writable(false);
            stored.set_enumerable(false);
            stored.set_configurable(false);
            bump_descriptor_epoch();
            ensure_descriptors()["length"] = stored;
        }
        return applied;
    }
    // Captured before any placeholder (store_in_overflow) write below can make
    // has_own_property look true for a property that's brand new in this very call.
    bool existed_before_this_call = has_own_property(key);

    // Reject new properties on non-extensible objects
    if (!is_extensible() && !existed_before_this_call) {
        return false;
    }

    // A brand-new plain data property carrying exactly the default attributes
    // is indistinguishable from what an assignment creates, so it belongs in
    // the shape like one. Defining it through descriptors_ instead materialized
    // a map for the object and dropped it out of shape mode -- and JSON.parse
    // defines every member of every parsed object this way, so a payload paid
    // a map entry per key. Anything exotic, pre-existing, index-shaped or
    // short of all three attributes still takes the full path below.
    if (get_type() == ObjectType::Ordinary && !existed_before_this_call &&
        desc.is_data_descriptor() && desc.has_value() &&
        desc.has_writable() && desc.is_writable() &&
        desc.has_enumerable() && desc.is_enumerable() &&
        desc.has_configurable() && desc.is_configurable() &&
        !is_array_index(key)) {
        store_in_overflow(key, desc.get_value());
        return true;
    }

    HybridDescriptorMap& descs = ensure_descriptors();

    // An accessor kept in the shape's slots (a literal's) has no place for a value: turning it into anything else goes through the descriptor map.
    if (shape_ && !desc.is_accessor_descriptor() && shape_->is_accessor_slot(key)) migrate_to_dictionary_mode();

    // Early non-configurable check -- runs BEFORE elements_ is written.
    // Covers both descriptors_-stored and externally-stored (e.g. Array.length) properties.
    if (current_context_ && has_own_property(key)) {
        // get_property_descriptor (not the raw descriptors_ entry) so that Arguments
        // param-mapped slots are seen as the DATA descriptor they present to callers,
        // not the internal accessor used for the parameter-binding mapping.
        PropertyDescriptor existing_desc = get_property_descriptor(key);
        if (existing_desc.has_configurable() && !existing_desc.is_configurable()) {
            if (desc.has_configurable() && desc.is_configurable()) {
                return false; // caller (defineProperty_fn/defineProperties_fn) handles throwing
            }
            if (desc.has_enumerable() && desc.is_enumerable() != existing_desc.is_enumerable()) {
                return false;
            }
            if (!desc.is_generic_descriptor()) {
                bool existing_is_accessor = existing_desc.is_accessor_descriptor();
                bool new_is_accessor = desc.is_accessor_descriptor();
                if (existing_is_accessor != new_is_accessor) return false;
                if (existing_is_accessor) {
                    if (desc.has_getter() && desc.get_getter() != existing_desc.get_getter()) return false;
                    if (desc.has_setter() && desc.get_setter() != existing_desc.get_setter()) return false;
                } else {
                    if (existing_desc.has_writable() && !existing_desc.is_writable()) {
                        if (desc.has_writable() && desc.is_writable()) return false;
                        if (desc.has_value() && !desc.get_value().same_value(existing_desc.get_value())) return false;
                    }
                }
            }
        }
    }

    if (desc.is_data_descriptor()) {
        // ES6 9.4.4.3: if Arguments has a live param-mapped accessor for this index,
        // {value:V} updates the binding and keeps the mapping active (do not replace the accessor).
        // Only sever when desc explicitly sets writable:false.
        if (get_type() == ObjectType::Arguments && desc.has_value()) {
            auto* it = descs.find(key);
            if (it && it->is_accessor_descriptor()) {
                Function* gfn = it->get_getter()
                    ? as_function(it->get_getter()) : nullptr;
                if (gfn && gfn->is_mapped_arguments_accessor() && current_context_) {
                    bool still_valid = true;
                    // Update param binding
                    if (it->has_setter()) {
                        Function* setter_fn = as_function(it->get_setter());
                        if (setter_fn) {
                            setter_fn->call(*current_context_, {desc.get_value()}, Value(this));
                            // Defense-in-depth re-resolve (see the analogous
                            // comment in get_property_descriptor) -- `gfn` being
                            // provably genuine means `setter_fn` can no longer
                            // run attacker JS here, but keep the safe pattern.
                            it = descs.find(key);
                            still_valid = (it && it->is_accessor_descriptor());
                        }
                    }
                    if (still_valid) {
                        // Apply any attribute changes to the accessor descriptor
                        if (desc.has_enumerable())   it->set_enumerable(desc.is_enumerable());
                        if (desc.has_configurable()) it->set_configurable(desc.is_configurable());
                        // Sever only when explicitly non-writable
                        if (desc.has_writable() && !desc.is_writable()) {
                            PropertyDescriptor data(desc.get_value());
                            data.set_writable(false);
                            data.set_enumerable(it->is_enumerable());
                            data.set_configurable(it->is_configurable());
                            *it = data;
                            uint32_t idx;
                            if (is_array_index(key, &idx)) {
                                if (idx >= elements_length()) resize_elements(idx + 1);
                                (*element_ptr(idx)) = desc.get_value();
                            }
                        }
                        return true;
                    }
                    // Mapped slot vanished mid-call -- `it` may now be null.
                    // Unreachable in practice now that `gfn` is provably genuine
                    // (its call body never touches this object's own
                    // properties), but guard it explicitly below regardless.
                }
                // Non-param accessor (user-installed): just call its setter if present
                if (it && it->has_setter() && current_context_) {
                    Function* setter_fn = as_function(it->get_setter());
                    if (setter_fn) setter_fn->call(*current_context_, {desc.get_value()}, Value(this));
                }
            }
        }
        uint32_t index;
        if (is_array_index(key, &index)) {
            // Growing past a non-writable "length" must throw, not silently grow.
            if (get_type() == ObjectType::Array && desc.has_value() &&
                static_cast<double>(index) >= static_cast<double>(get_length())) {
                PropertyDescriptor length_desc = get_property_descriptor("length");
                if (length_desc.has_writable() && !length_desc.is_writable()) {
                    return false;
                }
            }
            // cap growth to avoid huge upfront allocation on a sparse high index --
            // only consult the cost check when this index would actually GROW the
            // dense array; an already-in-bounds index needs no growth at all, and
            // sparse_growth_too_costly(index, old_size) underflows (uint64_t wraps)
            // if index < old_size, wrongly reporting an in-bounds write as "too costly".
            bool index_in_bounds = index < elements_length();
            if (desc.has_value() && (index_in_bounds || !sparse_growth_too_costly(index, elements_length()))) {
                if (index >= elements_length()) {
                    size_t old_size = elements_length();
                    resize_elements(static_cast<uint32_t>(index + 1));
                    // Mark intermediate positions as holes, matching set_element().
                    if (index > old_size) {
                        auto& de = ensure_deleted_elements();
                        for (size_t i = old_size; i < index; ++i) {
                            de.insert(static_cast<uint32_t>(i));
                        }
                    }
                }
                (*element_ptr(index)) = desc.get_value();
                if (auto* de = deleted_elements()) de->erase(index);
                // ArraySetLength side effect: defining index N on an Array bumps length to N+1
                // if N >= current length (15.4.5.1 step 4.e.ii).
                if (get_type() == ObjectType::Array) {
                    bump_array_length(static_cast<double>(index) + 1);
                }
            } else if (desc.has_value()) {
                // Beyond the dense-array growth cap -- same sparse_overflow_ fallback as set_element().
                store_in_overflow(key, desc.get_value());
                if (get_type() == ObjectType::Array) {
                    bump_array_length(static_cast<double>(index) + 1);
                }
            }
        } else {
            // Array "length" must still go through ToUint32 validation (RangeError for
            // NaN/negative/non-integer/>2^32-1) even via defineProperty -- the overflow
            // fast path below bypasses Object::set_property's length-specific checks.
            Value coerced_value = desc.get_value();
            bool length_shrink_blocked = false;
            if (get_type() == ObjectType::Array && key == "length" && desc.has_value()) {
                double length_double = desc.get_value().to_number();
                if (current_context_ && current_context_->has_exception()) return false;
                // to_number() swallows the "valueOf/toString both non-primitive" case as NaN;
                // re-check explicitly here so it throws instead of yielding a bogus RangeError.
                if (std::isnan(length_double) && desc.get_value().is_object() && current_context_) {
                    Object* val_obj = desc.get_value().as_object();
                    bool got_primitive = false;
                    Value valueOf_fn = val_obj->get_property("valueOf");
                    if (current_context_->has_exception()) return false;
                    if (valueOf_fn.is_function()) {
                        Value prim = valueOf_fn.as_function()->call(*current_context_, {}, desc.get_value());
                        if (current_context_->has_exception()) return false;
                        got_primitive = !prim.is_object() && !prim.is_function();
                    }
                    if (!got_primitive) {
                        Value toString_fn = val_obj->get_property("toString");
                        if (current_context_->has_exception()) return false;
                        if (toString_fn.is_function()) {
                            Value prim = toString_fn.as_function()->call(*current_context_, {}, desc.get_value());
                            if (current_context_->has_exception()) return false;
                            got_primitive = !prim.is_object() && !prim.is_function();
                        }
                    }
                    if (!got_primitive) {
                        current_context_->throw_type_error("Cannot convert object to primitive value");
                        return false;
                    }
                }
                if (length_double < 0 || length_double != std::floor(length_double) || length_double > 4294967295.0) {
                    if (current_context_) current_context_->throw_range_error("Invalid array length");
                    return false;
                }
                coerced_value = Value(length_double);
                // Shrink stops at the first non-configurable element; final length = that index+1.
                if (length_double < elements_length()) {
                    size_t old_size = elements_length();
                    size_t requested_size = static_cast<size_t>(length_double);
                    size_t actual_size = old_size;
                    auto* de = deleted_elements();
                    for (size_t i = old_size; i-- > requested_size; ) {
                        bool is_hole = de && de->count(static_cast<uint32_t>(i));
                        if (!is_hole) {
                            auto* dit = descs.find(std::to_string(i));
                            if (dit && !dit->is_configurable()) {
                                length_shrink_blocked = true;
                                actual_size = i + 1;
                                break;
                            }
                        }
                        actual_size = i;
                    }
                    resize_elements(static_cast<uint32_t>(actual_size));
                    for (size_t i = actual_size; i < old_size; ++i) {
                        descs.erase(std::to_string(i));
                    }
                    if (length_shrink_blocked) coerced_value = Value(static_cast<double>(actual_size));
                }
            }
            // Directly update the shape slot to bypass writable check on existing props.
            // Descriptor-only keys must NOT take this branch: they go through the virtual
            // set_property() below, which subclasses (Function "prototype"/"name") intercept.
            if (desc.has_value()) {
                if (has_shape_slot(key)) {
                    set_shape_slot(key, coerced_value);
                    // get_property_descriptor() checks descriptors_ first -- keep it in sync.
                    if (auto* it = descs.find(key)) {
                        it->set_value(coerced_value);
                    }
                    // A bare value write must not silently drop an explicit attribute
                    // change (e.g. defineProperty({value, configurable:true}) on a
                    // property whose attrs so far only lived implicitly/in shape defaults).
                    // An accessor turning into a data property is merged below, against the accessor it was.
                    auto* accessor_entry = descs.find(key);
                    const bool was_accessor = existed_before_this_call && accessor_entry &&
                                              accessor_entry->is_accessor_descriptor();
                    if (!was_accessor && (desc.has_writable() || desc.has_enumerable() || desc.has_configurable())) {
                        PropertyDescriptor merged = get_property_descriptor(key);
                        merged.set_value(coerced_value);
                        if (desc.has_writable())     merged.set_writable(desc.is_writable());
                        if (desc.has_enumerable())   merged.set_enumerable(desc.is_enumerable());
                        if (desc.has_configurable()) merged.set_configurable(desc.is_configurable());
                        note_descriptor_key(key); descs[key] = merged;
                    }
                } else if (existed_before_this_call) {
                    auto* existing_entry = descs.find(key);
                    if (existing_entry && existing_entry->is_accessor_descriptor()) {
                        // An accessor turned into a data property: [[DefineOwnProperty]] stores the
                        // value; calling set_property would run the very setter being replaced.
                        store_in_overflow(key, coerced_value);
                    } else {
                        set_property(key, coerced_value, desc.get_attributes());
                    }
                } else {
                    // [[DefineOwnProperty]] creates own property directly, bypassing inherited setters
                    store_in_overflow(key, coerced_value);
                    note_descriptor_key(key); descs[key] = desc;
                }
            }
            if (length_shrink_blocked) {
                if (current_context_) current_context_->throw_type_error("Cannot redefine non-configurable array element");
                return false;
            }
        }
    } else if (desc.is_accessor_descriptor() || desc.is_generic_descriptor()) {
        // Ensure the property exists (in overflow) so has_own_property works
        uint32_t index;
        if (is_array_index(key, &index)) {
            uint32_t new_size = index + 1;
            if (get_type() == ObjectType::Array && new_size > get_length()) {
                bump_array_length(static_cast<double>(new_size));
            }
        } else if (!has_own_property(key)) {
            store_in_overflow(key, Value());
        }
    }

    // Merge attribute-only descriptors: generic descriptors, and data descriptors that
    // specify writable/enumerable/configurable but not value (e.g. defineProperty with
    // {writable:false} alone must not overwrite the existing value).
    bool is_attr_only = desc.is_generic_descriptor() ||
                        (desc.is_data_descriptor() && !desc.has_value());
    // A descriptor entry alone doesn't prove the property pre-existed: the
    // placeholder store_in_overflow() above creates a Default-attrs entry on
    // dictionary-mode objects. A brand-new property must still take the create
    // path (WEC=false spec default), not inherit those placeholder attrs.
    if (is_attr_only) {
        if (existed_before_this_call && descs.count(key)) {
            PropertyDescriptor& existing = descs[key];
            // Non-configurable property enforcement -- only when configurable was explicitly set to false
            // and only when called from a live JS context (not during engine initialization)
            if (current_context_ && existing.has_configurable() && !existing.is_configurable()) {
                // Cannot change configurable to true
                if (desc.has_configurable() && desc.is_configurable()) {
                    current_context_->throw_type_error("Cannot redefine non-configurable property: " + key);
                    return false;
                }
                // Cannot change enumerable
                if (existing.has_enumerable() && desc.has_enumerable() && desc.is_enumerable() != existing.is_enumerable()) {
                    current_context_->throw_type_error("Cannot change enumerable of non-configurable property: " + key);
                    return false;
                }
            }
            // ES6 9.4.4.3: if defineProperty makes a mapped arg non-writable, sever the mapping.
            if (get_type() == ObjectType::Arguments && existing.is_accessor_descriptor() &&
                    desc.has_writable() && !desc.is_writable()) {
                Function* gfn = existing.get_getter()
                    ? as_function(existing.get_getter()) : nullptr;
                if (gfn && gfn->is_mapped_arguments_accessor() && current_context_) {
                    // Capture before the call, and re-resolve after (below) as
                    // defense-in-depth -- see the analogous comment in
                    // get_property_descriptor.
                    bool was_enumerable = existing.is_enumerable();
                    bool was_configurable = existing.is_configurable();
                    Value cur = gfn->call(*current_context_, {}, Value(this));
                    // Re-resolve after the call instead of writing through the
                    // (possibly now-dangling) `existing` reference.
                    auto* it2 = descs.find(key);
                    if (it2) {
                        PropertyDescriptor data(cur);
                        data.set_writable(false);
                        data.set_enumerable(was_enumerable);
                        data.set_configurable(was_configurable);
                        if (desc.has_enumerable())   data.set_enumerable(desc.is_enumerable());
                        if (desc.has_configurable()) data.set_configurable(desc.is_configurable());
                        *it2 = data;
                        uint32_t idx;
                        if (is_array_index(key, &idx)) {
                            if (idx >= elements_length()) resize_elements(idx + 1);
                            (*element_ptr(idx)) = cur;
                        }
                    }
                    // Whether or not the slot still existed, the mapping-sever
                    // request has been handled (or the target vanished, which
                    // makes it moot) -- either way this call is done.
                    return true;
                }
            }
            if (desc.is_data_descriptor() && existing.is_accessor_descriptor()) {
                // {writable: ...} makes it a data property, valued undefined, keeping what it
                // was not told to change.
                PropertyDescriptor data{Value(), PropertyAttributes::None};
                data.set_writable(desc.is_writable());
                data.set_enumerable(desc.has_enumerable() ? desc.is_enumerable() : existing.is_enumerable());
                data.set_configurable(desc.has_configurable() ? desc.is_configurable() : existing.is_configurable());
                store_in_overflow(key, Value());
                note_descriptor_key(key); descs[key] = data;
                return true;
            }
            if (desc.has_writable())     existing.set_writable(desc.is_writable());
            if (desc.has_enumerable())   existing.set_enumerable(desc.is_enumerable());
            if (desc.has_configurable()) existing.set_configurable(desc.is_configurable());
        } else {
            // No existing descriptor entry -- create one preserving the current value.
            // Brand-new properties default to WEC=false (spec); only a property that
            // genuinely existed before this call inherits the WEC=true shape default.
            // get_own_property() (not get_property()) since a brand-new own property must
            // default to undefined, not whatever the prototype chain happens to expose.
            Value current_val = existed_before_this_call ? get_own_property(key) : Value();
            PropertyDescriptor merged(current_val,
                existed_before_this_call ? PropertyAttributes::Default : PropertyAttributes::None);
            if (desc.has_writable())     merged.set_writable(desc.is_writable());
            if (desc.has_enumerable())   merged.set_enumerable(desc.is_enumerable());
            if (desc.has_configurable()) merged.set_configurable(desc.is_configurable());
            note_descriptor_key(key); descs[key] = merged;
            push_extra_property_order(key);
        }
    } else {
        // When replacing with a data/accessor descriptor that doesn't specify all attribute
        // flags, merge the unspecified ones from the existing descriptor so we don't silently
        // reset writable/enumerable/configurable to their defaults.
        if (existed_before_this_call && descs.count(key)) {
            PropertyDescriptor& existing = descs[key];
            // Enforce non-configurable constraints (same as ObjectBuiltin.cpp user-space check,
            // but also catches C++ callers like JSON.parse's CreateDataProperty).
            if (current_context_ && existing.has_configurable() && !existing.is_configurable()) {
                if (desc.has_configurable() && desc.is_configurable()) return false;
                bool existing_is_accessor = existing.is_accessor_descriptor();
                bool new_is_accessor = desc.is_accessor_descriptor();
                if (existing_is_accessor != new_is_accessor) return false;
                if (!existing_is_accessor && existing.has_writable() && !existing.is_writable()) {
                    if (desc.has_writable() && desc.is_writable()) return false;
                }
            }
            PropertyDescriptor merged = desc;
            if (!desc.has_writable())     { if (existing.has_writable())     merged.set_writable(existing.is_writable()); }
            if (!desc.has_enumerable())   { if (existing.has_enumerable())   merged.set_enumerable(existing.is_enumerable()); }
            if (!desc.has_configurable()) { if (existing.has_configurable()) merged.set_configurable(existing.is_configurable()); }
            // Preserve existing getter/setter when not specified in the new accessor descriptor.
            // Exception: don't preserve param-mapped Arguments setters (spec 10.4.4.4: defining
            // an accessor on a mapped slot severs the mapping, clearing the setter).
            if (desc.is_accessor_descriptor() && existing.is_accessor_descriptor()) {
                bool is_param_mapped = false;
                if (existing.has_getter()) {
                    Function* gfn = as_function(existing.get_getter());
                    if (gfn && gfn->is_mapped_arguments_accessor()) is_param_mapped = true;
                }
                if (!is_param_mapped) {
                    if (!desc.has_getter() && existing.has_getter()) merged.set_getter(existing.get_getter());
                    if (!desc.has_setter() && existing.has_setter()) merged.set_setter(existing.get_setter());
                }
            }
            note_descriptor_key(key); descs[key] = merged;
        } else {
            // No existing descriptor entry. For a property already in shape/overflow,
            // preserve the unspecified attributes (shape default is WEC=true) so that
            // defineProperty({value:X}) on an existing enumerable prop keeps it enumerable.
            if (existed_before_this_call) {
                PropertyDescriptor current = get_property_descriptor(key);
                PropertyDescriptor merged = desc;
                if (!desc.has_writable()     && current.has_writable())     merged.set_writable(current.is_writable());
                if (!desc.has_enumerable()   && current.has_enumerable())   merged.set_enumerable(current.is_enumerable());
                if (!desc.has_configurable() && current.has_configurable()) merged.set_configurable(current.is_configurable());
                note_descriptor_key(key); descs[key] = merged;
            } else {
                note_descriptor_key(key); descs[key] = desc;
            }
            push_extra_property_order(key);
        }
    }

    return true;
}

void CustomObjectBase::trace(Visitor& v) {
    switch (get_custom_kind()) {
        case CustomKind::Generator: static_cast<Generator*>(this)->trace(v); return;
        case CustomKind::AsyncGenerator: static_cast<AsyncGenerator*>(this)->trace(v); return;
        case CustomKind::AsyncHold: static_cast<AsyncHold*>(this)->trace(v); return;
        case CustomKind::ArrayIterator: static_cast<ArrayIterator*>(this)->trace(v); return;
        case CustomKind::MapIterator: static_cast<MapIterator*>(this)->trace(v); return;
        case CustomKind::SetIterator: static_cast<SetIterator*>(this)->trace(v); return;
        case CustomKind::Host: static_cast<DOMObject*>(this)->trace(v); return;
        // AsyncIterator/StringIterator/ModuleNamespace/DeferredNamespace hold
        // no extra cell references and rely on the base body as-is.
        default: trace_default(v); return;
    }
}

bool CustomObjectBase::has_property(const std::string& key) const {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<const ModuleNamespaceObject*>(this)->has_property(key);
        case CustomKind::DeferredNamespace: return static_cast<const DeferredNamespaceObject*>(this)->has_property(key);
        case CustomKind::Host: return static_cast<const DOMObject*>(this)->legacy_has_property(key);
        default: return has_property_default(key);
    }
}

bool CustomObjectBase::has_own_property(const std::string& key) const {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<const ModuleNamespaceObject*>(this)->has_own_property(key);
        case CustomKind::DeferredNamespace: return static_cast<const DeferredNamespaceObject*>(this)->has_own_property(key);
        case CustomKind::Host: return static_cast<const DOMObject*>(this)->legacy_has_own_property(key);
        default: return has_own_property_default(key);
    }
}

Value CustomObjectBase::get_property(const std::string& key) const {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<const ModuleNamespaceObject*>(this)->get_property(key);
        case CustomKind::DeferredNamespace: return static_cast<const DeferredNamespaceObject*>(this)->get_property(key);
        case CustomKind::Host: return static_cast<const DOMObject*>(this)->legacy_get_property(key);
        default: return get_property_default(key);
    }
}

bool CustomObjectBase::set_property(const std::string& key, const Value& value, PropertyAttributes attrs) {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<ModuleNamespaceObject*>(this)->set_property(key, value, attrs);
        case CustomKind::DeferredNamespace: return static_cast<DeferredNamespaceObject*>(this)->set_property(key, value, attrs);
        case CustomKind::Host: return static_cast<DOMObject*>(this)->legacy_set_property(key, value, attrs);
        default: return set_property_default(key, value, attrs);
    }
}

bool CustomObjectBase::delete_property(const std::string& key) {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<ModuleNamespaceObject*>(this)->delete_property(key);
        case CustomKind::DeferredNamespace: return static_cast<DeferredNamespaceObject*>(this)->delete_property(key);
        case CustomKind::Host: return static_cast<DOMObject*>(this)->legacy_delete_property(key);
        default: return delete_property_default(key);
    }
}

std::vector<std::string> CustomObjectBase::get_own_property_keys() const {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<const ModuleNamespaceObject*>(this)->get_own_property_keys();
        case CustomKind::DeferredNamespace: return static_cast<const DeferredNamespaceObject*>(this)->get_own_property_keys();
        case CustomKind::Host: return static_cast<const DOMObject*>(this)->legacy_get_own_property_keys();
        default: return get_own_property_keys_default();
    }
}

std::vector<std::string> CustomObjectBase::get_enumerable_keys() const {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<const ModuleNamespaceObject*>(this)->get_enumerable_keys();
        case CustomKind::DeferredNamespace: return static_cast<const DeferredNamespaceObject*>(this)->get_enumerable_keys();
        case CustomKind::Host: return static_cast<const DOMObject*>(this)->legacy_get_enumerable_keys();
        default: return get_enumerable_keys_default();
    }
}

PropertyDescriptor CustomObjectBase::get_property_descriptor(const std::string& key) const {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<const ModuleNamespaceObject*>(this)->get_property_descriptor(key);
        case CustomKind::DeferredNamespace: return static_cast<const DeferredNamespaceObject*>(this)->get_property_descriptor(key);
        case CustomKind::Host: return static_cast<const DOMObject*>(this)->legacy_get_property_descriptor(key);
        default: return get_property_descriptor_default(key);
    }
}

bool CustomObjectBase::set_property_descriptor(const std::string& key, const PropertyDescriptor& desc) {
    switch (get_custom_kind()) {
        case CustomKind::ModuleNamespace: return static_cast<ModuleNamespaceObject*>(this)->set_property_descriptor(key, desc);
        case CustomKind::DeferredNamespace: return static_cast<DeferredNamespaceObject*>(this)->set_property_descriptor(key, desc);
        case CustomKind::Host: return static_cast<DOMObject*>(this)->legacy_set_property_descriptor(key, desc);
        default: return set_property_descriptor_default(key, desc);
    }
}

uint32_t Object::get_length() const {
    if (get_type() == ObjectType::Proxy) {
        return static_cast<const Proxy*>(this)->get_length();
    }
    if (get_type() == ObjectType::TypedArray) {
        return static_cast<uint32_t>(static_cast<const TypedArrayBase*>(this)->length());
    }
    if (get_type() == ObjectType::Array || get_type() == ObjectType::Arguments) {
        // A descriptor only exists when defineProperty recorded something the
        // header cannot express (a non-writable length); it wins when it does.
        // Arguments objects are built on the array representation and are
        // retyped only after their length is set, so they read the same way.
        if (auto* d = descriptors()) {
            if (auto* it = d->find("length")) {
                if (it->is_data_descriptor() && it->has_value() && it->get_value().is_number()) {
                    return static_cast<uint32_t>(it->get_value().as_number());
                }
            }
        }
        return array_length();
    }
    // plain array-likes (e.g. Array.prototype.every.call(plainObj)) store length as a property
    // ToLength per spec: coerce length via ToNumber. Apply to all non-Array/Arguments types
    // so that Boolean/Number/String wrappers and custom objects with prototype-chain length work.
    if (get_type() != ObjectType::Array && get_type() != ObjectType::Arguments
        && get_type() != ObjectType::TypedArray && has_property("length")) {
        Value length_val = get_property("length");
        if (!length_val.is_symbol() && !length_val.is_undefined() && !length_val.is_null()) {
            double n = length_val.to_number();
            if (!std::isnan(n) && n >= 0) {
                if (std::isinf(n)) return static_cast<uint32_t>(elements_length()); // Infinity: use actual size
                return static_cast<uint32_t>(std::min(n, (double)UINT32_MAX));
            }
            return 0; // NaN or negative: ToLength = 0
        }
        // length property exists but getter returns undefined/null: ToLength = 0
        return 0;
    }
    // No "length" property at all on a generic object: ToLength(undefined) = 0.
    if (get_type() != ObjectType::Array && get_type() != ObjectType::Arguments
        && get_type() != ObjectType::TypedArray) {
        return 0;
    }
    return static_cast<uint32_t>(elements_length());
}

void Object::set_length(uint32_t length) {
    if (get_type() == ObjectType::Array) {
        // The header holds it. Going through a descriptor gave every array a
        // descriptor map -- hundreds of bytes for one number -- and dropped it
        // into dictionary mode, which costs the array its shape as well.
        if (length < elements_length()) resize_elements(length);
        ensure_butterfly_extras().array_length = length;
        invalidate_dense();
        // An array with no hole, nothing sparse and no index descriptor is dense up to its element count whatever its length (kDensePrefixBit).
        if (!has_index_descriptor()) {
            auto* holes = deleted_elements();
            auto* sparse = sparse_overflow();
            if ((!holes || holes->empty()) && (!sparse || sparse->empty())) mark_dense_prefix();
        }
        return;
    }
    PropertyDescriptor length_desc(Value(static_cast<double>(length)),
        static_cast<PropertyAttributes>(PropertyAttributes::Writable));
    set_property_descriptor("length", length_desc);
}

void Object::push(const Value& value) {
    uint32_t length = get_length();
    set_element(length, value);
    set_length(length + 1);
}

Value Object::pop() {
    uint32_t length = get_length();
    if (length == 0) {
        return Value();
    }
    
    Value result = get_element(length - 1);
    delete_element(length - 1);
    set_length(length - 1);
    return result;
}

void Object::unshift(const Value& value) {
    uint32_t length = get_length();

    for (uint32_t i = length; i > 0; --i) {
        if (i < elements_length()) {
            Value element = get_element(i - 1);
            set_element(i, element);
        }
    }
    
    set_element(0, value);
    set_length(length + 1);
}

Value Object::shift() {
    uint32_t length = get_length();
    if (length == 0) {
        return Value();
    }
    
    Value result = get_element(0);
    
    for (uint32_t i = 0; i < length - 1; ++i) {
        Value element = get_element(i + 1);
        set_element(i, element);
    }
    
    delete_element(length - 1);
    set_length(length - 1);
    return result;
}

std::unique_ptr<Object> Object::map(Function* callback, Context& ctx, const Value& thisArg) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    uint32_t length = get_length();
    auto result = ObjectFactory::create_array(length);

    for (uint32_t i = 0; i < length; i++) {
        Value element = get_element(i);
        if (!element.is_undefined()) {
            if (callback) {
                try {
                    std::vector<Value> args = {
                        element,
                        Value(static_cast<double>(i)),
                        Value(this)
                    };

                    Value mapped_value = callback->call(ctx, args, thisArg);
                    if (!ctx.has_exception()) {
                        result->set_element(i, mapped_value);
                    } else {
                        break;
                    }
                } catch (const std::exception& e) {
                    result->set_element(i, Value());
                }
            } else {
                result->set_element(i, element);
            }
        }
    }

    return result;
}

std::unique_ptr<Object> Object::filter(Function* callback, Context& ctx, const Value& thisArg) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    uint32_t length = get_length();
    auto result = ObjectFactory::create_array(0);
    uint32_t result_index = 0;

    for (uint32_t i = 0; i < length; i++) {
        Value element = get_element(i);
        if (!element.is_undefined()) {
            const Value args[] = {element, Value(static_cast<double>(i)), Value(this)};
            Value should_include = callback->call_register_args(ctx, args, thisArg);
            if (ctx.has_exception()) return nullptr;

            if (should_include.to_boolean()) {
                result->set_element(result_index++, element);
            }
        }
    }

    result->set_length(result_index);
    return result;
}

void Object::forEach(Function* callback, Context& ctx, const Value& thisArg) {
    if (get_type() != ObjectType::Array) {
        return;
    }

    uint32_t length = get_length();

    for (uint32_t i = 0; i < length; i++) {
        Value element = get_element(i);
        if (!element.is_undefined()) {
            const Value args[] = {element, Value(static_cast<double>(i)), Value(this)};

            Value result = callback->call_register_args(ctx, args, thisArg);
            if (ctx.has_exception()) return;
        }
    }
}

Value Object::reduce(Function* callback, const Value& initial_value, Context& ctx) {
    if (get_type() != ObjectType::Array) {
        return Value();
    }
    
    uint32_t length = get_length();
    Value accumulator = initial_value;
    uint32_t start_index = 0;
    
    if (initial_value.is_undefined() && length > 0) {
        accumulator = get_element(0);
        start_index = 1;
    }
    
    for (uint32_t i = start_index; i < length; i++) {
        Value element = get_element(i);
        if (!element.is_undefined()) {
            const Value args[] = {accumulator, element, Value(static_cast<double>(i)), Value(this)};
            accumulator = callback->call_register_args(ctx, args, Value());
            if (ctx.has_exception()) return Value();
        }
    }
    
    return accumulator;
}

Value Object::reduceRight(Function* callback, const Value& initial_value, Context& ctx) {
    if (get_type() != ObjectType::Array) {
        return Value();
    }

    uint32_t length = get_length();
    if (length == 0 && initial_value.is_undefined()) {
        ctx.throw_type_error("Reduce of empty array with no initial value");
        return Value();
    }

    Value accumulator = initial_value;
    int32_t start_index = static_cast<int32_t>(length) - 1;

    if (initial_value.is_undefined() && length > 0) {
        accumulator = get_element(length - 1);
        start_index = static_cast<int32_t>(length) - 2;
    }

    for (int32_t i = start_index; i >= 0; i--) {
        Value element = get_element(static_cast<uint32_t>(i));
        if (!element.is_undefined()) {
            const Value args[] = {accumulator, element, Value(static_cast<double>(i)), Value(this)};
            accumulator = callback->call_register_args(ctx, args, Value());
            if (ctx.has_exception()) return Value();
        }
    }

    return accumulator;
}

Value Object::groupBy(Function* callback, Context& ctx) {
    if (get_type() != ObjectType::Array) {
        return Value();
    }
    
    auto result = ObjectFactory::create_object();
    
    Value length_val = this->get_property("length");
    if (!length_val.is_number()) {
        return Value(result.release());
    }
    
    int length = static_cast<int>(length_val.to_number());
    
    for (int i = 0; i < length; i++) {
        Value element = this->get_property(std::to_string(i));
        
        const Value callback_args[] = {element, Value(static_cast<double>(i)), Value(this)};
        Value key = callback->call_register_args(ctx, callback_args, Value());
        std::string key_str = key.to_string();
        
        Value group = result->get_property(key_str);
        if (!group.is_object()) {
            auto new_group = ObjectFactory::create_array();
            result->set_property(key_str, Value(new_group.release()));
            group = result->get_property(key_str);
        }
        
        Object* group_array = group.as_object();
        Value group_length = group_array->get_property("length");
        int group_len = static_cast<int>(group_length.to_number());
        group_array->set_property(std::to_string(group_len), element);
        group_array->set_property("length", Value(static_cast<double>(group_len + 1)));
    }
    
    std::cout << "Array.groupBy: Grouped " << length << " elements into object with proper formatting" << std::endl;
    return Value(result.release());
}

std::unique_ptr<Object> Object::flat(uint32_t depth) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    auto result = ObjectFactory::create_array(0);
    uint32_t length = get_length();

    std::function<void(Object*, uint32_t)> flatten_into;
    flatten_into = [&](Object* source, uint32_t current_depth) {
        uint32_t source_length = source->get_length();
        for (uint32_t i = 0; i < source_length; i++) {
            Value element = source->get_element(i);

            if (element.is_object() && element.as_object()->is_array() && current_depth > 0) {
                flatten_into(element.as_object(), current_depth - 1);
            } else {
                result->push(element);
            }
        }
    };

    flatten_into(this, depth);
    return result;
}

std::unique_ptr<Object> Object::flatMap(Function* callback, Context& ctx, const Value& thisArg) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    auto result = ObjectFactory::create_array(0);
    uint32_t length = get_length();

    for (uint32_t i = 0; i < length; i++) {
        Value element = get_element(i);

        const Value args[] = {element, Value(static_cast<double>(i)), Value(this)};
        Value mapped = callback->call_register_args(ctx, args, thisArg);
        if (ctx.has_exception()) return result;

        if (mapped.is_object() && mapped.as_object()->is_array()) {
            Object* mapped_array = mapped.as_object();
            uint32_t mapped_length = mapped_array->get_length();
            for (uint32_t j = 0; j < mapped_length; j++) {
                result->push(mapped_array->get_element(j));
            }
        } else {
            result->push(mapped);
        }
    }

    return result;
}

Object* Object::copyWithin(int32_t target, int32_t start, int32_t end) {
    if (get_type() != ObjectType::Array) {
        return this;
    }

    uint32_t length = get_length();
    int32_t len = static_cast<int32_t>(length);

    int32_t to = target < 0 ? std::max(len + target, 0) : std::min(target, len);
    int32_t from = start < 0 ? std::max(len + start, 0) : std::min(start, len);
    int32_t final = end == -1 ? len : (end < 0 ? std::max(len + end, 0) : std::min(end, len));

    int32_t count = std::min(final - from, len - to);

    if (count <= 0) return this;

    if (from < to && to < from + count) {
        for (int32_t i = count - 1; i >= 0; i--) {
            set_element(static_cast<uint32_t>(to + i), get_element(static_cast<uint32_t>(from + i)));
        }
    } else {
        for (int32_t i = 0; i < count; i++) {
            set_element(static_cast<uint32_t>(to + i), get_element(static_cast<uint32_t>(from + i)));
        }
    }

    return this;
}

Value Object::findLast(Function* callback, Context& ctx, const Value& thisArg) {
    if (get_type() != ObjectType::Array) {
        return Value();
    }

    uint32_t length = get_length();
    for (int32_t i = static_cast<int32_t>(length) - 1; i >= 0; i--) {
        Value element = get_element(static_cast<uint32_t>(i));
        const Value args[] = {element, Value(static_cast<double>(i)), Value(this)};
        Value result = callback->call_register_args(ctx, args, thisArg);
        if (ctx.has_exception()) return Value();
        if (result.to_boolean()) {
            return element;
        }
    }
    return Value();
}

Value Object::findLastIndex(Function* callback, Context& ctx, const Value& thisArg) {
    if (get_type() != ObjectType::Array) {
        return Value(-1.0);
    }

    uint32_t length = get_length();
    for (int32_t i = static_cast<int32_t>(length) - 1; i >= 0; i--) {
        Value element = get_element(static_cast<uint32_t>(i));
        const Value args[] = {element, Value(static_cast<double>(i)), Value(this)};
        Value result = callback->call_register_args(ctx, args, thisArg);
        if (ctx.has_exception()) return Value(-1.0);
        if (result.to_boolean()) {
            return Value(static_cast<double>(i));
        }
    }
    return Value(-1.0);
}

std::unique_ptr<Object> Object::toSpliced(uint32_t start, uint32_t deleteCount, const std::vector<Value>& items) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    uint32_t length = get_length();
    uint32_t actualStart = std::min(start, length);
    uint32_t actualDeleteCount = std::min(deleteCount, length - actualStart);
    uint32_t newLength = length - actualDeleteCount + items.size();

    auto result = ObjectFactory::create_array(newLength);

    for (uint32_t i = 0; i < actualStart; i++) {
        result->set_element(i, get_element(i));
    }

    for (size_t i = 0; i < items.size(); i++) {
        result->set_element(actualStart + i, items[i]);
    }

    for (uint32_t i = actualStart + actualDeleteCount; i < length; i++) {
        result->set_element(items.size() + i - actualDeleteCount, get_element(i));
    }

    return result;
}

Object* Object::fill(const Value& value, int32_t start, int32_t end) {
    if (get_type() != ObjectType::Array) {
        return this;
    }

    uint32_t length = get_length();
    int32_t len = static_cast<int32_t>(length);

    int32_t k = start < 0 ? std::max(len + start, 0) : std::min(start, len);
    int32_t final = end == -1 ? len : (end < 0 ? std::max(len + end, 0) : std::min(end, len));

    for (int32_t i = k; i < final; i++) {
        set_element(static_cast<uint32_t>(i), value);
    }

    return this;
}

std::unique_ptr<Object> Object::toSorted(Function* compareFn, Context& ctx) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    uint32_t length = get_length();
    auto result = ObjectFactory::create_array(length);

    for (uint32_t i = 0; i < length; i++) {
        result->set_element(i, get_element(i));
    }

    if (compareFn) {
        for (uint32_t i = 0; i < length - 1; i++) {
            for (uint32_t j = 0; j < length - i - 1; j++) {
                Value a = result->get_element(j);
                Value b = result->get_element(j + 1);
                const Value args[] = {a, b};
                Value cmp = compareFn->call_register_args(ctx, args, Value());
                if (ctx.has_exception()) return result;
                if (cmp.to_number() > 0) {
                    result->set_element(j, b);
                    result->set_element(j + 1, a);
                }
            }
        }
    } else {
        for (uint32_t i = 0; i < length - 1; i++) {
            for (uint32_t j = 0; j < length - i - 1; j++) {
                Value a = result->get_element(j);
                Value b = result->get_element(j + 1);
                if (a.to_string() > b.to_string()) {
                    result->set_element(j, b);
                    result->set_element(j + 1, a);
                }
            }
        }
    }

    return result;
}

std::unique_ptr<Object> Object::with_method(uint32_t index, const Value& value) {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    uint32_t length = get_length();
    auto result = ObjectFactory::create_array(length);

    for (uint32_t i = 0; i < length; i++) {
        if (i == index) {
            result->set_element(i, value);
        } else {
            result->set_element(i, get_element(i));
        }
    }

    return result;
}

Value Object::at(int32_t index) {
    if (get_type() != ObjectType::Array) {
        return Value();
    }

    uint32_t length = get_length();
    int32_t len = static_cast<int32_t>(length);

    int32_t k = index < 0 ? len + index : index;

    if (k < 0 || k >= len) {
        return Value();
    }

    return get_element(static_cast<uint32_t>(k));
}

std::unique_ptr<Object> Object::toReversed() {
    if (get_type() != ObjectType::Array) {
        return ObjectFactory::create_array(0);
    }

    uint32_t length = get_length();
    auto result = ObjectFactory::create_array(length);

    for (uint32_t i = 0; i < length; i++) {
        result->set_element(i, get_element(length - 1 - i));
    }

    return result;
}

bool Object::is_shared_array_buffer() const {
    return get_type() == ObjectType::ArrayBuffer &&
           static_cast<const ArrayBuffer*>(this)->is_shared();
}

Object* Object::get_prototype() const {
    if (get_type() == ObjectType::Proxy) {
        return static_cast<const Proxy*>(this)->get_prototype();
    }
    return proto_;
}

void Object::prevent_extensions() {
    proto_.set_flag(kNotExtensible);
}

void Object::reopen_extensible() {
    // Engine-internal only (e.g. a deferred namespace filling its own exports);
    // user-visible extensibility is one-way.
    proto_.clear_flag(kNotExtensible);
}

void Object::seal() {
    prevent_extensions();

    auto prop_names = get_own_property_keys();
    for (const auto& prop_name : prop_names) {
        PropertyDescriptor desc = get_property_descriptor(prop_name);
        desc.set_configurable(false);
        set_property_descriptor(prop_name, desc);
    }
}

void Object::freeze() {
    prevent_extensions();

    auto prop_names = get_own_property_keys();
    for (const auto& prop_name : prop_names) {
        PropertyDescriptor desc = get_property_descriptor(prop_name);
        desc.set_configurable(false);
        desc.set_writable(false);
        set_property_descriptor(prop_name, desc);
    }
}

bool Object::is_sealed() const {
    if (is_extensible()) {
        return false;
    }

    auto prop_names = get_own_property_keys();
    for (const auto& prop_name : prop_names) {
        PropertyDescriptor desc = get_property_descriptor(prop_name);
        if (desc.is_configurable()) {
            return false;
        }
    }

    return true;
}

bool Object::is_frozen() const {
    if (is_extensible()) {
        return false;
    }

    auto prop_names = get_own_property_keys();
    for (const auto& prop_name : prop_names) {
        PropertyDescriptor desc = get_property_descriptor(prop_name);
        if (desc.is_configurable() || (desc.is_data_descriptor() && desc.is_writable())) {
            return false;
        }
    }

    return true;
}

bool Object::is_array_index(const std::string& key, uint32_t* index) const {
    if (key.empty() || key[0] < '0' || key[0] > '9') {
        return false;  // Must start with a digit
    }
    if (key[0] == '0' && key.length() > 1) {
        return false;  // No leading zeros (except "0" itself)
    }

    // (Digits only, at most ten of them, and below 2^32 - 1: read here rather than by strtoul, which a map keyed by numbers asked for on every lookup.)
    if (key.length() > 10) return false;
    uint64_t val = 0;
    for (const char c : key) {
        if (c < '0' || c > '9') return false;
        val = val * 10 + static_cast<uint64_t>(c - '0');
    }
    if (val > 0xFFFFFFFEULL) return false;
    if (index) *index = static_cast<uint32_t>(val);
    return true;
}

bool Object::sparse_growth_too_costly(uint32_t index, uint32_t old_size) {
    constexpr uint32_t kAbsoluteCap = 10000000;
    constexpr uint64_t kMaxSingleGap = 10000;
    if (index > kAbsoluteCap) return true;
    return (static_cast<uint64_t>(index) - old_size) > kMaxSingleGap;
}

void Object::define_fresh_property(const std::string& key, const PropertyDescriptor& desc) {
    migrate_to_dictionary_mode();
    note_descriptor_key(key);
    ensure_descriptors()[key] = desc;
    push_extra_property_order(key);
}

void Object::copy_fresh_properties(const Object& from) {
    migrate_to_dictionary_mode();
    ensure_descriptors().copy_inline(*from.peek_extras()->descriptors);
    RareExtras& e = ensure_extras();
    e.extra_property_order = from.peek_extras()->extra_property_order;
    e.next_order_snapshot = from.peek_extras()->next_order_snapshot;
}

void Object::fill_fresh_elements(const Value* values, uint32_t count) {
    if (count == 0) return;
    Collector::write_barrier(this);
    resize_elements(count);
    for (uint32_t i = 0; i < count; i++) *element_ptr(i) = values[i];
    if (get_type() == ObjectType::Array) bump_array_length(static_cast<double>(count));
}

bool Object::has_own_descriptors_or_order() const {
    if (descriptors()) return true;
    RareExtras* e = peek_extras();
    return e && !e->extra_property_order.empty();
}

void Object::set_fresh_value(size_t at, const Value& value) {
    Collector::write_barrier(this);
    peek_extras()->descriptors->inline_at(at).set_value(value);
}

bool Object::store_in_overflow(const std::string& key, const Value& value) {
    uint32_t index;
    if (is_array_index(key, &index)) {
        auto& overflow = ensure_sparse_overflow();
        bool is_new_property = overflow.find(index) == overflow.end();
        overflow[index] = value;
        if (is_new_property) {
            push_extra_property_order(key);
        }
        if (used_as_prototype()) note_prototype_changed();
        return true;
    }

    // Callers must not seed descriptors_ for this key before calling (see
    // set_property), or a brand-new key would look pre-existing here and skip
    // insertion-order tracking.
    auto* d0 = descriptors();
    bool is_new_property = !has_shape_slot(key) && !(d0 && d0->count(key) > 0);

    bool went_to_shape = set_shape_slot(key, value);
    if (!went_to_shape) {
        // Either the transition cap was hit on a new key, or this object already
        // migrated -- either way the value now belongs directly in descriptors_.
        migrate_to_dictionary_mode();
        // ensure_descriptors() moves the descriptor epoch, which retires every global's lookup cache in the program: the
        // promise it keeps is that no descriptor address a cache holds has moved. An object already in dictionary mode that
        // gains a key without the spill (insert_keeps_addresses), or rewrites one no cache holds the value of, moves no
        // address -- and a dictionary-mode object is never a receiver a shape-keyed cache matches (learn_proto). So a script
        // that fills an object used as a map no longer sends every global access back to resolve the name again.
        HybridDescriptorMap* existing = descriptors();
        HybridDescriptorMap& descs = existing ? *existing : ensure_descriptors();
        if (existing) {
            auto* hit = existing->find(key);
            if ((hit && hit->value_cached()) || (!hit && !existing->insert_keeps_addresses())) bump_descriptor_epoch();
            proto_.set_flag(kHasDescriptors);
            note_shape_facts();
        }
        auto* it = descs.find(key);
        if (it) {
            it->set_value(value);
        } else {
            note_descriptor_key(key); descs[key] = PropertyDescriptor(value, PropertyAttributes::Default);
        }
    }

    if (is_new_property) {
        // Shape-resident properties get their order from Shape::properties_
        // in_order() instead -- only extras-resident (migrated/descriptor)
        // ones need their own tracking here. Mirrored back out in
        // delete_property/remove_own_property above.
        if (!went_to_shape) {
            push_extra_property_order(key);
        }
    }

    // A new own property (or an attribute-changing dictionary-mode overwrite
    // above) can change whether this object, if consulted as a prototype,
    // still blocks a [[Set]] -- see proto_epoch()'s doc comment.
    if (used_as_prototype()) note_prototype_changed();
    return true;
}

void Object::clear_properties() {
    resize_elements(0);

    if (auto* so = sparse_overflow()) {
        so->clear();
    }
    shape_ = Shape::root();
    // shape butterfly region cleared implicitly by clear_properties' shape_ reset below
    if (auto* d = descriptors()) {
        bump_descriptor_epoch();
        d->clear();
    }
    if (RareExtras* extras = peek_extras()) {
        extras->extra_property_order.clear();
        extras->private_fields.clear();
        extras->next_order_snapshot = 0;
    }

    set_type(ObjectType::Ordinary);
    proto_.clear_flags();
}

std::string Object::describe() const {
    // String/Number wrapper objects store their primitive in [[PrimitiveValue]]
    if (has_property("[[PrimitiveValue]]")) {
        Value pv = get_property("[[PrimitiveValue]]");
        if (pv.is_string()) {
            return pv.to_string();
        }
    }

    if (get_type() == ObjectType::Array) {
        std::ostringstream oss;
        for (uint32_t i = 0; i < elements_length(); ++i) {
            if (i > 0) oss << ",";
            if (!(*element_ptr(i)).is_undefined()) {
                oss << (*element_ptr(i)).to_string();
            }
        }
        return oss.str();
    }

    if (get_type() == ObjectType::Proxy) {
        return "[object Object]";
    }

    // Check for custom toString property in constructor
    // For Test262Error and similar custom errors
    Value constructor_prop = get_property("constructor");
    if (!constructor_prop.is_undefined() && constructor_prop.is_function()) {
        Function* ctor = constructor_prop.as_function();
        if (ctor) {
            Value proto_val = ctor->get_property("prototype");
            if (!proto_val.is_undefined() && proto_val.is_object()) {
                Object* proto = proto_val.as_object();
                Value proto_toString = proto->get_property("toString");
                // If prototype has a custom toString, try to format using properties
                if (!proto_toString.is_undefined() && proto_toString.is_function()) {
                    // Try to mimic what toString would do
                    Value message_prop = get_property("message");
                    if (!message_prop.is_undefined()) {
                        std::string ctor_name = ctor->get_name();
                        std::string message = message_prop.to_string();
                        if (!ctor_name.empty() && ctor_name != "Object") {
                            // Only add ": " if message is not empty
                            if (message.empty()) {
                                return ctor_name;
                            }
                            return ctor_name + ": " + message;
                        }
                    }
                }
            }
        }
    }

    // Fallback: check for name and message properties (Error objects)
    // This handles Error objects that don't have a custom toString method
    if (get_type() == ObjectType::Error) {
        Value name_prop = get_property("name");
        Value message_prop = get_property("message");

        std::string name = name_prop.is_undefined() ? "Error" : name_prop.to_string();
        std::string message = message_prop.is_undefined() ? "" : message_prop.to_string();

        if (message.empty()) {
            return name;
        }
        return name + ": " + message;
    }

    // For non-Error objects, check if they have message property (like Test262Error)
    Value message_prop = get_property("message");
    if (!message_prop.is_undefined()) {
        std::string message_str = message_prop.to_string();

        // Try to get constructor name from prototype chain
        Object* proto = proto_;
        while (proto) {
            Value ctor_val = proto->get_property("constructor");
            if (!ctor_val.is_undefined() && ctor_val.is_function()) {
                Function* ctor = ctor_val.as_function();
                std::string ctor_name = ctor ? ctor->get_name() : "";
                if (!ctor_name.empty() && ctor_name != "Object") {
                    // Only add ": " if message is not empty
                    if (message_str.empty()) {
                        return ctor_name;
                    }
                    return ctor_name + ": " + message_str;
                }
            }
            proto = proto->get_prototype();
        }

        // Fallback: check if prototype has toString (custom error types like Test262Error)
        proto = proto_;
        if (proto) {
            Value toString_val = proto->get_property("toString");
            if (!toString_val.is_undefined() && toString_val.is_function()) {
                // This is likely a custom error type
                // Check if it has a name property
                Value name_val = get_property("name");
                if (!name_val.is_undefined()) {
                    std::string name = name_val.to_string();
                    if (!name.empty()) {
                        // Only add ": " if message is not empty
                        if (message_str.empty()) {
                            return name;
                        }
                        return name + ": " + message_str;
                    }
                }
                // If no name but has custom toString, assume it's an error-like object
                // Default to "Error: message" format for compatibility
                if (message_str.empty()) {
                    return "Error";
                }
                return "Error: " + message_str;
            }
        }

        // Ultimate fallback: just return message
        return message_str;
    }

    return "[object Object]";
}

PropertyDescriptor Object::create_data_descriptor(const Value& value, PropertyAttributes attrs) const {
    return PropertyDescriptor(value, attrs);
}


PropertyDescriptor::PropertyDescriptor() : type_(Generic),
    attributes_(PropertyAttributes::None),
    has_value_(false), has_getter_(false), has_setter_(false),
    has_writable_(false), has_enumerable_(false), has_configurable_(false), value_() {
    getter_ = nullptr;
    setter_ = nullptr;
}

PropertyDescriptor::PropertyDescriptor(const Value& value, PropertyAttributes attrs)
    : type_(Data), attributes_(attrs),
      has_value_(true), has_getter_(false), has_setter_(false),
      has_writable_(true), has_enumerable_(true), has_configurable_(true), value_(value) {
}

PropertyDescriptor::PropertyDescriptor(Object* getter, Object* setter, PropertyAttributes attrs)
    : type_(Accessor), attributes_(attrs),
      has_value_(false), has_getter_(true), has_setter_(true),
      has_writable_(false), has_enumerable_(true), has_configurable_(true), value_() {
    getter_ = getter;
    setter_ = setter;
}

void PropertyDescriptor::set_value(const Value& value) {
    value_ = value;
    has_value_ = true;
    if (type_ == Generic) type_ = Data;
}

void PropertyDescriptor::set_getter(Object* getter) {
    getter_ = getter;
    has_getter_ = true;
    if (type_ == Generic) type_ = Accessor;
}

void PropertyDescriptor::set_setter(Object* setter) {
    setter_ = setter;
    has_setter_ = true;
    if (type_ == Generic) type_ = Accessor;
}

void PropertyDescriptor::set_writable(bool writable) {
    if (writable) {
        attributes_ = static_cast<PropertyAttributes>(attributes_ | PropertyAttributes::Writable);
    } else {
        attributes_ = static_cast<PropertyAttributes>(attributes_ & ~PropertyAttributes::Writable);
    }
    has_writable_ = true;
    // ES5 8.10: A descriptor with [[Writable]] is a data descriptor
    if (type_ == Generic) type_ = Data;
}

void PropertyDescriptor::set_enumerable(bool enumerable) {
    if (enumerable) {
        attributes_ = static_cast<PropertyAttributes>(attributes_ | PropertyAttributes::Enumerable);
    } else {
        attributes_ = static_cast<PropertyAttributes>(attributes_ & ~PropertyAttributes::Enumerable);
    }
    has_enumerable_ = true;
}

void PropertyDescriptor::set_configurable(bool configurable) {
    if (configurable) {
        attributes_ = static_cast<PropertyAttributes>(attributes_ | PropertyAttributes::Configurable);
    } else {
        attributes_ = static_cast<PropertyAttributes>(attributes_ & ~PropertyAttributes::Configurable);
    }
    has_configurable_ = true;
}


namespace ObjectFactory {

void initialize_memory_pools() {}

std::unique_ptr<Object> create_object_with_slots(uint32_t slots) {
    void* cell = Object::operator new(sizeof(Object), Object::inline_butterfly_bytes(slots), Object::PureTag{});
    Object* obj = ::new (cell) Object(Object::ObjectType::Ordinary);
    obj->adopt_inline_butterfly(sizeof(Object), slots);
    if (Object* obj_proto = get_object_prototype()) obj->initialize_prototype_of_new(obj_proto);
    return std::unique_ptr<Object>(obj);
}

std::unique_ptr<Object> create_array_with_room(uint32_t capacity, uint32_t shape_slots) {
    // (An array with nothing in it yet has room for four, as one made by the constructor does, and in its cell: a block of its own was a second allocation and
    // made the cell one the sweep has to destroy.)
    if (capacity == 0) capacity = 4;
    if (capacity > kInlineArrayMax) {
        // One block of the size asked for, not four elements first and another after.
        auto array = std::unique_ptr<Object>(::new (Object::operator new(sizeof(Object), Object::PureTag{})) Object(Object::ObjectType::Array, Object::StorageAdoptedTag{}));
        array->reserve_elements(capacity);
        array->set_length(0);
        if (Object* array_proto = get_array_prototype()) array->initialize_prototype_of_new(array_proto);
        return array;
    }
    void* cell = Object::operator new(sizeof(Object), Object::inline_array_bytes(capacity) + shape_slots * sizeof(Value), Object::PureTag{});
    Object* array = ::new (cell) Object(Object::ObjectType::Array, Object::StorageAdoptedTag{});
    array->adopt_inline_array_butterfly(sizeof(Object), capacity, shape_slots);
    if (Object* array_proto = get_array_prototype()) array->initialize_prototype_of_new(array_proto);
    return std::unique_ptr<Object>(array);
}

ArrayLiteralImage g_array_literal_images[kInlineArrayMax + 1];

Object* new_array_literal(uint32_t n) {
    if (n <= kInlineArrayMax) {
        ArrayLiteralImage& im = g_array_literal_images[n];
        const uint32_t cap = n ? n : 4;
        const size_t bytes = sizeof(Object) + Object::inline_array_bytes(cap);
        if (im.words * 8 == bytes && !Engine::multi_heap() && im.proto == get_array_prototype()) {
            void* cell = Object::operator new(sizeof(Object), bytes - sizeof(Object), Object::PureTag{});
            std::memcpy(cell, im.image, bytes);
            Object* copy = static_cast<Object*>(cell);
            copy->adopt_copied_inline_array_butterfly(sizeof(Object), cap);
            return copy;
        }
        Object* arr = create_array_with_room(n).release();
        if (n) {
            arr->set_length(n);
            arr->reserve_elements(n);
        }
        if (bytes % 8 == 0 && bytes / 8 <= kArrayLiteralImageWords && !Engine::multi_heap() && arr->butterfly_is_inline() &&
            arr->get_prototype() == get_array_prototype() && arr->get_prototype()) {
            std::memcpy(im.image, arr, bytes);
            im.proto = arr->get_prototype();
            im.words = bytes / 8;
        }
        return arr;
    }
    Object* arr = create_array_with_room(n).release();
    arr->set_length(n);
    arr->reserve_elements(n);
    return arr;
}

// An object or an array made bare is given no room in its cell: a program can make millions that stay empty or hold one thing (measured on a 3 MB script, room for four
// properties or four elements was 35 and 48 MB of resident memory), and the places that are known to fill what they make ask for the room themselves (an iterator result).

std::unique_ptr<Object> get_pooled_object() {
    Object* raw = ::new (Object::operator new(sizeof(Object), Object::PureTag{})) Object(Object::ObjectType::Ordinary);
    auto obj = std::unique_ptr<Object>(raw);
    Object* obj_proto = get_object_prototype();
    if (obj_proto) {
        obj->initialize_prototype_of_new(obj_proto);
    }
    return obj;
}

std::unique_ptr<Object> get_pooled_array() {
    // Room for the first four elements in the cell (what the constructor reserved in a block of its own, which made the cell one the sweep has to destroy).
    auto array = std::unique_ptr<Object>(::new (Object::operator new(sizeof(Object), Object::PureTag{})) Object(Object::ObjectType::Array));
    Object* array_proto = get_array_prototype();
    if (array_proto) {
        array->initialize_prototype_of_new(array_proto);
    }
    return array;
}

void return_to_pool(std::unique_ptr<Object> obj) {
    (void)obj;
}

// The running realm's own (see Realm): a realm made later on the same thread has
// its own, and does not move these.
void set_object_prototype(Object* prototype) {
    if (Realm* realm = g_current_realm) realm->object_proto = prototype;
}

Object* get_object_prototype() {
    Realm* realm = g_current_realm;
    return realm ? realm->object_proto : nullptr;
}

void set_array_prototype(Object* prototype) {
    if (Realm* realm = g_current_realm) realm->array_proto = prototype;
}

Object* get_array_prototype() {
    Realm* realm = g_current_realm;
    return realm ? realm->array_proto : nullptr;
}

void set_function_prototype(Object* prototype) {
    if (Realm* realm = g_current_realm) realm->function_proto = prototype;
}

Object* get_function_prototype() {
    Realm* realm = g_current_realm;
    return realm ? realm->function_proto : nullptr;
}

void set_pristine_function_call(Function* fn) {
    if (Realm* realm = g_current_realm) realm->pristine_call = fn;
}

Function* get_pristine_function_call() {
    Realm* realm = g_current_realm;
    return realm ? realm->pristine_call : nullptr;
}

void set_pristine_function_apply(Function* fn) {
    if (Realm* realm = g_current_realm) realm->pristine_apply = fn;
}

Function* get_pristine_function_apply() {
    Realm* realm = g_current_realm;
    return realm ? realm->pristine_apply : nullptr;
}

Value box_primitive_this_sloppy(Context& ctx, const Value& this_value) {
    if (!this_value.is_number() && !this_value.is_string() && !this_value.is_boolean() &&
        !this_value.is_symbol() && !this_value.is_bigint()) {
        return this_value;
    }
    const char* ctor_name = this_value.is_number() ? "Number"
                          : this_value.is_string() ? "String"
                          : this_value.is_boolean() ? "Boolean"
                          : this_value.is_symbol() ? "Symbol" : "BigInt";
    Object::ObjectType obj_type = this_value.is_number() ? Object::ObjectType::Number
                                : this_value.is_string() ? Object::ObjectType::String
                                : this_value.is_boolean() ? Object::ObjectType::Boolean
                                : this_value.is_symbol() ? Object::ObjectType::Symbol
                                : Object::ObjectType::BigInt;
    // A String wrapper is exotic: it carries `length` and an index property per
    // character. Building a bare Object here gave sloppy-mode `this` a String
    // that reported length 0 and had no indices, unlike the one Object() makes.
    auto wrapper = this_value.is_string() ? create_string(this_value.to_string())
                                          : std::make_unique<Object>(obj_type);
    if (!this_value.is_string()) wrapper->set_property("[[PrimitiveValue]]", this_value);
    Object* global = ctx.get_global_object();
    if (global) {
        Value ctor_val = global->get_property(ctor_name);
        if (ctor_val.is_function()) {
            Value proto = ctor_val.as_function()->get_property("prototype");
            if (proto.is_object()) wrapper->initialize_prototype(proto.as_object());
        }
    }
    return Value(wrapper.release());
}

std::unique_ptr<Object> create_object(Object* prototype) {
    try {
        if (!prototype) {
            return get_pooled_object();
        }
        
        Object* raw = ::new (Object::operator new(sizeof(Object), Object::PureTag{})) Object(Object::ObjectType::Ordinary);
        if (prototype) raw->initialize_prototype_of_new(prototype);
        return std::unique_ptr<Object>(raw);
    } catch (...) {
        return nullptr;
    }
}

std::unique_ptr<Object> create_array(uint32_t length) {
    std::unique_ptr<Object> array = create_array_with_room(4);
    if (array && length) array->set_length(length);
    return array;
}

std::unique_ptr<Object> create_function() {
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        return std::make_unique<Object>(func_proto, Object::ObjectType::Function);
    }
    return std::make_unique<Object>(Object::ObjectType::Function);
}

std::unique_ptr<Object> create_string(const std::string& value) {
    auto str_obj = std::make_unique<Object>(Object::ObjectType::String);
    // A wrapper still being built is reachable from no cache, and it has no
    // prototype yet, so nothing it defines can run script: its descriptors do
    // not move the epoch. A sloppy method called on a string boxes its `this`
    // on every call, and each box used to invalidate every global read the
    // optimizing tier had folded, for the life of the program.
    Object::DescriptorEpochHold hold;
    // Indices and length are counted in UTF-16 code units, not in the bytes
    // the storage happens to use. Walking bytes gave a wrapper whose length
    // was the byte count and whose properties each held one byte of a
    // multi-byte sequence, so Object("a<astral>b") reported six characters and
    // none of them were characters.
    const size_t units = utf16_length(value);
    PropertyDescriptor length_desc(Value(static_cast<double>(units)),
        static_cast<PropertyAttributes>(PropertyAttributes::None));
    str_obj->set_property_descriptor("length", length_desc);
    str_obj->set_property("[[PrimitiveValue]]", Value(value), PropertyAttributes::Writable);
    // String exotic: each index is a non-writable, non-configurable, enumerable character property
    const std::u16string all_units = utf16_units_of(value);
    for (size_t i = 0; i < all_units.size(); i++) {
        PropertyDescriptor char_desc(Value(encode_utf16_unit(all_units[i])),
            static_cast<PropertyAttributes>(PropertyAttributes::Enumerable));
        str_obj->set_property_descriptor(std::to_string(i), char_desc);
    }
    return str_obj;
}

std::unique_ptr<Object> create_number(double value) {
    auto num_obj = std::make_unique<Object>(Object::ObjectType::Number);
    num_obj->set_property("value", Value(value));
    return num_obj;
}

std::unique_ptr<Object> create_boolean(bool value) {
    auto bool_obj = std::make_unique<Object>(Object::ObjectType::Boolean);
    bool_obj->set_property("[[PrimitiveValue]]", Value(value), PropertyAttributes::Writable);
    return bool_obj;
}

std::unique_ptr<Object> create_error(const std::string& message) {
    auto error_obj = std::make_unique<Error>(Error::Type::Error, message);

    return std::unique_ptr<Object>(error_obj.release());
}

std::unique_ptr<Object> create_promise(Context* ctx) {
    auto promise_obj = std::make_unique<Promise>(ctx);
    // %Promise%, not whatever the global binding names now: a promise the
    // engine itself makes -- for `import()`, for an async function -- is the
    // realm's, and replacing globalThis.Promise does not change that.
    // "prototype" on the intrinsic constructor is {writable:false,
    // configurable:false} -- it can never be reassigned once set -- so the
    // species protector's own cached pointer (captured once, from this same
    // intrinsic, when Promise was registered) answers this exactly as well
    // as reading the property fresh, without the read: every internally
    // created promise (one per .then(), among others) paid a property
    // lookup here for an answer that was always going to be the same value.
    if (Object* cached_proto = Object::watched_promise_prototype()) {
        promise_obj->initialize_prototype(cached_proto);
        return std::unique_ptr<Object>(promise_obj.release());
    }
    Function* intrinsic = Context::intrinsic_promise();
    if (intrinsic) {
        Value proto = static_cast<Object*>(intrinsic)->get_property("prototype");
        if (proto.is_object()) promise_obj->initialize_prototype(proto.as_object());
    } else if (ctx) {
        Value promise_ctor = ctx->get_binding("Promise");
        if (promise_ctor.is_function()) {
            Value proto = static_cast<Object*>(promise_ctor.as_function())->get_property("prototype");
            if (proto.is_object()) promise_obj->initialize_prototype(proto.as_object());
        }
    }
    return std::unique_ptr<Object>(promise_obj.release());
}

}

}
