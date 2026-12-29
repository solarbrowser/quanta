/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "quanta/core/runtime/DOMObject.h"
#include "quanta/core/runtime/StableSort.h"
#include "quanta/core/engine/builtins/ArrayBuiltin.h"
#include <span>
#include <optional>
#include "quanta/core/engine/Context.h"
#include "quanta/core/vm/Interpreter.h"
#include "quanta/core/vm/Bytecode.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/parser/Parser.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/String.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/Iterator.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/Promise.h"
#include "quanta/core/engine/builtins/ObjectBuiltin.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <sstream>
#include <unordered_set>
#include "quanta/parser/AST.h"

namespace Quanta {

// An element of an array-like that a host answers indices for itself (a NodeList, an HTMLCollection), asked of its hook by number:
// what Array.prototype's methods called on one would otherwise ask by a string made of the index and read back as one, twice.
// True with the element when the object has it; false when the caller should ask as usual.
static inline bool host_element(const Object* o, uint32_t index, Value& out) {
    return o->get_type() == Object::ObjectType::Custom &&
           static_cast<const CustomObjectBase*>(o)->get_custom_kind() == CustomObjectBase::CustomKind::Host &&
           static_cast<const DOMObject*>(static_cast<const CustomObjectBase*>(o))->legacy_indexed(index, out);
}


// ToObject for array generics: boxes primitive this (bool/number/string) with the correct prototype. 
// Only Array.prototype methods should call this -- Iterator/Number/String methods must NOT box
static Object* array_to_object(Context& ctx, const Value& receiver) {
    if (receiver.is_nullish()) return nullptr;
    Object* obj = receiver.as_object_or_null();
    // The receiver as it really is: get_this_binding above answers null for a
    // primitive, which these generics still have to box.
    Value prim = receiver;
    if (prim.is_symbol() || prim.is_bigint()) {
        // Reuse Object()'s wrapper setup rather than duplicating it here.
        Value obj_ctor_val = ctx.get_binding("Object");
        if (obj_ctor_val.is_function()) {
            Value boxed = obj_ctor_val.as_function()->call(ctx, {prim});
            if (boxed.is_object()) {
                Object* raw = boxed.as_object();
                ctx.set_this_value(Value(raw));
                return raw;
            }
        }
        return obj;
    }
    if (!prim.is_boolean() && !prim.is_number() && !prim.is_string()) return obj;
    // Box the primitive
    const char* ctor_name = nullptr;
    std::unique_ptr<Object> boxed;
    if (prim.is_boolean()) { boxed = ObjectFactory::create_boolean(prim.to_boolean()); ctor_name = "Boolean"; }
    else if (prim.is_number()) { boxed = ObjectFactory::create_number(prim.to_number()); ctor_name = "Number"; }
    else { boxed = ObjectFactory::create_string(prim.to_string()); ctor_name = "String"; }
    if (ctor_name) {
        if (Object* ctor = ctx.get_built_in_object(ctor_name)) {
            Value proto = ctor->get_property("prototype");
            if (proto.is_object()) boxed->initialize_prototype(proto.as_object());
        }
    }
    Object* raw = boxed.release();
    // Pin in context so GC can't collect during this call
    ctx.set_this_value(Value(raw));
    return raw;
}

// Array's own string conversion is the ordinary one: Value::to_string_checked.
static std::string sort_default_to_string(Context& ctx, const Value& v) {
    std::string out;
    v.to_string_checked(ctx, out);
    return out;
}

// ToNumber via ToPrimitive("number"): valueOf() then toString(), throwing if neither yields a
// primitive (Value::to_number() just falls back to NaN instead).
// Value::to_number() already implements ToPrimitive("number") with exception propagation.
static double to_number_throwing(Context& ctx, const Value& v) {
    double n = v.to_number();
    if (ctx.has_exception()) return 0;
    return n;
}

// LengthOfArrayLike: ToLength(Get(obj, "length")), clamped to [0, 2^53-1] -- unlike
// Object::get_length() this isn't capped to uint32_t.
// Whether every index of `o` can be read straight out of the dense element
// vector. The generics otherwise build a string key per element and look it up
// twice (has_property then get_property), which allocates and walks the
// prototype chain each time.
//
// A whitelist, and holes are deliberately excluded rather than handled: a hole
// has to be resolved against the prototype, and each method treats one
// differently -- indexOf skips it, includes reads it as undefined, map keeps
// it, forEach skips it. Letting a hole near this path would break all four at
// once, so anything but a fully dense array takes the code that was always
// there. Same for a receiver that is not a real Array: a typed array, a Proxy,
// an arguments object and a plain {length} array-like all reach these methods
// through .call().
static bool dense_fast(Object* o) {
    return o && o->has_only_dense_elements();
}

// True when a result array may be filled by writing its elements rather than
// defining each index one at a time. The species constructor can hand back
// anything at all, so this asks for the whole shape: an ordinary Array, still
// empty, extensible, no per-index attributes of its own, and no index property
// inherited from its prototype. On such an object a CreateDataProperty at an
// index and an element store are indistinguishable.
static bool fresh_dense_target(Object* o) {
    return o && o->get_type() == Object::ObjectType::Array &&
           !o->has_index_descriptor() && o->element_count() == 0 &&
           o->is_extensible() && o->proto_chain_has_no_indices();
}

// The length of an ordinary array is a header field, and get_property returns
// exactly that for one -- but only after building the key string and walking
// the generic property path to reach it. Every array method starts with this
// call, and push and pop are little else.
static bool array_length_fast(Object* obj, double& out) {
    if (!obj || obj->get_type() != Object::ObjectType::Array) return false;
    out = static_cast<double>(obj->get_length());
    return true;
}

// The write side of the same shortcut. Unlike the read it needs a gate: a
// length that defineProperty made non-writable must refuse the store, and the
// keyed path is what knows to.
static bool set_array_length_fast(Context& ctx, Object* obj, double new_length) {
    if (obj->has_plain_array_length() && new_length >= 0 && new_length <= 4294967295.0) {
        return obj->set_array_length_coerced(static_cast<uint32_t>(new_length));
    }
    bool ok = obj->set_property("length", Value(new_length));
    return ok && !ctx.has_exception();
}

static double array_like_length(Context& ctx, Object* obj) {
    double fast;
    if (array_length_fast(obj, fast)) return fast;
    Value len_val = obj->get_property("length");
    if (ctx.has_exception()) return 0;
    double n = to_number_throwing(ctx, len_val);
    if (ctx.has_exception()) return 0;
    if (std::isnan(n) || n <= 0) return 0;
    if (n > 9007199254740991.0) return 9007199254740991.0;
    return std::floor(n);
}

// ToIntegerOrInfinity, throwing variant of to_number_throwing.
static double to_integer_or_infinity_throwing(Context& ctx, const Value& v) {
    double n = to_number_throwing(ctx, v);
    if (ctx.has_exception() || std::isnan(n)) return 0;
    if (std::isinf(n)) return n;
    return std::trunc(n);
}

// Array.fromAsync (spec 23.1.2.1): drives iteration via recursive Promise
// chaining, since native functions can't suspend a fiber. Per-step state lives
// as hidden properties on result_promise (GC-rooted, survives microtask ticks);
// handler functions are created once in fa_setup_handlers and reused each step.
static void fa_request_next(Context& ctx, Promise* result_promise);
static void fa_request_arraylike_next(Context& ctx, Promise* result_promise);

// CreateDataPropertyOrThrow: just [[DefineOwnProperty]], throwing if it returns false.
// No has_own_property/is_extensible pre-check -- on a Proxy those fire extra traps.
// CreateDataProperty for an index the caller is filling in order. A plain
// Array with nothing but dense elements takes the element write, which is the
// same observable result without building a key string; anything else -- a
// species-created object, an array that already has per-index attributes --
// goes through the keyed form below.
// Every builder that fills a result by ascending index should come through
// here, not through the keyed form: defining an index as a descriptor puts it
// in the descriptor map and drops the array out of dense mode, so a
// hundred-thousand-element result pays a map entry per element instead of a
// slot. The keyed form is still the fallback whenever the shape below does not
// hold, so routing a call site here can only help.
static bool create_indexed_data_property(Context& ctx, Object* target, double index, const Value& v) {
    // Appending at exactly the end of the dense region is the shape every one
    // of these builders has: it grows by one, so no gap is opened and the
    // result is the same own data property the keyed form would define.
    // Writing PAST the end would fill the skipped slots with undefined where a
    // hole belongs, which is why the index has to match element_count exactly.
    if (target->get_type() == Object::ObjectType::Array &&
        !target->has_index_descriptor() &&
        index >= 0 && index == static_cast<double>(target->element_count())) {
        // The VM's own append: the same conditions its keyed store clears the way with -- extensible, no index
        // anywhere on the prototype chain -- and then the two counters and the store.
        if (target->is_extensible() && target->proto_chain_has_no_indices() &&
            target->store_dense_element(static_cast<uint32_t>(index), v)) {
            return true;
        }
        target->set_element(static_cast<uint32_t>(index), v);
        if (ctx.has_exception()) return false;
        return true;
    }
    bool ok = target->set_property_descriptor(Value(index).to_string(),
                                              PropertyDescriptor(v, PropertyAttributes::Default));
    if (ctx.has_exception()) return false;
    if (!ok) {
        ctx.throw_type_error("Cannot define property: " + Value(index).to_string());
        return false;
    }
    return true;
}

static bool create_data_property_or_throw(Context& ctx, Object* target, const std::string& key, const Value& v) {
    bool ok = target->set_property_descriptor(key, PropertyDescriptor(v, PropertyAttributes::Default));
    if (ctx.has_exception()) return false;
    if (!ok) {
        ctx.throw_type_error("Cannot define property: " + key);
        return false;
    }
    return true;
}

static void fa_reject(Context& ctx, Promise* result_promise, const Value& reason) {
    // Close the iterator (if any) before rejecting -- spec requires IteratorClose on
    // abrupt completion so generator finally blocks run (e.g. rejecting thenables).
    if (!result_promise->is_pending()) return;
    Value iter_v = result_promise->get_internal_slot("__fa_iter__");
    if (iter_v.is_object()) {
        Value ret_fn = iter_v.as_object()->get_property("return");
        if (ret_fn.is_function()) {
            ret_fn.as_function()->call(ctx, {}, iter_v);
            ctx.clear_exception();
        }
    }
    result_promise->reject(reason);
}

// Spec step 10: CreateDataPropertyOrThrow(A, ToString(k), mappedValue).
// "length" isn't touched per-element -- it's set once the loop ends (on_next_settled's done case).
static void fa_set_and_advance(Context& ctx, Promise* result_promise, const Value& value) {
    Value arr_v = result_promise->get_internal_slot("__fa_arr__");
    Value idx_v = result_promise->get_internal_slot("__fa_idx__");
    uint32_t idx = static_cast<uint32_t>(idx_v.to_number());
    if (arr_v.is_object()) {
        if (!create_indexed_data_property(ctx, arr_v.as_object(), static_cast<double>(idx), value)) {
            Value e = ctx.get_exception(); ctx.clear_exception();
            fa_reject(ctx, result_promise, e);
            return;
        }
    }
    result_promise->set_internal_slot("__fa_idx__", Value(static_cast<double>(idx + 1)));
    fa_request_next(ctx, result_promise);
}

// Registers a generic resolve/reject pair on `p` that route into `on_fulfilled_key`
// (looked up on result_promise, called with the resolved value) or generic rejection.
static void fa_chain(Context& ctx, Promise* result_promise, Promise* p, const char* on_fulfilled_key) {
    Value ff = result_promise->get_internal_slot(on_fulfilled_key);
    Value fr = result_promise->get_internal_slot("__fa_on_reject__");
    if (ctx.has_exception()) return;
    p->then(ff.is_function() ? ff.as_function() : nullptr,
            fr.is_function() ? fr.as_function() : nullptr);
}

static void fa_setup_handlers(Context& ctx, Promise* result_promise) {
    (void)ctx;
    // Generic rejection: reject result_promise with the reason. Bind via closure
    // over the raw Promise* (mirrors Promise.all's pattern of capturing rp).
    Promise* rp = result_promise;
    auto reject_fn = ObjectFactory::create_native_function("",
        [rp](Context& c, std::span<const Value> args, Value receiver) -> Value {
            fa_reject(c, rp, args.empty() ? Value() : args[0]);
            return Value();
        });
    // The lambda above holds rp only as a raw C++ pointer, which the collector
    // cannot see -- rp itself is otherwise reachable only through whatever the
    // caller of Array.fromAsync still holds, and that reference can be long
    // gone by the time a later step in this chain runs. Pinning rp back onto
    // its own handler closes the loop: as long as anything keeps this handler
    // alive (a pending microtask, a promise's then_records_), rp stays
    // reachable through this edge too.
    reject_fn->set_internal_slot("__fa_owner__", Value(rp));
    result_promise->set_internal_slot("__fa_on_reject__", Value(reject_fn.release()));

    // Step 1: handle the (possibly-awaited) iterator-result object {value, done}.
    auto on_next_settled = ObjectFactory::create_native_function("",
        [rp](Context& c, std::span<const Value> args, Value receiver) -> Value {
            Value nr = args.empty() ? Value() : args[0];
            if (!nr.is_object()) {
                c.throw_type_error("iterator result is not an object");
                Value e = c.get_exception(); c.clear_exception();
                fa_reject(c, rp, e);
                return Value();
            }
            Value done = nr.as_object()->get_property("done");
            if (c.has_exception()) { Value e = c.get_exception(); c.clear_exception(); fa_reject(c, rp, e); return Value(); }
            if (done.to_boolean()) {
                Value arr_v = rp->get_internal_slot("__fa_arr__");
                Value idx_v = rp->get_internal_slot("__fa_idx__");
                // Spec: Set(A, "length", k, true) once the loop ends, not per element.
                if (arr_v.is_object() && !arr_v.as_object()->set_property("length", idx_v)) {
                    if (!c.has_exception()) c.throw_type_error("Cannot set property 'length'");
                    Value e = c.get_exception(); c.clear_exception();
                    fa_reject(c, rp, e);
                    return Value();
                }
                if (rp->is_pending()) rp->fulfill(arr_v);
                return Value();
            }
            Value value = nr.as_object()->get_property("value");
            if (c.has_exception()) { Value e = c.get_exception(); c.clear_exception(); fa_reject(c, rp, e); return Value(); }

            Value used_async_v = rp->get_internal_slot("__fa_async__");
            if (!used_async_v.to_boolean()) {
                // Sync iterator (CreateAsyncFromSyncIterator): Await the value too.
                Promise* vp = Promise::resolve(value);
                fa_chain(c, rp, vp, "__fa_on_value__");
            } else {
                Value cb = rp->get_internal_slot("__fa_on_value__");
                if (cb.is_function()) cb.as_function()->call(c, {value}, Value());
            }
            return Value();
        });
    on_next_settled->set_internal_slot("__fa_owner__", Value(rp));
    result_promise->set_internal_slot("__fa_on_next_settled__", Value(on_next_settled.release()));

    // Step 2: value (now resolved) -- apply mapfn if present (and Await its result).
    auto on_value = ObjectFactory::create_native_function("",
        [rp](Context& c, std::span<const Value> args, Value receiver) -> Value {
            Value value = args.empty() ? Value() : args[0];
            Value mapfn_v = rp->get_internal_slot("__fa_mapfn__");
            if (mapfn_v.is_function()) {
                Value idx_v = rp->get_internal_slot("__fa_idx__");
                Value this_arg = rp->get_internal_slot("__fa_thisarg__");
                const Value margs[] = { value, idx_v };
                Value mapped = mapfn_v.as_function()->call_register_args(c, margs, this_arg);
                if (c.has_exception()) { Value e = c.get_exception(); c.clear_exception(); fa_reject(c, rp, e); return Value(); }
                Promise* mp = Promise::resolve(mapped);
                fa_chain(c, rp, mp, "__fa_on_mapped__");
            } else {
                fa_set_and_advance(c, rp, value);
            }
            return Value();
        });
    on_value->set_internal_slot("__fa_owner__", Value(rp));
    result_promise->set_internal_slot("__fa_on_value__", Value(on_value.release()));

    // Step 3: mapped value (now resolved) -- store and advance to the next index.
    auto on_mapped = ObjectFactory::create_native_function("",
        [rp](Context& c, std::span<const Value> args, Value receiver) -> Value {
            fa_set_and_advance(c, rp, args.empty() ? Value() : args[0]);
            return Value();
        });
    on_mapped->set_internal_slot("__fa_owner__", Value(rp));
    result_promise->set_internal_slot("__fa_on_mapped__", Value(on_mapped.release()));
}

// Array-like path (no @@asyncIterator/@@iterator): index through .length,
// Awaiting each element (spec: Set nextValue to ? Await(Get(arrayLike, Pk))).
static void fa_request_arraylike_next(Context& ctx, Promise* result_promise) {
    Value idx_v = result_promise->get_internal_slot("__fa_idx__");
    Value len_v = result_promise->get_internal_slot("__fa_len__");
    uint32_t idx = static_cast<uint32_t>(idx_v.to_number());
    uint32_t len = static_cast<uint32_t>(len_v.to_number());
    if (idx >= len) {
        Value arr_v = result_promise->get_internal_slot("__fa_arr__");
        // Spec: Set(A, "length", len, true) once the loop ends, not per element.
        if (arr_v.is_object() && !arr_v.as_object()->set_property("length", idx_v)) {
            if (!ctx.has_exception()) ctx.throw_type_error("Cannot set property 'length'");
            Value e = ctx.get_exception(); ctx.clear_exception();
            fa_reject(ctx, result_promise, e);
            return;
        }
        if (result_promise->is_pending()) result_promise->fulfill(arr_v);
        return;
    }
    Value arraylike = result_promise->get_internal_slot("__fa_arraylike__");
    Object* al_obj = arraylike.is_function()
        ? static_cast<Object*>(arraylike.as_function()) : (arraylike.is_object() ? arraylike.as_object() : nullptr);
    if (!al_obj) {
        ctx.throw_type_error("Array.fromAsync: array-like is not an object");
        Value e = ctx.get_exception(); ctx.clear_exception();
        fa_reject(ctx, result_promise, e);
        return;
    }
    Value element = al_obj->get_property(std::to_string(idx));
    if (ctx.has_exception()) {
        Value e = ctx.get_exception(); ctx.clear_exception();
        fa_reject(ctx, result_promise, e);
        return;
    }
    Promise* ep = Promise::resolve(element);
    fa_chain(ctx, result_promise, ep, "__fa_on_value__");
}

// Drives the next iteration step: requests the array-like element when no
// iterator is in use, otherwise calls the iterator's next() method.
static void fa_request_next(Context& ctx, Promise* result_promise) {
    Value next_fn_v = result_promise->get_internal_slot("__fa_next__");
    if (next_fn_v.is_undefined()) {
        fa_request_arraylike_next(ctx, result_promise);
        return;
    }
    Value iterator_v = result_promise->get_internal_slot("__fa_iter__");
    if (!next_fn_v.is_function()) {
        ctx.throw_type_error("iterator has no next method");
        Value e = ctx.get_exception(); ctx.clear_exception();
        fa_reject(ctx, result_promise, e);
        return;
    }
    Value next_result = next_fn_v.as_function()->call(ctx, {}, iterator_v);
    if (ctx.has_exception()) {
        Value e = ctx.get_exception(); ctx.clear_exception();
        fa_reject(ctx, result_promise, e);
        return;
    }
    Promise* np = Promise::resolve(next_result);
    fa_chain(ctx, result_promise, np, "__fa_on_next_settled__");
}

// GetFunctionRealm-lite: tracks every realm's intrinsic %Array% so a foreign one can be
// detected. Thread-local: createRealm's realms all share the creating thread.
static std::unordered_set<Function*>& all_array_intrinsics() {
    static thread_local std::unordered_set<Function*> registry;
    return registry;
}

// ArrayCreate's own length check: a plain (non-species) array can't exceed 2^32-1.
// `realm_ctx` is the CURRENT realm per spec (9.4.2.3/23.1.1.3 ArrayCreate) --
// the calling array method's OWN defining realm (home_ctx), not necessarily
// the ambient caller's ctx: `arr.slice()` on a cross-realm array invokes
// THAT realm's own slice, inherited through arr's own prototype chain.
static Value array_create_or_range_error(Context& ctx, double length, Context* realm_ctx) {
    if (length > 4294967295.0) {
        ctx.throw_range_error("Invalid array length");
        return Value();
    }
    auto arr = ObjectFactory::create_array(static_cast<uint32_t>(length));
    Engine::fixup_new_array_realm(arr.get(), realm_ctx);
    return Value(arr.release());
}

// The ordinary case of ArraySpeciesCreate: a plain array of the running realm, which is also the method's own, with no "constructor" of its own and neither
// %Array.prototype%.constructor nor %Array%[Symbol.species] written since the realm made them. The reads would find %Array% and then %Array% itself,
// whose construct makes the plain array array_create_or_range_error makes.
static bool species_is_plain_array(Object* original_array, Context* home_ctx) {
    if (original_array->get_type() != Object::ObjectType::Array || !Object::array_species_protector_intact()) return false;
    const Realm& realm = current_realm();
    return original_array->get_prototype() == realm.array_proto && (!home_ctx || home_ctx->realm() == &realm) &&
           !original_array->has_own_property("constructor");
}

static Value array_species_create(Context& ctx, Object* original_array, double length, Context* home_ctx) {
    if (length == 0) length = 0; // normalize -0 to +0
    if (species_is_plain_array(original_array, home_ctx)) return array_create_or_range_error(ctx, length, home_ctx);
    bool is_actual_array = original_array->is_array();
    if (!is_actual_array && original_array->get_type() == Object::ObjectType::Proxy) {
        Object* target = static_cast<Proxy*>(original_array)->get_proxy_target();
        while (target && target->get_type() == Object::ObjectType::Proxy) {
            target = static_cast<Proxy*>(target)->get_proxy_target();
        }
        is_actual_array = target && target->is_array();
    }
    if (!is_actual_array) {
        return array_create_or_range_error(ctx, length, home_ctx);
    }
    Value ctor_val = original_array->get_property("constructor");
    if (ctx.has_exception()) return Value();
    if (ctor_val.is_undefined()) {
        return array_create_or_range_error(ctx, length, home_ctx);
    }
    if (ctor_val.is_function() || ctor_val.is_object()) {
        Object* ctor = ctor_val.is_function()
            ? static_cast<Object*>(ctor_val.as_function())
            : ctor_val.as_object();
        // A foreign-realm %Array% is treated as if C were undefined. "thisRealm"
        // (9.4.2.3 step 6a) is the array method's OWN realm (home_ctx), not the
        // ambient caller's -- see array_create_or_range_error's own comment.
        if (ctor_val.is_function() && static_cast<Function*>(ctor_val.as_function())->is_constructor()) {
            Function* ctor_fn = ctor_val.as_function();
            Value this_realm_array = home_ctx ? home_ctx->get_binding("Array") : ctx.get_binding("Array");
            bool is_foreign_array_intrinsic = all_array_intrinsics().count(ctor_fn) > 0 &&
                !(this_realm_array.is_function() && this_realm_array.as_function() == ctor_fn);
            if (is_foreign_array_intrinsic) {
                return array_create_or_range_error(ctx, length, home_ctx);
            }
        }
        Symbol* species_sym = Symbol::get_well_known(Symbol::SPECIES);
        if (species_sym) {
            Value species_val = ctor->get_property(species_sym->to_property_key());
            if (ctx.has_exception()) return Value();
            if (species_val.is_null() || species_val.is_undefined()) {
                return array_create_or_range_error(ctx, length, home_ctx);
            } else if (species_val.is_function() &&
                       static_cast<Function*>(species_val.as_function())->is_constructor()) {
                Function* species_fn = species_val.as_function();
                Value result = species_fn->construct(ctx, {Value(length)});
                if (ctx.has_exception()) return Value();
                return result;
            } else {
                ctx.throw_type_error("Species constructor is not a constructor");
                return Value();
            }
        }
        return array_create_or_range_error(ctx, length, home_ctx);
    }
    // Non-undefined, non-object constructor (null/number/string/boolean): never
    // a constructor, so step 9 of ArraySpeciesCreate throws unconditionally.
    ctx.throw_type_error("constructor property is not a constructor");
    return Value();
}

// IsArray: unwraps Proxy chains (throwing if revoked), unlike Object::is_array().
static bool is_array_spec(Context& ctx, Object* obj) {
    while (obj && obj->get_type() == Object::ObjectType::Proxy) {
        Proxy* p = static_cast<Proxy*>(obj);
        if (p->is_revoked()) { ctx.throw_type_error("Cannot perform operation on a revoked proxy"); return false; }
        obj = p->get_proxy_target();
    }
    return obj && obj->is_array();
}

// FlattenIntoArray (23.1.3.13.1): recursively copies source's elements into target
// starting at start, flattening nested arrays up to depth levels, optionally mapping
// each element first. Returns the next free target index, or -1 on exception.
static double flatten_into_array(Context& ctx, Object* target, Object* source, double source_len,
                                  double start, double depth, Function* mapper_fn = nullptr,
                                  const Value& this_arg = Value()) {
    double target_index = start;
    for (double source_index = 0; source_index < source_len; source_index++) {
        Value element;
        // Re-asked every turn: a mapper callback may have reshaped the source.
        if (source->has_only_dense_elements() && source_index < static_cast<double>(source->element_count())) {
            element = source->get_element_unchecked(static_cast<uint32_t>(source_index));
        } else {
            std::string key = Value(source_index).to_string();
            bool exists = source->has_property(key);
            if (ctx.has_exception()) return -1;
            if (!exists) continue;
            element = source->get_property(key);
            if (ctx.has_exception()) return -1;
        }
        if (mapper_fn) {
            const Value call_args[] = {element, Value(source_index), Value(source)};
            element = mapper_fn->call_register_args(ctx, call_args, this_arg);
            if (ctx.has_exception()) return -1;
        }

        bool should_flatten = depth > 0 && is_array_spec(ctx, element.is_object() ? element.as_object() : nullptr);
        if (ctx.has_exception()) return -1;
        if (should_flatten) {
            double element_len = array_like_length(ctx, element.as_object());
            if (ctx.has_exception()) return -1;
            target_index = flatten_into_array(ctx, target, element.as_object(), element_len,
                                               target_index, depth - 1);
            if (ctx.has_exception()) return -1;
        } else {
            if (target_index >= 9007199254740991.0) {
                ctx.throw_type_error("flatten target index exceeded 2**53 - 1");
                return -1;
            }
            if (!create_indexed_data_property(ctx, target, target_index, element)) return -1;
            target_index++;
        }
    }
    return target_index;
}

void register_array_builtins(Context& ctx, Object* function_prototype) {
    // This native function's own realm (the realm register_array_builtins is
    // setting up), captured once at registration time -- every plain-Object/
    // plain-Array result this file hands back to script must use THIS realm's
    // own intrinsic prototype, not whichever realm's thread_local cache
    // happens to be live (see Engine::fixup_new_object_realm/_array_realm's
    // own doc comment). Free in the single/no-realm case.
    Context* home_ctx = &ctx;
    auto array_constructor = ObjectFactory::create_native_constructor_with_new_target("Array",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            std::unique_ptr<Object> array;
            if (args.empty()) {
                array = ObjectFactory::create_array();
            } else if (args.size() == 1 && args[0].is_number()) {
                double length_val = args[0].to_number();
                if (length_val < 0 || length_val >= 4294967296.0 || length_val != std::floor(length_val)) {
                    ctx.throw_range_error("Invalid array length");
                    return Value();
                }
                array = ObjectFactory::create_array();
                array->set_property("length", Value(length_val));
            } else {
                array = ObjectFactory::create_array();
                for (size_t i = 0; i < args.size(); i++) {
                    array->set_element(static_cast<uint32_t>(i), args[i]);
                }
                array->set_property("length", Value(static_cast<double>(args.size())));
            }
            Engine::fixup_new_array_realm(array.get(), home_ctx);
            // ES6: subclassing - use new.target.prototype if different from Array.prototype
            if (new_target.is_function() || new_target.is_object()) {
                Object* nt_obj = new_target.is_function()
                    ? static_cast<Object*>(new_target.as_function()) : new_target.as_object();
                Value nt_proto = nt_obj->get_property("prototype");
                if (nt_proto.is_function()) {
                    array->initialize_prototype(static_cast<Object*>(nt_proto.as_function()));
                } else if (nt_proto.is_object()) {
                    array->initialize_prototype(nt_proto.as_object());
                } else if (Object* realm_default = Engine::realm_intrinsic_prototype_for(nt_obj, "Array")) {
                    // GetPrototypeFromConstructor's fallback: new.target's own
                    // "prototype" isn't an object, so the default comes from
                    // new.target's OWN realm (GetFunctionRealm), not this realm's.
                    array->initialize_prototype(realm_default);
                }
            }
            return Value(array.release());
        }, 1);

    array_constructor->set_intrinsic(3);      // (`new Array()` and `new Array(n)` are made by the JIT's call helper without the generic construct)
    auto isArray_fn = ObjectFactory::create_native_function("isArray",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx;
            if (args.empty()) return Value(false);
            const Value& arg = args[0];
            if (!arg.is_object()) return Value(false);
            Object* obj = arg.as_object();
            while (obj && obj->get_type() == Object::ObjectType::Proxy) {
                Proxy* proxy = static_cast<Proxy*>(obj);
                if (proxy->is_revoked()) {
                    ctx.throw_type_error("Array.isArray called on revoked Proxy");
                    return Value();
                }
                Object* target = proxy->get_proxy_target();
                if (!target) return Value(false);
                obj = target;
            }
            return Value(obj && obj->is_array());
        }, 1);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    isArray_fn->mark_native_context_safe();
    Function* isArray_ptr = isArray_fn.release();
    PropertyAttributes isArray_attrs = PropertyAttributes::BuiltinFunction;
    array_constructor->set_property("isArray", Value(isArray_ptr), isArray_attrs);

    auto from_fn = ObjectFactory::create_native_function("from",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Value items = args.empty() ? Value() : args[0];
            Value thisArg = (args.size() > 2) ? args[2] : Value();

            // Validate mapfn (spec step 2-3: if not undefined, must be callable).
            Function* mapfn = nullptr;
            if (args.size() > 1 && !args[1].is_undefined()) {
                if (!args[1].is_function()) {
                    ctx.throw_type_error("Array.from: mapfn must be callable");
                    return Value();
                }
                mapfn = args[1].as_function();
            }

            // Determine result array constructor: `this` if it's a constructor, else Array.
            Object* this_binding = array_to_object(ctx, receiver);
            Function* ctor = (this_binding && this_binding->is_function())
                ? static_cast<Function*>(this_binding) : nullptr;

            auto make_result = [&](uint32_t length) -> Object* {
                if (ctor) {
                    Value v = ctor->construct(ctx, {Value(static_cast<double>(length))});
                    if (ctx.has_exception()) return nullptr;
                    if (v.is_object()) return v.as_object();
                    if (v.is_function()) return static_cast<Object*>(v.as_function());
                }
                auto arr = ObjectFactory::create_array(length);
                Engine::fixup_new_array_realm(arr.get(), home_ctx);
                return arr.release();
            };

            // null/undefined → TypeError
            if (items.is_null() || items.is_undefined()) {
                ctx.throw_type_error("Array.from called on null or undefined");
                return Value();
            }

            // Copying a plain dense array with the default iterator still in
            // place: the protocol below would build an iterator object, a
            // result object and a next() call for every element, none of which
            // anything can observe here. No mapfn, and no species constructor
            // to hand the result to.
            if (!mapfn && Object::array_iterator_protector_intact() &&
                (items.is_object() || items.is_function())) {
                // `this` is the constructor the result comes from, and for a
                // plain Array.from(...) call that is this realm's Array
                // itself -- the same identity check array_species_create
                // makes. A subclass or a foreign realm's Array has to go
                // through the protocol.
                Value realm_array = ctx.get_binding("Array");
                const bool plain_ctor = !ctor ||
                    (realm_array.is_function() && realm_array.as_function() == ctor);
                Object* src = items.is_function() ? static_cast<Object*>(items.as_function())
                                                  : items.as_object();
                if (plain_ctor && Object::array_iterates_plainly(src) && dense_fast(src)) {
                    const uint32_t n = static_cast<uint32_t>(src->element_count());
                    auto out = ObjectFactory::create_array(n);
                    Engine::fixup_new_array_realm(out.get(), home_ctx);
                    out->copy_elements_from(*src, 0, 0, n);
                    out->set_length(n);
                    return Value(out.release());
                }
            }

            // Iterable protocol -- also handle primitives (number/boolean/bigint/symbol) by boxing.
            bool is_iterable_candidate = items.is_object() || items.is_function() || items.is_string()
                || items.is_number() || items.is_boolean() || items.is_bigint() || items.is_symbol();
            if (is_iterable_candidate) {
                Object* src_obj = nullptr;
                Value items_boxed = items;
                if (!items.is_object() && !items.is_function()) {
                    // Box primitive to find Symbol.iterator via prototype chain.
                    Value obj_ctor = ctx.get_binding("Object");
                    if (obj_ctor.is_function()) {
                        Value boxed = obj_ctor.as_function()->call(ctx, {items});
                        if (!ctx.has_exception() && (boxed.is_object() || boxed.is_function())) {
                            items_boxed = boxed;
                        }
                    }
                }
                if (items.is_string()) {
                    // Box string via Object() to expose its iterator
                    Value obj_ctor = ctx.get_binding("Object");
                    if (obj_ctor.is_function()) {
                        Value boxed = obj_ctor.as_function()->call(ctx, {items});
                        if (!ctx.has_exception() && boxed.is_object()) { items_boxed = boxed; src_obj = boxed.as_object(); }
                    }
                    if (!src_obj) {
                        // Fallback: iterate over string code units directly
                        std::string str = items.to_string();
                        uint32_t len = static_cast<uint32_t>(str.size());
                        Object* res = make_result(len);
                        if (!res) return Value();
                        for (uint32_t i = 0; i < len; i++) {
                            Value el(std::string(1, str[i]));
                            if (mapfn) { el = mapfn->call(ctx, {el, Value(static_cast<double>(i))}, thisArg); if (ctx.has_exception()) return Value(); }
                            if (!create_indexed_data_property(ctx, res, static_cast<double>(i), el)) return Value();
                        }
                        res->set_property("length", Value(static_cast<double>(len)));
                        return Value(res);
                    }
                } else {
                    // Use boxed value for primitives (number, boolean, etc.) to access prototype chain.
                    if (items_boxed.is_function()) src_obj = static_cast<Object*>(items_boxed.as_function());
                    else if (items_boxed.is_object()) src_obj = items_boxed.as_object();
                    else if (items.is_function()) src_obj = static_cast<Object*>(items.as_function());
                    else if (items.is_object()) src_obj = items.as_object();
                }

                Symbol* iter_sym = Symbol::get_well_known(Symbol::ITERATOR);
                if (iter_sym && src_obj) {
                    Value iter_method = src_obj->get_property(iter_sym->to_property_key());
                    if (ctx.has_exception()) return Value();
                    if (!iter_method.is_undefined() && !iter_method.is_null() && !iter_method.is_function()) {
                        ctx.throw_type_error("@@iterator is not callable");
                        return Value();
                    }
                    if (iter_method.is_function()) {
                        // Spec: Construct(C) happens BEFORE GetIterator (calling iter_method).
                        Object* res = nullptr;
                        if (ctor) {
                            Value rv = ctor->construct(ctx, std::span<const Value>{});
                            if (ctx.has_exception()) return Value();
                            res = rv.is_object() ? rv.as_object()
                                : rv.is_function() ? static_cast<Object*>(rv.as_function()) : nullptr;
                        }
                        if (!res) {
                            auto fallback = ObjectFactory::create_array(0);
                            Engine::fixup_new_array_realm(fallback.get(), home_ctx);
                            res = fallback.release();
                        }

                        Value iterator_obj = iter_method.as_function()->call(ctx, {}, items_boxed);
                        if (ctx.has_exception()) return Value();
                        if (!iterator_obj.is_object()) { ctx.throw_type_error("Array.from: iterator must return an object"); return Value(); }
                        Object* iterator = iterator_obj.as_object();
                        Value next_fn = iterator->get_property("next");
                        if (ctx.has_exception()) return Value();
                        if (!next_fn.is_function()) { ctx.throw_type_error("Array.from: iterator.next must be a function"); return Value(); }
                        // IteratorClose: call .return() but preserve the completion value.
                        auto close_iter = [&]() {
                            bool had_exc = ctx.has_exception();
                            Value saved_exc = had_exc ? ctx.get_exception() : Value();
                            if (had_exc) ctx.clear_exception();
                            Value rm = iterator->get_property("return");
                            if (rm.is_function()) { rm.as_function()->call(ctx, {}, iterator_obj); ctx.clear_exception(); }
                            if (had_exc) ctx.throw_exception(saved_exc);
                        };
                        uint32_t idx = 0;
                        for (uint32_t ii = 0; ii < 0xFFFFFFFFu; ii++) {
                            Value result = next_fn.as_function()->call(ctx, {}, iterator_obj);
                            if (ctx.has_exception()) { close_iter(); return Value(); }
                            if (!result.is_object()) { ctx.throw_type_error("Array.from: iterator result not an object"); return Value(); }
                            Value done_v = result.as_object()->get_property("done");
                            if (ctx.has_exception()) { close_iter(); return Value(); }
                            if (done_v.to_boolean()) break;
                            Value val = result.as_object()->get_property("value");
                            if (ctx.has_exception()) { close_iter(); return Value(); }
                            if (mapfn) {
                                val = mapfn->call(ctx, {val, Value(static_cast<double>(idx))}, thisArg);
                                if (ctx.has_exception()) { close_iter(); return Value(); }
                            }
                            if (!create_indexed_data_property(ctx, res, static_cast<double>(idx), val)) { close_iter(); return Value(); }
                            idx++;
                        }
                        bool ok = res->set_property("length", Value(static_cast<double>(idx)));
                        if (!ok) { ctx.throw_type_error("Cannot set length"); return Value(); }
                        return Value(res);
                    }
                }
            }

            // Array-like fallback (.length + indexed access).
            Object* al_obj = (items.is_object() || items.is_function())
                ? (items.is_function() ? static_cast<Object*>(items.as_function()) : items.as_object())
                : nullptr;
            double len_d = al_obj ? array_like_length(ctx, al_obj) : 0.0;
            if (ctx.has_exception()) return Value();
            if (len_d > 4294967295.0) { ctx.throw_range_error("Invalid array length"); return Value(); }
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));
            Object* res = make_result(length);
            if (!res) return Value();
            for (uint32_t i = 0; i < length; i++) {
                Value el = al_obj ? al_obj->get_property(std::to_string(i)) : Value();
                if (ctx.has_exception()) return Value();
                if (mapfn) { el = mapfn->call(ctx, {el, Value(static_cast<double>(i))}, thisArg); if (ctx.has_exception()) return Value(); }
                if (!create_indexed_data_property(ctx, res, static_cast<double>(i), el)) return Value();
            }
            bool ok = res->set_property("length", Value(static_cast<double>(length)));
            if (!ok) { ctx.throw_type_error("Cannot set length"); return Value(); }
            return Value(res);
        }, 1);
    Function* from_ptr = from_fn.release();
    PropertyAttributes from_attrs = PropertyAttributes::BuiltinFunction;
    array_constructor->set_property("from", Value(from_ptr), from_attrs);

    auto of_fn = ObjectFactory::create_native_function("of",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* this_binding = array_to_object(ctx, receiver);
            Function* constructor = nullptr;
            if (this_binding && this_binding->is_function() &&
                static_cast<Function*>(this_binding)->is_constructor()) {
                constructor = static_cast<Function*>(this_binding);
            }

            Object* result = nullptr;
            if (constructor) {
                std::vector<Value> constructor_args = { Value(static_cast<double>(args.size())) };
                Value constructed = constructor->construct(ctx, constructor_args);
                if (constructed.is_object()) {
                    result = constructed.as_object();
                } else {
                    auto arr = ObjectFactory::create_array();
                    Engine::fixup_new_array_realm(arr.get(), home_ctx);
                    result = arr.release();
                }
            } else {
                auto arr = ObjectFactory::create_array();
                Engine::fixup_new_array_realm(arr.get(), home_ctx);
                result = arr.release();
            }

            for (size_t i = 0; i < args.size(); i++) {
                std::string idx_s = std::to_string(i);
                PropertyDescriptor d(args[i], static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Enumerable | PropertyAttributes::Configurable));
                bool ok = result->set_property_descriptor(idx_s, d);
                if (ctx.has_exception()) return Value();
                if (!ok) {
                    ctx.throw_type_error("Array.of: cannot define property");
                    return Value();
                }
            }
            result->set_property("length", Value(static_cast<double>(args.size())));
            return Value(result);
        }, 0);
    Function* of_ptr = of_fn.release();
    PropertyAttributes of_attrs = PropertyAttributes::BuiltinFunction;
    array_constructor->set_property("of", Value(of_ptr), of_attrs);

    auto fromAsync_fn = ObjectFactory::create_native_function("fromAsync",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Value items = args.empty() ? Value() : args[0];
            Value this_arg = args.size() > 2 ? args[2] : Value();

            auto result_promise_obj = ObjectFactory::create_promise(&ctx);
            Promise* result_promise = static_cast<Promise*>(result_promise_obj.get());

            // Validate mapfn before anything else (spec step 3b: IsCallable check).
            Function* mapfn = nullptr;
            if (args.size() > 1 && !args[1].is_undefined()) {
                if (!args[1].is_function()) {
                    ctx.throw_type_error("Array.fromAsync mapfn argument must be callable");
                    Value e = ctx.get_exception(); ctx.clear_exception();
                    result_promise->reject(e);
                    return Value(result_promise_obj.release());
                }
                mapfn = args[1].as_function();
            }

            if (items.is_null() || items.is_undefined()) {
                ctx.throw_type_error("Array.fromAsync requires an iterable or array-like object");
                Value e = ctx.get_exception(); ctx.clear_exception();
                result_promise->reject(e);
                return Value(result_promise_obj.release());
            }

            // ToObject: box primitives so we can check for iterator methods and .length.
            Value items_boxed = items;
            if (!items.is_object() && !items.is_function()) {
                Value obj_ctor = ctx.get_binding("Object");
                if (obj_ctor.is_function()) {
                    Value boxed = obj_ctor.as_function()->call(ctx, {items});
                    if (ctx.has_exception()) { Value e = ctx.get_exception(); ctx.clear_exception(); result_promise->reject(e); return Value(result_promise_obj.release()); }
                    if (boxed.is_object() || boxed.is_function()) items_boxed = boxed;
                }
            }

            // Resolve the iterator: prefer @@asyncIterator, then @@iterator
            // (sync iterators are conceptually wrapped via CreateAsyncFromSyncIterator --
            // their yielded values get an extra Await, handled in fa_setup_handlers).
            Value iterator_val;
            Value next_fn_val;
            bool used_async_iterator = false;
            if (items_boxed.is_object() || items_boxed.is_function()) {
                Object* items_obj = items_boxed.is_function()
                    ? static_cast<Object*>(items_boxed.as_function()) : items_boxed.as_object();
                Value iter_method;
                Symbol* async_iter_sym = Symbol::get_well_known(Symbol::ASYNC_ITERATOR);
                if (async_iter_sym) {
                    iter_method = items_obj->get_property(async_iter_sym->to_property_key());
                    if (ctx.has_exception()) { Value e = ctx.get_exception(); ctx.clear_exception(); result_promise->reject(e); return Value(result_promise_obj.release()); }
                }
                if (!iter_method.is_undefined() && !iter_method.is_null() && !iter_method.is_function()) {
                    ctx.throw_type_error("@@asyncIterator is not callable");
                    Value e = ctx.get_exception(); ctx.clear_exception();
                    result_promise->reject(e);
                    return Value(result_promise_obj.release());
                }
                if (iter_method.is_function()) {
                    used_async_iterator = true;
                } else {
                    Symbol* iter_sym = Symbol::get_well_known(Symbol::ITERATOR);
                    if (iter_sym) {
                        iter_method = items_obj->get_property(iter_sym->to_property_key());
                        if (ctx.has_exception()) { Value e = ctx.get_exception(); ctx.clear_exception(); result_promise->reject(e); return Value(result_promise_obj.release()); }
                    }
                    if (!iter_method.is_undefined() && !iter_method.is_null() && !iter_method.is_function()) {
                        ctx.throw_type_error("@@iterator is not callable");
                        Value e = ctx.get_exception(); ctx.clear_exception();
                        result_promise->reject(e);
                        return Value(result_promise_obj.release());
                    }
                }
                if (iter_method.is_function()) {
                    iterator_val = iter_method.as_function()->call(ctx, {}, items_boxed);
                    if (ctx.has_exception()) {
                        Value e = ctx.get_exception(); ctx.clear_exception();
                        result_promise->reject(e);
                        return Value(result_promise_obj.release());
                    }
                    if (!iterator_val.is_object()) {
                        ctx.throw_type_error("Array.fromAsync: iterator must be an object");
                        Value ite = ctx.get_exception(); ctx.clear_exception();
                        result_promise->reject(ite);
                        return Value(result_promise_obj.release());
                    }
                    next_fn_val = iterator_val.as_object()->get_property("next");
                }
            }

            // Use the `this` constructor for the result array if it's a constructor
            // (Array.fromAsync.call(MyClass, ...) should produce instanceof MyClass).
            Object* this_obj2 = receiver.as_object_or_null();
            Function* this_ctor = (this_obj2 && this_obj2->is_function())
                ? static_cast<Function*>(this_obj2) : nullptr;

            auto make_plain_result_array = [&]() -> Object* {
                auto arr = ObjectFactory::create_array(0);
                Engine::fixup_new_array_realm(arr.get(), &ctx);
                return arr.release();
            };
            auto construct_result = [&](const std::vector<Value>& ctor_args) -> Object* {
                if (!this_ctor) return make_plain_result_array();
                Value arr_val = this_ctor->construct(ctx, ctor_args);
                if (ctx.has_exception()) return nullptr;
                return (arr_val.is_object() || arr_val.is_function())
                    ? (arr_val.is_function() ? static_cast<Object*>(arr_val.as_function()) : arr_val.as_object())
                    : make_plain_result_array();
            };

            if (next_fn_val.is_function()) {
                // Iterator path: length isn't known upfront, so Construct(C) takes no args.
                Object* result_arr = construct_result({});
                if (ctx.has_exception()) { Value e = ctx.get_exception(); ctx.clear_exception(); result_promise->reject(e); return Value(result_promise_obj.release()); }
                result_promise->set_internal_slot("__fa_arr__", Value(result_arr));
                result_promise->set_internal_slot("__fa_iter__", iterator_val);
                result_promise->set_internal_slot("__fa_next__", next_fn_val);
                result_promise->set_internal_slot("__fa_mapfn__", mapfn ? Value(mapfn) : Value());
                result_promise->set_internal_slot("__fa_thisarg__", this_arg);
                result_promise->set_internal_slot("__fa_async__", Value(used_async_iterator));
                result_promise->set_internal_slot("__fa_idx__", Value(0.0));
                fa_setup_handlers(ctx, result_promise);
                fa_request_next(ctx, result_promise);
                return Value(result_promise_obj.release());
            }

            // Array-like fallback (no iterator method): spec iterates via .length,
            // Awaiting each element before mapping.
            Object* al_obj = (items_boxed.is_object() || items_boxed.is_function())
                ? (items_boxed.is_function() ? static_cast<Object*>(items_boxed.as_function()) : items_boxed.as_object())
                : nullptr;
            double length_d = al_obj ? array_like_length(ctx, al_obj) : 0.0;
            if (ctx.has_exception()) { Value e = ctx.get_exception(); ctx.clear_exception(); result_promise->reject(e); return Value(result_promise_obj.release()); }
            if (length_d > 4294967295.0) {
                ctx.throw_range_error("Invalid array length");
                Value e = ctx.get_exception(); ctx.clear_exception();
                result_promise->reject(e);
                return Value(result_promise_obj.release());
            }
            uint32_t length = static_cast<uint32_t>(length_d < 0 ? 0 : length_d);
            // Array-like path: Construct(C, [len]) per spec, unlike the iterator path above.
            Object* result_arr = construct_result({ Value(length_d) });
            if (ctx.has_exception()) { Value e = ctx.get_exception(); ctx.clear_exception(); result_promise->reject(e); return Value(result_promise_obj.release()); }
            result_promise->set_internal_slot("__fa_arr__", Value(result_arr));
            result_promise->set_internal_slot("__fa_arraylike__", items_boxed);
            result_promise->set_internal_slot("__fa_len__", Value(static_cast<double>(length)));
            result_promise->set_internal_slot("__fa_mapfn__", mapfn ? Value(mapfn) : Value());
            result_promise->set_internal_slot("__fa_thisarg__", this_arg);
            result_promise->set_internal_slot("__fa_async__", Value(true));
            result_promise->set_internal_slot("__fa_idx__", Value(0.0));
            fa_setup_handlers(ctx, result_promise);
            fa_request_arraylike_next(ctx, result_promise);
            return Value(result_promise_obj.release());
        });

    PropertyDescriptor fromAsync_length_desc(Value(1.0), PropertyAttributes::None);
    fromAsync_length_desc.set_configurable(true);
    fromAsync_length_desc.set_enumerable(false);
    fromAsync_length_desc.set_writable(false);
    fromAsync_fn->set_property_descriptor("length", fromAsync_length_desc);

    array_constructor->set_property("fromAsync", Value(fromAsync_fn.release()), PropertyAttributes::BuiltinFunction);

    auto species_getter = ObjectFactory::create_native_function("get [Symbol.species]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            Object* this_binding = array_to_object(ctx, receiver);
            if (this_binding) {
                return Value(this_binding);
            }
            return Value();
        }, 0);

    PropertyDescriptor species_desc;
    species_desc.set_getter(species_getter.release());
    species_desc.set_enumerable(false);
    species_desc.set_configurable(true);
    array_constructor->set_property_descriptor(Symbol::SPECIES, species_desc);

    auto array_prototype = ObjectFactory::create_array();

    // Array.prototype's [[Prototype]] is %Object.prototype%, not %Function.prototype%.
    Value object_ctor = ctx.get_binding("Object");
    if (object_ctor.is_function()) {
        Value object_proto = object_ctor.as_function()->get_property("prototype");
        if (object_proto.is_object()) array_prototype->initialize_prototype(object_proto.as_object());
    }

    auto find_fn = ObjectFactory::create_native_function("find",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value();

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.find callback must be a function"); return Value();
            }

            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            VM::RepeatCall again(ctx, callback, thisArg);
            for (uint32_t i = 0; i < length; i++) {
                Value element = this_obj->get_element(i);
                const Value callback_args[] = {element, Value(static_cast<double>(i)), Value(this_obj)};
                Value result = again(callback_args);
                if (ctx.has_exception()) return Value();

                if (result.to_boolean()) {
                    return element;
                }
            }

            return Value();
        });

    PropertyDescriptor find_length_desc(Value(1.0), PropertyAttributes::Configurable);
    find_length_desc.set_enumerable(false);
    find_length_desc.set_writable(false);
    find_fn->set_property_descriptor("length", find_length_desc);

    find_fn->set_property("name", Value(std::string("find")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    find_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::Find));
    PropertyDescriptor find_desc(Value(find_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("find", find_desc);

    auto findLast_fn = ObjectFactory::create_native_function("findLast",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                ctx.throw_type_error("Array.prototype.findLast called on non-object");
                return Value();
            }

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            // ToLength: cap at 2^53-1 (not 2^32-1) for array-like objects
            int64_t length = static_cast<int64_t>(len_d > 9007199254740991.0 ? 9007199254740991.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty()) {
                ctx.throw_type_error("Array.prototype.findLast requires a callback function");
                return Value();
            }

            Value callback = args[0];
            if (!callback.is_function()) {
                ctx.throw_type_error("Array.prototype.findLast callback must be a function");
                return Value();
            }

            Function* callback_fn = callback.as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();
            VM::RepeatCall again(ctx, callback_fn, thisArg);
            for (int64_t i = static_cast<int64_t>(length) - 1; i >= 0; i--) {
                Value element = this_obj->get_element(static_cast<uint32_t>(i));
                const Value callback_args[] = {element, Value(static_cast<double>(i)), Value(this_obj)};
                Value result = again(callback_args);
                if (ctx.has_exception()) return Value();
                if (result.to_boolean()) {
                    return element;
                }
            }
            return Value();
        }, 1);

    findLast_fn->set_property("name", Value(std::string("findLast")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    PropertyDescriptor findLast_desc(Value(findLast_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("findLast", findLast_desc);

    auto findLastIndex_fn = ObjectFactory::create_native_function("findLastIndex",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                ctx.throw_type_error("Array.prototype.findLastIndex called on non-object");
                return Value();
            }

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            int64_t length = static_cast<int64_t>(len_d > 9007199254740991.0 ? 9007199254740991.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty()) {
                ctx.throw_type_error("Array.prototype.findLastIndex requires a callback function");
                return Value();
            }

            Value callback = args[0];
            if (!callback.is_function()) {
                ctx.throw_type_error("Array.prototype.findLastIndex callback must be a function");
                return Value();
            }

            Function* callback_fn = callback.as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();
            if (ctx.has_exception()) return Value();
            VM::RepeatCall again(ctx, callback_fn, thisArg);
            for (int64_t i = static_cast<int64_t>(length) - 1; i >= 0; i--) {
                Value element = this_obj->get_element(static_cast<uint32_t>(i));
                const Value callback_args[] = {element, Value(static_cast<double>(i)), Value(this_obj)};
                Value result = again(callback_args);
                if (ctx.has_exception()) return Value();
                if (result.to_boolean()) {
                    return Value(static_cast<double>(i));
                }
            }
            return Value(-1.0);
        }, 1);

    findLastIndex_fn->set_property("name", Value(std::string("findLastIndex")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    PropertyDescriptor findLastIndex_desc(Value(findLastIndex_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("findLastIndex", findLastIndex_desc);

    auto with_fn = ObjectFactory::create_native_function("with",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            double index_arg = args.empty() ? 0.0 : to_integer_or_infinity_throwing(ctx, args[0]);
            if (ctx.has_exception()) return Value();
            double actual_index = index_arg >= 0 ? index_arg : length + index_arg;

            if (actual_index >= length || actual_index < 0) {
                ctx.throw_range_error("Array.prototype.with index out of bounds");
                return Value();
            }
            if (length > 4294967295.0) { ctx.throw_range_error("Invalid array length"); return Value(); }

            Value new_value = args.size() > 1 ? args[1] : Value();

            auto result = ObjectFactory::create_array(static_cast<uint32_t>(length));
            Engine::fixup_new_array_realm(result.get(), home_ctx);
            Object* result_obj = result.get();
            const bool with_fast = dense_fast(this_obj) &&
                                   length == static_cast<double>(this_obj->element_count());
            if (with_fast) {
                // Everything but the replaced index is a verbatim run.
                const uint32_t n = static_cast<uint32_t>(length);
                const uint32_t at = static_cast<uint32_t>(actual_index);
                result_obj->copy_elements_from(*this_obj, 0, 0, at);
                result_obj->copy_elements_from(*this_obj, at + 1, at + 1, n - at - 1);
                result_obj->set_element(at, new_value);
                result_obj->set_length(n);
                return Value(result.release());
            }
            for (double i = 0; i < length; i++) {
                Value v;
                if (i == actual_index) {
                    v = new_value;
                } else if (with_fast) {
                    v = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                } else {
                    v = this_obj->get_property(Value(i).to_string());
                    if (ctx.has_exception()) return Value();
                }
                // The result is the array this call just made: nothing can
                // observe it yet, so the define is an element store. Going
                // through CreateDataProperty would build an index string for
                // every element, which is what the read above just stopped
                // doing.
                result_obj->set_element(static_cast<uint32_t>(i), v);
            }
            result_obj->set_length(static_cast<uint32_t>(length));

            return Value(result.release());
        }, 2);

    with_fn->set_property("name", Value(std::string("with")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    PropertyDescriptor with_desc(Value(with_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("with", with_desc);

    auto at_fn = ObjectFactory::create_native_function("at",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                ctx.throw_type_error("Array.prototype.at called on non-object");
                return Value();
            }

            if (args.empty()) {
                return Value();
            }

            // Spec order: LengthOfArrayLike is captured BEFORE ToIntegerOrInfinity(index),
            // since the latter can run user code (valueOf) that mutates the receiver's length.
            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));
            double idx_d = to_integer_or_infinity_throwing(ctx, args[0]);
            if (ctx.has_exception()) return Value();
            int32_t index = static_cast<int32_t>(std::isnan(idx_d) ? 0.0 : idx_d);

            if (index < 0) {
                index = static_cast<int32_t>(length) + index;
            }

            if (index < 0 || index >= static_cast<int32_t>(length)) {
                return Value();
            }

            return this_obj->get_element(static_cast<uint32_t>(index));
        }, 1);

    at_fn->set_property("name", Value(std::string("at")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    PropertyDescriptor at_desc(Value(at_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("at", at_desc);


    auto includes_fn = ObjectFactory::create_native_function("includes",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            Value search_element = args.empty() ? Value() : args[0];

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            if (length == 0) return Value(false);

            double from_index = 0;
            if (args.size() > 1) {
                from_index = to_integer_or_infinity_throwing(ctx, args[1]);
                if (ctx.has_exception()) return Value();
            }

            if (from_index < 0) {
                from_index = std::max(length + from_index, 0.0);
            }

            bool inc_fast = dense_fast(this_obj);
            if (inc_fast && search_element.is_finite_double()) {
                const double x = search_element.as_finite_double();
                for (double i = from_index; i < length; i++) {
                    const Value e = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                    if (e.is_finite_double() && e.as_finite_double() == x) return Value(true);
                }
                return Value(false);
            }
            for (double i = from_index; i < length; i++) {
                Value element;
                if (inc_fast) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                } else {
                    element = this_obj->get_property(Value(i).to_string());
                    if (ctx.has_exception()) return Value();
                }

                if (search_element.is_number() && element.is_number()) {
                    double search_num = search_element.to_number();
                    double element_num = element.to_number();

                    if (std::isnan(search_num) && std::isnan(element_num)) {
                        return Value(true);
                    }

                    if (search_num == element_num) {
                        return Value(true);
                    }
                } else if (element.strict_equals(search_element)) {
                    return Value(true);
                }
            }

            return Value(false);
        }, 1);


    includes_fn->set_property("name", Value(std::string("includes")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    PropertyDescriptor array_includes_desc(Value(includes_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("includes", array_includes_desc);

    auto flat_fn = ObjectFactory::create_native_function("flat",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double source_len = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            double depth = 1.0;
            if (!args.empty() && !args[0].is_undefined()) {
                depth = to_integer_or_infinity_throwing(ctx, args[0]);
                if (ctx.has_exception()) return Value();
                if (depth < 0) depth = 0.0;
            }

            Value result_val = array_species_create(ctx, this_obj, 0, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }

            // No explicit length-set step in the spec (see flatMap's identical case).
            flatten_into_array(ctx, result, this_obj, source_len, 0, depth);
            if (ctx.has_exception()) return Value();

            return result_val;
        }, 0);

    PropertyDescriptor flat_length_desc(Value(0.0), PropertyAttributes::Configurable);
    flat_fn->set_property_descriptor("length", flat_length_desc);

    flat_fn->set_property("name", Value(std::string("flat")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    PropertyDescriptor flat_desc(Value(flat_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("flat", flat_desc);

    auto flatMap_fn = ObjectFactory::create_native_function("flatMap",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double source_len = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.flatMap mapperFunction must be a function");
                return Value();
            }
            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            Value result_val = array_species_create(ctx, this_obj, 0, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }

            // No explicit length-set step in the spec.
            // A real array's length auto-updates as each index is defined.
            flatten_into_array(ctx, result, this_obj, source_len, 0, 1, callback, thisArg);
            if (ctx.has_exception()) return Value();

            return result_val;
        }, 1);

    flatMap_fn->set_property("name", Value(std::string("flatMap")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    PropertyDescriptor flatMap_desc(Value(flatMap_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("flatMap", flatMap_desc);

    auto fill_fn = ObjectFactory::create_native_function("fill",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value();

            Value fill_value = args.empty() ? Value() : args[0];

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            double start_raw = args.size() > 1 ? to_integer_or_infinity_throwing(ctx, args[1]) : 0.0;
            if (ctx.has_exception()) return Value();
            double start = start_raw < 0 ? std::max(length + start_raw, 0.0) : std::min(start_raw, length);

            double end_raw = args.size() > 2 && !args[2].is_undefined()
                ? to_integer_or_infinity_throwing(ctx, args[2]) : length;
            if (ctx.has_exception()) return Value();
            double end = end_raw < 0 ? std::max(length + end_raw, 0.0) : std::min(end_raw, length);

            bool fill_fast = dense_fast(this_obj);
            // An ordinary array's holes (`new Array(n).fill(x)` is all holes): with nothing on it or above it that a
            // write to an index could run into, the element write is [[Set]] there too.
            const bool holes_fast = this_obj->get_type() == Object::ObjectType::Array && !this_obj->has_index_descriptor() &&
                                    this_obj->is_extensible() && this_obj->has_plain_array_length() &&
                                    this_obj->proto_chain_has_no_indices() && end <= 4294967294.0;
            for (double k = start; k < end; k++) {
                // Within a dense array the receiver already owns the index, so
                // [[Set]] never reaches the prototype and the element write is
                // the same operation.
                if (holes_fast || (fill_fast && k < this_obj->element_count())) {
                    this_obj->set_element(static_cast<uint32_t>(k), fill_value);
                    if (ctx.has_exception()) return Value();
                    continue;
                }
                bool ok = this_obj->set_property(Value(k).to_string(), fill_value);
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot set property '" + Value(k).to_string() + "'"); return Value(); }
            }
            return Value(this_obj);
        }, 1);

    PropertyDescriptor fill_length_desc(Value(1.0), PropertyAttributes::Configurable);
    fill_fn->set_property_descriptor("length", fill_length_desc);

    fill_fn->set_property("name", Value(std::string("fill")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    PropertyDescriptor fill_desc(Value(fill_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("fill", fill_desc);

    auto array_keys_fn = ObjectFactory::create_native_function("keys",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            auto result = ObjectFactory::create_array();
            result->set_element(0, Value(0));
            result->set_element(1, Value(1));
            result->set_element(2, Value(2));
            result->set_property("length", Value(3.0));
            return Value(result.release());
        }, 1);
    PropertyDescriptor keys_desc(Value(array_keys_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("keys", keys_desc);

    auto array_values_fn = ObjectFactory::create_native_function("values",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            auto result = ObjectFactory::create_array();
            result->set_element(0, Value(1));
            result->set_element(1, Value(2));
            result->set_element(2, Value(3));
            result->set_property("length", Value(3.0));
            return Value(result.release());
        }, 1);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    array_values_fn->mark_native_context_safe();
    PropertyDescriptor values_desc(Value(array_values_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("values", values_desc);

    auto array_entries_fn = ObjectFactory::create_native_function("entries",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            auto result = ObjectFactory::create_array();

            auto pair0 = ObjectFactory::create_array();
            pair0->set_element(0, Value(0));
            pair0->set_element(1, Value(1));
            pair0->set_property("length", Value(2.0));

            result->set_element(0, Value(pair0.release()));
            result->set_property("length", Value(1.0));
            return Value(result.release());
        }, 1);
    PropertyDescriptor entries_desc(Value(array_entries_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("entries", entries_desc);

    auto array_toString_fn = ObjectFactory::create_native_function("toString",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                ctx.throw_type_error("Array.prototype.toString called on non-object");
                return Value();
            }

            // Spec: Get(O, "join") - goes through Proxy get trap via virtual dispatch
            Value join_val = this_obj->get_property("join");
            if (join_val.is_function()) {
                Function* join_fn = join_val.as_function();
                std::vector<Value> call_args;
                return join_fn->call(ctx, call_args, Value(this_obj));
            }

            // Spec step 3: if join isn't callable, fall back to the real %Object.prototype.toString%.
            // Not a live "toString" lookup (a test can delete that property).
            // Not a hardcoded "[object Object]" either (must still report e.g. "[object Array]").
            return object_prototype_to_string(ctx, Value(this_obj));
        });
    PropertyDescriptor array_toString_desc(Value(array_toString_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("toString", array_toString_desc);

    auto array_push_fn = ObjectFactory::create_native_function("push",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                ctx.throw_type_error("Array.prototype.push called on non-object");
                return Value();
            }

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (length + static_cast<double>(args.size()) > 9007199254740991.0) {
                ctx.throw_type_error("Array.prototype.push: length would exceed 2**53 - 1");
                return Value();
            }

            bool stored_densely = false;
            for (const auto& arg : args) {
                // Appending to a plain dense array is an element write; the
                // keyed [[Set]] below is for array-likes, a Proxy, an array
                // whose indices carry attributes, or a length that has run
                // ahead of the storage. push does a full [[Set]], so the
                // prototype chain has to be clear of index properties too --
                // an inherited setter at that index is entitled to run, and
                // may make the array non-extensible from inside itself.
                // has_only_dense_elements is what the element store wants
                // asked: it covers holes and spilled indices as well, and an
                // array carrying either must not come out of this claiming to
                // be dense.
                if (this_obj->has_only_dense_elements() &&
                    length == static_cast<double>(this_obj->element_count()) &&
                    this_obj->is_extensible() &&
                    this_obj->proto_chain_has_no_indices() &&
                    this_obj->store_dense_element(static_cast<uint32_t>(length), arg)) {
                    stored_densely = true;
                } else {
                    // Set(O, key, value, true): OrdinarySet, which reports
                    // failure when an inherited non-writable data property at
                    // that index blocks the write -- set_property would just
                    // shadow it.
                    bool ok = this_obj->ordinary_set(Value(length).to_string(), arg);
                    if (ctx.has_exception()) return Value();
                    if (!ok) {
                        ctx.throw_type_error("Cannot add property, object is not extensible");
                        return Value();
                    }
                }
                length++;
            }

            // Every element went in through the dense store, which moved the
            // header's length with it; setting it again to the value it
            // already holds is the whole of what this call would do.
            if (!stored_densely || !this_obj->has_only_dense_elements() ||
                static_cast<double>(this_obj->get_length()) != length) {
                if (!set_array_length_fast(ctx, this_obj, length)) {
                    if (!ctx.has_exception()) ctx.throw_type_error("Cannot set property 'length'");
                    return Value();
                }
            }

            return Value(length);
        }, 1);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    array_push_fn->mark_native_context_safe();


    PropertyDescriptor push_desc(Value(array_push_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("push", push_desc);

    auto copyWithin_fn = ObjectFactory::create_native_function("copyWithin",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            auto relative_to_actual = [&](double rel) {
                return rel < 0 ? std::max(length + rel, 0.0) : std::min(rel, length);
            };

            double target_arg = args.empty() ? 0.0 : to_integer_or_infinity_throwing(ctx, args[0]);
            if (ctx.has_exception()) return Value();
            double target = relative_to_actual(target_arg);

            double start_arg = args.size() > 1 ? to_integer_or_infinity_throwing(ctx, args[1]) : 0.0;
            if (ctx.has_exception()) return Value();
            double start = relative_to_actual(start_arg);

            double end_arg = (args.size() > 2 && !args[2].is_undefined())
                ? to_integer_or_infinity_throwing(ctx, args[2]) : length;
            if (ctx.has_exception()) return Value();
            double end = relative_to_actual(end_arg);

            double count = std::min(end - start, length - target);

            // A dense array copies its own elements; the keyed form below
            // builds two index strings per element, which is all a copyWithin
            // of any size does.
            if (count > 0 && dense_fast(this_obj) &&
                length == static_cast<double>(this_obj->element_count())) {
                this_obj->move_elements(static_cast<uint32_t>(target),
                                        static_cast<uint32_t>(start),
                                        static_cast<uint32_t>(count));
                return Value(this_obj);
            }

            auto copy_one = [&](double from, double to) -> bool {
                std::string from_key = Value(from).to_string();
                std::string to_key = Value(to).to_string();
                bool present = this_obj->has_property(from_key);
                if (ctx.has_exception()) return false;
                if (present) {
                    Value v = this_obj->get_property(from_key);
                    if (ctx.has_exception()) return false;
                    bool ok = this_obj->set_property(to_key, v);
                    if (ctx.has_exception()) return false;
                    if (!ok) { ctx.throw_type_error("Cannot set property '" + to_key + "'"); return false; }
                } else {
                    bool ok = this_obj->delete_property(to_key);
                    if (ctx.has_exception()) return false;
                    if (!ok) { ctx.throw_type_error("Cannot delete property '" + to_key + "'"); return false; }
                }
                return true;
            };

            if (count > 0) {
                if (start < target && target < start + count) {
                    for (double i = count - 1; i >= 0; i--) {
                        if (!copy_one(start + i, target + i)) return Value();
                    }
                } else {
                    for (double i = 0; i < count; i++) {
                        if (!copy_one(start + i, target + i)) return Value();
                    }
                }
            }

            return Value(this_obj);
        }, 2);

    PropertyDescriptor copyWithin_length_desc(Value(2.0), PropertyAttributes::None);
    copyWithin_length_desc.set_configurable(true);
    copyWithin_length_desc.set_enumerable(false);
    copyWithin_length_desc.set_writable(false);
    copyWithin_fn->set_property_descriptor("length", copyWithin_length_desc);

    PropertyDescriptor copyWithin_desc(Value(copyWithin_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("copyWithin", copyWithin_desc);

    auto lastIndexOf_fn = ObjectFactory::create_native_function("lastIndexOf",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                return Value(-1.0);
            }

            Value searchElement = args.empty() ? Value() : args[0];
            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (length == 0) {
                return Value(-1.0);
            }

            double fromIndex = length - 1;
            if (args.size() > 1) {
                double int_from = to_integer_or_infinity_throwing(ctx, args[1]);
                if (ctx.has_exception()) return Value();
                if (int_from < 0) {
                    fromIndex = length + int_from;
                } else {
                    fromIndex = std::min(int_from, length - 1);
                }
                if (fromIndex == 0) fromIndex = 0; // normalize -0 to +0
            }

            bool last_fast = dense_fast(this_obj);
            for (double i = fromIndex; i >= 0; i--) {
                Value element;
                if (last_fast) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                } else {
                    std::string key = Value(i).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (!present) continue;
                    element = this_obj->get_property(key);
                    if (ctx.has_exception()) return Value();
                }
                if (element.strict_equals(searchElement)) {
                    return Value(i);
                }
            }

            return Value(-1.0);
        }, 1);

    PropertyDescriptor lastIndexOf_length_desc(Value(1.0), PropertyAttributes::None);
    lastIndexOf_length_desc.set_configurable(true);
    lastIndexOf_length_desc.set_enumerable(false);
    lastIndexOf_length_desc.set_writable(false);
    lastIndexOf_fn->set_property_descriptor("length", lastIndexOf_length_desc);

    PropertyDescriptor lastIndexOf_desc(Value(lastIndexOf_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("lastIndexOf", lastIndexOf_desc);

    auto reduceRight_fn = ObjectFactory::create_native_function("reduceRight",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.reduceRight callback must be a function");
                return Value();
            }
            Function* callback_func = args[0].as_function();

            if (length == 0 && args.size() < 2) {
                ctx.throw_type_error("Reduce of empty array with no initial value");
                return Value();
            }

            double k = length - 1;
            Value accumulator;

            if (args.size() >= 2) {
                accumulator = args[1];
            } else {
                bool found = false;
                for (; k >= 0; k--) {
                    std::string key = Value(k).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (present) {
                        accumulator = this_obj->get_property(key);
                        if (ctx.has_exception()) return Value();
                        k--;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    ctx.throw_type_error("Reduce of empty array with no initial value");
                    return Value();
                }
            }

            VM::RepeatCall again(ctx, callback_func, Value());
            for (; k >= 0; k--) {
                Value element;
                // Re-asked every iteration, like reduce: the callback is user
                // code and may put a hole in the array or make it sparse.
                if (dense_fast(this_obj) && k < static_cast<double>(this_obj->element_count())) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(k));
                } else {
                    std::string key = Value(k).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (!present) continue;
                    element = this_obj->get_property(key);
                    if (ctx.has_exception()) return Value();
                }
                const Value callback_args[] = { accumulator, element, Value(k), Value(this_obj) };
                accumulator = again(callback_args);
                if (ctx.has_exception()) return Value();
            }

            return accumulator;
        }, 1);

    PropertyDescriptor reduceRight_length_desc(Value(1.0), PropertyAttributes::None);
    reduceRight_length_desc.set_configurable(true);
    reduceRight_length_desc.set_enumerable(false);
    reduceRight_length_desc.set_writable(false);
    reduceRight_fn->set_property_descriptor("length", reduceRight_length_desc);

    PropertyDescriptor reduceRight_desc(Value(reduceRight_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("reduceRight", reduceRight_desc);

    auto toLocaleString_fn = ObjectFactory::create_native_function("toLocaleString",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // ECMA-402: the locales and options go on to every element's own toLocaleString.
            const Value forwarded[2] = {args.size() > 0 ? args[0] : Value(), args.size() > 1 ? args[1] : Value()};
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(std::string(""));

            uint32_t length = this_obj->get_length();
            if (ctx.has_exception()) return Value();
            std::string result;

            for (uint32_t i = 0; i < length; i++) {
                if (i > 0) {
                    result += ",";
                }

                Value element = this_obj->get_element(i);

                if (!element.is_null() && !element.is_undefined()) {
                    // Invoke(element, "toLocaleString") per spec.
                    Value fn_val;
                    if (element.is_object() || element.is_function()) {
                        Object* elem_obj = element.is_function()
                            ? static_cast<Object*>(element.as_function()) : element.as_object();
                        fn_val = elem_obj->get_property("toLocaleString");
                        if (ctx.has_exception()) return Value();
                    } else {
                        // Primitive: look up toLocaleString on the matching wrapper's prototype.
                        const char* ctor_name = element.is_boolean() ? "Boolean"
                            : element.is_number() ? "Number" : element.is_bigint() ? "BigInt" : nullptr;
                        if (ctor_name) {
                            Value ctor = ctx.get_binding(ctor_name);
                            if (ctor.is_function()) {
                                Value proto = static_cast<Object*>(ctor.as_function())->get_property("prototype");
                                if (proto.is_object()) fn_val = proto.as_object()->get_property("toLocaleString");
                                if (ctx.has_exception()) return Value();
                            }
                        }
                    }
                    if (fn_val.is_function()) {
                        Value str_val = fn_val.as_function()->call(ctx, std::vector<Value>{forwarded[0], forwarded[1]}, element);
                        if (ctx.has_exception()) return Value();
                        result += sort_default_to_string(ctx, str_val);
                        if (ctx.has_exception()) return Value();
                        continue;
                    }
                    result += element.to_string();
                }
            }

            return Value(result);
        });
    PropertyDescriptor array_toLocaleString_desc(Value(toLocaleString_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("toLocaleString", array_toLocaleString_desc);

    auto toReversed_fn = ObjectFactory::create_native_function("toReversed",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                auto empty = ObjectFactory::create_array();
                Engine::fixup_new_array_realm(empty.get(), home_ctx);
                return Value(empty.release());
            }

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            // ArrayCreate(len): RangeError if len > 2**32 - 1, before touching any element.
            if (len_d > 4294967295.0) { ctx.throw_range_error("Invalid array length"); return Value(); }
            uint32_t length = static_cast<uint32_t>(len_d);
            auto result = ObjectFactory::create_array(length);
            Engine::fixup_new_array_realm(result.get(), home_ctx);

            const bool rev_fast = dense_fast(this_obj) &&
                                  len_d == static_cast<double>(this_obj->element_count());
            if (rev_fast) {
                result->copy_elements_reversed_from(*this_obj, length);
                result->set_length(length);
                return Value(result.release());
            }
            for (uint32_t i = 0; i < length; i++) {
                result->set_element(i, this_obj->get_property(Value(length - 1 - i).to_string()));
                if (ctx.has_exception()) return Value();
            }
            result->set_length(length);
            return Value(result.release());
        }, 0);
    PropertyDescriptor toReversed_desc(Value(toReversed_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("toReversed", toReversed_desc);

    auto toSorted_fn = ObjectFactory::create_native_function("toSorted",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }

            Function* compareFn = nullptr;
            if (!args.empty() && !args[0].is_undefined()) {
                if (!args[0].is_function()) {
                    ctx.throw_type_error("Array.prototype.toSorted: comparefn must be a function or undefined");
                    return Value();
                }
                compareFn = args[0].as_function();
            }

            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            if (length > 4294967295.0) { ctx.throw_range_error("Invalid array length"); return Value(); }

            auto result = ObjectFactory::create_array(static_cast<uint32_t>(length));
            Engine::fixup_new_array_realm(result.get(), home_ctx);

            // read-through-holes: Get for every index, no HasProperty check.
            // Rooted: the compare callback below runs user code that can trigger GC.
            std::vector<Value> items;
            ValueVectorRoot items_root(&items);
            items.reserve(static_cast<size_t>(length));
            const bool sorted_fast = dense_fast(this_obj) &&
                                     length == static_cast<double>(this_obj->element_count());
            for (double i = 0; i < length; i++) {
                if (sorted_fast) {
                    items.push_back(this_obj->get_element_unchecked(static_cast<uint32_t>(i)));
                    continue;
                }
                items.push_back(this_obj->get_property(Value(i).to_string()));
                if (ctx.has_exception()) return Value();
            }

            bool sort_error = false;
            std::optional<VM::RepeatCall> again;
            if (compareFn) again.emplace(ctx, compareFn, Value());
            auto compare = [&](const Value& a, const Value& b) -> int {
                if (sort_error) return 0;
                if (a.is_undefined() && b.is_undefined()) return 0;
                if (a.is_undefined()) return 1;
                if (b.is_undefined()) return -1;
                if (compareFn) {
                    const Value pair[2] = {a, b};
                    Value cmp_result = (*again)(pair);
                    if (ctx.has_exception()) { sort_error = true; return 0; }
                    double cmp = cmp_result.to_number();
                    if (std::isnan(cmp)) return 0;
                    return cmp > 0 ? 1 : (cmp < 0 ? -1 : 0);
                }
                std::string str_a = sort_default_to_string(ctx, a);
                if (ctx.has_exception()) { sort_error = true; return 0; }
                std::string str_b = sort_default_to_string(ctx, b);
                if (ctx.has_exception()) { sort_error = true; return 0; }
                return str_a.compare(str_b);
            };
            {
                // (Indices are sorted, not the values: a Value moved into the sort's own buffer is out of the collector's sight.)
                std::vector<uint32_t> order(items.size());
                for (size_t i = 0; i < order.size(); i++) order[i] = static_cast<uint32_t>(i);
                safe_stable_sort(order, [&](uint32_t i, uint32_t j) { return compare(items[i], items[j]) < 0; });
                if (ctx.has_exception()) return Value();
                std::vector<Value> sorted_items;
                ValueVectorRoot sorted_items_root(&sorted_items);
                sorted_items.reserve(items.size());
                for (uint32_t i : order) sorted_items.push_back(items[i]);
                items.swap(sorted_items);
            }
            if (ctx.has_exception()) return Value();

            for (size_t j = 0; j < items.size(); j++) {
                if (!create_indexed_data_property(ctx, result.get(), static_cast<double>(j), items[j])) return Value();
            }

            return Value(result.release());
        }, 1);
    PropertyDescriptor toSorted_desc(Value(toSorted_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("toSorted", toSorted_desc);

    auto toSpliced_fn = ObjectFactory::create_native_function("toSpliced",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            double start_arg = args.empty() ? 0.0 : to_integer_or_infinity_throwing(ctx, args[0]);
            if (ctx.has_exception()) return Value();
            double actual_start = start_arg < 0 ? std::max(length + start_arg, 0.0) : std::min(start_arg, length);

            double item_count = args.size() > 2 ? static_cast<double>(args.size() - 2) : 0;
            double actual_delete_count;
            if (args.empty()) {
                actual_delete_count = 0;
            } else if (args.size() == 1) {
                actual_delete_count = length - actual_start;
            } else {
                double dc = to_integer_or_infinity_throwing(ctx, args[1]);
                if (ctx.has_exception()) return Value();
                actual_delete_count = std::min(std::max(dc, 0.0), length - actual_start);
            }

            double new_len = length + item_count - actual_delete_count;
            if (new_len > 9007199254740991.0) {
                ctx.throw_type_error("Array.prototype.toSpliced: resulting length would exceed 2**53 - 1");
                return Value();
            }
            if (new_len > 4294967295.0) { ctx.throw_range_error("Invalid array length"); return Value(); }

            auto result = ObjectFactory::create_array(static_cast<uint32_t>(new_len));
            Engine::fixup_new_array_realm(result.get(), home_ctx);
            Object* result_obj = result.get();

            const bool spliced_fast = dense_fast(this_obj) &&
                                      length == static_cast<double>(this_obj->element_count());
            if (spliced_fast) {
                const uint32_t st = static_cast<uint32_t>(actual_start);
                const uint32_t dc = static_cast<uint32_t>(actual_delete_count);
                const uint32_t ic = static_cast<uint32_t>(item_count);
                const uint32_t nl = static_cast<uint32_t>(new_len);
                result_obj->copy_elements_from(*this_obj, 0, 0, st);
                for (uint32_t k = 0; k < ic; k++) result_obj->set_element(st + k, args[k + 2]);
                result_obj->copy_elements_from(*this_obj, st + dc, st + ic, nl - st - ic);
                result_obj->set_length(nl);
                return Value(result.release());
            }
            double i = 0;
            double r = actual_start;
            for (; i < actual_start; i++) {
                Value v;
                if (spliced_fast) {
                    v = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                } else {
                    v = this_obj->get_property(Value(i).to_string());
                    if (ctx.has_exception()) return Value();
                }
                // Same as with(): the result is this call's own fresh array.
                result_obj->set_element(static_cast<uint32_t>(i), v);
            }
            for (size_t arg_i = 2; arg_i < args.size(); arg_i++) {
                result_obj->set_element(static_cast<uint32_t>(i), args[arg_i]);
                i++;
            }
            r += actual_delete_count;
            for (; i < new_len; i++, r++) {
                Value v;
                if (spliced_fast) {
                    v = this_obj->get_element_unchecked(static_cast<uint32_t>(r));
                } else {
                    v = this_obj->get_property(Value(r).to_string());
                    if (ctx.has_exception()) return Value();
                }
                result_obj->set_element(static_cast<uint32_t>(i), v);
            }
            result_obj->set_length(static_cast<uint32_t>(new_len));

            return Value(result.release());
        }, 2);
    PropertyDescriptor toSpliced_desc(Value(toSpliced_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("toSpliced", toSpliced_desc);

    auto array_concat_fn = ObjectFactory::create_native_function("concat",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array.prototype.concat called on null or undefined"); return Value(); }
            Object* this_array = array_to_object(ctx, receiver);

            // ES6: use @@species constructor for result
            Value result_val = array_species_create(ctx, this_array, 0, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }

            auto is_spreadable = [&ctx](Object* obj) -> bool {
                Value sv = obj->get_property(Symbol::IS_CONCAT_SPREADABLE);
                if (ctx.has_exception()) return false;
                if (!sv.is_undefined()) return sv.to_boolean();
                Object* target = obj;
                while (target && target->get_type() == Object::ObjectType::Proxy) {
                    Proxy* p = static_cast<Proxy*>(target);
                    if (p->is_revoked()) { ctx.throw_type_error("Cannot perform operation on a revoked proxy"); return false; }
                    target = p->get_proxy_target();
                }
                return target && target->is_array();
            };

            double n = 0;
            auto spread_into = [&](Object* obj) -> bool {
                double obj_length = array_like_length(ctx, obj);
                if (ctx.has_exception()) return false;
                if (n + obj_length > 9007199254740991.0) {
                    ctx.throw_type_error("Array.prototype.concat: resulting length would exceed 2**53 - 1");
                    return false;
                }
                bool src_fast = dense_fast(obj);
                // Re-asked per source: the destination has to still be the
                // ordinary dense array it started as, and everything written
                // so far has to be exactly its elements, or the block copy
                // would land somewhere the defines below would not.
                const bool dest_bulk =
                    result->get_type() == Object::ObjectType::Array &&
                    !result->has_index_descriptor() && result->is_extensible() &&
                    result->proto_chain_has_no_indices() &&
                    static_cast<double>(result->element_count()) == n;
                if (src_fast && dest_bulk &&
                    obj_length == static_cast<double>(obj->element_count())) {
                    result->copy_elements_from(*obj, 0, static_cast<uint32_t>(n),
                                               static_cast<uint32_t>(obj_length));
                    n += obj_length;
                    return true;
                }
                for (double i = 0; i < obj_length; i++) {
                    bool present;
                    Value elem;
                    if (src_fast && i < obj->element_count()) {
                        present = true;
                        elem = obj->get_element_unchecked(static_cast<uint32_t>(i));
                    } else {
                        std::string key = Value(i).to_string();
                        present = obj->has_property(key);
                        if (ctx.has_exception()) return false;
                        if (present) {
                            elem = obj->get_property(key);
                            if (ctx.has_exception()) return false;
                        }
                    }
                    if (present) {
                        if (!create_indexed_data_property(ctx, result, n, elem)) return false;
                    }
                    n++;
                }
                return true;
            };

            bool this_spreadable = is_spreadable(this_array);
            if (ctx.has_exception()) return Value();
            if (this_spreadable) {
                if (!spread_into(this_array)) return Value();
            } else {
                if (!create_data_property_or_throw(ctx, result, Value(n).to_string(), Value(this_array))) return Value();
                n++;
            }

            for (const auto& arg : args) {
                if (arg.is_object() || arg.is_function()) {
                    Object* arg_obj = arg.is_function()
                        ? static_cast<Object*>(arg.as_function())
                        : arg.as_object();
                    bool arg_spreadable = is_spreadable(arg_obj);
                    if (ctx.has_exception()) return Value();
                    if (arg_spreadable) {
                        if (!spread_into(arg_obj)) return Value();
                        continue;
                    }
                }
                if (!create_data_property_or_throw(ctx, result, Value(n).to_string(), arg)) return Value();
                n++;
            }

            bool ok = result->set_property("length", Value(n));
            if (ctx.has_exception()) return Value();
            if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
            return result_val;
        }, 1);
    PropertyDescriptor concat_desc(Value(array_concat_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("concat", concat_desc);

    auto every_fn = ObjectFactory::create_native_function("every",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(false);

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.every callback must be a function"); return Value();
            }

            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            VM::RepeatCall again(ctx, callback, thisArg);
            for (uint32_t i = 0; i < length; i++) {
                Value element;
                if (dense_fast(this_obj) && i < this_obj->element_count()) {
                    element = this_obj->get_element_unchecked(i);
                } else {
                    if (!this_obj->has_property(std::to_string(i))) continue;
                    element = this_obj->get_property(std::to_string(i));
                    if (ctx.has_exception()) return Value();
                }
                const Value callback_args[] = { element, Value(static_cast<double>(i)), Value(this_obj) };
                Value result = again(callback_args);
                if (ctx.has_exception()) return Value();
                if (!result.to_boolean()) return Value(false);
            }
            return Value(true);
        }, 1);
    every_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::Every));
    PropertyDescriptor every_desc(Value(every_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("every", every_desc);

    auto filter_fn = ObjectFactory::create_native_function("filter",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.filter callback must be a function");
                return Value();
            }
            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            // ES6: use @@species constructor for result
            Value result_val = array_species_create(ctx, this_obj, 0, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }

            double to = 0;
            VM::RepeatCall again(ctx, callback, thisArg);
            for (double k = 0; k < length; k++) {
                Value element;
                if (dense_fast(this_obj) && k < this_obj->element_count()) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(k));
                } else {
                    std::string key = Value(k).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (!present) continue;
                    element = this_obj->get_property(key);
                    if (ctx.has_exception()) return Value();
                }
                const Value callback_args[] = { element, Value(k), Value(this_obj) };
                Value test_result = again(callback_args);
                if (ctx.has_exception()) return Value();
                if (test_result.to_boolean()) {
                    if (!create_indexed_data_property(ctx, result, to, element)) return Value();
                    to++;
                }
            }
            bool ok = result->set_property("length", Value(to));
            if (ctx.has_exception()) return Value();
            if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
            return result_val;
        }, 1);
    filter_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::Filter));
    PropertyDescriptor filter_desc(Value(filter_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("filter", filter_desc);

    auto forEach_fn = ObjectFactory::create_native_function("forEach",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value();

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.forEach callback must be a function");
                return Value();
            }

            Function* callback = args[0].as_function();
            Value this_arg = args.size() > 1 ? args[1] : Value();

            VM::RepeatCall again(ctx, callback, this_arg);
            for (uint32_t i = 0; i < length; i++) {
                Value element;
                if (dense_fast(this_obj) && i < this_obj->element_count()) {
                    element = this_obj->get_element_unchecked(i);
                } else if (host_element(this_obj, i, element)) {
                } else {
                    if (!this_obj->has_property(std::to_string(i))) {
                        continue;
                    }
                    element = this_obj->get_element(i);
                }
                const Value callback_args[] = {element, Value(static_cast<double>(i)), Value(this_obj)};
                again(callback_args);
                if (ctx.has_exception()) return Value();
            }
            return Value();
        }, 1);
    forEach_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::ForEach));
    PropertyDescriptor forEach_desc(Value(forEach_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("forEach", forEach_desc);

    auto indexOf_fn = ObjectFactory::create_native_function("indexOf",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(-1.0);

            Value search_element = args.empty() ? Value() : args[0];

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            if (length == 0) return Value(-1.0);

            double start_index = 0;
            if (args.size() > 1) {
                double from_index = to_integer_or_infinity_throwing(ctx, args[1]);
                if (ctx.has_exception()) return Value();
                if (from_index >= length) return Value(-1.0);
                start_index = from_index < 0 ? std::max(length + from_index, 0.0) : from_index;
                if (start_index == 0) start_index = 0; // normalize -0 to +0
            }

            bool fast = dense_fast(this_obj);
            if (fast && search_element.is_finite_double()) {
                // A finite number among elements: only another finite double can equal it, and nothing here can run script.
                const double x = search_element.as_finite_double();
                for (double i = start_index; i < length; i++) {
                    const Value e = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                    if (e.is_finite_double() && e.as_finite_double() == x) return Value(i);
                }
                return Value(-1.0);
            }
            if (fast && search_element.is_string()) {
                const String* x = search_element.as_string();
                for (double i = start_index; i < length; i++) {
                    const Value e = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                    if (e.is_string() && e.as_string()->str() == x->str()) return Value(i);
                }
                return Value(-1.0);
            }
            for (double i = start_index; i < length; i++) {
                Value element;
                if (fast) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                } else if (i < 4294967295.0 && host_element(this_obj, static_cast<uint32_t>(i), element)) {
                } else {
                    std::string key = Value(i).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (!present) continue;
                    element = this_obj->get_property(key);
                    if (ctx.has_exception()) return Value();
                }
                if (element.strict_equals(search_element)) {
                    return Value(i);
                }
            }
            return Value(-1.0);
        }, 1);
    PropertyDescriptor array_indexOf_desc(Value(indexOf_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("indexOf", array_indexOf_desc);

    auto map_fn = ObjectFactory::create_native_function("map",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.map callback must be a function");
                return Value();
            }
            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            // ES6: use @@species constructor for result
            Value result_val = array_species_create(ctx, this_obj, length, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }
            // The result is filled front to back, one element per source element: room for all of them at once
            // instead of a regrowth on every append. Only for a source that is dense, so a huge sparse length
            // does not reserve what it will never fill.
            if (result->get_type() == Object::ObjectType::Array && dense_fast(this_obj) && length == this_obj->element_count() &&
                length <= (1u << 24) && result->element_count() == 0) {
                result->reserve_elements(static_cast<uint32_t>(length));
            }

            VM::RepeatCall again(ctx, callback, thisArg);
            for (double k = 0; k < length; k++) {
                // Re-asked every turn: the callback may have punched a hole,
                // shortened the array or given an index attributes.
                bool present;
                Value element;
                std::string key;
                if (dense_fast(this_obj) && k < this_obj->element_count()) {
                    present = true;
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(k));
                } else {
                    key = Value(k).to_string();
                    present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (present) {
                        element = this_obj->get_property(key);
                        if (ctx.has_exception()) return Value();
                    }
                }
                if (present) {
                    const Value callback_args[] = { element, Value(k), Value(this_obj) };
                    Value mapped = again(callback_args);
                    if (ctx.has_exception()) return Value();
                    if (!create_indexed_data_property(ctx, result, k, mapped)) return Value();
                }
            }
            return result_val;
        }, 1);
    map_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::Map));
    PropertyDescriptor map_desc(Value(map_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("map", map_desc);

    auto reduce_fn = ObjectFactory::create_native_function("reduce",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.reduce callback must be a function");
                return Value();
            }
            Function* callback = args[0].as_function();

            if (length == 0 && args.size() < 2) {
                ctx.throw_type_error("Reduce of empty array with no initial value");
                return Value();
            }

            double k = 0;
            Value accumulator;

            if (args.size() > 1) {
                accumulator = args[1];
            } else {
                bool found = false;
                for (; k < length; k++) {
                    std::string key = Value(k).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (present) {
                        accumulator = this_obj->get_property(key);
                        if (ctx.has_exception()) return Value();
                        k++;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    ctx.throw_type_error("Reduce of empty array with no initial value");
                    return Value();
                }
            }

            VM::RepeatCall again(ctx, callback, Value());
            for (; k < length; k++) {
                Value element;
                if (dense_fast(this_obj) && k < this_obj->element_count()) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(k));
                } else {
                    std::string key = Value(k).to_string();
                    bool present = this_obj->has_property(key);
                    if (ctx.has_exception()) return Value();
                    if (!present) continue;
                    element = this_obj->get_property(key);
                    if (ctx.has_exception()) return Value();
                }
                const Value callback_args[] = { accumulator, element, Value(k), Value(this_obj) };
                accumulator = again(callback_args);
                if (ctx.has_exception()) return Value();
            }

            return accumulator;
        }, 1);
    reduce_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::Reduce));
    PropertyDescriptor reduce_desc(Value(reduce_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("reduce", reduce_desc);

    auto some_fn = ObjectFactory::create_native_function("some",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(false);

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.some callback must be a function"); return Value();
            }

            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            VM::RepeatCall again(ctx, callback, thisArg);
            for (uint32_t i = 0; i < length; i++) {
                Value element;
                if (dense_fast(this_obj) && i < this_obj->element_count()) {
                    element = this_obj->get_element_unchecked(i);
                } else {
                    if (!this_obj->has_property(std::to_string(i))) {
                        continue;
                    }
                    element = this_obj->get_element(i);
                }
                const Value callback_args[] = { element, Value(static_cast<double>(i)), Value(this_obj) };
                Value result = again(callback_args);
                if (ctx.has_exception()) return Value();
                if (result.to_boolean()) {
                    return Value(true);
                }
            }

            return Value(false);
        }, 1);
    some_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::Some));
    PropertyDescriptor some_desc(Value(some_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("some", some_desc);

    auto findIndex_fn = ObjectFactory::create_native_function("findIndex",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(-1.0);

            double len_d = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            uint32_t length = static_cast<uint32_t>(len_d > 4294967295.0 ? 4294967295.0 : (len_d < 0 ? 0 : len_d));

            if (args.empty() || !args[0].is_function()) {
                ctx.throw_type_error("Array.prototype.findIndex callback must be a function"); return Value();
            }

            Function* callback = args[0].as_function();
            Value thisArg = args.size() > 1 ? args[1] : Value();

            VM::RepeatCall again(ctx, callback, thisArg);
            for (uint32_t i = 0; i < length; i++) {
                Value element = this_obj->get_element(i);
                const Value callback_args[] = { element, Value(static_cast<double>(i)), Value(this_obj) };
                Value result = again(callback_args);
                if (ctx.has_exception()) return Value();
                if (result.to_boolean()) {
                    return Value(static_cast<double>(i));
                }
            }

            return Value(-1.0);
        }, 1);
    findIndex_fn->set_intrinsic(kArrayMethodIntrinsic + static_cast<uint8_t>(InlineArrayMethod::FindIndex));
    PropertyDescriptor findIndex_desc(Value(findIndex_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("findIndex", findIndex_desc);

    auto join_fn = ObjectFactory::create_native_function("join",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(std::string(""));

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            std::string separator = ",";
            if (!args.empty() && !args[0].is_undefined()) {
                separator = sort_default_to_string(ctx, args[0]);
                if (ctx.has_exception()) return Value();
            }
            std::string result = "";

            for (double i = 0; i < length; i++) {
                if (i > 0) result += separator;
                // An element's toString can run, so the shape is re-asked.
                Value element;
                if (dense_fast(this_obj) && i < this_obj->element_count()) {
                    element = this_obj->get_element_unchecked(static_cast<uint32_t>(i));
                } else {
                    element = this_obj->get_property(Value(i).to_string());
                    if (ctx.has_exception()) return Value();
                }
                if (!element.is_undefined() && !element.is_null()) {
                    result += sort_default_to_string(ctx, element);
                    if (ctx.has_exception()) return Value();
                }
                if (result.size() > String::kMaxBytes) { ctx.throw_range_error("Invalid string length"); return Value(); }
            }
            return Value(result);
        }, 1);
    PropertyDescriptor join_desc(Value(join_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("join", join_desc);

    auto pop_fn = ObjectFactory::create_native_function("pop",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value();

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (length == 0) {
                bool ok = this_obj->set_property("length", Value(0.0));
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
                return Value();
            }

            double new_length = length - 1;

            // Popping a dense array is a read and a length store; the keyed
            // form builds the index string and does three keyed operations
            // with it, every call.
            if (dense_fast(this_obj) &&
                length == static_cast<double>(this_obj->element_count())) {
                Value last = this_obj->get_element_unchecked(static_cast<uint32_t>(new_length));
                if (!set_array_length_fast(ctx, this_obj, new_length)) {
                    if (!ctx.has_exception()) ctx.throw_type_error("Cannot set property 'length'");
                    return Value();
                }
                return last;
            }

            std::string idx = Value(new_length).to_string();
            Value element = this_obj->get_property(idx);
            if (ctx.has_exception()) return Value();

            bool deleted = this_obj->delete_property(idx);
            if (ctx.has_exception()) return Value();
            if (!deleted) { ctx.throw_type_error("Cannot delete property '" + idx + "'"); return Value(); }

            bool ok = this_obj->set_property("length", Value(new_length));
            if (ctx.has_exception()) return Value();
            if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }

            return element;
        }, 0);
    PropertyDescriptor pop_desc(Value(pop_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("pop", pop_desc);

    auto reverse_fn = ObjectFactory::create_native_function("reverse",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(this_obj);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            // Each side's HasProperty/Get must run before the other side's HasProperty --
            // a getter can mutate the object mid-loop (e.g. array.length = 0).
            // A present-vs-absent pair sets one side and deletes the other.
            double middle = std::floor(length / 2.0);
            if (dense_fast(this_obj) && length == static_cast<double>(this_obj->element_count())) {
                // Both sides are present and owned, so the pair is a plain swap
                // with none of the present-vs-absent bookkeeping below.
                for (double lower = 0; lower != middle; lower++) {
                    uint32_t lo = static_cast<uint32_t>(lower);
                    uint32_t hi = static_cast<uint32_t>(length - lower - 1);
                    Value tmp = this_obj->get_element_unchecked(lo);
                    this_obj->set_element(lo, this_obj->get_element_unchecked(hi));
                    this_obj->set_element(hi, tmp);
                    if (ctx.has_exception()) return Value();
                }
                return Value(this_obj);
            }
            for (double lower = 0; lower != middle; lower++) {
                double upper = length - lower - 1;
                std::string lower_key = Value(lower).to_string();
                std::string upper_key = Value(upper).to_string();

                bool lower_exists = this_obj->has_property(lower_key);
                if (ctx.has_exception()) return Value();
                Value lower_value;
                if (lower_exists) {
                    lower_value = this_obj->get_property(lower_key);
                    if (ctx.has_exception()) return Value();
                }
                bool upper_exists = this_obj->has_property(upper_key);
                if (ctx.has_exception()) return Value();
                Value upper_value;
                if (upper_exists) {
                    upper_value = this_obj->get_property(upper_key);
                    if (ctx.has_exception()) return Value();
                }

                if (lower_exists && upper_exists) {
                    bool ok = this_obj->set_property(lower_key, upper_value);
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot set property '" + lower_key + "'"); return Value(); }
                    ok = this_obj->set_property(upper_key, lower_value);
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot set property '" + upper_key + "'"); return Value(); }
                } else if (upper_exists) {
                    bool ok = this_obj->set_property(lower_key, upper_value);
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot set property '" + lower_key + "'"); return Value(); }
                    bool deleted = this_obj->delete_property(upper_key);
                    if (ctx.has_exception()) return Value();
                    if (!deleted) { ctx.throw_type_error("Cannot delete property '" + upper_key + "'"); return Value(); }
                } else if (lower_exists) {
                    bool deleted = this_obj->delete_property(lower_key);
                    if (ctx.has_exception()) return Value();
                    if (!deleted) { ctx.throw_type_error("Cannot delete property '" + lower_key + "'"); return Value(); }
                    bool ok = this_obj->set_property(upper_key, lower_value);
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot set property '" + upper_key + "'"); return Value(); }
                }
            }
            return Value(this_obj);
        }, 0);
    PropertyDescriptor reverse_desc(Value(reverse_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("reverse", reverse_desc);

    auto shift_fn = ObjectFactory::create_native_function("shift",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value();

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            if (length == 0) {
                bool ok = this_obj->set_property("length", Value(0.0));
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
                return Value();
            }

            // A dense array moves its elements. The keyed walk below builds two
            // index strings per element and does three keyed lookups with them,
            // which on an array of any size is the whole cost of the method --
            // the actual data movement is nothing next to it.
            if (dense_fast(this_obj) &&
                length == static_cast<double>(this_obj->element_count())) {
                Value first = this_obj->get_element_unchecked(0);
                const uint32_t n = static_cast<uint32_t>(length);
                this_obj->move_elements(0, 1, n - 1);
                bool ok = this_obj->set_property("length", Value(length - 1));
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
                return first;
            }

            Value first = this_obj->get_property("0");
            if (ctx.has_exception()) return Value();

            for (double i = 1; i < length; i++) {
                std::string from_key = Value(i).to_string();
                std::string to_key = Value(i - 1).to_string();
                if (this_obj->has_property(from_key)) {
                    Value v = this_obj->get_property(from_key);
                    if (ctx.has_exception()) return Value();
                    bool ok = this_obj->set_property(to_key, v);
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot set property '" + to_key + "'"); return Value(); }
                } else {
                    bool deleted = this_obj->delete_property(to_key);
                    if (ctx.has_exception()) return Value();
                    if (!deleted) { ctx.throw_type_error("Cannot delete property '" + to_key + "'"); return Value(); }
                }
            }

            std::string last_key = Value(length - 1).to_string();
            bool deleted = this_obj->delete_property(last_key);
            if (ctx.has_exception()) return Value();
            if (!deleted) { ctx.throw_type_error("Cannot delete property '" + last_key + "'"); return Value(); }

            bool ok = this_obj->set_property("length", Value(length - 1));
            if (ctx.has_exception()) return Value();
            if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }

            return first;
        }, 0);
    PropertyDescriptor shift_desc(Value(shift_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("shift", shift_desc);

    auto slice_fn = ObjectFactory::create_native_function("slice",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                auto empty = ObjectFactory::create_array();
                Engine::fixup_new_array_realm(empty.get(), home_ctx);
                return Value(empty.release());
            }

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            double start = 0;
            if (!args.empty()) {
                start = to_integer_or_infinity_throwing(ctx, args[0]);
                if (ctx.has_exception()) return Value();
            }
            start = start < 0 ? std::max(length + start, 0.0) : std::min(start, length);

            double end = length;
            if (args.size() >= 2 && !args[1].is_undefined()) {
                end = to_integer_or_infinity_throwing(ctx, args[1]);
                if (ctx.has_exception()) return Value();
            }
            end = end < 0 ? std::max(length + end, 0.0) : std::min(end, length);

            double count = end > start ? end - start : 0;
            // ES6: use @@species constructor for result
            Value result_val = array_species_create(ctx, this_obj, count, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }

            double n = 0;
            bool slice_fast = dense_fast(this_obj);
            // `slice.call(arguments)`: an arguments object with nothing mapped onto an index holds them as plain elements.
            const bool plain_arguments = this_obj->get_type() == Object::ObjectType::Arguments && !this_obj->has_index_descriptor();
            if (slice_fast && length == static_cast<double>(this_obj->element_count()) &&
                fresh_dense_target(result)) {
                const uint32_t cnt = static_cast<uint32_t>(count);
                result->copy_elements_from(*this_obj, static_cast<uint32_t>(start), 0, cnt);
                result->set_length(cnt);
                return result_val;
            }
            for (double k = start; k < end; k++) {
                bool present;
                Value elem;
                if ((slice_fast || (plain_arguments && !this_obj->element_is_hole(static_cast<uint32_t>(k)))) && k < this_obj->element_count()) {
                    present = true;
                    elem = this_obj->get_element_unchecked(static_cast<uint32_t>(k));
                } else if (k < 4294967295.0 && host_element(this_obj, static_cast<uint32_t>(k), elem)) {
                    present = true;
                } else {
                    std::string pk = Value(k).to_string();
                    present = this_obj->has_property(pk);
                    if (ctx.has_exception()) return Value();
                    if (present) {
                        elem = this_obj->get_property(pk);
                        if (ctx.has_exception()) return Value();
                    }
                }
                if (present) {
                    if (!create_indexed_data_property(ctx, result, n, elem)) return Value();
                }
                n++;
            }
            bool ok = result->set_property("length", Value(n));
            if (ctx.has_exception()) return Value();
            if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
            return result_val;
        }, 2);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    slice_fn->mark_native_context_safe();
    PropertyDescriptor slice_desc(Value(slice_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("slice", slice_desc);

    auto sort_fn = ObjectFactory::create_native_function("sort",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(this_obj);

            Function* compareFn = nullptr;
            if (!args.empty() && !args[0].is_undefined()) {
                if (!args[0].is_function()) {
                    ctx.throw_type_error("Array.prototype.sort: compareFn must be a function or undefined");
                    return Value();
                }
                compareFn = args[0].as_function();
            }

            uint32_t length = this_obj->get_length();
            if (ctx.has_exception()) return Value();
            if (length <= 1) return Value(this_obj);

            std::optional<VM::RepeatCall> again;
            if (compareFn) again.emplace(ctx, compareFn, Value());
            auto compare = [&](const Value& a, const Value& b) -> int {
                if (a.is_undefined() && b.is_undefined()) return 0;
                if (a.is_undefined()) return 1;
                if (b.is_undefined()) return -1;

                if (compareFn) {
                    // On this frame rather than a fresh vector per comparison:
                    // sorting a few hundred elements asks this a few thousand
                    // times, and both values are rooted where they already sit
                    // (see call_register_args).
                    const Value compare_args[2] = { a, b };
                    Value result = (*again)(
                        std::span<const Value>(compare_args, 2));
                    if (ctx.has_exception()) return 0;
                    double cmp = result.to_number();
                    if (std::isnan(cmp)) return 0;
                    return cmp > 0 ? 1 : (cmp < 0 ? -1 : 0);
                } else {
                    std::string str_a = sort_default_to_string(ctx, a);
                    if (ctx.has_exception()) return 0;
                    std::string str_b = sort_default_to_string(ctx, b);
                    if (ctx.has_exception()) return 0;
                    return str_a.compare(str_b);
                }
            };

            // Spec: read each present index once (holes get no [[Get]] at all), sort the
            // snapshot in memory, then [[Set]] the sorted items back and [[Delete]] the rest.
            std::vector<Value> items;
            ValueVectorRoot items_root(&items);
            items.reserve(length);
            bool sort_fast = dense_fast(this_obj);
            for (uint32_t i = 0; i < length; i++) {
                if (sort_fast && i < this_obj->element_count()) {
                    items.push_back(this_obj->get_element_unchecked(i));
                } else if (this_obj->has_property(std::to_string(i))) {
                    items.push_back(this_obj->get_property(std::to_string(i)));
                    if (ctx.has_exception()) return Value();
                }
            }

            // Sorting `items` directly would hand libstdc++'s merge step a
            // scratch buffer of its own, outside ValueVectorRoot's reach --
            // a GC while the comparator runs (it's arbitrary JS) can then
            // collect a Value that exists only in that invisible buffer.
            // Sorting plain indices instead means the only thing ever in
            // that scratch buffer is a uint32_t, so the actual Values never
            // leave `items`, where they stay rooted throughout.
            std::vector<uint32_t> order(items.size());
            for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
            // Without a comparator every comparison converts both sides to strings. When no element can run script doing
            // so (all primitives), each is converted once and the keys are what is compared.
            std::vector<std::string> keys;
            bool keyed = false;
            if (!compareFn) {
                keyed = true;
                for (const Value& v : items) {
                    if (!(v.is_string() || v.is_number() || v.is_boolean() || v.is_null() || v.is_undefined())) { keyed = false; break; }
                }
                if (keyed) {
                    keys.resize(items.size());
                    for (size_t i = 0; i < items.size(); i++)
                        if (!items[i].is_undefined()) keys[i] = sort_default_to_string(ctx, items[i]);
                }
            }
            safe_stable_sort(order, [&](uint32_t i, uint32_t j) {
                if (keyed) {
                    const bool ui = items[i].is_undefined(), uj = items[j].is_undefined();
                    if (ui || uj) return !ui && uj;
                    return keys[i].compare(keys[j]) < 0;
                }
                return compare(items[i], items[j]) < 0;
            });
            if (ctx.has_exception()) return Value();
            std::vector<Value> sorted_items;
            ValueVectorRoot sorted_items_root(&sorted_items);
            sorted_items.reserve(items.size());
            for (uint32_t i : order) sorted_items.push_back(items[i]);
            items.swap(sorted_items);

            uint32_t item_count = static_cast<uint32_t>(items.size());
            // The comparator has run by now, so the shape is asked again.
            bool writeback_fast = dense_fast(this_obj);
            for (uint32_t j = 0; j < item_count; j++) {
                if (writeback_fast && j < this_obj->element_count()) {
                    this_obj->set_element(j, items[j]);
                    continue;
                }
                this_obj->set_property(std::to_string(j), items[j]);
                if (ctx.has_exception()) return Value();
            }
            for (uint32_t j = item_count; j < length; j++) {
                this_obj->delete_property(std::to_string(j));
                if (ctx.has_exception()) return Value();
            }

            return Value(this_obj);
        }, 1);
    PropertyDescriptor sort_desc(Value(sort_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("sort", sort_desc);

    auto splice_fn = ObjectFactory::create_native_function("splice",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) {
                auto empty = ObjectFactory::create_array();
                Engine::fixup_new_array_realm(empty.get(), home_ctx);
                return Value(empty.release());
            }

            // A dense plain array, given numbers (nothing in the steps below can run a script then): what they do comes to a plain array of the
            // deleted elements and the one move of the tail, without a property read, a keyed write or a length set by name.
            if ((args.empty() || args[0].is_number()) && (args.size() < 2 || args[1].is_number()) && this_obj->has_only_dense_elements() &&
                this_obj->has_plain_array_length() && species_is_plain_array(this_obj, home_ctx)) {
                const double n = static_cast<double>(this_obj->element_count());
                double st = args.empty() ? 0 : to_integer_or_infinity_throwing(ctx, args[0]);
                st = st < 0 ? std::max(n + st, 0.0) : std::min(st, n);
                const double dc = args.empty() ? 0 : args.size() == 1 ? n - st
                                : std::min(std::max(to_integer_or_infinity_throwing(ctx, args[1]), 0.0), n - st);
                const uint32_t ic = args.size() > 2 ? static_cast<uint32_t>(args.size() - 2) : 0;
                constexpr uint32_t kMaxDeleted = 32;
                if (!ctx.has_exception() && dc <= kMaxDeleted && n + ic - dc <= 4294967295.0 &&
                    (ic <= dc || (this_obj->is_extensible() && this_obj->proto_chain_has_no_indices()))) {
                    const uint32_t s = static_cast<uint32_t>(st), d = static_cast<uint32_t>(dc);
                    auto removed = ObjectFactory::create_array_with_room(d);
                    // (The allocation is behind: nothing between the reads and the fill can move or collect.)
                    if (d) {
                        Value taken[kMaxDeleted];
                        for (uint32_t k = 0; k < d; k++) taken[k] = this_obj->get_element_unchecked(s + k);
                        removed->reserve_elements(d);      // (fill_new_array sets the length, and the new array stays marked dense)
                        removed->fill_new_array(taken, d);
                    }
                    Engine::fixup_new_array_realm(removed.get(), home_ctx);
                    Object* result = removed.release();
                    if (this_obj->splice_dense(s, d, ic ? args.data() + 2 : nullptr, ic)) return Value(result);
                    // (Not reached: the array was checked to be what splice_dense takes. The general steps below would still be right.)
                }
                if (ctx.has_exception()) return Value();
            }

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();

            double start = 0;
            if (!args.empty()) {
                start = to_integer_or_infinity_throwing(ctx, args[0]);
                if (ctx.has_exception()) return Value();
            }
            start = start < 0 ? std::max(length + start, 0.0) : std::min(start, length);

            double item_count = args.size() > 2 ? static_cast<double>(args.size() - 2) : 0;
            double delete_count;
            if (args.empty()) {
                delete_count = 0;
            } else if (args.size() == 1) {
                delete_count = length - start;
            } else {
                double dc = to_integer_or_infinity_throwing(ctx, args[1]);
                if (ctx.has_exception()) return Value();
                delete_count = std::min(std::max(dc, 0.0), length - start);
            }

            if (length + item_count - delete_count > 9007199254740991.0) {
                ctx.throw_type_error("Array.prototype.splice: resulting length would exceed 2**53 - 1");
                return Value();
            }

            Value result_val = array_species_create(ctx, this_obj, delete_count, home_ctx);
            if (ctx.has_exception()) return Value();
            Object* result = result_val.is_object() ? result_val.as_object()
                           : result_val.is_function() ? static_cast<Object*>(result_val.as_function())
                           : nullptr;
            if (!result) { ctx.throw_type_error("Species constructor did not return an object"); return Value(); }

            bool splice_fast = dense_fast(this_obj);
            for (double k = 0; k < delete_count; k++) {
                if (splice_fast && (start + k) < static_cast<double>(this_obj->element_count())) {
                    Value v = this_obj->get_element_unchecked(static_cast<uint32_t>(start + k));
                    if (!create_indexed_data_property(ctx, result, k, v)) return Value();
                    continue;
                }
                std::string from_key = Value(start + k).to_string();
                bool present = this_obj->has_property(from_key);
                if (ctx.has_exception()) return Value();
                if (present) {
                    Value v = this_obj->get_property(from_key);
                    if (ctx.has_exception()) return Value();
                    if (!create_data_property_or_throw(ctx, result, Value(k).to_string(), v)) return Value();
                }
            }
            bool len_ok = result->set_property("length", Value(delete_count));
            if (ctx.has_exception()) return Value();
            if (!len_ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }

            std::vector<Value> items_to_insert(args.begin() + (args.size() > 2 ? 2 : args.size()), args.end());

            // The tail move is the same one shift and unshift make, in whichever
            // direction the splice needs. The keyed walk below builds two index
            // strings per element moved, which is the whole cost of a splice on
            // an array of any size. Growing needs push's extra terms because it
            // writes past the end; shrinking only needs the store to be dense.
            const bool splice_grows = item_count > delete_count;
            // (A length made read-only is left to the keyed steps: they delete what falls off the end before the length write refuses.)
            if (dense_fast(this_obj) && this_obj->has_plain_array_length() &&
                length == static_cast<double>(this_obj->element_count()) &&
                length + item_count - delete_count <= 4294967295.0 &&
                (!splice_grows ||
                 (this_obj->is_extensible() && this_obj->proto_chain_has_no_indices()))) {
                const uint32_t st = static_cast<uint32_t>(start);
                const uint32_t dc = static_cast<uint32_t>(delete_count);
                const uint32_t ic = static_cast<uint32_t>(item_count);
                const uint32_t n = static_cast<uint32_t>(length);
                const uint32_t tail = n - st - dc;
                if (splice_grows) {
                    for (uint32_t k = 0; k < ic - dc; k++) {
                        this_obj->set_element(n + k, Value());
                        if (ctx.has_exception()) return Value();
                    }
                }
                if (ic != dc) this_obj->move_elements(st + ic, st + dc, tail);
                for (uint32_t k = 0; k < ic; k++) {
                    this_obj->set_element(st + k, items_to_insert[k]);
                    if (ctx.has_exception()) return Value();
                }
                bool ok = this_obj->set_property("length", Value(length - delete_count + item_count));
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
                return result_val;
            }

            if (item_count < delete_count) {
                for (double k = start; k < length - delete_count; k++) {
                    std::string from_key = Value(k + delete_count).to_string();
                    std::string to_key = Value(k + item_count).to_string();
                    bool present = this_obj->has_property(from_key);
                    if (ctx.has_exception()) return Value();
                    if (present) {
                        Value v = this_obj->get_property(from_key);
                        if (ctx.has_exception()) return Value();
                        bool ok = this_obj->set_property(to_key, v);
                        if (ctx.has_exception()) return Value();
                        if (!ok) { ctx.throw_type_error("Cannot set property '" + to_key + "'"); return Value(); }
                    } else {
                        bool ok = this_obj->delete_property(to_key);
                        if (ctx.has_exception()) return Value();
                        if (!ok) { ctx.throw_type_error("Cannot delete property '" + to_key + "'"); return Value(); }
                    }
                }
                for (double k = length; k > length - delete_count + item_count; k--) {
                    bool ok = this_obj->delete_property(Value(k - 1).to_string());
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot delete property"); return Value(); }
                }
            } else if (item_count > delete_count) {
                for (double k = length - delete_count; k > start; k--) {
                    std::string from_key = Value(k + delete_count - 1).to_string();
                    std::string to_key = Value(k + item_count - 1).to_string();
                    bool present = this_obj->has_property(from_key);
                    if (ctx.has_exception()) return Value();
                    if (present) {
                        Value v = this_obj->get_property(from_key);
                        if (ctx.has_exception()) return Value();
                        bool ok = this_obj->set_property(to_key, v);
                        if (ctx.has_exception()) return Value();
                        if (!ok) { ctx.throw_type_error("Cannot set property '" + to_key + "'"); return Value(); }
                    } else {
                        bool ok = this_obj->delete_property(to_key);
                        if (ctx.has_exception()) return Value();
                        if (!ok) { ctx.throw_type_error("Cannot delete property '" + to_key + "'"); return Value(); }
                    }
                }
            }

            for (size_t i = 0; i < items_to_insert.size(); i++) {
                bool ok = this_obj->set_property(Value(start + static_cast<double>(i)).to_string(), items_to_insert[i]);
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot set property"); return Value(); }
            }

            bool final_ok = this_obj->set_property("length", Value(length - delete_count + item_count));
            if (ctx.has_exception()) return Value();
            if (!final_ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }

            return result_val;
        }, 2);
    PropertyDescriptor splice_desc(Value(splice_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("splice", splice_desc);

    auto unshift_fn = ObjectFactory::create_native_function("unshift",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value(0.0);

            double length = array_like_length(ctx, this_obj);
            if (ctx.has_exception()) return Value();
            double argCount = static_cast<double>(args.size());

            if (argCount > 0) {
                if (length + argCount > 9007199254740991.0) {
                    ctx.throw_type_error("Array.prototype.unshift: length would exceed 2**53 - 1");
                    return Value();
                }

                // Same move as shift, in the other direction, and the same
                // reason for taking it: the keyed walk below builds two index
                // strings per element. The gate is push's -- unshift both
                // reads every index and writes past the end, so the prototype
                // chain has to be clear and the receiver extensible -- plus
                // the hole-freeness the move itself needs.
                const uint32_t n = static_cast<uint32_t>(length);
                const uint32_t added = static_cast<uint32_t>(argCount);
                if (dense_fast(this_obj) && length == static_cast<double>(this_obj->element_count()) &&
                    this_obj->is_extensible() && this_obj->proto_chain_has_no_indices() &&
                    length + argCount <= 4294967295.0) {
                    // Grow first: the move needs both ranges inside the store,
                    // and appending keeps it dense.
                    for (uint32_t k = 0; k < added; k++) {
                        this_obj->set_element(n + k, Value());
                        if (ctx.has_exception()) return Value();
                    }
                    this_obj->move_elements(added, 0, n);
                    for (uint32_t k = 0; k < added; k++) {
                        this_obj->set_element(k, args[k]);
                        if (ctx.has_exception()) return Value();
                    }
                    bool len_ok = this_obj->set_property("length", Value(length + argCount));
                    if (ctx.has_exception()) return Value();
                    if (!len_ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
                    return Value(length + argCount);
                }

                for (double i = length - 1; i >= 0; i--) {
                    std::string from_key = Value(i).to_string();
                    std::string to_key = Value(i + argCount).to_string();
                    if (this_obj->has_property(from_key)) {
                        Value v = this_obj->get_property(from_key);
                        if (ctx.has_exception()) return Value();
                        bool ok = this_obj->set_property(to_key, v);
                        if (ctx.has_exception()) return Value();
                        if (!ok) { ctx.throw_type_error("Cannot set property '" + to_key + "'"); return Value(); }
                    } else {
                        bool deleted = this_obj->delete_property(to_key);
                        if (ctx.has_exception()) return Value();
                        if (!deleted) { ctx.throw_type_error("Cannot delete property '" + to_key + "'"); return Value(); }
                    }
                }

                for (size_t i = 0; i < args.size(); i++) {
                    bool ok = this_obj->set_property(Value(static_cast<double>(i)).to_string(), args[i]);
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot add property, object is not extensible"); return Value(); }
                }
            }

            double new_length = length + argCount;
            bool ok = this_obj->set_property("length", Value(new_length));
            if (ctx.has_exception()) return Value();
            if (!ok) { ctx.throw_type_error("Cannot set property 'length'"); return Value(); }
            return Value(new_length);
        }, 1);
    PropertyDescriptor unshift_desc(Value(unshift_fn.release()),
        PropertyAttributes::BuiltinFunction);
    array_prototype->set_property_descriptor("unshift", unshift_desc);

    Object* array_proto_ptr = array_prototype.get();

    PropertyDescriptor array_constructor_desc(Value(array_constructor.get()),
        PropertyAttributes::BuiltinFunction);
    array_proto_ptr->set_property_descriptor("constructor", array_constructor_desc);

    auto array_iterator_fn = ObjectFactory::create_native_function("[Symbol.iterator]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            if (receiver.is_nullish()) { ctx.throw_type_error("Array method called on null or undefined"); return Value(); }
            Object* this_obj = array_to_object(ctx, receiver);
            if (!this_obj) return Value();
            auto iterator = ObjectFactory::create_object();
            struct ArrIterState { Object* arr; uint32_t index = 0; };
            auto state = std::make_shared<ArrIterState>(ArrIterState{this_obj, 0});
            auto next_fn = ObjectFactory::create_native_function("next",
                [state](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                    (void)ctx; (void)args;
                    uint32_t length = state->arr->get_length();
                    auto result = ObjectFactory::create_object();
                    if (state->index >= length) {
                        result->set_property("done", Value(true));
                        result->set_property("value", Value());
                    } else {
                        result->set_property("done", Value(false));
                        result->set_property("value", state->arr->get_element(state->index));
                        state->index++;
                    }
                    return Value(result.release());
                }, 0);
            iterator->set_property("next", Value(next_fn.release()));
            if (Iterator::s_array_iterator_prototype_()) {
                iterator->initialize_prototype(Iterator::s_array_iterator_prototype_());
            }
            return Value(iterator.release());
        }, 0);
    array_proto_ptr->set_property(Symbol::ITERATOR, Value(array_iterator_fn.release()), PropertyAttributes::BuiltinFunction);

    Symbol* unscopables_symbol = Symbol::get_well_known(Symbol::UNSCOPABLES);
    if (unscopables_symbol) {
        auto unscopables_obj = ObjectFactory::create_object();
        unscopables_obj->initialize_prototype(nullptr);
        unscopables_obj->set_property("at", Value(true));
        unscopables_obj->set_property("copyWithin", Value(true));
        unscopables_obj->set_property("entries", Value(true));
        unscopables_obj->set_property("fill", Value(true));
        unscopables_obj->set_property("find", Value(true));
        unscopables_obj->set_property("findIndex", Value(true));
        unscopables_obj->set_property("findLast", Value(true));
        unscopables_obj->set_property("findLastIndex", Value(true));
        unscopables_obj->set_property("flat", Value(true));
        unscopables_obj->set_property("flatMap", Value(true));
        unscopables_obj->set_property("includes", Value(true));
        unscopables_obj->set_property("keys", Value(true));
        unscopables_obj->set_property("toReversed", Value(true));
        unscopables_obj->set_property("toSorted", Value(true));
        unscopables_obj->set_property("toSpliced", Value(true));
        unscopables_obj->set_property("values", Value(true));
        PropertyDescriptor unscopables_desc(Value(unscopables_obj.release()), PropertyAttributes::Configurable);
        array_proto_ptr->set_property_descriptor(unscopables_symbol->to_property_key(), unscopables_desc);
    }

    array_constructor->set_property("prototype", Value(array_prototype.release()), PropertyAttributes::None);

    auto array_species_getter = ObjectFactory::create_native_function("get [Symbol.species]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            return Value(receiver.as_object_or_null());
        }, 0);

    PropertyDescriptor array_species_desc;
    array_species_desc.set_getter(array_species_getter.get());
    array_species_desc.set_enumerable(false);
    array_species_desc.set_configurable(true);

    Value array_species_symbol = ctx.get_global_object()->get_property("Symbol");
    if (array_species_symbol.is_object()) {
        Object* symbol_constructor = array_species_symbol.as_object();
        Value species_key = symbol_constructor->get_property("species");
        if (species_key.is_symbol()) {
            array_constructor->set_property_descriptor(species_key.as_symbol()->to_property_key(), array_species_desc);
        }
    }

    array_species_getter.release();

    ObjectFactory::set_array_prototype(array_proto_ptr);

    if (function_prototype) array_constructor->initialize_prototype(function_prototype);
    all_array_intrinsics().insert(array_constructor.get());
    Object::watch_array_species(array_constructor.get());
    ctx.register_built_in_object("Array", array_constructor.release());
}

} // namespace Quanta
