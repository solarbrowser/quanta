/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/DOMObject.h"
#include <span>
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/TypedArray.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/parser/AST.h"
#include <iostream>
#include <algorithm>
#include <unordered_set>
#include <cstdlib>

namespace Quanta {

// A property key as a trap sees it: a symbol is the Symbol, not the string it is stored under.
static Value trap_key(const std::string& key) {
    if (Symbol::is_symbol_key(key)) {
        if (Symbol* sym = Symbol::find_by_property_key(key)) return Value(sym);
    }
    return Value(key);
}

// A proxy's target may itself be a proxy, whose own object has no extensibility flag or own
// properties of its own: ask it through its traps, as [[IsExtensible]] and [[GetOwnProperty]] do.
static bool extensible_through_traps(Object* target) {
    return target->get_type() == Object::ObjectType::Proxy
        ? static_cast<Proxy*>(target)->is_extensible_trap() : target->is_extensible();
}

// [[GetOwnProperty]] of the target: whether it has the property, and if so its descriptor.
static bool target_own_property(Object* target, const std::string& key, PropertyDescriptor* desc = nullptr) {
    if (target->get_type() == Object::ObjectType::Proxy) {
        PropertyDescriptor found = static_cast<Proxy*>(target)->get_own_property_descriptor_trap(trap_key(key));
        if (desc) *desc = found;
        return found.is_data_descriptor() || found.is_accessor_descriptor();
    }
    if (!target->has_own_property(key)) return false;
    if (desc) *desc = target->get_property_descriptor(key);
    return true;
}




void Proxy::trace(Visitor& v) {
    Object::trace_default(v);
    v.visit_object(target_);
    v.visit_object(handler_);
}


// CreateArrayFromList's array is created in the CURRENT realm -- ObjectFactory::create_array
// stamped it with the thread_local "last realm set up" Array.prototype, which is wrong once
// 2+ realms exist. Free in the (overwhelmingly common) single/no-realm case.
static void fixup_array_realm(Object* array, Context* ctx) {
    if (!ctx || !Engine::multi_engine()) return;
    if (Object* realm_proto = Engine::get_realm_intrinsic_prototype(ctx, "Array")) {
        array->initialize_prototype_of_new(realm_proto);
    }
}

// Same as fixup_array_realm, for ObjectCreate(%ObjectPrototype%) call sites
// (e.g. FromPropertyDescriptor) that must use the CURRENT realm's own
// %Object.prototype%, not whichever realm's thread_local cache is live.
static void fixup_object_realm(Object* obj, Context* ctx) {
    if (!ctx || !Engine::multi_engine()) return;
    if (Object* realm_proto = Engine::get_realm_intrinsic_prototype(ctx, "Object")) {
        obj->initialize_prototype_of_new(realm_proto);
    }
}

// Helper: convert a Value key (possibly Symbol) to a property key string
static std::string to_prop_key(const Value& key) {
    if (key.is_symbol()) return key.as_symbol()->to_property_key();
    return key.to_string();
}

// OrdinarySet(O, P, V, Receiver), defined further below -- forward declared for set_trap's use.
// Not static: super's [[Set]] in member.cpp is the same algorithm with Receiver = this.
bool ordinary_set_with_receiver(Object* O, const std::string& key, const Value& value, Object* receiver, Context& ctx);
// from_prop_key is defined further below; forward-declared for ordinary_get_with_receiver's use.
static Value from_prop_key(const std::string& key);

// OrdinaryGet(O, P, Receiver): walks O's prototype chain, calls accessors with receiver as `this`.
static Value ordinary_get_with_receiver(Object* O, const std::string& key, Object* receiver) {
    PropertyDescriptor desc = O->get_property_descriptor(key);
    if (desc.is_data_descriptor()) return desc.get_value();
    if (desc.is_accessor_descriptor()) {
        Function* getter = desc.get_getter() ? as_function(desc.get_getter()) : nullptr;
        if (!getter) return Value();
        Context* ctx = Object::current_context_;
        if (!ctx) return Value();
        return getter->call(*ctx, {}, receiver ? Value(receiver) : Value());
    }
    Object* proto = O->get_prototype();
    if (!proto) return Value();
    if (proto->get_type() == Object::ObjectType::Proxy) {
        return static_cast<Proxy*>(proto)->get_trap(from_prop_key(key), receiver ? Value(receiver) : Value());
    }
    return ordinary_get_with_receiver(proto, key, receiver);
}

// Helper: create Value from internal property key string, restoring actual Symbol objects.
static Value from_prop_key(const std::string& key) {
    if (Symbol::is_symbol_key(key)) {
        if (Symbol* sym = Symbol::find_by_property_key(key)) return Value(sym);
    }
    return Value(key);
}

// IsCallable(target): recurses through nested Proxy targets, since [[Call]] existence is static.
static bool target_callable(Object* target) {
    if (!target) return false;
    if (target->get_type() == Object::ObjectType::Proxy) return static_cast<Proxy*>(target)->target_was_callable();
    return target->is_function();
}

// OrdinarySetPrototypeOf: same-value short-circuit, extensibility check, then cycle detection.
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

Proxy::Proxy(Object* target, Object* handler)
    : Object(ObjectType::Proxy), target_(target), handler_(handler),
      target_was_callable_(target_callable(target)) {
    Object::note_proxy_made();
}

Function* Proxy::get_trap_method(const char* name) const {
    if (!handler_) return nullptr;
    Value trap = handler_->get_property(name);
    if (trap.is_undefined() || trap.is_null()) return nullptr;
    if (!trap.is_function()) {
        if (Object::current_context_) {
            Object::current_context_->throw_type_error(std::string("Proxy trap \"") + name + "\" is not callable");
        }
        return nullptr;
    }
    return trap.as_function();
}

Value Proxy::get_trap(const Value& key) {
    return get_trap(key, Value(static_cast<Object*>(this)));
}

Value Proxy::get_trap(const Value& key, const Value& receiver) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'get' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("get");
    if (Object::current_context_ && Object::current_context_->has_exception()) return Value();

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        Value result = ctx ? trap_fn->call(*ctx, {Value(target_), key, receiver}, Value(handler_))
                            : target_->get_property(key.to_string());
        // A trap that throws is the whole result: the invariants below only judge a value.
        if (ctx && ctx->has_exception()) return Value();
        // The trap may have revoked this proxy itself (target_ now null) -- skip the
        // invariant checks below, which read target_.
        if (is_revoked()) return result;
        // Invariant: non-writable, non-configurable data property => result must equal target value
        std::string key_str = to_prop_key(key);
        PropertyDescriptor target_desc = target_->get_property_descriptor(key_str);
        if (target_desc.is_data_descriptor() && !target_desc.is_writable() && !target_desc.is_configurable()) {
            Value tval = target_desc.get_value();
            bool same = (result.is_undefined() && tval.is_undefined()) ||
                        (result.is_null() && tval.is_null()) ||
                        (result.is_number() && tval.is_number() && result.as_number() == tval.as_number()) ||
                        (result.is_string() && tval.is_string() && result.to_string() == tval.to_string()) ||
                        (result.is_boolean() && tval.is_boolean() && result.to_boolean() == tval.to_boolean()) ||
                        (result.is_object() && tval.is_object() && result.as_object() == tval.as_object()) ||
                        (result.is_function() && tval.is_function() && result.as_function() == tval.as_function());
            if (!same) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'get' proxy invariant violated: non-writable non-configurable property");
                throw std::runtime_error("TypeError: 'get' proxy invariant violated: non-writable non-configurable property");
            }
        }
        // Invariant: non-configurable accessor without an actual getter function => result must be undefined.
        if (target_desc.is_accessor_descriptor() && !target_desc.is_configurable() && !target_desc.get_getter()) {
            if (!result.is_undefined()) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'get' proxy invariant violated: non-configurable accessor without getter");
                throw std::runtime_error("TypeError: 'get' proxy invariant violated: non-configurable accessor without getter");
            }
        }
        return result;
    }

    // No get trap: forward target.[[Get]](P, Receiver) preserving the receiver for accessor `this`.
    Object* recv = receiver.is_function() ? static_cast<Object*>(receiver.as_function())
                 : receiver.is_object() ? receiver.as_object() : nullptr;
    if (target_->get_type() == ObjectType::Proxy) {
        return static_cast<Proxy*>(target_)->get_trap(key, receiver);
    }
    return ordinary_get_with_receiver(target_, to_prop_key(key), recv);
}

bool Proxy::set_trap(const Value& key, const Value& value) {
    return set_trap(key, value, Value(static_cast<Object*>(this)));
}

bool Proxy::set_trap(const Value& key, const Value& value, const Value& receiver) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'set' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("set");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        bool result = ctx ? trap_fn->call(*ctx, {Value(target_), key, value, receiver}, Value(handler_)).to_boolean()
                           : target_->set_property(key.to_string(), value);
        if (ctx && ctx->has_exception()) return false;
        if (result) {
            // Invariant: non-writable, non-configurable data property => new value must equal existing
            std::string key_str = to_prop_key(key);
            PropertyDescriptor target_desc = target_->get_property_descriptor(key_str);
            if (target_desc.is_data_descriptor() && !target_desc.is_writable() && !target_desc.is_configurable()) {
                Value tval = target_desc.get_value();
                bool same = (value.is_undefined() && tval.is_undefined()) ||
                            (value.is_null() && tval.is_null()) ||
                            (value.is_number() && tval.is_number() && value.as_number() == tval.as_number()) ||
                            (value.is_string() && tval.is_string() && value.to_string() == tval.to_string()) ||
                            (value.is_boolean() && tval.is_boolean() && value.to_boolean() == tval.to_boolean()) ||
                            (value.is_object() && tval.is_object() && value.as_object() == tval.as_object()) ||
                            (value.is_function() && tval.is_function() && value.as_function() == tval.as_function());
                if (!same) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'set' proxy invariant violated: non-writable non-configurable property");
                    throw std::runtime_error("TypeError: 'set' proxy invariant violated: non-writable non-configurable property");
                }
            }
            // Invariant: non-configurable accessor without an actual setter function => cannot set.
            if (target_desc.is_accessor_descriptor() && !target_desc.is_configurable() && !target_desc.get_setter()) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'set' proxy invariant violated: non-configurable accessor without setter");
                throw std::runtime_error("TypeError: 'set' proxy invariant violated: non-configurable accessor without setter");
            }
        }
        return result;
    }

    // No set trap: delegate to target.[[Set]](P, V, Receiver) -- OrdinarySet against the real receiver.
    std::string key_str = to_prop_key(key);
    Context* ctx = Object::current_context_;
    if (!ctx) { target_->set_property(key_str, value); return true; }
    Object* receiver_obj = receiver.is_function() ? static_cast<Object*>(receiver.as_function())
                          : receiver.is_object() ? receiver.as_object() : nullptr;
    return ordinary_set_with_receiver(target_, key_str, value, receiver_obj, *ctx);
}

bool Proxy::has_trap(const Value& key) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'has' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("has");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        bool result = ctx ? trap_fn->call(*ctx, {Value(target_), key}, Value(handler_)).to_boolean()
                           : target_->has_property(key.to_string());
        if (Object::current_context_ && Object::current_context_->has_exception()) return false;
        if (!result) {
            std::string key_str = to_prop_key(key);
            PropertyDescriptor target_desc;
            if (target_own_property(target_, key_str, &target_desc)) {
                // Invariant: cannot hide non-configurable own property
                if (!target_desc.is_configurable()) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'has' proxy invariant violated: non-configurable own property cannot be reported non-existent");
                    throw std::runtime_error("TypeError: 'has' proxy invariant violated: non-configurable own property cannot be reported non-existent");
                }
                // Invariant: cannot hide own property of non-extensible target
                if (!extensible_through_traps(target_)) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'has' proxy invariant violated: own property of non-extensible target cannot be reported non-existent");
                    throw std::runtime_error("TypeError: 'has' proxy invariant violated: own property of non-extensible target cannot be reported non-existent");
                }
            }
        }
        return result;
    }

    // Use has_own_property to avoid Object.prototype methods leaking into with scopes
    // and causing infinite recursion via get trap re-entrancy.
    std::string key_str = to_prop_key(key);
    if (target_->has_own_property(key_str)) return true;
    Object* proto = target_->get_prototype();
    while (proto) {
        if (proto->has_own_property(key_str)) return true;
        proto = proto->get_prototype();
    }
    return false;
}

bool Proxy::delete_trap(const Value& key) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'deleteProperty' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("deleteProperty");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        bool result = ctx ? trap_fn->call(*ctx, {Value(target_), key}, Value(handler_)).to_boolean()
                           : target_->delete_property(key.to_string());
        if (ctx && ctx->has_exception()) return false;
        if (result) {
            std::string key_str = to_prop_key(key);
            PropertyDescriptor target_desc = target_->get_property_descriptor(key_str);
            if (target_desc.is_data_descriptor() || target_desc.is_accessor_descriptor()) {
                if (!target_desc.is_configurable()) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'deleteProperty' proxy invariant violated: non-configurable property cannot be deleted");
                    throw std::runtime_error("TypeError: 'deleteProperty' proxy invariant violated: non-configurable property cannot be deleted");
                }
                bool target_extensible = target_->get_type() == ObjectType::Proxy
                    ? static_cast<Proxy*>(target_)->is_extensible_trap() : extensible_through_traps(target_);
                if (Object::current_context_ && Object::current_context_->has_exception()) return false;
                if (!target_extensible) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'deleteProperty' proxy invariant violated: cannot report success for existing property on non-extensible target");
                    throw std::runtime_error("TypeError: 'deleteProperty' proxy invariant violated: cannot report success for existing property on non-extensible target");
                }
            }
        }
        return result;
    }

    return target_->delete_property(key.to_string());
}

std::vector<std::string> Proxy::own_keys_trap() {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'ownKeys' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("ownKeys");
    if (Object::current_context_ && Object::current_context_->has_exception()) return {};

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        std::vector<std::string> result;
        if (!ctx) {
            result = target_->get_own_property_keys();
        } else {
            Value trap_result = trap_fn->call(*ctx, {Value(target_)}, Value(handler_));
            if (ctx->has_exception()) return {};
            if (!trap_result.is_object() && !trap_result.is_function()) {
                ctx->throw_type_error("'ownKeys' trap must return an object");
                return {};
            }
            Object* arr = trap_result.is_function() ? static_cast<Object*>(trap_result.as_function()) : trap_result.as_object();
            uint32_t len = arr->get_length();
            for (uint32_t i = 0; i < len; ++i) {
                Value elem = arr->get_element(i);
                if (!elem.is_string() && !elem.is_symbol()) {
                    ctx->throw_type_error("'ownKeys' trap must return a list of strings and symbols");
                    return {};
                }
                result.push_back(elem.is_symbol() ? elem.as_symbol()->to_property_key() : elem.to_string());
            }
        }
        // Invariant: no duplicate keys (spec step 22)
        {
            std::unordered_set<std::string> seen;
            for (const auto& rk : result) {
                if (!seen.insert(rk).second) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'ownKeys' proxy trap returned duplicate key");
                    throw std::runtime_error("TypeError: 'ownKeys' proxy trap returned duplicate key");
                }
            }
        }
        // Invariant: must include all non-configurable own properties (string or symbol keys)
        std::vector<std::string> target_keys = target_->get_type() == ObjectType::Proxy
            ? static_cast<Proxy*>(target_)->own_keys_trap() : target_->get_own_property_keys();
        for (const auto& tkey : target_keys) {
            PropertyDescriptor td = target_->get_property_descriptor(tkey);
            if (!td.is_configurable()) {
                bool found = std::find(result.begin(), result.end(), tkey) != result.end();
                if (!found) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'ownKeys' proxy invariant violated: must report all non-configurable own properties");
                    throw std::runtime_error("TypeError: 'ownKeys' proxy invariant violated: must report all non-configurable own properties");
                }
            }
        }
        // Invariant: if target non-extensible, result must match exactly the target's own keys
        if (!extensible_through_traps(target_)) {
            for (const auto& rkey : result) {
                bool found = std::find(target_keys.begin(), target_keys.end(), rkey) != target_keys.end();
                if (!found) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'ownKeys' proxy invariant violated: non-extensible target, key not in target");
                    throw std::runtime_error("TypeError: 'ownKeys' proxy invariant violated: non-extensible target, key not in target");
                }
            }
            for (const auto& tkey : target_keys) {
                bool found = std::find(result.begin(), result.end(), tkey) != result.end();
                if (!found) {
                    if (Object::current_context_) Object::current_context_->throw_type_error("'ownKeys' proxy invariant violated: non-extensible target, missing target key");
                    throw std::runtime_error("TypeError: 'ownKeys' proxy invariant violated: non-extensible target, missing target key");
                }
            }
        }
        return result;
    }

    if (target_->get_type() == ObjectType::Proxy) {
        return static_cast<Proxy*>(target_)->own_keys_trap();
    }
    return target_->get_own_property_keys();
}

Value Proxy::get_prototype_of_trap() {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'getPrototypeOf' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("getPrototypeOf");
    if (Object::current_context_ && Object::current_context_->has_exception()) return Value();

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        Value result;
        if (!ctx) {
            Object* p = target_->get_prototype();
            result = p ? Value(p) : Value::null();
        } else {
            result = trap_fn->call(*ctx, {Value(target_)}, Value(handler_));
            if (ctx->has_exception()) return Value();
            if (!result.is_null() && !result.is_object() && !result.is_function()) {
                ctx->throw_type_error("'getPrototypeOf' trap must return an object or null");
                return Value();
            }
        }
        // Invariant: if target is non-extensible, returned prototype must match target's prototype
        if (!extensible_through_traps(target_)) {
            Object* target_proto = target_->get_prototype();
            Object* result_proto = result.is_null() ? nullptr :
                result.is_object() ? result.as_object() :
                result.is_function() ? static_cast<Object*>(result.as_function()) : nullptr;
            if (result_proto != target_proto) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'getPrototypeOf' proxy invariant violated: must return target's prototype for non-extensible target");
                throw std::runtime_error("TypeError: 'getPrototypeOf' proxy invariant violated: must return target's prototype for non-extensible target");
            }
        }
        return result;
    }

    Object* proto = target_->get_prototype();
    return proto ? Value(proto) : Value::null();
}

bool Proxy::set_prototype_of_trap(Object* proto) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'setPrototypeOf' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("setPrototypeOf");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    bool target_is_proxy = target_->get_type() == ObjectType::Proxy;
    if (!trap_fn) {
        if (target_is_proxy) return static_cast<Proxy*>(target_)->set_prototype_of_trap(proto);
        return ordinary_set_prototype_of(target_, proto);
    }

    Context* ctx = Object::current_context_;
    if (!ctx) { target_->set_prototype(proto); return true; }

    Value proto_val = proto ? Value(proto) : Value::null();
    bool boolean_trap_result = trap_fn->call(*ctx, {Value(target_), proto_val}, Value(handler_)).to_boolean();
    if (ctx->has_exception()) return false;
    if (!boolean_trap_result) return false;

    // IsExtensible(target) and target.[[GetPrototypeOf]]() must go through target's own trap if it's a Proxy.
    bool extensible_target = extensible_through_traps(target_);
    if (ctx->has_exception()) return false;
    if (extensible_target) return true;

    Object* target_proto;
    if (target_is_proxy) {
        Value tp = static_cast<Proxy*>(target_)->get_prototype_of_trap();
        if (ctx->has_exception()) return false;
        target_proto = tp.is_null() ? nullptr : (tp.is_function() ? static_cast<Object*>(tp.as_function()) : tp.as_object());
    } else {
        target_proto = target_->get_prototype();
    }
    if (proto != target_proto) {
        ctx->throw_type_error("'setPrototypeOf' proxy invariant violated: cannot change prototype of non-extensible target");
        return false;
    }
    return true;
}

bool Proxy::is_extensible_trap() {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'isExtensible' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    bool target_is_proxy = target_->get_type() == ObjectType::Proxy;
    Function* trap_fn = get_trap_method("isExtensible");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        if (!ctx) return extensible_through_traps(target_);
        bool result = trap_fn->call(*ctx, {Value(target_)}, Value(handler_)).to_boolean();
        if (ctx->has_exception()) return false;
        // Invariant: must return same value as Object.isExtensible(target)
        bool target_result = extensible_through_traps(target_);
        if (ctx->has_exception()) return false;
        if (result != target_result) {
            ctx->throw_type_error("'isExtensible' proxy invariant violated: must return same as target.isExtensible()");
            return false;
        }
        return result;
    }

    return extensible_through_traps(target_);
}

bool Proxy::prevent_extensions_trap() {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'preventExtensions' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    bool target_is_proxy = target_->get_type() == ObjectType::Proxy;
    Function* trap_fn = get_trap_method("preventExtensions");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        if (!ctx) { target_->prevent_extensions(); return true; }
        bool result = trap_fn->call(*ctx, {Value(target_)}, Value(handler_)).to_boolean();
        if (ctx->has_exception()) return false;
        // Invariant: if result is true, target must be non-extensible
        bool target_extensible = extensible_through_traps(target_);
        if (ctx->has_exception()) return false;
        if (result && target_extensible) {
            ctx->throw_type_error("'preventExtensions' proxy invariant violated: trap returned true but target is still extensible");
            return false;
        }
        return result;
    }

    if (target_is_proxy) return static_cast<Proxy*>(target_)->prevent_extensions_trap();
    target_->prevent_extensions();
    return true;
}

PropertyDescriptor Proxy::get_own_property_descriptor_trap(const Value& key) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'getOwnPropertyDescriptor' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("getOwnPropertyDescriptor");
    if (Object::current_context_ && Object::current_context_->has_exception()) return PropertyDescriptor();

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        PropertyDescriptor result;
        if (!ctx) {
            result = target_->get_type() == Object::ObjectType::Proxy
                ? static_cast<Proxy*>(target_)->get_own_property_descriptor_trap(key)
                : target_->get_property_descriptor(key.to_string());
        } else {
            Value trap_result = trap_fn->call(*ctx, {Value(target_), key}, Value(handler_));
            if (ctx->has_exception()) return PropertyDescriptor();
            if (!trap_result.is_undefined()) {
                if (!trap_result.is_object() && !trap_result.is_function()) {
                    ctx->throw_type_error("'getOwnPropertyDescriptor' trap result must be an object or undefined");
                    return PropertyDescriptor();
                }
                Object* desc_obj = trap_result.is_function()
                    ? static_cast<Object*>(trap_result.as_function()) : trap_result.as_object();
                if (desc_obj->has_own_property("value")) result.set_value(desc_obj->get_property("value"));
                if (desc_obj->has_own_property("writable")) result.set_writable(desc_obj->get_property("writable").to_boolean());
                if (desc_obj->has_own_property("enumerable")) result.set_enumerable(desc_obj->get_property("enumerable").to_boolean());
                if (desc_obj->has_own_property("configurable")) result.set_configurable(desc_obj->get_property("configurable").to_boolean());
                if (desc_obj->has_own_property("get")) {
                    Value getter = desc_obj->get_property("get");
                    if (getter.is_function()) result.set_getter(getter.as_function());
                }
                if (desc_obj->has_own_property("set")) {
                    Value setter = desc_obj->get_property("set");
                    if (setter.is_function()) result.set_setter(setter.as_function());
                }
            }
        }
        std::string key_str = to_prop_key(key);
        auto violation = [](const char* what) {
            std::string message = std::string("'getOwnPropertyDescriptor' proxy invariant violated: ") + what;
            if (Object::current_context_) Object::current_context_->throw_type_error(message);
            throw std::runtime_error("TypeError: " + message);
        };
        // 10.5.5 steps 9-17, in the order the spec makes the observable calls.
        PropertyDescriptor target_desc;
        const bool target_has_own = target_own_property(target_, key_str, &target_desc);
        if (Object::current_context_ && Object::current_context_->has_exception()) return PropertyDescriptor();
        const bool result_exists = result.is_data_descriptor() || result.is_accessor_descriptor();

        if (!result_exists) {
            if (!target_has_own) return result;
            if (!target_desc.is_configurable()) violation("non-configurable property cannot be non-existent");
            if (!extensible_through_traps(target_)) violation("non-extensible target, cannot hide existing property");
            return result;
        }

        const bool extensible = extensible_through_traps(target_);
        // CompletePropertyDescriptor: what the result leaves out is false or undefined.
        const bool result_accessor = result.is_accessor_descriptor();
        const bool result_configurable = result.has_configurable() && result.is_configurable();
        const bool result_enumerable = result.has_enumerable() && result.is_enumerable();
        const bool result_writable = !result_accessor && result.has_writable() && result.is_writable();

        // IsCompatiblePropertyDescriptor(extensible, result, targetDesc)
        if (!target_has_own) {
            if (!extensible) violation("cannot report non-existent property on non-extensible target");
        } else if (!target_desc.is_configurable()) {
            const char* incompatible = "descriptor not compatible with non-configurable target property";
            if (result_configurable) violation(incompatible);
            if (result_enumerable != target_desc.is_enumerable()) violation(incompatible);
            if (result_accessor != target_desc.is_accessor_descriptor()) violation(incompatible);
            if (target_desc.is_accessor_descriptor()) {
                Object* result_get = result.has_getter() ? result.get_getter() : nullptr;
                Object* result_set = result.has_setter() ? result.get_setter() : nullptr;
                if (result_get != target_desc.get_getter() || result_set != target_desc.get_setter()) violation(incompatible);
            } else if (!target_desc.is_writable()) {
                if (result_writable) violation(incompatible);
                const Value result_value = result.has_value() ? result.get_value() : Value();
                if (!result_value.same_value(target_desc.get_value())) violation(incompatible);
            }
        }

        if (!result_configurable) {
            if (!target_has_own) violation("cannot report non-configurable for non-existent property");
            if (target_desc.is_configurable()) violation("cannot report non-configurable for configurable property");
            if (result.is_data_descriptor() && !result_writable && target_desc.is_data_descriptor() &&
                target_desc.is_writable()) {
                violation("non-configurable non-writable result requires non-writable target");
            }
        }
        return result;
    }

    if (target_->get_type() == Object::ObjectType::Proxy) {
        return static_cast<Proxy*>(target_)->get_own_property_descriptor_trap(key);
    }
    return target_->get_property_descriptor(to_prop_key(key));
}

bool Proxy::define_property_trap(const Value& key, const PropertyDescriptor& desc) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'defineProperty' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    Function* trap_fn = get_trap_method("defineProperty");
    if (Object::current_context_ && Object::current_context_->has_exception()) return false;

    if (trap_fn) {
        Context* ctx = Object::current_context_;
        bool result;
        if (!ctx) {
            result = target_->set_property_descriptor(key.to_string(), desc);
        } else {
            // FromPropertyDescriptor: only include keys actually present on this (possibly partial) descriptor.
            auto desc_obj = ObjectFactory::create_object();
            fixup_object_realm(desc_obj.get(), ctx);
            if (desc.has_value()) desc_obj->set_property("value", desc.get_value());
            if (desc.has_writable()) desc_obj->set_property("writable", Value(desc.is_writable()));
            if (desc.has_getter()) {
                Object* getter = desc.get_getter();
                desc_obj->set_property("get", getter ? Value(getter) : Value());
            }
            if (desc.has_setter()) {
                Object* setter = desc.get_setter();
                desc_obj->set_property("set", setter ? Value(setter) : Value());
            }
            if (desc.has_enumerable()) desc_obj->set_property("enumerable", Value(desc.is_enumerable()));
            if (desc.has_configurable()) desc_obj->set_property("configurable", Value(desc.is_configurable()));
            std::vector<Value> args = {Value(target_), key, Value(desc_obj.release())};
            result = trap_fn->call(*ctx, args, Value(handler_)).to_boolean();
            if (ctx->has_exception()) return false;
        }
        if (!result) return false;

        // Invariant checks after trap returns true
        std::string key_str = to_prop_key(key);
        bool target_extensible = extensible_through_traps(target_);
        PropertyDescriptor probed_desc;
        bool target_has_own = target_own_property(target_, key_str, &probed_desc);
        bool setting_config_false = desc.has_configurable() && !desc.is_configurable();

        if (!target_has_own) {
            // Cannot add property to non-extensible target
            if (!target_extensible) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'defineProperty' proxy invariant violated: cannot add property to non-extensible target");
                throw std::runtime_error("TypeError: 'defineProperty' proxy invariant violated: cannot add property to non-extensible target");
            }
            // Cannot define non-configurable property that doesn't exist on target
            if (setting_config_false) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'defineProperty' proxy invariant violated: cannot define non-configurable property absent from target");
                throw std::runtime_error("TypeError: 'defineProperty' proxy invariant violated: cannot define non-configurable property absent from target");
            }
        } else {
            PropertyDescriptor target_desc = probed_desc;
            if (!target_desc.is_configurable()) {
                // IsCompatiblePropertyDescriptor against a non-configurable target property.
                const char* msg = "'defineProperty' proxy invariant violated: descriptor not compatible with non-configurable target property";
                if (desc.has_configurable() && desc.is_configurable()) {
                    if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                    throw std::runtime_error(std::string("TypeError: ") + msg);
                }
                if (desc.has_enumerable() && desc.is_enumerable() != target_desc.is_enumerable()) {
                    if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                    throw std::runtime_error(std::string("TypeError: ") + msg);
                }
                bool desc_is_generic = !desc.is_data_descriptor() && !desc.is_accessor_descriptor();
                if (!desc_is_generic && desc.is_accessor_descriptor() != target_desc.is_accessor_descriptor()) {
                    if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                    throw std::runtime_error(std::string("TypeError: ") + msg);
                }
                if (target_desc.is_accessor_descriptor()) {
                    if (desc.has_getter() && desc.get_getter() != target_desc.get_getter()) {
                        if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                        throw std::runtime_error(std::string("TypeError: ") + msg);
                    }
                    if (desc.has_setter() && desc.get_setter() != target_desc.get_setter()) {
                        if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                        throw std::runtime_error(std::string("TypeError: ") + msg);
                    }
                } else if (!target_desc.is_writable()) {
                    if (desc.has_writable() && desc.is_writable()) {
                        if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                        throw std::runtime_error(std::string("TypeError: ") + msg);
                    }
                    if (desc.has_value() && !desc.get_value().same_value(target_desc.get_value())) {
                        if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                        throw std::runtime_error(std::string("TypeError: ") + msg);
                    }
                } else if (desc.has_writable() && !desc.is_writable()) {
                    // Non-configurable but still-writable target: defineProperty can't make it non-writable.
                    if (Object::current_context_) Object::current_context_->throw_type_error(msg);
                    throw std::runtime_error(std::string("TypeError: ") + msg);
                }
            }
            // Separate from the above: configurable target rejects settingConfigFalse outright.
            if (setting_config_false && target_desc.is_configurable()) {
                if (Object::current_context_) Object::current_context_->throw_type_error("'defineProperty' proxy invariant violated: cannot set configurable:false when target property is configurable");
                throw std::runtime_error("TypeError: 'defineProperty' proxy invariant violated: cannot set configurable:false when target property is configurable");
            }
        }
        return true;
    }

    return target_->set_property_descriptor(key.to_string(), desc);
}

Value Proxy::apply_trap(std::span<const Value> args, const Value& this_value) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'apply' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    // Invariant: proxy is only callable if target is callable (target may itself be a callable Proxy).
    if (!target_->is_function() && !(target_->get_type() == ObjectType::Proxy && static_cast<Proxy*>(target_)->target_was_callable())) {
        if (Object::current_context_) Object::current_context_->throw_type_error("proxy target is not callable");
        throw std::runtime_error("TypeError: proxy target is not callable");
    }

    Function* trap_fn = get_trap_method("apply");
    if (Object::current_context_ && Object::current_context_->has_exception()) return Value();

    Context* ctx = Object::current_context_;
    if (trap_fn) {
        if (!ctx) return Value();
        auto args_array = ObjectFactory::create_array(static_cast<uint32_t>(args.size()));
        for (size_t i = 0; i < args.size(); ++i)
            args_array->set_element(static_cast<uint32_t>(i), args[i]);
        fixup_array_realm(args_array.get(), ctx);
        std::vector<Value> call_args = {Value(target_), this_value, Value(args_array.release())};
        return trap_fn->call(*ctx, call_args, Value(handler_));
    }

    if (!ctx) return Value();
    if (target_->get_type() == ObjectType::Proxy) {
        return static_cast<Proxy*>(target_)->apply_trap(args, this_value);
    }
    Function* func = static_cast<Function*>(target_);
    // Function::call still takes a vector -- a trap is not a hot path, so the
    // arguments are materialized here rather than widening that signature.
    return func->call(*ctx, std::vector<Value>(args.begin(), args.end()), this_value);
}

// IsConstructor(obj): recurses through nested Proxy targets to the underlying Function.
static bool object_is_constructor(Object* obj) {
    if (obj->get_type() == Object::ObjectType::Proxy) {
        return object_is_constructor(static_cast<Proxy*>(obj)->get_proxy_target());
    }
    return obj->is_function() && static_cast<Function*>(obj)->is_constructor();
}

Value Proxy::construct_trap(std::span<const Value> args, Object* new_target) {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'construct' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }

    // Invariant: proxy is only constructable if target is constructable (target may itself be a Proxy).
    bool target_is_proxy = target_->get_type() == ObjectType::Proxy;
    bool target_constructible = target_is_proxy
        ? object_is_constructor(target_)
        : (target_->is_function() && static_cast<Function*>(target_)->is_constructor());
    if (!target_constructible) {
        if (Object::current_context_) Object::current_context_->throw_type_error("proxy target is not a constructor");
        throw std::runtime_error("TypeError: proxy target is not a constructor");
    }

    Object* nt = new_target ? new_target : static_cast<Object*>(this);
    Value nt_value(nt);

    Function* trap_fn = get_trap_method("construct");
    if (Object::current_context_ && Object::current_context_->has_exception()) return Value();

    if (trap_fn) {
        Context* trap_ctx = Object::current_context_;
        Value result;
        if (!trap_ctx) {
            result = Value();
        } else {
            auto args_array = ObjectFactory::create_array(static_cast<uint32_t>(args.size()));
            for (size_t i = 0; i < args.size(); ++i)
                args_array->set_element(static_cast<uint32_t>(i), args[i]);
            fixup_array_realm(args_array.get(), trap_ctx);
            std::vector<Value> call_args = {Value(target_), Value(args_array.release()), nt_value};
            result = trap_fn->call(*trap_ctx, call_args, Value(handler_));
        }
        if (trap_ctx && trap_ctx->has_exception()) return Value();
        // Invariant: construct trap must return an object
        if (!result.is_object() && !result.is_function()) {
            if (Object::current_context_) Object::current_context_->throw_type_error("proxy construct trap must return an object");
            throw std::runtime_error("TypeError: proxy construct trap must return an object");
        }
        return result;
    }

    Context* ctx = Object::current_context_;
    if (!ctx) return Value();

    // No construct trap: propagate to target's own [[Construct]] (target may be a Proxy too).
    if (target_is_proxy) {
        return static_cast<Proxy*>(target_)->construct_trap(args, nt);
    }
    Function* target_fn = static_cast<Function*>(target_);

    // GetPrototypeFromConstructor(newTarget): may fire the proxy's get trap and revoke it.
    // A native that takes new.target does it itself, once, when it makes its object.
    auto new_object = ObjectFactory::create_object();
    Value target_proto;
    if (!target_fn->takes_new_target()) {
        target_proto = nt->get_property("prototype");
        if (ctx->has_exception()) return Value();
    }
    if (target_fn->takes_new_target()) {
        // nothing to install: the native decides
    } else if (target_proto.is_object()) {
        new_object->initialize_prototype(target_proto.as_object());
    } else if (target_proto.is_function()) {
        new_object->initialize_prototype(static_cast<Object*>(target_proto.as_function()));
    } else if (nt == this && is_revoked()) {
        // GetFunctionRealm(constructor): a revoked proxy has no [[ProxyHandler]] to find a realm through.
        ctx->throw_type_error("Cannot perform 'get' on a proxy that has been revoked");
        return Value();
    } else if (Object* realm_default = Engine::realm_intrinsic_prototype_for(nt, "Object")) {
        // GetPrototypeFromConstructor's fallback: newTarget's own "prototype"
        // isn't an object, so the default comes from newTarget's OWN realm --
        // same reasoning as Function::construct's identical fallback.
        new_object->initialize_prototype(realm_default);
    }

    Value this_value(new_object.get());

    Function* target_super = target_fn->super_constructor();
    if (target_super) {
        ctx->create_binding("__super__", Value(target_super));
    }

    ctx->set_in_constructor_call(true);
    ctx->set_super_called(false);
    ctx->set_new_target(nt_value);
    // Tells Function::call's native path this is a construct invocation, so it won't reset new.target to undefined.
    ctx->set_pending_construct_call(true);
    const std::vector<Value> args_vec(args.begin(), args.end());
    Value result = target_fn->call(*ctx, args_vec, this_value);
    bool super_was_called = ctx->was_super_called();
    ctx->set_in_constructor_call(false);
    ctx->set_new_target(Value());
    if (ctx->has_exception()) return Value();

    if (!super_was_called && target_super) {
        Function* super_ctor = target_super;
        ctx->set_in_constructor_call(true);
        ctx->set_new_target(nt_value);
        ctx->set_pending_construct_call(true);
        Value super_result = super_ctor->call(*ctx, args_vec, this_value);
        ctx->set_in_constructor_call(false);
        ctx->set_new_target(Value());
        if (!super_result.is_undefined()) result = super_result;
    }

    if ((result.is_object() || result.is_function()) && result.as_object() != new_object.get()) {
        return result;
    }
    return Value(new_object.release());
}

bool Proxy::set_property(const std::string& key, const Value& value, PropertyAttributes attrs) {
    return set_trap(trap_key(key), value);
}

bool Proxy::has_property(const std::string& key) const {
    return const_cast<Proxy*>(this)->has_trap(trap_key(key));
}

bool Proxy::delete_property(const std::string& key) {
    return delete_trap(trap_key(key));
}

Value Proxy::get_element(uint32_t index) const {
    return get_property(std::to_string(index));
}

uint32_t Proxy::get_length() const {
    Value lv = get_property("length");
    return lv.is_number() ? static_cast<uint32_t>(lv.as_number()) : 0;
}

Object* Proxy::get_prototype() const {
    // Delegate so virtual-dispatch callers (e.g. instanceof) get the same invariant checks as Object.getPrototypeOf.
    Value result = const_cast<Proxy*>(this)->get_prototype_of_trap();
    if (result.is_null() || (Object::current_context_ && Object::current_context_->has_exception())) return nullptr;
    if (result.is_function()) return result.as_function();
    if (result.is_object()) return result.as_object();
    return nullptr;
}

void Proxy::revoke() {
    target_ = nullptr;
    handler_ = nullptr;
}

void Proxy::throw_if_revoked(Context& ctx) const {
    if (is_revoked()) {
        ctx.throw_type_error("Proxy has been revoked");
    }
}


Value Proxy::get_property(const std::string& key) const {
    if (is_revoked()) {
        if (Object::current_context_) Object::current_context_->throw_type_error("Cannot perform 'get' on a proxy that has been revoked");
        throw std::runtime_error("TypeError: Proxy has been revoked");
    }
    // Pass actual Symbol objects for well-known symbol keys so get trap receives them correctly
    return const_cast<Proxy*>(this)->get_trap(from_prop_key(key));
}

PropertyDescriptor Proxy::get_property_descriptor(const std::string& key) const {
    return const_cast<Proxy*>(this)->get_own_property_descriptor_trap(from_prop_key(key));
}


Value Proxy::proxy_constructor(Context& ctx, std::span<const Value> args, Value receiver,
                                bool is_construct, Value new_target) {
    (void)new_target;
    if (!is_construct) {
        ctx.throw_type_error("Constructor Proxy requires 'new'");
        return Value();
    }
    if (args.size() < 2) {
        ctx.throw_type_error("Cannot create proxy with a non-object as target or handler");
        return Value();
    }
    
    if ((!args[0].is_object() && !args[0].is_function()) || !args[1].is_object()) {
        ctx.throw_type_error("Cannot create proxy with a non-object as target or handler");
        return Value();
    }

    Object* target = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
    Object* handler = args[1].as_object();
    
    auto proxy = std::make_unique<Proxy>(target, handler);
    return Value(proxy.release());
}

Value Proxy::proxy_revocable(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Proxy.revocable requires target and handler arguments");
        return Value();
    }
    
    if ((!args[0].is_object() && !args[0].is_function()) || !args[1].is_object()) {
        ctx.throw_type_error("Proxy.revocable requires object arguments");
        return Value();
    }

    Object* target = args[0].is_function() ? static_cast<Object*>(args[0].as_function()) : args[0].as_object();
    Object* handler = args[1].as_object();
    
    auto proxy = std::make_unique<Proxy>(target, handler);
    Proxy* proxy_ptr = proxy.get();
    
    // Proxy revocation functions are anonymous (name: "").
    auto revoke_fn = ObjectFactory::create_native_function("",
        [proxy_ptr](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx;
            (void)args;
            proxy_ptr->revoke();
            return Value();
        }, 0);

    auto result_obj = ObjectFactory::create_object();
    fixup_object_realm(result_obj.get(), &ctx);
    result_obj->set_property("proxy", Value(proxy.release()));
    result_obj->set_property("revoke", Value(revoke_fn.release()));

    return Value(result_obj.release());
}

void Proxy::setup_proxy(Context& ctx) {
    auto proxy_constructor_fn = ObjectFactory::create_native_constructor_with_new_target("Proxy", proxy_constructor, 2);
    // Per spec, Proxy has no 'prototype'; set_function_prototype(null) clears both the raw prototype_ ptr and the descriptor.
    proxy_constructor_fn->set_function_prototype(nullptr);

    auto revocable_fn = ObjectFactory::create_native_function("revocable", proxy_revocable, 2);
    proxy_constructor_fn->set_property("revocable", Value(revocable_fn.release()), PropertyAttributes::BuiltinFunction);

    ctx.register_built_in_object("Proxy", proxy_constructor_fn.release());
}


Value Reflect::reflect_get(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        ctx.throw_type_error("Reflect.get requires at least one argument");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.get");
    if (!target) {
        return Value();
    }
    
    std::string key = args.size() > 1 ? to_property_key(args[1]) : "";
    if (ctx.has_exception()) return Value();
    Value reflect_receiver = args.size() > 2 ? args[2] : args[0];

    // Walk the prototype chain of target to find an accessor; if found, call the getter
    // with the Reflect receiver as `this` (spec OrdinaryGet with explicit receiver).
    Object* current = target;
    while (current) {
        if (current->get_type() == Object::ObjectType::Proxy) {
            return static_cast<Proxy*>(current)->get_trap(trap_key(key), reflect_receiver);
        }
        // An exotic host object has a [[Get]] of its own, which is not its [[GetOwnProperty]] read through.
        if (DOMObject::exotic_of(current)) return current->get_property(key);
        PropertyDescriptor desc = current->get_property_descriptor(key);
        if (desc.is_accessor_descriptor()) {
            if (!desc.has_getter()) return Value();
            Function* getter_fn = as_function(desc.get_getter());
            if (!getter_fn) return Value();
            return getter_fn->call(ctx, {}, reflect_receiver);
        }
        if (desc.has_value()) return desc.get_value();
        current = current->get_prototype();
    }
    return Value();
}

// ES 9.1.9.1/9.1.9.2 OrdinarySet/OrdinarySetWithOwnDescriptor: when Receiver differs
// from the object being walked, data-property writes go through Receiver's own
// [[GetOwnProperty]]/[[DefineOwnProperty]] (which fire Proxy traps if Receiver is a
// Proxy), not a plain write on the original target.
bool ordinary_set_with_receiver(Object* O, const std::string& key, const Value& value, Object* receiver, Context& ctx) {
    // An exotic host object's [[Set]] is its own.
    if (DOMObject::exotic_of(O)) {
        bool ok = O->set_property(key, value);
        return ok && !ctx.has_exception();
    }
    // A module namespace's own [[Set]] is "always false" (10.4.6.9), so it
    // never reaches the define step OrdinarySet would take on the receiver --
    // where a no-change define would have reported success. A deferred
    // namespace answers the same way, and reaching the define step would have
    // asked it for a descriptor, which is what makes a module evaluate.
    if (O && O->get_type() == Object::ObjectType::Custom) {
        auto kind = static_cast<CustomObjectBase*>(O)->get_custom_kind();
        if (kind == CustomObjectBase::CustomKind::ModuleNamespace ||
            kind == CustomObjectBase::CustomKind::DeferredNamespace) {
            return false;
        }
    }
    // TypedArray's own [[Set]] bypasses OrdinarySet entirely for a canonical numeric key.
    if (O->get_type() == Object::ObjectType::TypedArray) {
        TypedArrayBase* ta = static_cast<TypedArrayBase*>(O);
        double num_idx;
        if (ta->canonical_numeric_index(key, num_idx)) {
            if (O == receiver) {
                ta->set_property(key, value, PropertyAttributes::Default);
                return !ctx.has_exception();
            }
            if (!ta->is_valid_integer_index(num_idx)) {
                return true;
            }
            if (!receiver) return false;
            PropertyDescriptor existing;
            bool receiver_has_own = false;
            if (receiver->get_type() == Object::ObjectType::Proxy) {
                existing = static_cast<Proxy*>(receiver)->get_own_property_descriptor_trap(trap_key(key));
                if (ctx.has_exception()) return false;
                receiver_has_own = existing.has_value() || existing.is_accessor_descriptor();
            } else {
                receiver_has_own = receiver->has_own_property(key);
                if (receiver_has_own) existing = receiver->get_property_descriptor(key);
            }
            if (receiver_has_own) {
                if (existing.is_accessor_descriptor()) return false;
                if (existing.has_writable() && !existing.is_writable()) return false;
                PropertyDescriptor value_desc;
                value_desc.set_value(value);
                if (receiver->get_type() == Object::ObjectType::Proxy) {
                    return static_cast<Proxy*>(receiver)->define_property_trap(trap_key(key), value_desc);
                }
                return receiver->set_property_descriptor(key, value_desc);
            }
            PropertyDescriptor new_desc(value, PropertyAttributes::Default);
            if (receiver->get_type() == Object::ObjectType::Proxy) {
                return static_cast<Proxy*>(receiver)->define_property_trap(trap_key(key), new_desc);
            }
            return receiver->set_property_descriptor(key, new_desc);
        }
    }

    // O.[[Set]] on a Proxy means its actual [[Set]] (the "set" trap), not a manual OrdinarySet replay.
    if (O->get_type() == Object::ObjectType::Proxy) {
        bool result = static_cast<Proxy*>(O)->set_trap(trap_key(key), value, Value(receiver));
        return !ctx.has_exception() && result;
    }

    PropertyDescriptor own_desc;
    bool has_own = O->has_own_property(key);
    if (has_own) own_desc = O->get_property_descriptor(key);

    if (!has_own) {
        Object* parent = O->get_prototype();
        if (ctx.has_exception()) return false;
        if (parent) return ordinary_set_with_receiver(parent, key, value, receiver, ctx);
        own_desc = PropertyDescriptor(Value(), PropertyAttributes::Default);
    }

    if (own_desc.is_accessor_descriptor()) {
        if (!own_desc.has_setter() || !own_desc.get_setter()) return false;
        Function* setter = as_function(own_desc.get_setter());
        if (!setter) return false;
        setter->call(ctx, {value}, Value(receiver));
        return !ctx.has_exception();
    }

    if (own_desc.has_writable() && !own_desc.is_writable()) return false;
    if (!receiver) return false;

    PropertyDescriptor existing;
    bool receiver_has_own = false;
    if (receiver->get_type() == Object::ObjectType::Proxy) {
        existing = static_cast<Proxy*>(receiver)->get_own_property_descriptor_trap(trap_key(key));
        if (ctx.has_exception()) return false;
        receiver_has_own = existing.has_value() || existing.is_accessor_descriptor();
    } else {
        receiver_has_own = receiver->has_own_property(key);
        if (receiver_has_own) existing = receiver->get_property_descriptor(key);
    }

    if (receiver_has_own) {
        if (existing.is_accessor_descriptor()) return false;
        if (existing.has_writable() && !existing.is_writable()) return false;
        // Spec valueDesc = {[[Value]]: V} -- a partial descriptor that only updates
        // the value, leaving writable/enumerable/configurable as already set.
        PropertyDescriptor value_desc;
        value_desc.set_value(value);
        if (receiver->get_type() == Object::ObjectType::Proxy) {
            return static_cast<Proxy*>(receiver)->define_property_trap(trap_key(key), value_desc);
        }
        return receiver->set_property_descriptor(key, value_desc);
    }

    PropertyDescriptor new_desc(value, PropertyAttributes::Default);
    if (receiver->get_type() == Object::ObjectType::Proxy) {
        return static_cast<Proxy*>(receiver)->define_property_trap(trap_key(key), new_desc);
    }
    return receiver->set_property_descriptor(key, new_desc);
}

Value Reflect::reflect_set(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Reflect.set requires at least two arguments");
        return Value();
    }

    Object* target = to_object(args[0], ctx, "Reflect.set");
    if (!target) {
        return Value(false);
    }

    std::string key = to_property_key(args[1]);
    if (ctx.has_exception()) return Value();
    Value value = args.size() > 2 ? args[2] : Value();
    // Receiver need not be an Object -- a non-object receiver just makes [[Set]] return false.
    Value receiver_value = args.size() > 3 ? args[3] : Value(static_cast<Object*>(target));
    Object* reflect_receiver = receiver_value.is_function() ? static_cast<Object*>(receiver_value.as_function())
                      : receiver_value.is_object() ? receiver_value.as_object() : nullptr;

    bool result;
    if (target->get_type() == Object::ObjectType::Proxy) {
        result = static_cast<Proxy*>(target)->set_trap(trap_key(key), value, receiver_value);
        if (ctx.has_exception()) return Value();
    } else {
        result = ordinary_set_with_receiver(target, key, value, reflect_receiver, ctx);
        if (ctx.has_exception()) return Value();
    }
    return Value(result);
}

Value Reflect::reflect_has(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Reflect.has requires two arguments");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.has");
    if (!target) {
        return Value(false);
    }
    
    std::string key = to_property_key(args[1]);
    if (ctx.has_exception()) return Value();
    return Value(target->has_property(key));
}

Value Reflect::reflect_delete_property(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Reflect.deleteProperty requires two arguments");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.deleteProperty");
    if (!target) {
        return Value(false);
    }
    
    std::string key = to_property_key(args[1]);
    if (ctx.has_exception()) return Value();
    return Value(target->delete_property(key));
}

// Array index per spec: digits only, no leading zero (except "0"), value <= 2^32-2.
static bool is_array_index_key(const std::string& key, uint32_t* index) {
    if (key.empty() || key[0] < '0' || key[0] > '9') return false;
    if (key[0] == '0' && key.length() > 1) return false;
    char* end;
    unsigned long val = std::strtoul(key.c_str(), &end, 10);
    if (end != key.c_str() + key.length() || val > 0xFFFFFFFEUL) return false;
    *index = static_cast<uint32_t>(val);
    return true;
}

Value Reflect::reflect_own_keys(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        ctx.throw_type_error("Reflect.ownKeys requires one argument");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.ownKeys");
    if (!target) {
        return Value();
    }
    
    std::vector<std::string> keys;
    bool from_proxy_trap = target->get_type() == Object::ObjectType::Proxy;
    if (from_proxy_trap) {
        try {
            keys = static_cast<Proxy*>(target)->own_keys_trap();
        } catch (const std::runtime_error&) {
            if (!ctx.has_exception()) ctx.throw_type_error("'ownKeys' proxy invariant violated");
            return Value();
        }
        if (ctx.has_exception()) return Value();
    } else {
        keys = target->get_own_property_keys();
    }

    auto result_array = ObjectFactory::create_array(static_cast<uint32_t>(keys.size()));
    fixup_array_realm(result_array.get(), &ctx);

    if (from_proxy_trap) {
        // Proxy trap result order is spec-defined by the trap; preserve it as-is.
        uint32_t i = 0;
        for (const auto& key : keys) {
            if (Symbol::is_symbol_key(key)) {
                Symbol* sym = Symbol::find_by_property_key(key);
                result_array->set_element(i++, sym ? Value(sym) : Value(key));
            } else {
                result_array->set_element(i++, Value(key));
            }
        }
        return Value(result_array.release());
    }

    // Ordinary target: ES6 [[OwnPropertyKeys]] order -- integer indices ascending, then strings, then symbols.
    std::vector<std::pair<uint32_t, std::string>> index_keys;
    std::vector<std::string> string_keys, symbol_keys;
    for (const auto& key : keys) {
        // A well-known symbol's key is its own name rather than the "@@sym:"
        // form a user symbol gets, and it is no less a symbol for it.
        if (Symbol::is_symbol_key(key)) {
            symbol_keys.push_back(key);
            continue;
        }
        uint32_t idx;
        if (is_array_index_key(key, &idx)) {
            index_keys.push_back({idx, key});
        } else {
            string_keys.push_back(key);
        }
    }
    std::sort(index_keys.begin(), index_keys.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });

    uint32_t idx = 0;
    for (const auto& ik : index_keys) {
        result_array->set_element(idx++, Value(ik.second));
    }
    for (const auto& key : string_keys) {
        result_array->set_element(idx++, Value(key));
    }
    for (const auto& key : symbol_keys) {
        Symbol* sym = Symbol::find_by_property_key(key);
        if (sym) {
            result_array->set_element(idx++, Value(sym));
        } else {
            result_array->set_element(idx++, Value(key));
        }
    }

    return Value(result_array.release());
}

Value Reflect::reflect_get_prototype_of(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        ctx.throw_type_error("Reflect.getPrototypeOf requires one argument");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.getPrototypeOf");
    if (!target) {
        return Value();
    }
    
    Object* proto = target->get_prototype();
    DOMObject::exotic_get_prototype_of(target, proto);
    if (ctx.has_exception()) return Value();
    return proto ? Value(proto) : Value::null();
}

Value Reflect::reflect_set_prototype_of(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Reflect.setPrototypeOf requires two arguments");
        return Value();
    }

    Object* target = to_object(args[0], ctx, "Reflect.setPrototypeOf");
    if (!target) return Value();

    if (!args[1].is_null() && !args[1].is_object() && !args[1].is_function()) {
        ctx.throw_type_error("Reflect.setPrototypeOf proto must be an Object or null");
        return Value();
    }
    Object* proto = args[1].is_null() ? nullptr :
                   (args[1].is_function() ? static_cast<Object*>(args[1].as_function()) : args[1].as_object());

    if (target->get_type() == Object::ObjectType::Proxy) {
        bool status = static_cast<Proxy*>(target)->set_prototype_of_trap(proto);
        if (ctx.has_exception()) return Value();
        return Value(status);
    }

    return Value(ordinary_set_prototype_of(target, proto));
}

Value Reflect::reflect_is_extensible(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        ctx.throw_type_error("Reflect.isExtensible requires one argument");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.isExtensible");
    if (!target) {
        return Value(false);
    }

    if (target->get_type() == Object::ObjectType::Proxy) {
        bool result = static_cast<Proxy*>(target)->is_extensible_trap();
        if (ctx.has_exception()) return Value();
        return Value(result);
    }
    bool exotic_result = false;
    if (DOMObject::exotic_is_extensible(target, exotic_result)) return Value(exotic_result);
    return Value(target->is_extensible());
}

Value Reflect::reflect_prevent_extensions(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        ctx.throw_type_error("Reflect.preventExtensions requires one argument");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.preventExtensions");
    if (!target) {
        return Value(false);
    }
    if (!Function::materialize_lazy_stubs(ctx, target)) return Value();

    if (target->get_type() == Object::ObjectType::Proxy) {
        bool result = static_cast<Proxy*>(target)->prevent_extensions_trap();
        if (ctx.has_exception()) return Value();
        return Value(result);
    }
    bool exotic_result = true;
    if (DOMObject::exotic_prevent_extensions(target, exotic_result)) return Value(exotic_result);
    if (DOMObject::rejects_prevent_extensions(target)) return Value(false);
    target->prevent_extensions();
    return Value(true);
}

// IsCallable(value): true for a Function, or a Proxy wrapping a callable target.
static bool is_callable_value(const Value& value) {
    if (value.is_function()) return true;
    return value.is_object() && value.as_object()->get_type() == Object::ObjectType::Proxy &&
           static_cast<Proxy*>(value.as_object())->target_was_callable();
}

Value Reflect::reflect_apply(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 3) {
        ctx.throw_type_error("Reflect.apply requires three arguments");
        return Value();
    }

    if (!is_callable_value(args[0])) {
        ctx.throw_type_error("Reflect.apply first argument must be a function");
        return Value();
    }

    Value this_value = args[1];

    // CreateListFromArrayLike(argumentsList): any object with a "length" property, not just arrays.
    if (!args[2].is_object() && !args[2].is_function()) {
        ctx.throw_type_error("CreateListFromArrayLike: argumentsList must be an object");
        return Value();
    }
    Object* args_obj = args[2].is_function() ? static_cast<Object*>(args[2].as_function()) : args[2].as_object();
    Value length_val = args_obj->get_property("length");
    if (ctx.has_exception()) return Value();
    uint32_t length = static_cast<uint32_t>(length_val.to_number());
    std::vector<Value> apply_args;
    for (uint32_t i = 0; i < length; ++i) {
        apply_args.push_back(args_obj->get_property(std::to_string(i)));
        if (ctx.has_exception()) return Value();
    }

    if (args[0].is_object() && args[0].as_object()->get_type() == Object::ObjectType::Proxy) {
        return static_cast<Proxy*>(args[0].as_object())->apply_trap(apply_args, this_value);
    }
    return args[0].as_function()->call(ctx, apply_args, this_value);
}

// IsConstructor(value): true for a constructor Function, or a Proxy whose target chain is one.
static bool is_constructor_value(const Value& value) {
    if (value.is_function()) return value.as_function()->is_constructor();
    return value.is_object() && value.as_object()->get_type() == Object::ObjectType::Proxy &&
           object_is_constructor(value.as_object());
}

Value Reflect::reflect_construct(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Reflect.construct requires at least two arguments");
        return Value();
    }

    if (!is_constructor_value(args[0])) {
        ctx.throw_type_error("Reflect.construct first argument must be a function");
        return Value();
    }

    // Get newTarget (3rd argument), default to target if not provided
    Value new_target_value = args.size() >= 3 ? args[2] : args[0];
    if (!is_constructor_value(new_target_value)) {
        ctx.throw_type_error("Reflect.construct newTarget must be a constructor");
        return Value();
    }

    // CreateListFromArrayLike(argumentsList): any object with a "length" property, not just arrays.
    if (!args[1].is_object() && !args[1].is_function()) {
        ctx.throw_type_error("Reflect.construct argumentsList must be an object");
        return Value();
    }
    Object* args_obj = args[1].is_function() ? static_cast<Object*>(args[1].as_function()) : args[1].as_object();
    Value args_length_val = args_obj->get_property("length");
    if (ctx.has_exception()) return Value();
    uint32_t args_length = static_cast<uint32_t>(args_length_val.to_number());
    std::vector<Value> construct_args;
    for (uint32_t i = 0; i < args_length; ++i) {
        construct_args.push_back(args_obj->get_property(std::to_string(i)));
        if (ctx.has_exception()) return Value();
    }

    Object* new_target_obj = new_target_value.is_function()
        ? static_cast<Object*>(new_target_value.as_function()) : new_target_value.as_object();

    // Proxy target: dispatch straight to its [[Construct]], passing newTarget through.
    if (args[0].is_object() && args[0].as_object()->get_type() == Object::ObjectType::Proxy) {
        return static_cast<Proxy*>(args[0].as_object())->construct_trap(construct_args, new_target_obj);
    }

    Function* target = args[0].as_function();

    // If newTarget == target, use normal construct. Explicitly set new.target rather than
    // relying on Function::construct's own fallback (which only fires when new.target was
    // undefined) -- this call may itself be nested inside another constructor's body, which
    // would otherwise leak that enclosing new.target into this independent construction.
    if (new_target_obj == static_cast<Object*>(target)) {
        Value old_new_target = ctx.get_new_target();
        ctx.set_new_target(Value(static_cast<Object*>(target)));
        Value result = target->construct(ctx, construct_args);
        ctx.set_new_target(old_new_target);
        return result;
    }

    // Reflect.construct(target, args, newTarget): call target with new.target = newTarget
    // Create new object using newTarget's prototype
    auto new_object = ObjectFactory::create_object();
    Value nt_proto;
    // Native constructors resolve their own prototype from new.target *after*
    // argument validation (GetPrototypeFromConstructor ordering), so reading it
    // here would fire a newTarget.prototype getter too early.
    if (!target->is_native() && !target->super_call_reads_new_target()) {
        nt_proto = new_target_obj->get_property("prototype");
        if (ctx.has_exception()) return Value();
        // Spec fallback: if newTarget.prototype isn't an object, the default
        // comes from newTarget's OWN realm (GetFunctionRealm) -- see
        // Function::construct's identical fix for why target's own default
        // isn't right when newTarget is a cross-realm constructor.
        if (!nt_proto.is_object()) {
            // An ordinary function's default is %Object.prototype% whatever it is called.
            Object* realm_default = Engine::realm_intrinsic_prototype_for(new_target_obj, "Object");
            nt_proto = realm_default ? Value(realm_default) : target->get_property("prototype");
        }
        if (nt_proto.is_object()) new_object->initialize_prototype(nt_proto.as_object());
    }

    bool was_in_constructor = ctx.is_in_constructor_call();
    Value old_new_target = ctx.get_new_target();

    ctx.set_in_constructor_call(true);
    ctx.set_new_target(new_target_value);
    ctx.set_pending_construct_call(true);
    Value result = target->call(ctx, construct_args, Value(new_object.get()));
    // From here the object belongs to the collector, not to this scope. `this` was in the target's hands: it may be what the
    // target returned (an ES5-style constructor ends in `return _this`, and then `return result` below handed back an object that
    // the unique_ptr deleted on the way out), or it may have been stored somewhere before the constructor threw. Function::construct
    // releases its pre-allocated object for the same reason.
    Object* const made = new_object.release();
    ctx.set_in_constructor_call(was_in_constructor);
    ctx.set_new_target(old_new_target);

    if (!ctx.has_exception() && (result.is_object() || result.is_function())) {
        // Native constructors that allocate their own backing object (e.g. ArrayBuffer,
        // TypedArray) return a fresh object instead of mutating `this` -- apply the
        // newTarget prototype here (fetched only now, after the constructor ran).
        Object* result_obj = result.is_function() ? static_cast<Object*>(result.as_function()) : result.as_object();
        if (result_obj != made && !result_obj->get_prototype_raw()) {
            if (target->is_native()) {
                nt_proto = new_target_obj->get_property("prototype");
                if (ctx.has_exception()) return Value();
                if (!nt_proto.is_object()) {
                    // GetPrototypeFromConstructor's fallback belongs to
                    // newTarget's OWN realm (GetFunctionRealm), not target's --
                    // see Function::construct's identical fix for why.
                    Object* realm_default =
                        Engine::realm_intrinsic_prototype_for(new_target_obj, target->get_name());
                    nt_proto = realm_default ? Value(realm_default) : target->get_property("prototype");
                }
            }
            if (nt_proto.is_object()) result_obj->initialize_prototype(nt_proto.as_object());
        }
        return result;
    }
    return Value(made);
}

Value Reflect::reflect_get_own_property_descriptor(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        ctx.throw_type_error("Reflect.getOwnPropertyDescriptor requires two arguments");
        return Value();
    }
    
    Object* target = to_object(args[0], ctx, "Reflect.getOwnPropertyDescriptor");
    if (!target) {
        return Value();
    }

    std::string key = to_property_key(args[1]);
    if (ctx.has_exception()) return Value();

    if (!Function::materialize_lazy_stub(ctx, target, key)) return Value();
    PropertyDescriptor desc = target->get_type() == Object::ObjectType::Proxy
        ? static_cast<Proxy*>(target)->get_own_property_descriptor_trap(trap_key(key))
        : target->get_property_descriptor(key);
    if (ctx.has_exception()) return Value();

    return from_property_descriptor(desc, &ctx);
}

Value Reflect::reflect_define_property(Context& ctx, std::span<const Value> args, Value receiver) {
    Object* target = to_object(args.empty() ? Value() : args[0], ctx, "Reflect.defineProperty");
    if (!target) return Value(false);

    std::string key = to_property_key(args.size() > 1 ? args[1] : Value());
    if (ctx.has_exception()) return Value();
    if (!Function::materialize_lazy_stub(ctx, target, key)) return Value();

    Value attrs_val = args.size() > 2 ? args[2] : Value();
    if (!attrs_val.is_object()) {
        ctx.throw_type_error("Property descriptor must be an object");
        return Value(false);
    }

    Object* desc_obj = attrs_val.as_object();
    PropertyDescriptor prop_desc;
    
    if (desc_obj->has_own_property("get")) {
        Value getter = desc_obj->get_property("get");
        if (getter.is_function()) {
            prop_desc.set_getter(getter.as_object());
        }
    }
    
    if (desc_obj->has_own_property("set")) {
        Value setter = desc_obj->get_property("set");
        if (setter.is_function()) {
            prop_desc.set_setter(setter.as_object());
        }
    }
    
    if (desc_obj->has_own_property("value")) {
        Value value = desc_obj->get_property("value");
        prop_desc.set_value(value);
    }
    
    if (desc_obj->has_own_property("writable")) {
        prop_desc.set_writable(desc_obj->get_property("writable").to_boolean());
    }
    
    if (desc_obj->has_own_property("enumerable")) {
        prop_desc.set_enumerable(desc_obj->get_property("enumerable").to_boolean());
    }
    
    if (desc_obj->has_own_property("configurable")) {
        prop_desc.set_configurable(desc_obj->get_property("configurable").to_boolean());
    }
    
    bool success = target->set_property_descriptor(key, prop_desc);
    return Value(success);
}

void Reflect::setup_reflect(Context& ctx) {
    auto reflect_obj = ObjectFactory::create_object();
    
    auto get_fn = ObjectFactory::create_native_function("get", reflect_get, 2);
    auto set_fn = ObjectFactory::create_native_function("set", reflect_set, 3);
    auto has_fn = ObjectFactory::create_native_function("has", reflect_has, 2);
    auto delete_property_fn = ObjectFactory::create_native_function("deleteProperty", reflect_delete_property, 2);
    auto own_keys_fn = ObjectFactory::create_native_function("ownKeys", reflect_own_keys, 1);
    auto get_prototype_of_fn = ObjectFactory::create_native_function("getPrototypeOf", reflect_get_prototype_of, 1);
    auto set_prototype_of_fn = ObjectFactory::create_native_function("setPrototypeOf", reflect_set_prototype_of, 2);
    auto is_extensible_fn = ObjectFactory::create_native_function("isExtensible", reflect_is_extensible, 1);
    auto prevent_extensions_fn = ObjectFactory::create_native_function("preventExtensions", reflect_prevent_extensions, 1);
    auto apply_fn = ObjectFactory::create_native_function("apply", reflect_apply, 3);
    auto construct_fn = ObjectFactory::create_native_function("construct", reflect_construct, 2);
    auto get_own_property_descriptor_fn = ObjectFactory::create_native_function("getOwnPropertyDescriptor", reflect_get_own_property_descriptor, 2);
    auto define_property_fn = ObjectFactory::create_native_function("defineProperty", reflect_define_property, 3);

    // Reflect.* methods are writable, configurable, non-enumerable per spec (BuiltinFunction attrs).
    reflect_obj->set_property("get", Value(get_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("set", Value(set_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("has", Value(has_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("deleteProperty", Value(delete_property_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("ownKeys", Value(own_keys_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("getPrototypeOf", Value(get_prototype_of_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("setPrototypeOf", Value(set_prototype_of_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("isExtensible", Value(is_extensible_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("preventExtensions", Value(prevent_extensions_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("apply", Value(apply_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("construct", Value(construct_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("getOwnPropertyDescriptor", Value(get_own_property_descriptor_fn.release()), PropertyAttributes::BuiltinFunction);
    reflect_obj->set_property("defineProperty", Value(define_property_fn.release()), PropertyAttributes::BuiltinFunction);

    PropertyDescriptor reflect_tag_desc(Value(std::string("Reflect")), PropertyAttributes::Configurable);
    reflect_obj->set_property_descriptor(Symbol::TO_STRING_TAG, reflect_tag_desc);

    ctx.register_built_in_object("Reflect", reflect_obj.release());
}

Object* Reflect::to_object(const Value& value, Context& ctx, const char* who) {
    if (value.is_object()) {
        return value.as_object();
    }
    if (value.is_function()) {
        return static_cast<Object*>(value.as_function());
    }
    ctx.throw_type_error(std::string(who ? who : "Reflect operation") + " called on non-object");
    return nullptr;
}

std::string Reflect::to_property_key(const Value& value) {
    return value.to_property_key();
}

PropertyDescriptor Reflect::to_property_descriptor(const Value& value) {
    return PropertyDescriptor(value);
}

Value Reflect::from_property_descriptor(const PropertyDescriptor& desc, Context* realm_hint) {
    // get_property_descriptor()/get_own_property_descriptor_trap() only return a Generic-typed
    // descriptor for a property that doesn't exist at all (existing data/accessor properties are
    // always typed Data/Accessor) -- so Generic here means "undefined" per spec.
    if (desc.is_generic_descriptor()) {
        return Value();
    }
    auto desc_obj = ObjectFactory::create_object();
    fixup_object_realm(desc_obj.get(), realm_hint);
    if (desc.is_accessor_descriptor()) {
        Object* getter = desc.has_getter() ? desc.get_getter() : nullptr;
        Object* setter = desc.has_setter() ? desc.get_setter() : nullptr;
        desc_obj->set_property("get", getter ? Value(static_cast<Function*>(getter)) : Value());
        desc_obj->set_property("set", setter ? Value(static_cast<Function*>(setter)) : Value());
    } else {
        desc_obj->set_property("value", desc.get_value());
        desc_obj->set_property("writable", Value(desc.is_writable()));
    }
    desc_obj->set_property("enumerable", Value(desc.is_enumerable()));
    desc_obj->set_property("configurable", Value(desc.is_configurable()));
    return Value(desc_obj.release());
}

}
