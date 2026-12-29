/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "quanta/core/engine/builtins/ObjectBuiltin.h"
#include <span>
#include "quanta/core/runtime/BigInt.h"
#include "quanta/core/runtime/ShapeCaches.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/parser/Parser.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/TypedArray.h"
#include "quanta/core/runtime/DOMObject.h"
#include <cmath>
#include <sstream>
#include <algorithm>

#include "quanta/parser/AST.h"

namespace Quanta {

namespace {
// Object.keys' strings for the shapes it was last asked about (see its use).
struct KeysCache {
    static constexpr size_t kSlots = 64;
    Shape* shapes[kSlots] = {};
    std::vector<Value> arrays{kSlots};
    KeysCache() { Collector::push_value_vector(&arrays); }
    ~KeysCache() { Collector::pop_value_vector(&arrays); }
};
KeysCache& object_keys_cache() {
    static thread_local KeysCache cache;
    static thread_local const bool registered = ShapeCaches::on_forget([] {
        for (size_t i = 0; i < KeysCache::kSlots; i++) { cache.shapes[i] = nullptr; cache.arrays[i] = Value(); }
    });
    (void)registered;
    return cache;
}
}  // namespace

static Value from_prop_key(const std::string& key) {
    if (Symbol::is_symbol_key(key)) {
        if (Symbol* sym = Symbol::find_by_property_key(key)) return Value(sym);
    }
    return Value(key);
}

// GetV(receiver, key): finds the property on lookup_obj's chain but calls any getter with the original receiver.
static Value get_v(Context& ctx, Object* lookup_obj, const Value& receiver, const std::string& key) {
    Object* cur = lookup_obj;
    while (cur) {
        if (cur->has_own_property(key)) {
            PropertyDescriptor d = cur->get_property_descriptor(key);
            if (d.is_accessor_descriptor()) {
                Function* getter_fn = d.has_getter() && d.get_getter()
                    ? as_function(d.get_getter()) : nullptr;
                return getter_fn ? getter_fn->call(ctx, {}, receiver) : Value();
            }
            return d.get_value();
        }
        cur = cur->get_prototype();
    }
    return Value();
}

// OrdinarySetPrototypeOf: same-value short-circuit, then extensibility check, then cycle check.
static bool ordinary_set_prototype_of(Object* obj, Object* new_proto) {
    bool exotic_result = false;
    if (DOMObject::exotic_set_prototype_of(obj, new_proto, exotic_result)) return exotic_result;
    if (new_proto == obj->get_prototype()) return true;
    if (obj->has_internal_slot("__immutableProto__")) return false;
    if (!obj->is_extensible()) return false;
    Object* p = new_proto;
    while (p) {
        if (p == obj) return false;
        if (p->get_type() == Object::ObjectType::Proxy) break;
        p = p->get_prototype();
    }
    obj->set_prototype(new_proto);
    return true;
}


// ToPropertyDescriptor's six reads of an ordinary object whose six fields, where it has them, are plain data properties of its own, when no object on its prototype chain
// has any of the six names (worked out once per first prototype, good while no prototype and no descriptor has changed): each field read from the
// object's own slot, `has` set where there is one. False: the general reads are needed (a getter, a proxy, a name on the chain could be met).
static bool read_descriptor_fields_fast(Object* desc, Value out[6], bool has[6]) {
    static const std::string kNames[6] = {"get", "set", "value", "writable", "enumerable", "configurable"};
    if (desc->get_type() != Object::ObjectType::Ordinary || desc->has_any_descriptor_override()) return false;
    Shape* shape = desc->get_shape();
    if (!shape) return false;
    Object* proto = desc->get_prototype_raw();
    struct ChainCache { Object* proto = nullptr; uint64_t pe = 0, de = 0; bool ok = false; bool set = false; };
    static thread_local ChainCache c;
    const uint64_t pe = Object::proto_epoch(), de = Object::descriptor_epoch();
    if (!c.set || c.proto != proto || c.pe != pe || c.de != de) {
        bool ok = true;
        for (Object* p = proto; p && ok; p = p->get_prototype_raw()) {
            if (p->get_type() != Object::ObjectType::Ordinary) { ok = false; break; }
            for (const std::string& n : kNames) if (p->has_own_property(n)) { ok = false; break; }
        }
        c = {proto, pe, de, ok, true};
    }
    if (!c.ok) return false;
    for (int i = 0; i < 6; i++) {
        const int32_t slot = shape->find_slot(kNames[i]);
        if (slot < 0) continue;
        if (shape->is_accessor_slot(kNames[i])) return false;      // (an accessor of its own: read through its getter)
        const Value* v = desc->get_shape_slot_unchecked(static_cast<uint32_t>(slot));
        if (!v) return false;
        out[i] = *v;
        has[i] = true;
    }
    return true;
}

Value object_prototype_to_string(Context& ctx, const Value& this_val) {
    if (this_val.is_undefined()) {
        return Value(std::string("[object Undefined]"));
    }
    if (this_val.is_null()) {
        return Value(std::string("[object Null]"));
    }

    std::string builtinTag;
    Object* tag_obj = nullptr;  // object to check Symbol.toStringTag on

    auto get_proto_from_global = [&ctx](const std::string& name) -> Object* {
        Value ctor = ctx.get_binding(name);
        if (ctor.is_function()) {
            Value proto = ctor.as_function()->get_property("prototype");
            if (proto.is_object()) return proto.as_object();
        }
        return nullptr;
    };

    if (this_val.is_string()) {
        builtinTag = "String";
        tag_obj = get_proto_from_global("String");
    } else if (this_val.is_number()) {
        builtinTag = "Number";
        tag_obj = get_proto_from_global("Number");
    } else if (this_val.is_boolean()) {
        builtinTag = "Boolean";
        tag_obj = get_proto_from_global("Boolean");
    } else if (this_val.is_symbol()) {
        // No dedicated internal-slot tag (spec step 14 default).
        // "[object Symbol/BigInt]" comes from the deletable @@toStringTag property below.
        builtinTag = "Object";
        tag_obj = get_proto_from_global("Symbol");
    } else if (this_val.is_bigint()) {
        builtinTag = "Object";
        tag_obj = get_proto_from_global("BigInt");
    } else if (this_val.is_object() || this_val.is_function()) {
        Object* this_obj = this_val.is_function()
            ? static_cast<Object*>(this_val.as_function())
            : this_val.as_object();
        tag_obj = this_obj;

        Object::ObjectType obj_type = this_obj->get_type();

        // Resolve IsArray/IsCallable through Proxy chains now.
        // The @@toStringTag Get below may revoke a proxy along the chain mid-lookup.
        bool is_arr = this_obj->is_array();
        bool is_callable = this_obj->is_function();
        if (obj_type == Object::ObjectType::Proxy) {
            Object* target = this_obj;
            while (target && target->get_type() == Object::ObjectType::Proxy) {
                target = static_cast<Proxy*>(target)->get_proxy_target();
            }
            is_arr = target && target->is_array();
            is_callable = target && target->is_function();
        }

        if (obj_type == Object::ObjectType::Arguments) {
            builtinTag = "Arguments";
        } else if (is_arr) {
            builtinTag = "Array";
        } else if (obj_type == Object::ObjectType::String ||
            (this_obj->has_property("[[PrimitiveValue]]") && this_obj->get_property("[[PrimitiveValue]]").is_string())) {
            builtinTag = "String";
        } else if (obj_type == Object::ObjectType::Number ||
            (this_obj->has_own_property("[[PrimitiveValue]]") && this_obj->get_property("[[PrimitiveValue]]").is_number())) {
            builtinTag = "Number";
        } else if (obj_type == Object::ObjectType::Boolean ||
            (this_obj->has_own_property("[[PrimitiveValue]]") && this_obj->get_property("[[PrimitiveValue]]").is_boolean())) {
            builtinTag = "Boolean";
        } else if (obj_type == Object::ObjectType::Date) {
            builtinTag = "Date";
        } else if (obj_type == Object::ObjectType::RegExp) {
            builtinTag = "RegExp";
        } else if (obj_type == Object::ObjectType::Error) {
            builtinTag = "Error";
        } else if (obj_type == Object::ObjectType::Function || is_callable) {
            builtinTag = "Function";
        } else {
            builtinTag = "Object";
        }
    } else {
        builtinTag = "Object";
    }

    // ES6: Check Symbol.toStringTag (overrides builtinTag).
    // Walked manually instead of tag_obj->get_property(): its native-getter path returns `this`
    // instead of invoking the getter, breaking tags like %IteratorPrototype%[@@toStringTag].
    if (tag_obj) {
        Value tag;
        if (tag_obj->get_type() == Object::ObjectType::Proxy) {
            tag = tag_obj->get_property(Symbol::TO_STRING_TAG);
        } else {
            Object* cur = tag_obj;
            while (cur) {
                PropertyDescriptor d = cur->get_property_descriptor(Symbol::TO_STRING_TAG);
                if (d.is_accessor_descriptor()) {
                    if (d.has_getter()) {
                        Function* getter_fn = as_function(d.get_getter());
                        if (getter_fn) tag = getter_fn->call(ctx, {}, Value(tag_obj));
                    }
                    break;
                }
                if (d.is_data_descriptor()) {
                    tag = d.get_value();
                    break;
                }
                cur = cur->get_prototype();
            }
        }
        if (ctx.has_exception()) return Value();
        if (tag.is_string()) {
            builtinTag = tag.to_string();
        }
    }

    return Value("[object " + builtinTag + "]");
}

// Wraps a primitive (string/number/boolean/symbol/bigint) in its wrapper object, mirroring
// what `new Object(value)` does -- but called directly so ToObject (used internally by many
// built-ins) never observably invokes a possibly-overridden global "Object" binding.
static Value box_primitive(Context& ctx, const Value& value) {
    if (value.is_string()) {
        auto string_obj = ObjectFactory::create_string(value.to_string());
        if (Object* proto = Context::primitive_prototype(Context::PrimitiveKind::String)) string_obj->initialize_prototype(proto);
        return Value(string_obj.release());
    } else if (value.is_number()) {
        auto number_obj = std::make_unique<Object>(Object::ObjectType::Number);
        number_obj->set_property("[[PrimitiveValue]]", Value(value.as_number()), PropertyAttributes::Writable);
        if (Object* proto = Context::primitive_prototype(Context::PrimitiveKind::Number)) number_obj->initialize_prototype(proto);
        return Value(number_obj.release());
    } else if (value.is_boolean()) {
        auto boolean_obj = ObjectFactory::create_boolean(value.to_boolean());
        if (Object* proto = Context::primitive_prototype(Context::PrimitiveKind::Boolean)) boolean_obj->initialize_prototype(proto);
        return Value(boolean_obj.release());
    } else if (value.is_symbol()) {
        auto symbol_obj = std::make_unique<Object>(Object::ObjectType::Symbol);
        if (Object* proto = Context::primitive_prototype(Context::PrimitiveKind::Symbol)) symbol_obj->initialize_prototype(proto);
        symbol_obj->set_property("[[PrimitiveValue]]", value, PropertyAttributes::Writable);
        return Value(symbol_obj.release());
    } else if (value.is_bigint()) {
        // No own valueOf/toString: they must resolve through BigInt.prototype so
        // user overrides there stay observable (OrdinaryToPrimitive).
        auto bigint_obj = std::make_unique<Object>(Object::ObjectType::BigInt);
        if (Object* proto = Context::primitive_prototype(Context::PrimitiveKind::BigInt)) bigint_obj->initialize_prototype(proto);
        bigint_obj->set_property("[[PrimitiveValue]]", value, PropertyAttributes::Writable);
        return Value(bigint_obj.release());
    }
    auto obj = ObjectFactory::create_object();
    Engine::fixup_new_object_realm(obj.get(), &ctx);
    return Value(obj.release());
}

Object* to_object_or_throw(Context& ctx, const Value& this_val) {
    if (this_val.is_null() || this_val.is_undefined()) {
        ctx.throw_type_error("Cannot convert undefined or null to object");
        return nullptr;
    }
    if (this_val.is_object()) return this_val.as_object();
    if (this_val.is_function()) return static_cast<Object*>(this_val.as_function());
    Value boxed = box_primitive(ctx, this_val);
    return boxed.is_object() ? boxed.as_object() : nullptr;
}

void register_object_builtins(Context& ctx) {
    // This native function's own realm, captured once at registration time --
    // see Engine::fixup_new_object_realm/_array_realm's own doc comment, and
    // ArrayBuiltin.cpp's identical home_ctx (same reasoning, same pattern).
    Context* home_ctx = &ctx;
    auto object_constructor = ObjectFactory::create_native_constructor_with_new_target("Object",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            // Spec: if NewTarget is neither undefined nor the active function, return OrdinaryCreateFromConstructor.
            Object* active_object_ctor = ctx.get_built_in_object("Object");
            bool has_different_new_target = !new_target.is_undefined() &&
                !(new_target.is_function() && new_target.as_function() == static_cast<Function*>(active_object_ctor)) &&
                !(new_target.is_object() && new_target.as_object() == active_object_ctor);
            if (has_different_new_target) {
                auto new_obj = ObjectFactory::create_object();
                Object* nt_obj = new_target.is_function() ? static_cast<Object*>(new_target.as_function()) : new_target.as_object();
                if (nt_obj) {
                    Value proto = nt_obj->get_property("prototype");
                    if (proto.is_object()) new_obj->initialize_prototype(proto.as_object());
                    else if (proto.is_function()) new_obj->initialize_prototype(static_cast<Object*>(proto.as_function()));
                    else if (Object* realm_default = Engine::realm_intrinsic_prototype_for(nt_obj, "Object"))
                        new_obj->initialize_prototype(realm_default);
                }
                return Value(new_obj.release());
            }

            if (args.size() == 0) {
                auto obj = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(obj.get(), home_ctx);
                return Value(obj.release());
            }
            Value value = args[0];
            if (value.is_null() || value.is_undefined()) {
                auto obj = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(obj.get(), home_ctx);
                return Value(obj.release());
            }
            if (value.is_object() || value.is_function()) {
                return value;
            }
            return box_primitive(ctx, value);
        });

    auto keys_fn = ObjectFactory::create_native_function("keys",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() == 0) {
                ctx.throw_type_error("Object.keys requires at least 1 argument");
                return Value();
            }

            if (args[0].is_null()) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }
            if (args[0].is_undefined()) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }

            // ES6: Accept primitives — wrap strings to String objects
            if (args[0].is_string()) {
                std::string str = args[0].to_string();
                auto result = ObjectFactory::create_array();
                Engine::fixup_new_array_realm(result.get(), home_ctx);
                for (uint32_t i = 0; i < str.length(); i++) {
                    result->set_element(i, Value(std::to_string(i)));
                }
                result->set_property("length", Value(static_cast<double>(str.length())));
                return Value(result.release());
            }
            if (!args[0].is_object() && !args[0].is_function()) {
                auto arr = ObjectFactory::create_array();
                Engine::fixup_new_array_realm(arr.get(), home_ctx);
                return Value(arr.release());
            }

            Object* obj = args[0].is_function() ?
                static_cast<Object*>(args[0].as_function()) :
                args[0].as_object();

            // The keys of an object that for_each_own_enumerable_fast answers for depend on its shape alone (its for-in key list is remembered
            // the same way): the strings made for a shape are kept, in an array no script sees, and copied into each new result. Forgotten at a
            // major collection, as the shapes may go then.
            KeysCache& keys_cache = object_keys_cache();
            Shape* const cache_shape = obj->for_in_cache_shape();
            const size_t cache_slot = (reinterpret_cast<uintptr_t>(cache_shape) >> 4) & (KeysCache::kSlots - 1);
            if (cache_shape && keys_cache.shapes[cache_slot] == cache_shape && keys_cache.arrays[cache_slot].is_object()) {
                const Object* kept = keys_cache.arrays[cache_slot].as_object();
                const uint32_t n = static_cast<uint32_t>(kept->element_count());
                auto copy = ObjectFactory::create_array_with_room(n);
                Engine::fixup_new_array_realm(copy.get(), home_ctx);
                if (n) {
                    Value names[Shape::kMaxSlots];
                    for (uint32_t i = 0; i < n; i++) names[i] = kept->get_element_unchecked(i);
                    copy->reserve_elements(n);      // (fill_new_array sets the length, and the new array stays marked dense)
                    copy->fill_new_array(names, n);
                }
                return Value(copy.release());
            }

            // Insertion order and enumerability both come straight off the
            // shape here, so no descriptor is built and no key string is
            // copied on the way to the result. Bounded by Shape's slot cap,
            // which is what lets the name list sit in this frame.
            {
                const std::string* fast_names[Shape::kMaxSlots];
                uint32_t fast_n = 0;
                bool overflow = false;
                if (obj->for_each_own_enumerable_fast(
                        [&](const std::string& k, uint32_t, bool) {
                            if (fast_n < Shape::kMaxSlots) fast_names[fast_n++] = &k;
                            else overflow = true;
                        }) && !overflow) {
                    // The array, new, is filled in one go (no write barrier or density question for each key).
                    auto fast_array = ObjectFactory::create_array_with_room(fast_n);
                    Engine::fixup_new_array_realm(fast_array.get(), home_ctx);
                    if (fast_n) {
                        Value names[Shape::kMaxSlots];
                        for (uint32_t i = 0; i < fast_n; i++) names[i] = Value(*fast_names[i]);
                        fast_array->reserve_elements(fast_n);      // (fill_new_array sets the length, and the new array stays marked dense)
                        fast_array->fill_new_array(names, fast_n);
                        if (cache_shape) {
                            // (the kept copy: the result is the script's to change)
                            auto kept = ObjectFactory::create_array_with_room(fast_n);
                            kept->reserve_elements(fast_n);      // (fill_new_array sets the length, and the new array stays marked dense)
                            kept->fill_new_array(names, fast_n);
                            keys_cache.shapes[cache_slot] = cache_shape;
                            keys_cache.arrays[cache_slot] = Value(kept.release());
                        }
                    }
                    return Value(fast_array.release());
                }
            }

            std::vector<std::string> filtered;
            if (obj->get_type() == Object::ObjectType::Proxy) {
                Proxy* proxy = static_cast<Proxy*>(obj);
                std::vector<std::string> raw_keys;
                try {
                    raw_keys = proxy->own_keys_trap();
                } catch (const std::runtime_error&) {
                    if (!ctx.has_exception()) {
                        ctx.throw_type_error("'ownKeys' proxy invariant violated");
                    }
                    return Value();
                }
                if (ctx.has_exception()) return Value();
                // EnumerableOwnPropertyNames: for each String key, GetOwnProperty checks enumerability.
                for (const auto& k : raw_keys) {
                    if (Symbol::is_symbol_key(k)) continue;
                    PropertyDescriptor desc = proxy->get_own_property_descriptor_trap(from_prop_key(k));
                    if (ctx.has_exception()) return Value();
                    if ((desc.is_data_descriptor() || desc.is_accessor_descriptor()) && desc.is_enumerable()) {
                        filtered.push_back(k);
                    }
                }
            } else {
                // Filter out symbol-keyed properties
                for (const auto& k : obj->get_enumerable_keys()) {
                    if (!Symbol::is_symbol_key(k)) {
                        filtered.push_back(k);
                    }
                }
            }

            auto result_array = ObjectFactory::create_array(filtered.size());
            if (!result_array) {
                result_array = ObjectFactory::create_array(0);
            }
            Engine::fixup_new_array_realm(result_array.get(), home_ctx);
            result_array->reserve_dense_elements(static_cast<uint32_t>(filtered.size()));

            for (size_t i = 0; i < filtered.size(); i++) {
                result_array->set_element(i, Value(filtered[i]));
            }

            return Value(result_array.release());
        }, 1);
    object_constructor->set_property("keys", Value(keys_fn.release()), PropertyAttributes::BuiltinFunction);
    
    auto values_fn = ObjectFactory::create_native_function("values",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, args.empty() ? Value() : args[0]);
            if (!obj) return Value();

            // Data-only shape: the value is the slot, so the whole result is
            // one walk of the shape with no descriptor and no getter to run.
            // An accessor gives up the fast path rather than being called
            // here, because a getter can rewrite the very object being walked.
            {
                Value fast_vals[Shape::kMaxSlots];
                uint32_t fast_n = 0;
                bool bail = false;
                if (obj->for_each_own_enumerable_fast(
                        [&](const std::string&, uint32_t slot, bool is_accessor) {
                            if (is_accessor || fast_n >= Shape::kMaxSlots) { bail = true; return; }
                            const Value* v = obj->get_shape_slot_unchecked(slot);
                            if (!v) { bail = true; return; }
                            fast_vals[fast_n++] = *v;
                        }) && !bail) {
                    auto fast_array = ObjectFactory::create_array(fast_n);
                    Engine::fixup_new_array_realm(fast_array.get(), home_ctx);
                    fast_array->reserve_dense_elements(fast_n);
                    for (uint32_t i = 0; i < fast_n; i++) fast_array->set_element(i, fast_vals[i]);
                    return Value(fast_array.release());
                }
            }

            bool is_proxy = obj->get_type() == Object::ObjectType::Proxy;
            std::vector<std::string> own_keys;
            if (is_proxy) {
                own_keys = static_cast<Proxy*>(obj)->own_keys_trap();
            } else {
                own_keys = obj->get_own_property_keys();
            }
            if (ctx.has_exception()) return Value();

            auto result_array = ObjectFactory::create_array();
            Engine::fixup_new_array_realm(result_array.get(), home_ctx);
            uint32_t out_i = 0;
            for (const auto& key : own_keys) {
                // Symbol keys are never included in values()/entries().
                if (Symbol::is_symbol_key(key)) continue;

                // [[GetOwnPropertyDescriptor]] is re-checked per key, not snapshotted up
                // front -- an earlier key's getter may delete or hide a later one.
                Value value;
                if (is_proxy) {
                    Proxy* p = static_cast<Proxy*>(obj);
                    PropertyDescriptor desc = p->get_own_property_descriptor_trap(Value(key));
                    if (ctx.has_exception()) return Value();
                    if (!desc.is_data_descriptor() && !desc.is_accessor_descriptor()) continue;
                    if (!desc.is_enumerable()) continue;
                    value = p->get_trap(Value(key));
                } else {
                    PropertyDescriptor desc = obj->get_property_descriptor(key);
                    if (!obj->has_own_property(key) || !desc.is_enumerable()) continue;
                    value = obj->get_property(key);
                }
                if (ctx.has_exception()) return Value();
                result_array->set_element(out_i++, value);
            }

            return Value(result_array.release());
        }, 1);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    values_fn->mark_native_context_safe();
    object_constructor->set_property("values", Value(values_fn.release()), PropertyAttributes::BuiltinFunction);

    auto entries_fn = ObjectFactory::create_native_function("entries",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, args.empty() ? Value() : args[0]);
            if (!obj) return Value();

            // Same data-only shape as values(): key from the shape, value
            // from its slot, and an accessor hands the whole call back to the
            // general path rather than running a getter mid-walk.
            {
                const std::string* fast_names[Shape::kMaxSlots];
                Value fast_vals[Shape::kMaxSlots];
                uint32_t fast_n = 0;
                bool bail = false;
                if (obj->for_each_own_enumerable_fast(
                        [&](const std::string& k, uint32_t slot, bool is_accessor) {
                            if (is_accessor || fast_n >= Shape::kMaxSlots) { bail = true; return; }
                            const Value* v = obj->get_shape_slot_unchecked(slot);
                            if (!v) { bail = true; return; }
                            fast_names[fast_n] = &k;
                            fast_vals[fast_n++] = *v;
                        }) && !bail) {
                    auto fast_array = ObjectFactory::create_array(fast_n);
                    Engine::fixup_new_array_realm(fast_array.get(), home_ctx);
                    fast_array->reserve_dense_elements(fast_n);
                    for (uint32_t i = 0; i < fast_n; i++) {
                        auto pair = ObjectFactory::create_array(2);
                        Engine::fixup_new_array_realm(pair.get(), home_ctx);
                        pair->reserve_dense_elements(2);
                        pair->set_element(0, Value(*fast_names[i]));
                        pair->set_element(1, fast_vals[i]);
                        fast_array->set_element(i, Value(pair.release()));
                    }
                    return Value(fast_array.release());
                }
            }

            bool is_proxy = obj->get_type() == Object::ObjectType::Proxy;
            std::vector<std::string> own_keys;
            if (is_proxy) {
                own_keys = static_cast<Proxy*>(obj)->own_keys_trap();
            } else {
                own_keys = obj->get_own_property_keys();
            }
            if (ctx.has_exception()) return Value();

            auto result_array = ObjectFactory::create_array();
            Engine::fixup_new_array_realm(result_array.get(), home_ctx);
            uint32_t out_i = 0;
            for (const auto& key : own_keys) {
                if (Symbol::is_symbol_key(key)) continue;

                Value value;
                if (is_proxy) {
                    Proxy* p = static_cast<Proxy*>(obj);
                    PropertyDescriptor desc = p->get_own_property_descriptor_trap(Value(key));
                    if (ctx.has_exception()) return Value();
                    if (!desc.is_data_descriptor() && !desc.is_accessor_descriptor()) continue;
                    if (!desc.is_enumerable()) continue;
                    value = p->get_trap(Value(key));
                } else {
                    PropertyDescriptor desc = obj->get_property_descriptor(key);
                    if (!obj->has_own_property(key) || !desc.is_enumerable()) continue;
                    value = obj->get_property(key);
                }
                if (ctx.has_exception()) return Value();

                auto pair_array = ObjectFactory::create_array(2);
                Engine::fixup_new_array_realm(pair_array.get(), home_ctx);
                pair_array->set_element(0, Value(key));
                pair_array->set_element(1, value);
                result_array->set_element(out_i++, Value(pair_array.release()));
            }

            return Value(result_array.release());
        }, 1);
    object_constructor->set_property("entries", Value(entries_fn.release()), PropertyAttributes::BuiltinFunction);

    auto is_fn = ObjectFactory::create_native_function("is",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx;

            Value x = args.size() > 0 ? args[0] : Value();
            Value y = args.size() > 1 ? args[1] : Value();

            return Value(x.same_value(y));
        }, 2);

    PropertyDescriptor is_length_desc(Value(2.0), PropertyAttributes::Configurable);
    is_length_desc.set_enumerable(false);
    is_length_desc.set_writable(false);
    is_fn->set_property_descriptor("length", is_length_desc);
    object_constructor->set_property("is", Value(is_fn.release()), PropertyAttributes::BuiltinFunction);
    
    auto fromEntries_fn = ObjectFactory::create_native_function("fromEntries",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty() || args[0].is_null() || args[0].is_undefined()) {
                ctx.throw_type_error("Object.fromEntries requires an iterable argument");
                return Value();
            }

            auto result_obj = ObjectFactory::create_object();
            Engine::fixup_new_object_realm(result_obj.get(), home_ctx);

            // Per spec: closes the iterator if the entry itself (not the next()/done step) is malformed.
            auto close_on_entry_failure = [&](Object* iterator) {
                bool had_exc = ctx.has_exception();
                Value saved_exc = had_exc ? ctx.get_exception() : Value();
                if (had_exc) ctx.clear_exception();
                Value rm = iterator->get_property("return");
                ctx.clear_exception();
                if (rm.is_function()) {
                    rm.as_function()->call(ctx, {}, Value(iterator));
                    ctx.clear_exception();
                }
                if (had_exc) ctx.throw_exception(saved_exc);
            };

            // Per spec: use [[DefineOwnProperty]] not [[Set]] (avoids triggering inherited setters).
            auto add_entry = [&](const Value& entry, Object* iterator) -> bool {
                if (!entry.is_object() && !entry.is_function()) {
                    ctx.throw_type_error("Iterator value must be an object");
                    if (iterator) close_on_entry_failure(iterator);
                    return false;
                }
                Object* pair = entry.is_function()
                    ? static_cast<Object*>(entry.as_function()) : entry.as_object();
                // Get(entry, "0")/Get(entry, "1") per spec -- get_element is the
                // same read (own elements, descriptors, then the prototype chain)
                // without going through a string-keyed shape/descriptor lookup.
                Value key_val = pair->get_element(0);
                if (ctx.has_exception()) { if (iterator) close_on_entry_failure(iterator); return false; }
                Value val = pair->get_element(1);
                if (ctx.has_exception()) { if (iterator) close_on_entry_failure(iterator); return false; }
                std::string key = key_val.to_property_key();
                if (ctx.has_exception()) { if (iterator) close_on_entry_failure(iterator); return false; }
                // result_obj is fresh and every key here is written with the
                // default attributes -- create_own_data_property is the same
                // define, without set_property_descriptor's permanent switch
                // to descriptor-map storage (see the RegExp exec/rest-
                // destructuring fix this mirrors).
                result_obj->create_own_data_property(key, val);
                if (ctx.has_exception()) return false;
                return true;
            };

            Value target = args[0];
            Object* iterable = target.is_function()
                ? static_cast<Object*>(target.as_function()) : target.as_object();

            // A plain Array skips the iterator protocol only while the
            // protector holds, same fast path as spread (append_spread_values).
            if (iterable->is_array() && Object::array_iterator_protector_intact()) {
                uint32_t length = iterable->get_length();
                for (uint32_t i = 0; i < length; i++) {
                    Value entry = iterable->get_element(i);
                    if (!add_entry(entry, nullptr)) return Value();
                }
                return Value(result_obj.release());
            }

            Symbol* iter_sym = Symbol::get_well_known(Symbol::ITERATOR);
            if (!iter_sym) return Value(result_obj.release());
            Value iter_method = iterable->get_property(iter_sym->to_property_key());
            if (ctx.has_exception()) return Value();
            if (iter_method.is_function()) {
                Value iterator_obj = iter_method.as_function()->call(ctx, {}, Value(iterable));
                if (ctx.has_exception()) return Value();
                if (!iterator_obj.is_object()) {
                    ctx.throw_type_error("Iterator must return an object");
                    return Value();
                }
                Object* iterator = iterator_obj.as_object();
                Value next_method = iterator->get_property("next");
                if (ctx.has_exception()) return Value();
                if (!next_method.is_function()) {
                    ctx.throw_type_error("Iterator next must be a function");
                    return Value();
                }
                while (true) {
                    Value result = next_method.as_function()->call(ctx, {}, iterator_obj);
                    if (ctx.has_exception()) return Value();
                    if (!result.is_object()) {
                        ctx.throw_type_error("Iterator result must be an object");
                        return Value();
                    }
                    if (result.as_object()->get_property("done").to_boolean()) break;
                    Value entry = result.as_object()->get_property("value");
                    if (ctx.has_exception()) return Value();
                    if (!add_entry(entry, iterator)) return Value();
                }
            } else {
                uint32_t length = iterable->get_length();
                for (uint32_t i = 0; i < length; i++) {
                    Value entry = iterable->get_element(i);
                    if (!add_entry(entry, nullptr)) return Value();
                }
            }

            return Value(result_obj.release());
        }, 1);
    object_constructor->set_property("fromEntries", Value(fromEntries_fn.release()), PropertyAttributes::BuiltinFunction);
    
    auto create_fn = ObjectFactory::create_native_function("create",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() == 0) {
                ctx.throw_type_error("Object.create requires at least 1 argument");
                return Value();
            }

            Object* new_obj_ptr = nullptr;

            if (args[0].is_null()) {
                auto new_obj = ObjectFactory::create_object();
                if (!new_obj) {
                    ctx.throw_exception(Value(std::string("Error: Failed to create object")));
                    return Value();
                }
                new_obj->initialize_prototype(nullptr);  // Set prototype to null
                new_obj_ptr = new_obj.release();
            }
            else if (args[0].is_object() || args[0].is_function()) {
                Object* prototype = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
                auto new_obj = ObjectFactory::create_object(prototype);
                if (!new_obj) {
                    ctx.throw_exception(Value(std::string("Error: Failed to create object with prototype")));
                    return Value();
                }
                new_obj_ptr = new_obj.release();
            }
            else {
                ctx.throw_type_error("Object prototype may only be an Object or null");
                return Value();
            }

            if (args.size() > 1 && !args[1].is_undefined()) {
                // ToObject only throws for null/undefined; other primitives box into a wrapper
                // with no own enumerable properties, so the loop below just does nothing.
                Object* properties = to_object_or_throw(ctx, args[1]);
                if (!properties) return Value();

                auto prop_names = properties->get_enumerable_keys();

                for (const auto& prop_name : prop_names) {
                    Value descriptor_val = properties->get_property(prop_name);
                    if (ctx.has_exception()) return Value();
                    if (!descriptor_val.is_object() && !descriptor_val.is_function()) {
                        ctx.throw_type_error("Property description must be an object");
                        return Value();
                    }

                    Object* desc = descriptor_val.is_function()
                        ? static_cast<Object*>(descriptor_val.as_function()) : descriptor_val.as_object();
                    PropertyDescriptor prop_desc;

                    if (desc->has_property("get")) {
                        Value getter = desc->get_property("get");
                        if (ctx.has_exception()) return Value();
                        if (getter.is_undefined()) {
                            prop_desc.set_getter(nullptr); // marks as accessor descriptor
                        } else if (!getter.is_function()) {
                            ctx.throw_type_error("Property descriptor getter must be callable");
                            return Value();
                        } else {
                            prop_desc.set_getter(getter.as_object());
                        }
                    }
                    if (desc->has_property("set")) {
                        Value setter = desc->get_property("set");
                        if (ctx.has_exception()) return Value();
                        if (setter.is_undefined()) {
                            prop_desc.set_setter(nullptr); // marks as accessor descriptor
                        } else if (!setter.is_function()) {
                            ctx.throw_type_error("Property descriptor setter must be callable");
                            return Value();
                        } else {
                            prop_desc.set_setter(setter.as_object());
                        }
                    }

                    if (desc->has_property("value")) {
                        prop_desc.set_value(desc->get_property("value"));
                        if (ctx.has_exception()) return Value();
                    }
                    if (desc->has_property("writable")) {
                        prop_desc.set_writable(desc->get_property("writable").to_boolean());
                        if (ctx.has_exception()) return Value();
                    }
                    if (desc->has_property("enumerable")) {
                        prop_desc.set_enumerable(desc->get_property("enumerable").to_boolean());
                        if (ctx.has_exception()) return Value();
                    }
                    if (desc->has_property("configurable")) {
                        prop_desc.set_configurable(desc->get_property("configurable").to_boolean());
                        if (ctx.has_exception()) return Value();
                    }

                    bool has_accessor = desc->has_property("get") || desc->has_property("set");
                    bool has_data = desc->has_own_property("value") || desc->has_own_property("writable");
                    if (has_accessor && has_data) {
                        ctx.throw_type_error("Invalid property descriptor: cannot combine get/set with value/writable");
                        return Value();
                    }

                    bool ok = new_obj_ptr->set_property_descriptor(prop_name, prop_desc);
                    if (!ok && !ctx.has_exception()) {
                        ctx.throw_type_error("Cannot define property '" + prop_name + "'");
                        return Value();
                    }
                    if (ctx.has_exception()) return Value();
                }
            }

            return Value(new_obj_ptr);
        }, 2);
    object_constructor->set_property("create", Value(create_fn.release()), PropertyAttributes::BuiltinFunction);
    
    auto assign_fn = ObjectFactory::create_native_function("assign",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) {
                ctx.throw_type_error("Object.assign requires at least one argument");
                return Value();
            }

            Object* target_obj = to_object_or_throw(ctx, args[0]);
            if (!target_obj) return Value();

            for (size_t i = 1; i < args.size(); i++) {
                Value source = args[i];
                if (source.is_null() || source.is_undefined()) {
                    continue;
                }

                Object* source_obj = to_object_or_throw(ctx, source);
                if (!source_obj) return Value();

                bool source_is_proxy = (source_obj->get_type() == Object::ObjectType::Proxy);
                // No descriptor map at all means no key on this object can
                // carry non-default attributes, so a plain-data-slot hit below
                // is guaranteed enumerable -- skip building a PropertyDescriptor
                // and the separate get_property just to learn what this already
                // tells us in one shape probe.
                bool source_no_overrides = !source_is_proxy && !source_obj->has_any_descriptor_override();
                // The same walk the object spread makes: an ordinary source with no index keys, no symbol keys and nothing
                // in a descriptor map gives its key list straight from its shape, as the interned strings it holds.
                std::vector<const std::string*> shape_keys;
                bool use_shape_keys = false;
                if (source_no_overrides) {
                    size_t all = 0;
                    if (source_obj->for_each_own_enumerable_fast([&](const std::string&, uint32_t, bool) { all++; }, true)) {
                        source_obj->for_each_own_enumerable_fast([&](const std::string& k, uint32_t, bool) { shape_keys.push_back(&k); }, false);
                        use_shape_keys = shape_keys.size() == all;
                    }
                }
                std::vector<std::string> property_keys;
                if (!use_shape_keys) {
                    std::vector<std::string> all_keys;
                    if (source_is_proxy) {
                        all_keys = static_cast<Proxy*>(source_obj)->own_keys_trap();
                        if (ctx.has_exception()) return Value();
                    } else {
                        all_keys = source_obj->get_own_property_keys();
                    }

                    // For non-proxy: string-keyed props first, then symbol-keyed props.
                    // For proxy: preserve ownKeys trap order.
                    if (!source_is_proxy) {
                        std::vector<std::string> string_keys, symbol_keys;
                        for (const std::string& k : all_keys) {
                            if (Symbol::is_symbol_key(k)) symbol_keys.push_back(k);
                            else string_keys.push_back(k);
                        }
                        property_keys.insert(property_keys.end(), string_keys.begin(), string_keys.end());
                        property_keys.insert(property_keys.end(), symbol_keys.begin(), symbol_keys.end());
                    } else {
                        property_keys = all_keys;
                    }
                }

                // false: an exception is pending or the assignment failed, and the call returns.
                auto copy_one = [&](const std::string& prop) -> bool {
                    if (Object::is_internal_key(prop) || Object::is_marker_key(prop)) return true;
                    Value prop_key = from_prop_key(prop);
                    Value value;
                    bool is_enumerable = true;
                    if (source_is_proxy) {
                        Proxy* source_proxy = static_cast<Proxy*>(source_obj);
                        PropertyDescriptor desc = source_proxy->get_own_property_descriptor_trap(prop_key);
                        if (ctx.has_exception()) return false;
                        if (!desc.is_data_descriptor() && !desc.is_accessor_descriptor()) return true;
                        if (!desc.is_enumerable()) return true;
                        value = source_proxy->get_trap(prop_key);
                    } else if (source_no_overrides && source_obj->try_read_own_data_slot(prop, value)) {
                        // Falls through with is_enumerable left true.
                    } else {
                        PropertyDescriptor desc = source_obj->get_property_descriptor(prop);
                        if (!desc.is_enumerable() && desc.has_value()) {
                            is_enumerable = false;
                        }
                        value = source_obj->get_property(prop);
                    }
                    if (ctx.has_exception()) return false;
                    if (!is_enumerable) return true;
                    bool ok = target_obj->set_property(prop, value);
                    if (ctx.has_exception()) return false;
                    if (!ok) {
                        ctx.throw_type_error("Cannot assign to read only property '" + prop + "' of object");
                        return false;
                    }
                    return true;
                };
                if (use_shape_keys) {
                    for (const std::string* k : shape_keys) if (!copy_one(*k)) return Value();
                } else {
                    for (const std::string& prop : property_keys) if (!copy_one(prop)) return Value();
                }
            }

            return Value(target_obj);
        }, 2);
    object_constructor->set_property("assign", Value(assign_fn.release()), PropertyAttributes::BuiltinFunction);

    auto getPrototypeOf_fn = ObjectFactory::create_native_function("getPrototypeOf",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) {
                ctx.throw_type_error("Object.getPrototypeOf requires an argument");
                return Value();
            }

            Value obj_val = args[0];
            
            if (obj_val.is_null() || obj_val.is_undefined()) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }

            Object* obj = nullptr;
            if (obj_val.is_object()) {
                obj = obj_val.as_object();
            } else if (obj_val.is_function()) {
                obj = obj_val.as_function();
            } else {
                if (obj_val.is_string()) {
                    Value string_ctor = ctx.get_binding("String");
                    if (string_ctor.is_function()) {
                        Function* str_fn = string_ctor.as_function();
                        Value proto = str_fn->get_property("prototype");
                        return proto;
                    }
                } else if (obj_val.is_number()) {
                    Value number_ctor = ctx.get_binding("Number");
                    if (number_ctor.is_function()) {
                        Function* num_fn = number_ctor.as_function();
                        Value proto = num_fn->get_property("prototype");
                        return proto;
                    }
                } else if (obj_val.is_boolean()) {
                    Value boolean_ctor = ctx.get_binding("Boolean");
                    if (boolean_ctor.is_function()) {
                        Value proto = boolean_ctor.as_function()->get_property("prototype");
                        return proto;
                    }
                } else if (obj_val.is_symbol()) {
                    Value symbol_ctor = ctx.get_binding("Symbol");
                    if (symbol_ctor.is_function()) {
                        Value proto = symbol_ctor.as_function()->get_property("prototype");
                        return proto;
                    }
                } else if (obj_val.is_bigint()) {
                    Value bigint_ctor = ctx.get_binding("BigInt");
                    if (bigint_ctor.is_function()) {
                        Value proto = bigint_ctor.as_function()->get_property("prototype");
                        return proto;
                    }
                }
                return Value::null();
            }

            // For Proxy, call getPrototypeOf trap
            if (obj->get_type() == Object::ObjectType::Proxy) {
                return static_cast<Proxy*>(obj)->get_prototype_of_trap();
            }

            Object* proto = obj->get_prototype();
            if (DOMObject::exotic_get_prototype_of(obj, proto)) {
                if (ctx.has_exception()) return Value();
            }
            if (proto) {
                Function* func_proto = as_function(proto);
                if (func_proto) {
                    return Value(func_proto);
                }
                return Value(proto);
            }

            return Value::null();
        }, 1);
    object_constructor->set_property("getPrototypeOf", Value(getPrototypeOf_fn.release()), PropertyAttributes::BuiltinFunction);

    auto setPrototypeOf_fn = ObjectFactory::create_native_function("setPrototypeOf",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() < 2) {
                ctx.throw_type_error("Object prototype may only be an Object or null: undefined");
                return Value();
            }

            Value obj_val = args[0];
            Value proto_val = args[1];

            if (obj_val.is_null() || obj_val.is_undefined()) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }

            // proto must be Object or Null
            if (!proto_val.is_null() && !proto_val.is_object() && !proto_val.is_function()) {
                ctx.throw_type_error("Object prototype may only be an Object or null");
                return Value();
            }
            Object* new_proto = proto_val.is_null() ? nullptr :
                proto_val.is_function() ? static_cast<Object*>(proto_val.as_function()) : proto_val.as_object();

            // Primitives: RequireObjectCoercible succeeds, but [[SetPrototypeOf]] only
            // applies to real Objects -- return the primitive as-is per spec step 4.
            if (!obj_val.is_object() && !obj_val.is_function()) {
                return obj_val;
            }
            Object* obj = obj_val.is_function()
                ? static_cast<Object*>(obj_val.as_function()) : obj_val.as_object();

            // For Proxy, call setPrototypeOf trap
            if (obj->get_type() == Object::ObjectType::Proxy) {
                bool status = static_cast<Proxy*>(obj)->set_prototype_of_trap(new_proto);
                if (ctx.has_exception()) return Value();
                if (!status) {
                    ctx.throw_type_error("setPrototypeOf trap returned false");
                    return Value();
                }
                return obj_val;
            }

            if (!ordinary_set_prototype_of(obj, new_proto)) {
                ctx.throw_type_error("Cannot set prototype: not extensible or cyclic");
                return Value();
            }
            return obj_val;
        }, 2);
    object_constructor->set_property("setPrototypeOf", Value(setPrototypeOf_fn.release()), PropertyAttributes::BuiltinFunction);

    auto getOwnPropertyDescriptor_fn = ObjectFactory::create_native_function("getOwnPropertyDescriptor",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() < 2) {
                ctx.throw_type_error("Object.getOwnPropertyDescriptor requires 2 arguments");
                return Value();
            }

            Object* obj = to_object_or_throw(ctx, args[0]);
            if (!obj) return Value();

            std::string prop_name = args[1].to_property_key();
            if (ctx.has_exception()) return Value();

            PropertyDescriptor desc;
            if (obj->get_type() == Object::ObjectType::Proxy) {
                desc = static_cast<Proxy*>(obj)->get_own_property_descriptor_trap(from_prop_key(prop_name));
            } else {
                desc = obj->get_property_descriptor(prop_name);
                // (A host's stand-in for a property it makes when first used: the descriptor is the real one's.)
                if (desc.is_accessor_descriptor() && desc.get_getter() && desc.get_getter()->is_function() &&
                    static_cast<Function*>(desc.get_getter())->is_lazy_stub()) {
                    if (!Function::materialize_lazy_stub(ctx, obj, prop_name)) return Value();
                    desc = obj->get_property_descriptor(prop_name);
                }
            }

            if (!desc.is_data_descriptor() && !desc.is_accessor_descriptor()) {
                // For Proxy, has_own_property would re-check via the unrelated "has" trap.
                if (obj->get_type() == Object::ObjectType::Proxy) {
                    return Value();
                }
                if (!obj->has_own_property(prop_name)) {
                    return Value();
                }

                auto descriptor = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(descriptor.get(), home_ctx);
                Value prop_value = obj->get_property(prop_name);
                descriptor->set_property("value", prop_value);
                descriptor->set_property("writable", Value(true));
                descriptor->set_property("enumerable", Value(true));
                descriptor->set_property("configurable", Value(true));
                return Value(descriptor.release());
            }

            auto descriptor = ObjectFactory::create_object();
            Engine::fixup_new_object_realm(descriptor.get(), home_ctx);

            if (desc.is_data_descriptor()) {
                descriptor->set_property("value", desc.get_value());
                descriptor->set_property("writable", Value(desc.is_writable()));
                descriptor->set_property("enumerable", Value(desc.is_enumerable()));
                descriptor->set_property("configurable", Value(desc.is_configurable()));
            } else if (desc.is_generic_descriptor()) {
                descriptor->set_property("value", Value());
                descriptor->set_property("writable", Value(desc.is_writable()));
                descriptor->set_property("enumerable", Value(desc.is_enumerable()));
                descriptor->set_property("configurable", Value(desc.is_configurable()));
            } else if (desc.is_accessor_descriptor()) {
                if (desc.has_getter()) {
                    Object* getter = desc.get_getter();
                    if (getter && getter->is_function()) {
                        descriptor->set_property("get", Value(static_cast<Function*>(getter)));
                    } else {
                        descriptor->set_property("get", Value(getter));
                    }
                } else {
                    descriptor->set_property("get", Value());
                }
                if (desc.has_setter()) {
                    Object* setter = desc.get_setter();
                    if (setter && setter->is_function()) {
                        descriptor->set_property("set", Value(static_cast<Function*>(setter)));
                    } else {
                        descriptor->set_property("set", Value(setter));
                    }
                } else {
                    descriptor->set_property("set", Value());
                }
                descriptor->set_property("enumerable", Value(desc.is_enumerable()));
                descriptor->set_property("configurable", Value(desc.is_configurable()));
            }

            return Value(descriptor.release());
        }, 2);
    object_constructor->set_property("getOwnPropertyDescriptor", Value(getOwnPropertyDescriptor_fn.release()), PropertyAttributes::BuiltinFunction);

    auto defineProperty_fn = ObjectFactory::create_native_function("defineProperty",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() < 3) {
                ctx.throw_type_error("Object.defineProperty requires 3 arguments");
                return Value();
            }

            if (!args[0].is_object_like()) {
                ctx.throw_type_error("Object.defineProperty called on non-object");
                return Value();
            }

            Object* obj = args[0].is_object() ? args[0].as_object() : args[0].as_function();
            std::string prop_name = args[1].to_property_key();
            if (ctx.has_exception()) return Value();
            if (!Function::materialize_lazy_stub(ctx, obj, prop_name)) return Value();

            // Descriptor must be an object per spec step 3 ToPropertyDescriptor
            if (!args[2].is_object() && !args[2].is_function()) {
                ctx.throw_type_error("Property descriptor must be an object");
                return Value();
            }
            {
                Object* desc = args[2].is_function()
                    ? static_cast<Object*>(args[2].as_function()) : args[2].as_object();

                PropertyDescriptor prop_desc;

                // An ordinary descriptor object whose prototypes have none of the six names (a literal, nearly always): each field read from its own
                // slots in one look, nothing observable skipped (no getter and no proxy can be met on the way).
                Value fast_val[6];
                bool fast_has[6] = {};
                const bool fast = read_descriptor_fields_fast(desc, fast_val, fast_has);
                if (fast) {
                    if (fast_has[0]) {
                        if (fast_val[0].is_undefined()) prop_desc.set_getter(nullptr);
                        else if (!fast_val[0].is_function()) { ctx.throw_type_error("Property descriptor getter must be callable"); return Value(); }
                        else prop_desc.set_getter(fast_val[0].as_object());
                    }
                    if (fast_has[1]) {
                        if (fast_val[1].is_undefined()) prop_desc.set_setter(nullptr);
                        else if (!fast_val[1].is_function()) { ctx.throw_type_error("Property descriptor setter must be callable"); return Value(); }
                        else prop_desc.set_setter(fast_val[1].as_object());
                    }
                    if (fast_has[2]) prop_desc.set_value(fast_val[2]);
                    if (fast_has[3]) prop_desc.set_writable(fast_val[3].to_boolean());
                    if (fast_has[4]) prop_desc.set_enumerable(fast_val[4].to_boolean());
                    if (fast_has[5]) prop_desc.set_configurable(fast_val[5].to_boolean());
                } else {

                if (desc->has_property("get")) {
                    Value getter = desc->get_property("get");
                    if (getter.is_undefined()) {
                        prop_desc.set_getter(nullptr); // marks as accessor descriptor
                    } else if (!getter.is_function()) {
                        ctx.throw_type_error("Property descriptor getter must be callable");
                        return Value();
                    } else {
                        prop_desc.set_getter(getter.as_object());
                    }
                }

                if (desc->has_property("set")) {
                    Value setter = desc->get_property("set");
                    if (setter.is_undefined()) {
                        prop_desc.set_setter(nullptr); // marks as accessor descriptor
                    } else if (!setter.is_function()) {
                        ctx.throw_type_error("Property descriptor setter must be callable");
                        return Value();
                    } else {
                        prop_desc.set_setter(setter.as_object());
                    }
                }

                if (desc->has_property("value")) {
                    Value value = desc->get_property("value");
                    prop_desc.set_value(value);
                }

                if (desc->has_property("writable")) {
                    prop_desc.set_writable(desc->get_property("writable").to_boolean());
                }

                if (desc->has_property("enumerable")) {
                    prop_desc.set_enumerable(desc->get_property("enumerable").to_boolean());
                }

                if (desc->has_property("configurable")) {
                    prop_desc.set_configurable(desc->get_property("configurable").to_boolean());
                }
                }

                // Spec: accessor descriptor (get/set) and data descriptor (value/writable) are mutually exclusive
                // Only check for plain objects to avoid false positives from internal String wrapper "value" property
                bool has_accessor = fast ? (fast_has[0] || fast_has[1]) : (desc->has_property("get") || desc->has_property("set"));
                bool has_data = fast ? (fast_has[2] || fast_has[3]) : (desc->has_own_property("value") || desc->has_own_property("writable"));
                if (has_accessor && has_data) {
                    ctx.throw_type_error("Invalid property descriptor: cannot combine get/set with value/writable");
                    return Value();
                }

                // Non-configurable property enforcement (ES2022 10.1.6.3 ValidateAndApplyPropertyDescriptor).
                // Array "length" defers entirely to set_property_descriptor()'s ArraySetLength, which
                // needs to run before this generic check (see its RangeError-vs-configurability ordering).
                bool is_array_length = obj->is_array() && prop_name == "length";
                if (obj->get_type() != Object::ObjectType::Proxy && !is_array_length) {
                    PropertyDescriptor existing = obj->get_property_descriptor(prop_name);
                    if (obj->has_own_property(prop_name) && !existing.is_configurable()) {
                        if (prop_desc.has_configurable() && prop_desc.is_configurable()) {
                            ctx.throw_type_error("Cannot redefine non-configurable property '" + prop_name + "'");
                            return Value();
                        }
                        if (prop_desc.has_enumerable() &&
                            prop_desc.is_enumerable() != existing.is_enumerable()) {
                            ctx.throw_type_error("Cannot change enumerable of non-configurable property '" + prop_name + "'");
                            return Value();
                        }
                        // A generic descriptor ({} or {enumerable:true} alone) doesn't specify a
                        // kind, so it can't conflict with the existing kind.
                        bool existing_is_accessor = existing.is_accessor_descriptor();
                        bool new_is_accessor = prop_desc.is_accessor_descriptor();
                        if (!prop_desc.is_generic_descriptor() && existing_is_accessor != new_is_accessor) {
                            ctx.throw_type_error("Cannot change kind of non-configurable property '" + prop_name + "'");
                            return Value();
                        }
                        if (!existing_is_accessor && !prop_desc.is_generic_descriptor()) {
                            // Non-configurable data property: cannot make writable false->true
                            if (!existing.is_writable()) {
                                if (prop_desc.has_writable() && prop_desc.is_writable()) {
                                    ctx.throw_type_error("Cannot change writable of non-configurable property '" + prop_name + "'");
                                    return Value();
                                }
                                // Cannot change value of non-writable non-configurable property
                                if (prop_desc.has_value()) {
                                    Value existingVal = existing.get_value();
                                    Value newVal = prop_desc.get_value();
                                    // SameValue, not ===: NaN equals NaN, -0 does not equal +0.
                                    bool same;
                                    if (existingVal.is_number() && newVal.is_number()) {
                                        double a = existingVal.as_number(), b = newVal.as_number();
                                        if (std::isnan(a) && std::isnan(b)) same = true;
                                        else if (a == 0 && b == 0) same = (std::signbit(a) == std::signbit(b));
                                        else same = (a == b);
                                    } else {
                                        same = existingVal.strict_equals(newVal);
                                    }
                                    if (!same) {
                                        ctx.throw_type_error("Cannot change value of non-writable non-configurable property '" + prop_name + "'");
                                        return Value();
                                    }
                                }
                            }
                        } else {
                            // Non-configurable accessor: cannot change getter/setter
                            if (prop_desc.has_getter() && prop_desc.get_getter() != existing.get_getter()) {
                                ctx.throw_type_error("Cannot change getter of non-configurable property '" + prop_name + "'");
                                return Value();
                            }
                            if (prop_desc.has_setter() && prop_desc.get_setter() != existing.get_setter()) {
                                ctx.throw_type_error("Cannot change setter of non-configurable property '" + prop_name + "'");
                                return Value();
                            }
                        }
                    }
                }

                // Brand-new property (not existing): fill spec-default false for any
                // unspecified attribute so subsequent SameValue/writable checks work.
                // Skipped for Proxy: has_own_property would check the unrelated "has" trap instead.
                if (obj->get_type() != Object::ObjectType::Proxy && !obj->has_own_property(prop_name)) {
                    if (!prop_desc.has_configurable()) prop_desc.set_configurable(false);
                    if (!prop_desc.has_enumerable())   prop_desc.set_enumerable(false);
                    if (prop_desc.is_data_descriptor() && !prop_desc.has_writable())
                        prop_desc.set_writable(false);
                }

                bool success;
                if (obj->get_type() == Object::ObjectType::Proxy) {
                    success = static_cast<Proxy*>(obj)->define_property_trap(from_prop_key(prop_name), prop_desc);
                } else {
                    success = obj->set_property_descriptor(prop_name, prop_desc);
                }
                if (!success) {
                    if (!ctx.has_exception()) ctx.throw_type_error("Cannot define property");
                    return Value();
                }
            }

            return args[0];
        }, 3);
    object_constructor->set_property("defineProperty", Value(defineProperty_fn.release()), PropertyAttributes::BuiltinFunction);

    auto getOwnPropertyNames_fn = ObjectFactory::create_native_function("getOwnPropertyNames",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, args.empty() ? Value() : args[0]);
            if (!obj) return Value();
            auto result = ObjectFactory::create_array();
            Engine::fixup_new_array_realm(result.get(), home_ctx);

            std::vector<std::string> props;
            if (obj->get_type() == Object::ObjectType::Proxy) {
                try {
                    props = static_cast<Proxy*>(obj)->own_keys_trap();
                } catch (const std::runtime_error&) {
                    if (!ctx.has_exception()) ctx.throw_type_error("'ownKeys' proxy invariant violated");
                    return Value();
                }
                if (ctx.has_exception()) return Value();
            } else {
                props = obj->get_own_property_keys();
            }
            uint32_t result_index = 0;
            for (size_t i = 0; i < props.size(); i++) {
                // Skip symbol-keyed properties
                if (Symbol::is_symbol_key(props[i])) continue;
                result->set_element(result_index++, Value(props[i]));
            }
            result->set_property("length", Value(static_cast<double>(result_index)));

            return Value(result.release());
        }, 1);
    object_constructor->set_property("getOwnPropertyNames", Value(getOwnPropertyNames_fn.release()), PropertyAttributes::BuiltinFunction);

    // ES6: Object.getOwnPropertySymbols
    auto getOwnPropertySymbols_fn = ObjectFactory::create_native_function("getOwnPropertySymbols",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, args.empty() ? Value() : args[0]);
            if (!obj) return Value();
            auto result = ObjectFactory::create_array();
            Engine::fixup_new_array_realm(result.get(), home_ctx);
            std::vector<std::string> props;
            if (obj->get_type() == Object::ObjectType::Proxy) {
                props = static_cast<Proxy*>(obj)->own_keys_trap();
                if (ctx.has_exception()) return Value();
            } else {
                props = obj->get_own_property_keys();
            }
            uint32_t idx = 0;
            for (const auto& key : props) {
                if (Symbol::is_symbol_key(key)) {
                    Symbol* sym = Symbol::find_by_property_key(key);
                    if (sym) {
                        result->set_element(idx++, Value(sym));
                    }
                }
            }
            result->set_property("length", Value(static_cast<double>(idx)));
            return Value(result.release());
        }, 1);
    object_constructor->set_property("getOwnPropertySymbols", Value(getOwnPropertySymbols_fn.release()), PropertyAttributes::BuiltinFunction);

    auto defineProperties_fn = ObjectFactory::create_native_function("defineProperties",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() < 2) {
                ctx.throw_type_error("Object.defineProperties requires 2 arguments");
                return Value();
            }

            // (A function is an object: a class is given its static members this way.)
            if (!args[0].is_object() && !args[0].is_function()) {
                ctx.throw_type_error("Object.defineProperties called on non-object");
                return Value();
            }

            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
            if (!Function::materialize_lazy_stubs(ctx, obj)) return Value();

            // ToObject only throws for null/undefined; other primitives box into a wrapper
            // with no own enumerable properties, so the loop below just does nothing.
            if (args[1].is_null() || args[1].is_undefined()) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }
            if (!args[1].is_object() && !args[1].is_function()) {
                return args[0];
            }

            Object* properties = args[1].is_function()
                ? static_cast<Object*>(args[1].as_function()) : args[1].as_object();
            std::vector<std::string> prop_names;
            if (properties->get_type() == Object::ObjectType::Proxy) {
                for (const auto& key : static_cast<Proxy*>(properties)->own_keys_trap()) {
                    if (properties->get_property_descriptor(key).is_enumerable()) {
                        prop_names.push_back(key);
                    }
                }
            } else {
                prop_names = properties->get_enumerable_keys();
            }

            for (const auto& prop_name : prop_names) {
                Value descriptor_val = properties->get_property(prop_name);
                if (ctx.has_exception()) return Value();
                if (!descriptor_val.is_object() && !descriptor_val.is_function()) {
                    ctx.throw_type_error("Property description must be an object");
                    return Value();
                }

                Object* desc = descriptor_val.is_function()
                    ? static_cast<Object*>(descriptor_val.as_function()) : descriptor_val.as_object();
                PropertyDescriptor prop_desc;

                if (desc->has_property("get")) {
                    Value getter = desc->get_property("get");
                    if (ctx.has_exception()) return Value();
                    if (getter.is_undefined()) {
                        prop_desc.set_getter(nullptr); // marks as accessor descriptor
                    } else if (!getter.is_function()) {
                        ctx.throw_type_error("Property descriptor getter must be callable");
                        return Value();
                    } else {
                        prop_desc.set_getter(getter.as_object());
                    }
                }
                if (desc->has_property("set")) {
                    Value setter = desc->get_property("set");
                    if (ctx.has_exception()) return Value();
                    if (setter.is_undefined()) {
                        prop_desc.set_setter(nullptr); // marks as accessor descriptor
                    } else if (!setter.is_function()) {
                        ctx.throw_type_error("Property descriptor setter must be callable");
                        return Value();
                    } else {
                        prop_desc.set_setter(setter.as_object());
                    }
                }

                if (desc->has_property("value")) {
                    prop_desc.set_value(desc->get_property("value"));
                    if (ctx.has_exception()) return Value();
                }
                if (desc->has_property("writable")) {
                    prop_desc.set_writable(desc->get_property("writable").to_boolean());
                    if (ctx.has_exception()) return Value();
                }
                if (desc->has_property("enumerable")) {
                    prop_desc.set_enumerable(desc->get_property("enumerable").to_boolean());
                    if (ctx.has_exception()) return Value();
                }
                if (desc->has_property("configurable")) {
                    prop_desc.set_configurable(desc->get_property("configurable").to_boolean());
                    if (ctx.has_exception()) return Value();
                }

                bool has_accessor = desc->has_property("get") || desc->has_property("set");
                bool has_data = desc->has_own_property("value") || desc->has_own_property("writable");
                if (has_accessor && has_data) {
                    ctx.throw_type_error("Invalid property descriptor: cannot combine get/set with value/writable");
                    return Value();
                }

                if (!obj->has_own_property(prop_name)) {
                    if (!prop_desc.has_configurable()) prop_desc.set_configurable(false);
                    if (!prop_desc.has_enumerable())   prop_desc.set_enumerable(false);
                    if (prop_desc.is_data_descriptor() && !prop_desc.has_writable())
                        prop_desc.set_writable(false);
                }

                bool ok = obj->set_property_descriptor(prop_name, prop_desc);
                if (!ok && !ctx.has_exception()) {
                    ctx.throw_type_error("Cannot define property '" + prop_name + "'");
                    return Value();
                }
                if (ctx.has_exception()) return Value();
            }

            return args[0];
        }, 2);
    object_constructor->set_property("defineProperties", Value(defineProperties_fn.release()), PropertyAttributes::BuiltinFunction);

    auto getOwnPropertyDescriptors_fn = ObjectFactory::create_native_function("getOwnPropertyDescriptors",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, args.empty() ? Value() : args[0]);
            if (!obj) return Value();
            if (!Function::materialize_lazy_stubs(ctx, obj)) return Value();
            auto result = ObjectFactory::create_object();
            Engine::fixup_new_object_realm(result.get(), home_ctx);

            bool is_proxy = obj->get_type() == Object::ObjectType::Proxy;
            std::vector<std::string> prop_names;
            if (is_proxy) {
                prop_names = static_cast<Proxy*>(obj)->own_keys_trap();
            } else {
                prop_names = obj->get_own_property_keys();
            }
            if (ctx.has_exception()) return Value();

            bool is_regexp = !is_proxy && obj->get_type() == Object::ObjectType::RegExp;
            for (const auto& prop_name : prop_names) {
                // Filter internal implementation properties (not user-visible)
                if (Object::is_internal_key(prop_name) || Object::is_marker_key(prop_name)) continue;
                if (is_regexp && (prop_name == "source" || prop_name == "global" || prop_name == "ignoreCase" ||
                    prop_name == "multiline" || prop_name == "dotAll" || prop_name == "unicode" ||
                    prop_name == "unicodeSets" || prop_name == "sticky" || prop_name == "flags" ||
                    prop_name == "__pattern__" || prop_name == "__flags__")) continue;
                PropertyDescriptor desc = is_proxy
                    ? static_cast<Proxy*>(obj)->get_own_property_descriptor_trap(from_prop_key(prop_name))
                    : obj->get_property_descriptor(prop_name);
                if (ctx.has_exception()) return Value();
                if (!desc.is_data_descriptor() && !desc.is_accessor_descriptor()) continue;
                auto descriptor = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(descriptor.get(), home_ctx);

                if (desc.is_data_descriptor()) {
                    descriptor->set_property("value", desc.get_value());
                    descriptor->set_property("writable", Value(desc.is_writable()));
                    descriptor->set_property("enumerable", Value(desc.is_enumerable()));
                    descriptor->set_property("configurable", Value(desc.is_configurable()));
                } else if (desc.is_accessor_descriptor()) {
                    if (desc.has_getter()) {
                        descriptor->set_property("get", Value(desc.get_getter()));
                    } else {
                        descriptor->set_property("get", Value());
                    }
                    if (desc.has_setter()) {
                        descriptor->set_property("set", Value(desc.get_setter()));
                    } else {
                        descriptor->set_property("set", Value());
                    }
                    descriptor->set_property("enumerable", Value(desc.is_enumerable()));
                    descriptor->set_property("configurable", Value(desc.is_configurable()));
                } else {
                    Value prop_value = obj->get_property(prop_name);
                    descriptor->set_property("value", prop_value);
                    descriptor->set_property("writable", Value(true));
                    descriptor->set_property("enumerable", Value(true));
                    descriptor->set_property("configurable", Value(true));
                }

                result->set_property(prop_name, Value(descriptor.release()));
            }

            return Value(result.release());
        }, 1);
    object_constructor->set_property("getOwnPropertyDescriptors", Value(getOwnPropertyDescriptors_fn.release()), PropertyAttributes::BuiltinFunction);

    // TypedArray [[PreventExtensions]] returns false for views over a resizable
    // buffer (their index set can still change), so seal/freeze/preventExtensions throw.
    auto rejects_prevent_extensions = [](Object* obj) -> bool {
        // A legacy platform object's [[PreventExtensions]] answers false as well, and an exotic one decides.
        if (DOMObject::rejects_prevent_extensions(obj)) return true;
        bool exotic_result = true;
        if (DOMObject::exotic_prevent_extensions(obj, exotic_result)) return !exotic_result;
        if (!obj->is_typed_array()) return false;
        ArrayBuffer* buf = static_cast<TypedArrayBase*>(obj)->buffer();
        return buf && buf->is_resizable();
    };

    auto seal_fn = ObjectFactory::create_native_function("seal",
        [rejects_prevent_extensions](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) return Value();
            if (!args[0].is_object() && !args[0].is_function()) return args[0];
            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
            if (rejects_prevent_extensions(obj)) {
                ctx.throw_type_error("Cannot seal a typed array backed by a resizable buffer");
                return Value();
            }
            if (!Function::materialize_lazy_stubs(ctx, obj)) return Value();
            if (obj->get_type() == Object::ObjectType::Proxy) {
                Proxy* proxy = static_cast<Proxy*>(obj);
                bool ok = proxy->prevent_extensions_trap();
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Object.seal: preventExtensions returned false"); return Value(); }
                // SetIntegrityLevel(O, "sealed"): configurable:false on every own key (no writable change).
                std::vector<std::string> keys = proxy->own_keys_trap();
                if (ctx.has_exception()) return Value();
                for (const auto& key : keys) {
                    PropertyDescriptor desc;
                    desc.set_configurable(false);
                    proxy->define_property_trap(from_prop_key(key), desc);
                    if (ctx.has_exception()) return Value();
                }
            } else {
                obj->seal();
            }
            return args[0];
        }, 1);
    object_constructor->set_property("seal", Value(seal_fn.release()), PropertyAttributes::BuiltinFunction);

    auto freeze_fn = ObjectFactory::create_native_function("freeze",
        [rejects_prevent_extensions](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) return Value();
            if (!args[0].is_object() && !args[0].is_function()) return args[0];
            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
            if (rejects_prevent_extensions(obj)) {
                ctx.throw_type_error("Cannot freeze this object");
                return Value();
            }
            if (!Function::materialize_lazy_stubs(ctx, obj)) return Value();
            if (obj->get_type() == Object::ObjectType::Proxy) {
                Proxy* proxy = static_cast<Proxy*>(obj);
                bool ok = proxy->prevent_extensions_trap();
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Object.freeze: preventExtensions returned false"); return Value(); }
                std::vector<std::string> keys = proxy->own_keys_trap();
                if (ctx.has_exception()) return Value();
                for (const auto& key : keys) {
                    Value key_val = from_prop_key(key);
                    PropertyDescriptor current_desc = proxy->get_own_property_descriptor_trap(key_val);
                    if (ctx.has_exception()) return Value();
                    PropertyDescriptor desc;
                    desc.set_configurable(false);
                    if (current_desc.is_data_descriptor()) desc.set_writable(false);
                    proxy->define_property_trap(key_val, desc);
                    if (ctx.has_exception()) return Value();
                }
            } else if (obj->get_type() == Object::ObjectType::Custom) {
                // An exotic object decides for itself whether a property may be
                // redefined, and SetIntegrityLevel goes through that decision
                // rather than around it. A module namespace refuses every
                // redefinition, so it cannot be frozen at all.
                obj->prevent_extensions();
                for (const auto& key : obj->get_own_property_keys()) {
                    PropertyDescriptor current = obj->get_property_descriptor(key);
                    if (ctx.has_exception()) return Value();
                    PropertyDescriptor desc;
                    desc.set_configurable(false);
                    if (current.is_data_descriptor()) desc.set_writable(false);
                    bool defined = obj->set_property_descriptor(key, desc);
                    if (ctx.has_exception()) return Value();
                    if (!defined) {
                        ctx.throw_type_error("Cannot redefine property: " + key);
                        return Value();
                    }
                }
            } else {
                obj->freeze();
            }

            return args[0];
        }, 1);
    object_constructor->set_property("freeze", Value(freeze_fn.release()), PropertyAttributes::BuiltinFunction);

    auto preventExtensions_fn = ObjectFactory::create_native_function("preventExtensions",
        [rejects_prevent_extensions](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx;
            if (args.empty()) return Value();
            if (!args[0].is_object() && !args[0].is_function()) return args[0];

            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
            if (rejects_prevent_extensions(obj)) {
                ctx.throw_type_error("Cannot prevent extensions on this object");
                return Value();
            }
            if (!Function::materialize_lazy_stubs(ctx, obj)) return Value();
            if (obj->get_type() == Object::ObjectType::Proxy) {
                bool ok = static_cast<Proxy*>(obj)->prevent_extensions_trap();
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot prevent extensions"); return Value(); }
            } else {
                obj->prevent_extensions();
            }

            return args[0];
        }, 1);
    object_constructor->set_property("preventExtensions", Value(preventExtensions_fn.release()), PropertyAttributes::BuiltinFunction);

    auto isSealed_fn = ObjectFactory::create_native_function("isSealed",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) return Value(true);
            if (!args[0].is_object() && !args[0].is_function()) return Value(true);
            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
            if (obj->get_type() == Object::ObjectType::Proxy) {
                // TestIntegrityLevel("sealed") via proxy traps
                Proxy* proxy = static_cast<Proxy*>(obj);
                if (proxy->is_extensible_trap()) return Value(false);
                if (ctx.has_exception()) return Value();
                std::vector<std::string> keys = proxy->own_keys_trap();
                if (ctx.has_exception()) return Value();
                for (const auto& key : keys) {
                    PropertyDescriptor desc = proxy->get_own_property_descriptor_trap(from_prop_key(key));
                    if (ctx.has_exception()) return Value();
                    if (desc.is_configurable()) return Value(false);
                }
                return Value(true);
            }
            return Value(obj->is_sealed());
        }, 1);
    object_constructor->set_property("isSealed", Value(isSealed_fn.release()), PropertyAttributes::BuiltinFunction);

    auto isFrozen_fn = ObjectFactory::create_native_function("isFrozen",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) return Value(true);
            if (!args[0].is_object() && !args[0].is_function()) return Value(true);
            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
            if (obj->get_type() == Object::ObjectType::Proxy) {
                // TestIntegrityLevel("frozen") via proxy traps
                Proxy* proxy = static_cast<Proxy*>(obj);
                if (proxy->is_extensible_trap()) return Value(false);
                if (ctx.has_exception()) return Value();
                std::vector<std::string> keys = proxy->own_keys_trap();
                if (ctx.has_exception()) return Value();
                for (const auto& key : keys) {
                    PropertyDescriptor desc = proxy->get_own_property_descriptor_trap(from_prop_key(key));
                    if (ctx.has_exception()) return Value();
                    if (desc.is_configurable()) return Value(false);
                    if (desc.is_data_descriptor() && desc.is_writable()) return Value(false);
                }
                return Value(true);
            }
            return Value(obj->is_frozen());
        }, 1);
    object_constructor->set_property("isFrozen", Value(isFrozen_fn.release()), PropertyAttributes::BuiltinFunction);

    auto isExtensible_fn = ObjectFactory::create_native_function("isExtensible",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx;
            if (args.empty()) return Value(false);
            Object* obj = nullptr;
            if (args[0].is_object()) obj = args[0].as_object();
            else if (args[0].is_function()) obj = static_cast<Object*>(args[0].as_function());
            else return Value(false);
            if (obj->get_type() == Object::ObjectType::Proxy) {
                return Value(static_cast<Proxy*>(obj)->is_extensible_trap());
            }
            bool exotic_result = false;
            if (DOMObject::exotic_is_extensible(obj, exotic_result)) return Value(exotic_result);
            return Value(obj->is_extensible());
        }, 1);
    object_constructor->set_property("isExtensible", Value(isExtensible_fn.release()), PropertyAttributes::BuiltinFunction);

    auto hasOwn_fn = ObjectFactory::create_native_function("hasOwn",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, args.empty() ? Value() : args[0]);
            if (!obj) return Value();

            std::string prop_name = (args.size() < 2 ? Value() : args[1]).to_property_key();
            if (ctx.has_exception()) return Value();

            // HasOwnProperty uses [[GetOwnProperty]] -- the getOwnPropertyDescriptor trap, not "has".
            if (obj->get_type() == Object::ObjectType::Proxy) {
                PropertyDescriptor desc = static_cast<Proxy*>(obj)->get_own_property_descriptor_trap(from_prop_key(prop_name));
                if (ctx.has_exception()) return Value();
                return Value(desc.is_data_descriptor() || desc.is_accessor_descriptor());
            }
            return Value(obj->has_own_property(prop_name));
        }, 2);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    hasOwn_fn->mark_native_context_safe();
    object_constructor->set_property("hasOwn", Value(hasOwn_fn.release()), PropertyAttributes::BuiltinFunction);

    auto groupBy_fn = ObjectFactory::create_native_function("groupBy",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.size() < 2 || !args[1].is_function()) {
                ctx.throw_type_error("Object.groupBy requires a callback function");
                return Value();
            }
            Value items = args.empty() ? Value() : args[0];
            if (items.is_null() || items.is_undefined()) {
                ctx.throw_type_error("Object.groupBy requires an iterable");
                return Value();
            }
            Function* callback = args[1].as_function();

            // Result has null prototype per spec.
            auto result = ObjectFactory::create_object();
            result->initialize_prototype(nullptr);

            // Iterate via Symbol.iterator if available, else array-like.
            auto add_to_group = [&](const Value& element, double idx) -> bool {
                Value key_val = callback->call(ctx, {element, Value(idx)});
                if (ctx.has_exception()) return false;
                std::string key = key_val.to_property_key();
                if (ctx.has_exception()) return false;
                Value group = result->get_property(key);
                Object* group_array;
                if (group.is_object()) {
                    group_array = group.as_object();
                } else {
                    auto arr = ObjectFactory::create_array(0);
                    Engine::fixup_new_array_realm(arr.get(), home_ctx);
                    group_array = arr.get();
                    result->set_property(key, Value(arr.release()));
                }
                group_array->set_element(group_array->get_length(), element);
                return true;
            };

            Symbol* iter_sym = Symbol::get_well_known(Symbol::ITERATOR);
            bool used_iterator = false;
            if (iter_sym && (items.is_object() || items.is_function() || items.is_string())) {
                Object* src = items.is_function() ? static_cast<Object*>(items.as_function())
                    : items.is_object() ? items.as_object() : nullptr;
                if (src) {
                    Value iter_method = src->get_property(iter_sym->to_property_key());
                    if (ctx.has_exception()) return Value();
                    // groupBy only accepts iterables -- no array-like fallback.
                    // GetMethod: non-callable (incl. null) → TypeError; undefined → not iterable.
                    if (!iter_method.is_function()) {
                        if (!iter_method.is_undefined()) {
                            ctx.throw_type_error("items[Symbol.iterator] is not callable");
                        } else {
                            ctx.throw_type_error("items is not iterable");
                        }
                        return Value();
                    }
                    if (iter_method.is_function()) {
                        used_iterator = true;
                        Value iter_obj = iter_method.as_function()->call(ctx, {}, items);
                        if (ctx.has_exception()) return Value();
                        if (!iter_obj.is_object()) { ctx.throw_type_error("Iterator must be object"); return Value(); }
                        Object* iter = iter_obj.as_object();
                        Value next_fn = iter->get_property("next");
                        if (ctx.has_exception()) return Value();
                        if (!next_fn.is_function()) { ctx.throw_type_error("Iterator.next must be function"); return Value(); }
                        double idx = 0;
                        while (true) {
                            Value res = next_fn.as_function()->call(ctx, {}, iter_obj);
                            if (ctx.has_exception()) return Value();
                            if (!res.is_object()) { ctx.throw_type_error("Iterator result must be object"); return Value(); }
                            if (res.as_object()->get_property("done").to_boolean()) break;
                            Value el = res.as_object()->get_property("value");
                            if (ctx.has_exception()) return Value();
                            if (!add_to_group(el, idx++)) return Value();
                        }
                    }
                }
                if (!used_iterator && items.is_string()) {
                    std::string s = items.to_string();
                    double idx = 0;
                    size_t i = 0;
                    while (i < s.size()) {
                        unsigned char ch = static_cast<unsigned char>(s[i]);
                        size_t char_len = 1;
                        if (ch >= 0xF0) char_len = 4;
                        else if (ch >= 0xE0) char_len = 3;
                        else if (ch >= 0xC0) char_len = 2;
                        if (i + char_len > s.size()) char_len = 1;
                        if (!add_to_group(Value(s.substr(i, char_len)), idx++)) return Value();
                        i += char_len;
                    }
                    used_iterator = true;
                }
            }
            if (!used_iterator) {
                Object* al = (items.is_object() || items.is_function())
                    ? (items.is_function() ? static_cast<Object*>(items.as_function()) : items.as_object())
                    : nullptr;
                if (al) {
                    Value len_v = al->get_property("length");
                    if (ctx.has_exception()) return Value();
                    double len_d = len_v.to_number();
                    uint32_t len = static_cast<uint32_t>(std::isnan(len_d) || len_d < 0 ? 0.0
                        : len_d > 4294967295.0 ? 4294967295.0 : len_d);
                    for (uint32_t i = 0; i < len; i++) {
                        Value el = al->get_property(std::to_string(i));
                        if (ctx.has_exception()) return Value();
                        if (!add_to_group(el, (double)i)) return Value();
                    }
                }
            }

            return Value(result.release());
        }, 2);
    object_constructor->set_property("groupBy", Value(groupBy_fn.release()), PropertyAttributes::BuiltinFunction);

    auto object_prototype = ObjectFactory::create_object();

    auto proto_toString_fn = ObjectFactory::create_native_function("toString",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            return object_prototype_to_string(ctx, receiver);
        });

    PropertyDescriptor toString_name_desc(Value(std::string("toString")), PropertyAttributes::None);
    toString_name_desc.set_configurable(true);
    toString_name_desc.set_enumerable(false);
    toString_name_desc.set_writable(false);
    proto_toString_fn->set_property_descriptor("name", toString_name_desc);

    PropertyDescriptor toString_length_desc(Value(0.0), PropertyAttributes::Configurable);
    proto_toString_fn->set_property_descriptor("length", toString_length_desc);

    auto proto_hasOwnProperty_fn = ObjectFactory::create_native_function("hasOwnProperty",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // Spec: ToPropertyKey(P) happens BEFORE ToObject(this).
            std::string prop_name = (args.empty() ? Value() : args[0]).to_property_key();
            if (ctx.has_exception()) return Value();
            Object* this_obj = to_object_or_throw(ctx, receiver);
            if (!this_obj) return Value();
            if (this_obj->get_type() == Object::ObjectType::Proxy) {
                PropertyDescriptor desc = static_cast<Proxy*>(this_obj)->get_own_property_descriptor_trap(from_prop_key(prop_name));
                if (ctx.has_exception()) return Value();
                return Value(desc.is_data_descriptor() || desc.is_accessor_descriptor());
            }
            return Value(this_obj->has_own_property(prop_name));
        }, 1);

    PropertyDescriptor hasOwnProperty_name_desc(Value(std::string("hasOwnProperty")), PropertyAttributes::None);
    hasOwnProperty_name_desc.set_configurable(true);
    hasOwnProperty_name_desc.set_enumerable(false);
    hasOwnProperty_name_desc.set_writable(false);
    proto_hasOwnProperty_fn->set_property_descriptor("name", hasOwnProperty_name_desc);

    PropertyDescriptor hasOwnProperty_length_desc(Value(1.0), PropertyAttributes::Configurable);
    proto_hasOwnProperty_fn->set_property_descriptor("length", hasOwnProperty_length_desc);

    auto proto_isPrototypeOf_fn = ObjectFactory::create_native_function("isPrototypeOf",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // Spec step 1: if V is not an Object, return false BEFORE ToObject(this).
            if (args.empty() || !args[0].is_object_like()) {
                return Value(false);
            }
            Object* this_obj = to_object_or_throw(ctx, receiver);
            if (!this_obj) return Value();

            Object* obj = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();

            Object* current = obj->get_prototype();
            // Functions may not have [[Prototype]] set yet -- trigger lazy init
            if (!current && args[0].is_function()) {
                current = ObjectFactory::get_function_prototype();
                if (current) obj->set_prototype(current);
            }
            while (current) {
                if (current == this_obj) {
                    return Value(true);
                }
                current = current->get_prototype();
            }

            return Value(false);
        });

    PropertyDescriptor isPrototypeOf_name_desc(Value(std::string("isPrototypeOf")), PropertyAttributes::None);
    isPrototypeOf_name_desc.set_configurable(true);
    isPrototypeOf_name_desc.set_enumerable(false);
    isPrototypeOf_name_desc.set_writable(false);
    proto_isPrototypeOf_fn->set_property_descriptor("name", isPrototypeOf_name_desc);

    PropertyDescriptor isPrototypeOf_length_desc(Value(1.0), PropertyAttributes::Configurable);
    isPrototypeOf_length_desc.set_enumerable(false);
    isPrototypeOf_length_desc.set_writable(false);
    proto_isPrototypeOf_fn->set_property_descriptor("length", isPrototypeOf_length_desc);

    auto proto_propertyIsEnumerable_fn = ObjectFactory::create_native_function("propertyIsEnumerable",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            if (args.empty()) {
                return Value(false);
            }

            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) {
                ctx.throw_type_error("propertyIsEnumerable called on null or undefined");
                return Value(false);
            }

            std::string prop_name = args[0].to_property_key();
            if (ctx.has_exception()) return Value(false);

            // this_obj->has_own_property would call the unrelated "has" trap for a Proxy.
            if (this_obj->get_type() == Object::ObjectType::Proxy) {
                PropertyDescriptor desc = static_cast<Proxy*>(this_obj)->get_own_property_descriptor_trap(from_prop_key(prop_name));
                if (ctx.has_exception()) return Value(false);
                return Value((desc.is_data_descriptor() || desc.is_accessor_descriptor()) && desc.is_enumerable());
            }
            if (!this_obj->has_own_property(prop_name)) {
                return Value(false);
            }

            PropertyDescriptor desc = this_obj->get_property_descriptor(prop_name);
            return Value(desc.is_enumerable());
        }, 1);

    PropertyDescriptor propertyIsEnumerable_name_desc(Value(std::string("propertyIsEnumerable")), PropertyAttributes::None);
    propertyIsEnumerable_name_desc.set_configurable(true);
    propertyIsEnumerable_name_desc.set_enumerable(false);
    propertyIsEnumerable_name_desc.set_writable(false);
    proto_propertyIsEnumerable_fn->set_property_descriptor("name", propertyIsEnumerable_name_desc);

    PropertyDescriptor propertyIsEnumerable_length_desc(Value(1.0), PropertyAttributes::Configurable);
    propertyIsEnumerable_length_desc.set_enumerable(false);
    propertyIsEnumerable_length_desc.set_writable(false);
    proto_propertyIsEnumerable_fn->set_property_descriptor("length", propertyIsEnumerable_length_desc);

    auto proto_valueOf_fn = ObjectFactory::create_native_function("valueOf",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            Object* this_obj = to_object_or_throw(ctx, receiver);
            if (!this_obj) return Value();
            return Value(this_obj);
        }, 0);
    // Reads and computes only: the context is used for the receiver,
    // argument coercion and throwing, never stored.
    proto_valueOf_fn->mark_native_context_safe();

    // (Their intrinsic numbers let the interpreter know a plain object's conversion to a primitive without calling them: see binary_slow.)
    proto_toString_fn->set_intrinsic(5);
    proto_valueOf_fn->set_intrinsic(6);
    object_prototype->set_property("toString", Value(proto_toString_fn.release()), PropertyAttributes::BuiltinFunction);
    object_prototype->set_property("valueOf", Value(proto_valueOf_fn.release()), PropertyAttributes::BuiltinFunction);
    object_prototype->set_property("hasOwnProperty", Value(proto_hasOwnProperty_fn.release()), PropertyAttributes::BuiltinFunction);
    object_prototype->set_property("isPrototypeOf", Value(proto_isPrototypeOf_fn.release()), PropertyAttributes::BuiltinFunction);
    object_prototype->set_property("propertyIsEnumerable", Value(proto_propertyIsEnumerable_fn.release()), PropertyAttributes::BuiltinFunction);

    auto obj_toLocaleString_fn = ObjectFactory::create_native_function("toLocaleString",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            // Invoke(O, "toString"): GetV boxes only for the method lookup; Call binds
            // `this` to the ORIGINAL value O (e.g. a primitive boolean), not the boxed copy --
            // otherwise an overridden Boolean.prototype.toString sees `this` as an object.
            Value this_val = receiver;
            Object* this_obj = to_object_or_throw(ctx, this_val);
            if (!this_obj) return Value();
            Value toString_method = get_v(ctx, this_obj, this_val, "toString");
            if (ctx.has_exception()) return Value();
            if (toString_method.is_function()) {
                return toString_method.as_function()->call(ctx, {}, this_val);
            }
            return Value(this_obj);
        });
    object_prototype->set_property("toLocaleString", Value(obj_toLocaleString_fn.release()), PropertyAttributes::BuiltinFunction);

    Object* object_proto_ptr = object_prototype.get();
    ObjectFactory::set_object_prototype(object_proto_ptr);

    PropertyDescriptor object_proto_ctor_desc(Value(object_constructor.get()),
        static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));
    object_proto_ptr->set_property_descriptor("constructor", object_proto_ctor_desc);

    // ES6 Annex B: Object.prototype.__proto__ accessor property
    auto proto_getter = ObjectFactory::create_native_function("get __proto__",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            Object* this_obj = to_object_or_throw(ctx, receiver);
            if (!this_obj) return Value();
            Object* proto = this_obj->get_prototype();
            DOMObject::exotic_get_prototype_of(this_obj, proto);
            if (ctx.has_exception()) return Value();
            return proto ? Value(proto) : Value::null();
        }, 0);
    auto proto_setter = ObjectFactory::create_native_function("set __proto__",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Value this_val = receiver;
            if (this_val.is_undefined() || this_val.is_null()) {
                ctx.throw_type_error("Cannot set __proto__ on undefined or null");
                return Value();
            }
            if (!this_val.is_object() && !this_val.is_function()) return Value(); // primitives: no-op
            Object* this_obj = this_val.is_function()
                ? static_cast<Object*>(this_val.as_function()) : this_val.as_object();
            if (args.empty() || (!args[0].is_object() && !args[0].is_function() && !args[0].is_null()))
                return Value(); // non-object, non-null: no-op per spec
            Object* new_proto = args[0].is_null() ? nullptr
                : (args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object());

            bool ok;
            if (this_obj->get_type() == Object::ObjectType::Proxy) {
                // [[SetPrototypeOf]] dispatches entirely to the trap -- no separate extensibility/cycle check here.
                ok = static_cast<Proxy*>(this_obj)->set_prototype_of_trap(new_proto);
                if (ctx.has_exception()) return Value();
            } else {
                ok = ordinary_set_prototype_of(this_obj, new_proto);
            }
            if (!ok) { ctx.throw_type_error("Cannot set __proto__"); return Value(); }
            return Value();
        }, 1);
    PropertyDescriptor proto_desc;
    proto_desc.set_getter(proto_getter.release());
    proto_desc.set_setter(proto_setter.release());
    proto_desc.set_enumerable(false);
    proto_desc.set_configurable(true);
    object_proto_ptr->set_property_descriptor("__proto__", proto_desc);

    // ES2017 Annex B: Object.prototype.__defineGetter__ / __defineSetter__
    auto define_getter_fn = ObjectFactory::create_native_function("__defineGetter__",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // get_this_binding() returns nullptr when this was null/undefined (see Function::call)
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }
            if (args.size() < 2 || !args[1].is_function()) {
                ctx.throw_type_error("__defineGetter__: getter must be a function");
                return Value();
            }
            std::string key = args[0].to_property_key();
            PropertyDescriptor desc;
            desc.set_getter(args[1].as_function());
            desc.set_enumerable(true);
            desc.set_configurable(true);
            bool ok = (this_obj->get_type() == Object::ObjectType::Proxy)
                ? static_cast<Proxy*>(this_obj)->define_property_trap(from_prop_key(key), desc)
                : this_obj->set_property_descriptor(key, desc);
            if (!ok && !ctx.has_exception()) ctx.throw_type_error("Cannot define getter");
            if (ctx.has_exception()) return Value();
            return Value();
        }, 2);

    auto define_setter_fn = ObjectFactory::create_native_function("__defineSetter__",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // get_this_binding() returns nullptr when this was null/undefined (see Function::call)
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) {
                ctx.throw_type_error("Cannot convert undefined or null to object");
                return Value();
            }
            if (args.size() < 2 || !args[1].is_function()) {
                ctx.throw_type_error("__defineSetter__: setter must be a function");
                return Value();
            }
            std::string key = args[0].to_property_key();
            PropertyDescriptor desc;
            desc.set_setter(args[1].as_function());
            desc.set_enumerable(true);
            desc.set_configurable(true);
            bool ok = (this_obj->get_type() == Object::ObjectType::Proxy)
                ? static_cast<Proxy*>(this_obj)->define_property_trap(from_prop_key(key), desc)
                : this_obj->set_property_descriptor(key, desc);
            if (!ok && !ctx.has_exception()) ctx.throw_type_error("Cannot define setter");
            if (ctx.has_exception()) return Value();
            return Value();
        }, 2);

    PropertyAttributes define_getter_setter_attrs = static_cast<PropertyAttributes>(
        PropertyAttributes::Writable | PropertyAttributes::Configurable);
    object_proto_ptr->set_property_descriptor("__defineGetter__",
        PropertyDescriptor(Value(define_getter_fn.release()), define_getter_setter_attrs));
    object_proto_ptr->set_property_descriptor("__defineSetter__",
        PropertyDescriptor(Value(define_setter_fn.release()), define_getter_setter_attrs));

    // ES2017 Annex B: Object.prototype.__lookupGetter__ / __lookupSetter__
    auto lookup_getter_fn = ObjectFactory::create_native_function("__lookupGetter__",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, receiver);
            if (!obj) return Value();
            if (args.empty()) return Value();
            std::string key = args[0].to_property_key();
            if (ctx.has_exception()) return Value();
            if (!key.empty() && key[0] == '#') return Value();  // private names: never observable via Annex B lookup
            Object* cur = obj;
            while (cur) {
                if (!Function::materialize_lazy_stub(ctx, cur, key)) return Value();
                PropertyDescriptor d = (cur->get_type() == Object::ObjectType::Proxy)
                    ? static_cast<Proxy*>(cur)->get_own_property_descriptor_trap(from_prop_key(key))
                    : cur->get_property_descriptor(key);
                if (ctx.has_exception()) return Value();
                if (d.is_accessor_descriptor() && d.has_getter())
                    return d.get_getter() ? Value(d.get_getter()) : Value();
                // Non-generic descriptor found here -- stop (not cur->has_own_property, which for a Proxy walks too far).
                if (!d.is_generic_descriptor()) break;
                // Virtual call so a Proxy's getPrototypeOf trap actually fires.
                cur = cur->get_prototype();
                if (ctx.has_exception()) return Value();
            }
            return Value();
        }, 1);
    auto lookup_setter_fn = ObjectFactory::create_native_function("__lookupSetter__",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* obj = to_object_or_throw(ctx, receiver);
            if (!obj) return Value();
            if (args.empty()) return Value();
            std::string key = args[0].to_property_key();
            if (ctx.has_exception()) return Value();
            if (!key.empty() && key[0] == '#') return Value();  // private names: never observable via Annex B lookup
            Object* cur = obj;
            while (cur) {
                if (!Function::materialize_lazy_stub(ctx, cur, key)) return Value();
                PropertyDescriptor d = (cur->get_type() == Object::ObjectType::Proxy)
                    ? static_cast<Proxy*>(cur)->get_own_property_descriptor_trap(from_prop_key(key))
                    : cur->get_property_descriptor(key);
                if (ctx.has_exception()) return Value();
                if (d.is_accessor_descriptor() && d.has_setter())
                    return d.get_setter() ? Value(d.get_setter()) : Value();
                // Non-generic descriptor found here -- stop (not cur->has_own_property, which for a Proxy walks too far).
                if (!d.is_generic_descriptor()) break;
                // Virtual call so a Proxy's getPrototypeOf trap actually fires.
                cur = cur->get_prototype();
                if (ctx.has_exception()) return Value();
            }
            return Value();
        }, 1);
    object_proto_ptr->set_property_descriptor("__lookupGetter__",
        PropertyDescriptor(Value(lookup_getter_fn.release()), define_getter_setter_attrs));
    object_proto_ptr->set_property_descriptor("__lookupSetter__",
        PropertyDescriptor(Value(lookup_setter_fn.release()), define_getter_setter_attrs));

    // Mark Object.prototype as an immutable-prototype exotic object (ES 10.4.7).
    object_proto_ptr->set_internal_slot("__immutableProto__", Value(true));
    object_constructor->set_property("prototype", Value(object_prototype.release()), PropertyAttributes::None);

    ctx.register_built_in_object("Object", object_constructor.release());
}

} // namespace Quanta
