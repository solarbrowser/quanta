/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/runtime/Symbol.h"
#include <span>
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/gc/Heap.h"
#include "quanta/core/engine/Context.h"
#include <sstream>
#include <atomic>

namespace Quanta {

void Symbol::gc_trace_roots(Visitor& v) {
    for (const auto& e : well_known_symbols_) v.visit_symbol(e.second.get());
    for (const auto& e : global_registry_) v.visit_symbol(e.second.get());
    for (const auto& e : user_symbol_registry_) v.visit_symbol(e.second);
}


void* Symbol::operator new(size_t size) {
    return Heap::active().allocate(size, CellKind::Symbol);
}

void Symbol::operator delete(void* p) noexcept {
    Heap::cell_free(p);
}


constinit thread_local uint64_t Symbol::next_id_ = 1;
thread_local std::unordered_map<std::string, std::unique_ptr<Symbol>> Symbol::well_known_symbols_;
thread_local std::unordered_map<std::string, std::unique_ptr<Symbol>> Symbol::global_registry_;
thread_local std::unordered_map<std::string, Symbol*> Symbol::user_symbol_registry_;

const std::string Symbol::ITERATOR = "\xFF" "Symbol.iterator";
const std::string Symbol::ASYNC_ITERATOR = "\xFF" "Symbol.asyncIterator";
const std::string Symbol::MATCH = "\xFF" "Symbol.match";
const std::string Symbol::MATCH_ALL = "\xFF" "Symbol.matchAll";
const std::string Symbol::REPLACE = "\xFF" "Symbol.replace";
const std::string Symbol::SEARCH = "\xFF" "Symbol.search";
const std::string Symbol::SPLIT = "\xFF" "Symbol.split";
const std::string Symbol::HAS_INSTANCE = "\xFF" "Symbol.hasInstance";
const std::string Symbol::IS_CONCAT_SPREADABLE = "\xFF" "Symbol.isConcatSpreadable";
const std::string Symbol::SPECIES = "\xFF" "Symbol.species";
const std::string Symbol::TO_PRIMITIVE = "\xFF" "Symbol.toPrimitive";
const std::string Symbol::TO_STRING_TAG = "\xFF" "Symbol.toStringTag";
const std::string Symbol::UNSCOPABLES = "\xFF" "Symbol.unscopables";
const std::string Symbol::DISPOSE = "\xFF" "Symbol.dispose";
const std::string Symbol::ASYNC_DISPOSE = "\xFF" "Symbol.asyncDispose";

Symbol::Symbol(const std::string& description) : description_(description), id_(next_id_++) {}

std::unique_ptr<Symbol> Symbol::create(const std::string& description, bool has_description) {
    auto sym = std::unique_ptr<Symbol>(new Symbol(description));
    sym->has_description_ = has_description;
    // Register user symbols for getOwnPropertySymbols lookup
    std::string key = sym->to_property_key();
    if (key.starts_with("\xFF" "sym:")) {
        user_symbol_registry_[key] = sym.get();
    }
    return sym;
}

Symbol* Symbol::for_key(const std::string& key) {
    auto it = global_registry_.find(key);
    if (it != global_registry_.end()) {
        return it->second.get();
    }
    
    auto symbol = create(key);
    Symbol* ptr = symbol.get();
    global_registry_[key] = std::move(symbol);
    return ptr;
}

std::string Symbol::key_for(Symbol* symbol) {
    for (const auto& pair : global_registry_) {
        if (pair.second->equals(symbol)) {
            return pair.first;
        }
    }
    return "";
}

Symbol* Symbol::get_well_known(const std::string& name) {
    auto it = well_known_symbols_.find(name);
    if (it != well_known_symbols_.end()) {
        return it->second.get();
    }
    return nullptr;
}

// `key` is the mark and the name; the name alone is what the symbol calls itself.
void Symbol::add_well_known(const std::string& key) {
    std::unique_ptr<Symbol> symbol = create(key.substr(1));
    user_symbol_registry_.erase(symbol->property_key_cache_);
    symbol->property_key_cache_ = key;
    well_known_symbols_[key] = std::move(symbol);
}

void Symbol::initialize_well_known_symbols() {
    if (!well_known_symbols_.empty()) return;
    add_well_known(ITERATOR);
    add_well_known(ASYNC_ITERATOR);
    add_well_known(MATCH);
    add_well_known(MATCH_ALL);
    add_well_known(REPLACE);
    add_well_known(SEARCH);
    add_well_known(SPLIT);
    add_well_known(HAS_INSTANCE);
    add_well_known(IS_CONCAT_SPREADABLE);
    add_well_known(SPECIES);
    add_well_known(TO_PRIMITIVE);
    add_well_known(TO_STRING_TAG);
    add_well_known(UNSCOPABLES);
    add_well_known(DISPOSE);
    add_well_known(ASYNC_DISPOSE);
}

std::string Symbol::to_string() const {
    std::ostringstream oss;
    oss << "Symbol(";
    if (!description_.empty()) {
        oss << description_;
    }
    oss << ")";
    return oss.str();
}

std::string Symbol::to_property_key() const {
    return property_key();
}

const std::string& Symbol::property_key() const {
    // A well-known symbol's key was given to it (add_well_known). Any other uses a unique key based on their ID, fixed for
    // the Symbol's lifetime -- built once and reused for every further key
    // this Symbol names.
    if (property_key_cache_.empty()) {
        property_key_cache_ = "\xFF" "sym:" + std::to_string(id_);
    }
    return property_key_cache_;
}

bool Symbol::equals(const Symbol* other) const {
    return other && id_ == other->id_;
}

Symbol* Symbol::find_by_property_key(const std::string& key) {
    auto it = user_symbol_registry_.find(key);
    if (it != user_symbol_registry_.end()) {
        return it->second;
    }
    // A well-known symbol's key is its own name ("Symbol.iterator"), which the
    // user registry never holds. Without this the reflective operations --
    // getOwnPropertySymbols, Reflect.ownKeys -- reported the key as a string
    // and never as the symbol it is.
    for (const auto& e : well_known_symbols_) {
        if (e.second && e.second->to_property_key() == key) return e.second.get();
    }
    return nullptr;
}

Value Symbol::symbol_constructor(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    std::string description = "";
    if (!args.empty() && !args[0].is_undefined()) {
        description = args[0].to_string();
    }
    
    auto symbol = create(description);
    return Value(symbol.release());
}

Value Symbol::symbol_for(Context& ctx, std::span<const Value> args, Value receiver) {
    Value key_val = args.empty() ? Value() : args[0];
    // Spec: ToString(key) -- unlike ToPropertyKey, a Symbol argument must throw TypeError.
    if (key_val.is_symbol()) {
        ctx.throw_type_error("Cannot convert a Symbol value to a string");
        return Value();
    }
    std::string key = key_val.to_property_key();
    if (ctx.has_exception()) return Value();
    Symbol* symbol = for_key(key);
    return Value(symbol);
}

Value Symbol::symbol_key_for(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty() || !args[0].is_symbol()) {
        ctx.throw_type_error("Symbol.keyFor requires a symbol argument");
        return Value();
    }
    
    Symbol* symbol = args[0].as_symbol();
    std::string key = key_for(symbol);
    if (key.empty()) {
        return Value();
    }
    return Value(key);
}

Value Symbol::symbol_to_string(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)args;
    
    Value this_value = receiver;
    if (!this_value.is_symbol()) {
        ctx.throw_exception(Value(std::string("Symbol.prototype.toString called on non-symbol")));
        return Value();
    }
    
    Symbol* symbol = this_value.as_symbol();
    return Value(symbol->to_string());
}

Value Symbol::symbol_value_of(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)args;
    
    Value this_value = receiver;
    if (!this_value.is_symbol()) {
        ctx.throw_exception(Value(std::string("Symbol.prototype.valueOf called on non-symbol")));
        return Value();
    }
    
    return this_value;
}

}
