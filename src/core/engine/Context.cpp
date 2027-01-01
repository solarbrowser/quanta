/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/parser/NamePool.h"
#include "quanta/core/gc/FiberRegistry.h"
#include <span>
#include <deque>
#include <mutex>
#include "quanta/wasm/JSApi.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/engine/builtins/ArrayBuiltin.h"
#include "quanta/core/engine/builtins/StringBuiltin.h"
#include "quanta/core/engine/builtins/ObjectBuiltin.h"
#include "quanta/core/engine/builtins/NumberBuiltin.h"
#include "quanta/core/engine/builtins/BooleanBuiltin.h"
#include "quanta/core/engine/builtins/FunctionBuiltin.h"
#include "quanta/core/engine/builtins/BigIntBuiltin.h"
#include "quanta/core/engine/builtins/SymbolBuiltin.h"
#include "quanta/core/engine/builtins/ErrorBuiltin.h"
#include "quanta/core/engine/builtins/JsonBuiltin.h"
#include "quanta/core/engine/builtins/MathBuiltin.h"
#include "quanta/core/engine/builtins/IntlBuiltin.h"
#include "quanta/core/engine/builtins/DateBuiltin.h"
#include "quanta/core/engine/builtins/RegExpBuiltin.h"
#include "quanta/core/engine/builtins/PromiseBuiltin.h"
#include "quanta/core/engine/builtins/DisposableBuiltin.h"
#include "quanta/core/engine/builtins/ShadowRealmBuiltin.h"
#include "quanta/core/engine/builtins/IteratorBuiltin.h"
#include "quanta/core/engine/builtins/ArrayBufferBuiltin.h"
#include "quanta/core/engine/builtins/TypedArrayBuiltin.h"
#include "quanta/core/engine/builtins/GlobalsBuiltin.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/Async.h"
#include "quanta/core/runtime/Iterator.h"
#include "quanta/core/runtime/Generator.h"
#include "quanta/core/runtime/MapSet.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/Error.h"
#include "quanta/parser/AST.h"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace Quanta {

#if defined(__GLIBCXX__)
static_assert(sizeof(Context) == 192);
static_assert(sizeof(Environment) == 80);  // (one entry of its own: the rest follow it, see Environment::create)
#else
static_assert(sizeof(Context) <= 896);
static_assert(sizeof(Environment) <= 512);
#endif

ContextSurvivorGuard::~ContextSurvivorGuard() {
    if (!ptr) return;
    // Provably unreachable from anywhere -- see the doc comment above the
    // struct. Let it destruct normally instead of paying survivor-pool
    // registration (which also forces extra major GC cycles, Heap.cpp).
    if (!ptr->exposed_to_escape() &&
        (!ptr->get_owned_env() || !ptr->get_owned_env()->is_escaped())) {
        return;
    }
    if (eng) eng->add_survivor_context(ptr.release());
}

bool Environment::try_write_declarative_chain(const std::string* key, const Value& value) {
    for (Environment* e = this; e; e = e->outer_environment_) {
        if (e->type_ == Type::Object) return false;
        BindingSlot* s = e->slots_.find_interned(key);
        if (!s) continue;
        if (!s->initialized || !s->mutable_flag) return false;
        Collector::write_barrier_env_for(e, value);
        s->value = value;
        return true;
    }
    return false;
}

void Environment::gc_trace(Visitor& v) const {
    slots_.for_each([&v](const std::string&, const BindingSlot& slot) { v.visit(slot.value); });
    v.visit_object(binding_object_);
    v.visit_environment(outer_environment_);
}

void Context::gc_trace(Visitor& v) const {
    v.visit_environment(lexical_environment_);
    v.visit_environment(variable_environment_);
    // Usually the same object as lexical_environment_ (this realm's global
    // context sets both together -- see Program::hoist_lexical_declarations),
    // but traced separately/unconditionally so it stays reachable even
    // between top-level script runs, when nothing else necessarily points
    // to it.
    v.visit_environment(script_global_lexical_env_);
    v.visit_environment(owned_env_);
    for (const CallState* state = call_; state; state = state->outer) v.visit(state->this_value);
    v.visit_object(global_object_);
    if (builtins_) {
        if (builtins_->realm) builtins_->realm->trace(v);
        for (const auto& e : builtins_->objects) v.visit_object(e.second);
        for (const auto& e : builtins_->functions) v.visit_object(e.second);
        v.visit_object(builtins_->arguments_iterator);
        for (Object* t : builtins_->arguments_template) v.visit_object(t);
    }
    v.visit(current_exception_);
    v.visit(return_value_);
    for (const CallState* state = call_; state; state = state->outer) v.visit(state->new_target);
    v.visit(import_meta_);
}


namespace {
// Freed Context blocks awaiting reuse. Never subclassed, so every block is
// exactly sizeof(Context) -- no per-block size bookkeeping needed.
constexpr size_t kContextPoolCap = 16384;
struct ContextPool { void* head; size_t count; };
constinit thread_local ContextPool g_context_pool = {nullptr, 0};  // chained like the environment pool below

// QUANTA_GC_POISON covers heap CELLS (Collector.cpp's sweep), and neither a
// Context nor an Environment is one -- both are pooled plain C++ objects, so a
// freed one keeps its bytes and a use-after-free reads plausible data instead
// of crashing. Under the same flag, stop pooling them and stamp the block
// before handing it back, so a stale pointer fails loudly (and lands in ASan's
// quarantine) rather than silently answering. Without this the pool makes ASan
// blind to exactly the class of bug the collector can introduce here.
bool environment_poison() {
    static const bool on = [] {
        const char* v = std::getenv("QUANTA_GC_POISON");
        return v && *v && *v != '0';
    }();
    return on;
}
}

void* Context::operator new(size_t size) {
    if (void* p = g_context_pool.head) {
        g_context_pool.head = *static_cast<void**>(p);
        g_context_pool.count--;
        return p;
    }
    return ::operator new(size);
}

void Context::operator delete(void* ptr) {
    if (!ptr) return;
    if (environment_poison()) {
        std::memset(ptr, 0xE5, sizeof(Context));
        ::operator delete(ptr);
        return;
    }
    if (g_context_pool.count < kContextPoolCap) {
        *static_cast<void**>(ptr) = g_context_pool.head;
        g_context_pool.head = ptr;
        g_context_pool.count++;
        return;
    }
    ::operator delete(ptr);
}

void Environment::SlotMap::note_owner_impure(const void* map) { Heap::note_impure(map); }

void Environment::SlotMap::index_build() {
    size_t size = 64;
    while (size < 2u * ext_capacity) size <<= 1;
    ensure_overflow();      // (the index lives in the overflow map's allocation, which tells the sweep to destroy the cell)
    overflow->index.reset(new uint16_t[size]());
    overflow->index_mask = size - 1;
    for (uint16_t i = 0; i < ext_capacity; i++) if (ext[i].key()) index_insert(&ext[i]);
}

void Environment::SlotMap::ensure_overflow() {
    if (!overflow) {
        overflow = std::make_unique<OverflowHolder>();
        note_owner_impure(this);
    }
}

Environment* Environment::create(Type type, Environment* outer, size_t total_slots, int site) {
    // (Past the bound the first ones are still reserved, which the compiler numbered first; the rest are found by name. One made without a count has the
    // room every environment had in itself before, for the names it is given one by one.)
    if (total_slots == 0) total_slots = SlotMap::kDefaultSlots;
    const size_t extra = total_slots > SlotMap::kInlineCapacity ? std::min(total_slots, SlotMap::kMaxReservedSlots) - SlotMap::kInlineCapacity : 0;
    void* mem = Heap::active().allocate_pure(sizeof(Environment) + extra * sizeof(SlotMap::InlineEntry), CellKind::Environment);
    Environment* e = new (mem) Environment(type, outer);
    if (extra) e->slots_.adopt_trailing(reinterpret_cast<SlotMap::InlineEntry*>(e + 1), extra);
    return e;
}

bool Environment::build_image(size_t total_slots, size_t seeds, void (*seed)(Environment*, const void*), const void* arg, std::vector<uint64_t>& out) {
    if (total_slots == 0) total_slots = SlotMap::kDefaultSlots;  // (as create does)
    const size_t extra = total_slots > SlotMap::kInlineCapacity ? std::min(total_slots, SlotMap::kMaxReservedSlots) - SlotMap::kInlineCapacity : 0;
    const size_t bytes = sizeof(Environment) + extra * sizeof(SlotMap::InlineEntry);
    if (bytes % 8) return false;
    std::vector<uint64_t> buf(bytes / 8, 0);
    Environment* e = new (buf.data()) Environment(Type::Function, nullptr);
    if (extra) e->slots_.adopt_trailing(reinterpret_cast<SlotMap::InlineEntry*>(e + 1), extra);
    if (!e->fresh_with_room(seeds)) return false;
    seed(e, arg);
    // Nothing in a fresh, seeded environment owns memory (create() makes it a pure cell for that reason): checked here, as the copy is never destroyed.
    if (e->slots_.overflow || e->slots_.ext_owned || e->lexical_names_ || e->binding_object_) return false;
    if (extra) e->slots_.ext = nullptr;      // (the copy points it at its own trailing entries)
    out = std::move(buf);
    return true;
}
size_t Environment::jit_outer_offset() { return offsetof(Environment, outer_environment_); }
size_t Environment::jit_layout_id_offset() { return offsetof(Environment, layout_id_); }
namespace {
std::mutex& layout_registry_mutex() { static std::mutex m; return m; }
std::deque<Environment::LayoutRecord>& layout_registry() { static auto* r = new std::deque<Environment::LayoutRecord>(); return *r; }
}
uint32_t Environment::register_layout(std::vector<const std::string*> keys, std::vector<uint8_t> flags) {
    std::lock_guard<std::mutex> lock(layout_registry_mutex());
    auto& r = layout_registry();
    if (r.size() >= 0x7FFFFFF0u) return 0;
    r.push_back(LayoutRecord{std::move(keys), std::move(flags)});
    return static_cast<uint32_t>(r.size());
}
const Environment::LayoutRecord* Environment::layout_record(uint32_t id) {
    id &= ~kFarEntries;
    if (id == 0) return nullptr;
    std::lock_guard<std::mutex> lock(layout_registry_mutex());
    auto& r = layout_registry();
    return id <= r.size() ? &r[id - 1] : nullptr;
}
size_t Environment::jit_ext_offset() { return offsetof(Environment, slots_) + offsetof(SlotMap, ext); }
size_t Environment::jit_escaped_offset() { return offsetof(Environment, escaped_); }
size_t Environment::jit_referenced_offset() { return offsetof(Environment, referenced_); }
size_t Environment::jit_inner_count_offset() { return offsetof(Environment, inner_count_); }

size_t Context::jit_call_offset() { return offsetof(Context, call_); }
void Context::jit_class_field_init_bit(size_t& byte, uint8_t& mask) {
    // A bit-field has no offset to take: the flag is set on a zeroed copy of the layout, and the byte that changed is it.
    alignas(Context) unsigned char a[sizeof(Context)] = {}, b[sizeof(Context)] = {};
    reinterpret_cast<Context*>(b)->in_class_field_init_ = true;
    byte = 0; mask = 0;
    for (size_t i = 0; i < sizeof(Context); i++) if (a[i] != b[i]) { byte = i; mask = static_cast<uint8_t>(a[i] ^ b[i]); break; }
}

void Context::jit_exposed_bit(size_t& byte, uint8_t& mask) {
    alignas(Context) unsigned char a[sizeof(Context)] = {}, b[sizeof(Context)] = {};
    reinterpret_cast<Context*>(b)->exposed_to_escape_ = true;
    byte = 0; mask = 0;
    for (size_t i = 0; i < sizeof(Context); i++) if (a[i] != b[i]) { byte = i; mask = static_cast<uint8_t>(a[i] ^ b[i]); break; }
}

void Context::jit_param_eval_bit(size_t& byte, uint8_t& mask) {
    alignas(Context) unsigned char a[sizeof(Context)] = {}, b[sizeof(Context)] = {};
    reinterpret_cast<Context*>(b)->in_param_eval_ = true;
    byte = 0; mask = 0;
    for (size_t i = 0; i < sizeof(Context); i++) if (a[i] != b[i]) { byte = i; mask = static_cast<uint8_t>(a[i] ^ b[i]); break; }
}

Environment* Environment::create(Object* binding_object, Environment* outer, int site) {
    void* mem = Heap::active().allocate_pure(sizeof(Environment), CellKind::Environment);
    Environment* e = new (mem) Environment(binding_object, outer);
    return e;
}


Context::Context(Engine* engine, Type type)
    : type_(type), state_(State::Running),
      has_exception_(false), has_return_value_(false), has_break_(false), has_continue_(false),
      super_called_(false),
      lexical_environment_(nullptr), variable_environment_(nullptr),
      execution_depth_(0), global_object_(nullptr), current_exception_(),
      return_value_(),
      engine_(engine), current_filename_(Shape::intern("<unknown>")) {

    if (type == Type::Global) {
        initialize_global_context();
    }
}

Context::Context(Engine* engine, Context* parent, Type type)
    : type_(type), state_(State::Running),
      has_exception_(false), has_return_value_(false), has_break_(false), has_continue_(false),
      super_called_(false),
      lexical_environment_(nullptr), variable_environment_(nullptr),
      own_call_{parent ? parent->call_->this_value : Value(), Value(), parent && type != Type::Function ? parent->call_->strict : false},
      execution_depth_(0), global_object_(parent ? parent->global_object_ : nullptr),
      current_exception_(), return_value_(),
      engine_(engine), current_filename_(parent ? parent->current_filename_ : Shape::intern("<unknown>")) {



    // Builtins are registered once on the global context; children resolve
    // through that root instead of copying both maps on every call (the
    // copies dominated call-heavy profiles). The root is the engine's
    // global context, which outlives every child -- a parent pointer would
    // dangle for contexts that outlive their creator (generators/fibers).
    builtins_root_ = parent ? (parent->builtins_root_ ? parent->builtins_root_ : parent) : nullptr;
}


Context* CallContextPool::make_context(Engine* engine, Context* parent) {
    return new Context(engine, parent, Context::Type::Function);
}

void CallContextPool::hand_to_survivors(Context* ctx, Engine* engine) {
    if (engine) engine->add_survivor_context(ctx);
    else delete ctx;
}

void CallContextPool::destroy(Context* ctx) { delete ctx; }

void CallContextPool::drain() {
    for (size_t i = 0; i < g_call_context_pool_len; ++i) delete g_call_context_pool[i];
    g_call_context_pool_len = 0;
}

void Context::release_owned_env() {
    if (!owned_env_) return;
    // Block scopes still open when the environment goes back were abandoned
    // outright: a `return` out of a loop body or an exception unwinding past
    // one leaves its Environment on the chain with nothing else pointing at
    // it. They go through the same path pop_block_scope uses, which is what
    // decides whether a closure could still be holding one.
    //
    // Only after the walk has found owned_env_ on this chain: a context that
    // took no environment of its own is looking at a scope chain that belongs
    // to somebody else, and those are not ours to free.
    if (lexical_environment_ && lexical_environment_ != owned_env_) {
        bool chain_is_ours = false;
        for (Environment* e = lexical_environment_; e; e = e->get_outer()) {
            if (e == owned_env_) { chain_is_ours = true; break; }
        }
        if (chain_is_ours) {
            Environment* e = lexical_environment_;
            while (e != owned_env_) {
                Environment* outer = e->get_outer();
                if (!e->is_escaped()) Collector::release_env(e);
                else if (engine_) engine_->add_survivor_environment(e);
                e = outer;
            }
            lexical_environment_ = owned_env_;
        }
    }
    if (!owned_env_->is_escaped()) {
        Collector::release_env(owned_env_);
    } else if (engine_) {
        engine_->add_survivor_environment(owned_env_);
    }
    owned_env_ = nullptr;
    lexical_environment_ = nullptr;
    variable_environment_ = nullptr;
}

void Context::set_global_object(Object* global) {
    global_object_ = global;
}

bool Context::has_binding(const std::string& name) const {
    // `this` is frame state, always present, never a scope-chain binding.
    if (name == "this") return true;
    if (lexical_environment_) {
        return lexical_environment_->has_binding(name);
    }
    return false;
}

Value Context::get_binding(const std::string& name) const {
    if (name == "this") return call_->this_value;
    if (!check_execution_depth()) {
        const_cast<Context*>(this)->throw_exception(Value(std::string("execution depth exceeded")));
        return Value();
    }
    
    increment_execution_depth();
    Value result;
    
    if (lexical_environment_) {
        result = lexical_environment_->get_binding(name);
    } else {
        result = Value();
    }
    
    decrement_execution_depth();
    return result;
}

bool Context::set_binding(const std::string& name, const Value& value) {
    if (name == "this") { call_->this_value = value; return true; }
    if (lexical_environment_) {
        return lexical_environment_->set_binding(name, value);
    }
    return false;
}

Environment* Context::find_binding_env(const std::string& name) const {
    // No environment owns `this` any more -- callers fall back to get_binding,
    // which answers from the frame.
    if (name == "this") return nullptr;
    Environment* env = lexical_environment_;
    while (env) {
        if (env->has_own_binding(name)) return env;
        env = env->get_outer();
    }
    return nullptr;
}

Environment* Context::find_binding_env_interned(const std::string* key) const {
    if (*key == "this") return nullptr;  // see find_binding_env
    Environment* env = lexical_environment_;
    while (env) {
        if (env->has_own_binding_interned(key)) return env;
        env = env->get_outer();
    }
    return nullptr;
}

Environment* Environment::find_binding_env(const std::string& name) {
    if (has_own_binding(name)) return this;
    if (outer_environment_) return outer_environment_->find_binding_env(name);
    return nullptr;
}

std::unordered_map<std::string, Value> Context::snapshot_bindings() const {
    std::unordered_map<std::string, Value> snap;
    Environment* env = lexical_environment_;
    while (env) {
        for (const auto& name : env->get_binding_names()) {
            if (snap.find(name) == snap.end()) {
                Value v = env->get_binding(name);
                if (!v.is_undefined()) snap[name] = v;
            }
        }
        env = env->get_outer();
    }
    return snap;
}

void Context::restore_bindings(const std::unordered_map<std::string, Value>& snapshot) {
    for (const auto& pair : snapshot) {
        // Use set_binding which walks the chain to find and update the binding
        if (lexical_environment_ && lexical_environment_->has_binding(pair.first)) {
            lexical_environment_->set_binding(pair.first, pair.second);
        }
    }
}

bool Context::is_lexical_const(const std::string& name) const {
    Environment* env = lexical_environment_;
    while (env) {
        if (env->get_type() == Environment::Type::Object) {
            if (env->is_const_binding(name)) return true;
            if (env->get_binding_object() && env->get_binding_object()->has_property(name)) return false;
        } else if (env->has_mutable_flag(name)) {
            return !env->is_mutable_binding(name);
        }
        env = env->get_outer();
    }
    return false;
}

bool Context::create_binding(const std::string& name, const Value& value, bool mutable_binding, bool deletable, bool enumerable) {
    if (name == "this") { call_->this_value = value; return true; }
    if (variable_environment_) {
        return variable_environment_->create_binding(name, value, mutable_binding, deletable, enumerable);
    }
    return false;
}

void Context::create_binding_force(const std::string& name, const Value& value) {
    if (name == "this") { call_->this_value = value; return; }
    if (variable_environment_) {
        variable_environment_->force_set_binding(name, value);
    }
}

uint32_t Environment::s_binding_shadow_epoch = 1;

void Context::create_lexical_binding_force(const std::string& name, const Value& value) {
    // A binding the scope already has in a slot of its own (a block's function declaration made again each time the block is entered) is
    // written where it is: nothing is shadowed, so the name lookups cached across scopes (the shadow epoch's) still hold. A new binding, or
    // one of an object environment, may hide an outer one.
    const bool in_place = lexical_environment_ && lexical_environment_->get_type() != Environment::Type::Object &&
                          lexical_environment_->has_own_binding(name);
    if (!in_place) Environment::bump_binding_shadow_epoch();
    if (lexical_environment_) {
        lexical_environment_->force_set_binding(name, value);
    }
}

bool Context::create_var_binding(const std::string& name, const Value& value, bool mutable_binding) {
    if (variable_environment_) {
        // Regular var has DontDelete (non-deletable). Variables created by eval are deletable
        // per spec 18.2.1.3 CreateGlobalVarBinding(N, true).
        bool deletable = (type_ == Type::Eval);
        return variable_environment_->create_binding(name, value, mutable_binding, deletable);
    }
    return false;
}

bool Context::create_lexical_binding(const std::string& name, const Value& value, bool mutable_binding) {
    if (lexical_environment_) {
        bool ok = lexical_environment_->create_binding(name, value, mutable_binding, false); // lexical bindings are never deletable
        if (ok) {
            lexical_environment_->mark_lexical_declaration(name);
            if (!mutable_binding) lexical_environment_->mark_const_binding(name);
        }
        return ok;
    }
    return false;
}

void Context::create_global_function_binding(const std::string& name, const Value& value, bool configurable) {
    if (variable_environment_) {
        variable_environment_->create_global_function_binding(name, value, configurable);
    }
}

bool Context::is_in_tdz(const std::string& name) const {
    Environment* env = lexical_environment_;
    while (env) {
        bool in_tdz = false;
        if (env->declarative_binding_tdz(name, in_tdz)) return in_tdz;
        env = env->get_outer();
    }
    return false;
}

bool Context::is_in_tdz_interned(const std::string* key) const {
    Environment* env = lexical_environment_;
    while (env) {
        bool in_tdz = false;
        if (env->declarative_binding_tdz_interned(key, in_tdz)) return in_tdz;
        env = env->get_outer();
    }
    return false;
}

bool Context::delete_binding(const std::string& name) {
    // Walk the lexical environment chain to find the first env that owns this binding,
    // so that `delete x` inside a with(obj) block deletes from obj, not the global.
    Environment* env = lexical_environment_;
    while (env) {
        if (env->has_own_binding(name)) {
            return env->delete_binding(name);
        }
        env = env->get_outer();
    }
    // Unresolvable reference: spec 13.5.1.2 step 4c -- return true
    return true;
}

void Context::throw_exception(const Value& exception, bool raw) {
    // QUANTA_TRACE_THROW=1: every exception as it is thrown, for finding what a
    // script swallows (a page's own try/catch hides what it probed and failed).
    static const bool trace_throw = std::getenv("QUANTA_TRACE_THROW") != nullptr;
    if (__builtin_expect(trace_throw, 0)) {
        std::string what = exception.is_string() ? exception.to_string() : std::string("(value)");
        if (exception.is_object()) {
            Object* o = exception.as_object();
            Value m = o->get_property("message");
            Value n = o->get_property("name");
            if (has_exception()) clear_exception();
            what = (n.is_string() ? n.to_string() : std::string("Error")) + ": " + (m.is_string() ? m.to_string() : std::string());
        }
        fprintf(stderr, "THROW %s\n", what.substr(0, 300).c_str());
        // QUANTA_TRACE_THROW=2: the stack the error carries, too.
        static const bool with_stack = std::getenv("QUANTA_TRACE_THROW")[0] == '2';
        if (with_stack && exception.is_object()) {
            Value st = exception.as_object()->get_property("stack");
            if (has_exception()) clear_exception();
            if (st.is_string()) fprintf(stderr, "%s\n", st.to_string().substr(0, 900).c_str());
        }
    }
    if (exception.is_string() && !raw) {
        std::string error_msg = exception.to_string();

        // Parse error type from message prefix (e.g., "TypeError: message")
        std::string error_type;
        std::string message = error_msg;
        size_t colon_pos = error_msg.find(':');
        if (colon_pos != std::string::npos) {
            error_type = error_msg.substr(0, colon_pos);
            message = error_msg.substr(colon_pos + 1);
            // Trim leading whitespace from message
            size_t start = message.find_first_not_of(" \t");
            if (start != std::string::npos) {
                message = message.substr(start);
            }
        }

        // Create appropriate Error object based on type prefix
        std::unique_ptr<Error> error_obj;
        Object* prototype = nullptr;

        if (error_type == "TypeError") {
            error_obj = Error::create_type_error(message);
            prototype = get_built_in_object("TypeError");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        } else if (error_type == "ReferenceError") {
            error_obj = Error::create_reference_error(message);
            prototype = get_built_in_object("ReferenceError");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        } else if (error_type == "SyntaxError") {
            error_obj = Error::create_syntax_error(message);
            prototype = get_built_in_object("SyntaxError");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        } else if (error_type == "RangeError") {
            error_obj = Error::create_range_error(message);
            prototype = get_built_in_object("RangeError");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        } else if (error_type == "URIError") {
            error_obj = Error::create_uri_error(message);
            prototype = get_built_in_object("URIError");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        } else if (error_type == "EvalError") {
            error_obj = Error::create_eval_error(message);
            prototype = get_built_in_object("EvalError");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        } else {
            // Default to generic Error
            error_obj = Error::create_error(error_msg);
            prototype = get_built_in_object("Error");
            if (prototype) {
                prototype = prototype->get_property("prototype").as_object();
            }
        }

        // Set the prototype for proper toString inheritance
        if (prototype) {
            error_obj->initialize_prototype(prototype);
        }

        current_exception_ = Value(error_obj.release());
    } else {
        current_exception_ = exception;
    }

    has_exception_ = true;
    state_ = State::Thrown;

    if (current_exception_.is_object()) {
        Object* obj = current_exception_.as_object();
        Error* error = as_error(obj);
        if (error) {
            error->generate_stack_trace();
        }
    }
}

void Context::clear_exception() {
    current_exception_ = Value();
    has_exception_ = false;
    if (state_ == State::Thrown) {
        state_ = State::Running;
    }
}

void Context::throw_error(const std::string& message) {
    auto error = Error::create_error(message);
    error->generate_stack_trace();
    Value error_ctor = intrinsic_error_constructor("Error");
    if (error_ctor.is_function()) {
        Value proto = error_ctor.as_function()->get_property("prototype");
        if (proto.is_object()) error->initialize_prototype(proto.as_object());
    }
    throw_exception(Value(error.release()));
}

// The scope chain answers first, so code that shadowed the constructor still
// sees its own. But a `with` object in the way can refuse the name or throw
// outright -- a revoked Proxy does both -- and an engine error must not come
// out prototype-less because of that, so the realm's global answers then. Any
// exception the chain lookup raised belongs to nobody and is dropped.
//
// An error belongs to the realm that is running, which is not this Context's when a
// native made in another realm was called on it: the native is the one throwing.
Value Context::intrinsic_error_constructor(const std::string& name) {
    Realm* running = g_current_realm;
    if (__builtin_expect(running && running->global_ctx && running->global_ctx != this &&
                 realm() != running, 0)) {
        return running->global_ctx->intrinsic_error_constructor(name);
    }
    const bool had_exception = has_exception();
    Value saved = had_exception ? get_exception() : Value();
    Value ctor = get_binding(name);
    if (!had_exception && has_exception()) clear_exception();
    if (!ctor.is_function()) {
        if (Object* global = get_global_object()) {
            Value from_realm = global->get_property(name);
            if (!had_exception && has_exception()) clear_exception();
            if (from_realm.is_function()) ctor = from_realm;
        }
    }
    if (had_exception && !has_exception()) throw_exception(saved, true);
    return ctor;
}

void Context::throw_type_error(const std::string& message) {
    auto error = Error::create_type_error(message.find(kRenameMark) == std::string::npos ? message : strip_rename_marks(message));
    error->generate_stack_trace();

    Value type_error_ctor = intrinsic_error_constructor("TypeError");
    if (type_error_ctor.is_function()) {
        Function* ctor_fn = type_error_ctor.as_function();
        Value proto = ctor_fn->get_property("prototype");
        if (proto.is_object()) {
            error->initialize_prototype(proto.as_object());
        }
    }

    throw_exception(Value(error.release()));
}

void Context::throw_type_error_as(Context& realm, const std::string& message) {
    if (&realm == this) {
        throw_type_error(message);
        return;
    }
    {
        RealmScope realm_scope(realm.realm());
        realm.throw_type_error(message);
    }
    Value exc = realm.get_exception();
    realm.clear_exception();
    throw_exception(exc, true);
}

void Context::throw_syntax_error_as(Context& realm, const std::string& message) {
    if (&realm == this) {
        throw_syntax_error(message);
        return;
    }
    {
        RealmScope realm_scope(realm.realm());
        realm.throw_syntax_error(message);
    }
    Value exc = realm.get_exception();
    realm.clear_exception();
    throw_exception(exc, true);
}

void Context::throw_reference_error(const std::string& message) {
    auto error = Error::create_reference_error(message.find(kRenameMark) == std::string::npos ? message : strip_rename_marks(message));
    error->generate_stack_trace();

    Value ref_error_ctor = intrinsic_error_constructor("ReferenceError");
    if (ref_error_ctor.is_function()) {
        Function* ctor_fn = ref_error_ctor.as_function();
        Value proto = ctor_fn->get_property("prototype");
        if (proto.is_object()) {
            error->initialize_prototype(proto.as_object());
        }
    }

    throw_exception(Value(error.release()));
}

void Context::throw_syntax_error(const std::string& message) {
    auto error = Error::create_syntax_error(message);
    error->generate_stack_trace();

    Value syntax_error_ctor = intrinsic_error_constructor("SyntaxError");
    if (syntax_error_ctor.is_function()) {
        Function* ctor_fn = syntax_error_ctor.as_function();
        Value proto = ctor_fn->get_property("prototype");
        if (proto.is_object()) {
            error->initialize_prototype(proto.as_object());
        }
    }

    throw_exception(Value(error.release()));
}

void Context::throw_range_error(const std::string& message) {
    auto error = Error::create_range_error(message);
    error->generate_stack_trace();

    Value range_error_ctor = intrinsic_error_constructor("RangeError");
    if (range_error_ctor.is_function()) {
        Function* ctor_fn = range_error_ctor.as_function();
        Value proto = ctor_fn->get_property("prototype");
        if (proto.is_object()) {
            error->initialize_prototype(proto.as_object());
        }
    }

    throw_exception(Value(error.release()));
}

void Context::throw_uri_error(const std::string& message) {
    auto error = Error::create_uri_error(message);
    error->generate_stack_trace();

    Value uri_error_ctor = intrinsic_error_constructor("URIError");
    if (uri_error_ctor.is_function()) {
        Function* ctor_fn = uri_error_ctor.as_function();
        Value proto = ctor_fn->get_property("prototype");
        if (proto.is_object()) {
            error->initialize_prototype(proto.as_object());
        }
    }

    throw_exception(Value(error.release()));
}

Value Context::get_import_meta() {
    if (import_meta_.is_undefined()) {
        auto meta_obj = ObjectFactory::create_object();
        // Null prototype, spec 13.3.12.1.
        meta_obj->initialize_prototype(nullptr);
        if (engine_ && engine_->module_host()) {
            // The host says what import.meta holds; the module's own URL is what it is told.
            Object* meta = meta_obj.get();
            import_meta_ = Value(meta_obj.release());
            engine_->module_host()->init_import_meta(*this, meta, *current_filename_);
            return import_meta_;
        }
        meta_obj->set_property("url", Value(std::string("file://") + *current_filename_));
        import_meta_ = Value(meta_obj.release());
    }
    return import_meta_;
}

void Context::queue_microtask(std::function<void()> task, std::vector<Value> keep_alive) {
    EventLoop::instance().queue_microtask(std::move(task), std::move(keep_alive), realm());
}

void Context::drain_microtasks() {
    EventLoop::instance().drain_microtasks();
}

bool Context::has_pending_microtasks() const {
    return EventLoop::instance().has_pending_microtasks();
}

Object* Context::regexp_prototype() const {
    if (builtins_ && builtins_->regexp_prototype) return builtins_->regexp_prototype;
    if (builtins_root_ && builtins_root_->builtins_) return builtins_root_->builtins_->regexp_prototype;
    return nullptr;
}

Object* Context::cached_intrinsic_prototype(int kind) const {
    if (builtins_ && builtins_->intrinsic_protos[kind]) return builtins_->intrinsic_protos[kind];
    if (builtins_root_ && builtins_root_->builtins_) return builtins_root_->builtins_->intrinsic_protos[kind];
    return nullptr;
}

void Context::cache_intrinsic_prototype(int kind, Object* proto) {
    Context* root = builtins_root_ ? builtins_root_ : this;
    if (!root->builtins_) return;
    root->builtins_->intrinsic_protos[kind] = proto;
}

void Context::set_regexp_prototype(Object* proto) {
    if (!builtins_) builtins_ = std::make_unique<BuiltinMaps>();
    builtins_->regexp_prototype = proto;
}

Object* Context::arguments_iterator() const {
    if (builtins_ && builtins_->arguments_iterator) return builtins_->arguments_iterator;
    if (builtins_root_ && builtins_root_->builtins_) return builtins_root_->builtins_->arguments_iterator;
    return nullptr;
}

void Context::set_arguments_iterator(Object* fn) {
    // The realm's root owns it, like every other builtin: a function context
    // is gone long before the realm is.
    Context* owner = builtins_root_ ? builtins_root_ : this;
    if (!owner->builtins_) owner->builtins_ = std::make_unique<BuiltinMaps>();
    owner->builtins_->arguments_iterator = fn;
}

Object* Context::arguments_template(bool poisoned) const {
    if (builtins_ && builtins_->arguments_template[poisoned]) return builtins_->arguments_template[poisoned];
    if (builtins_root_ && builtins_root_->builtins_) return builtins_root_->builtins_->arguments_template[poisoned];
    return nullptr;
}

void Context::set_arguments_template(bool poisoned, Object* made) {
    // The realm's root owns it, like every other builtin: a function context
    // is gone long before the realm is.
    Context* owner = builtins_root_ ? builtins_root_ : this;
    if (!owner->builtins_) owner->builtins_ = std::make_unique<BuiltinMaps>();
    owner->builtins_->arguments_template[poisoned] = made;
}

void Context::root_built_in_object(const std::string& key, Object* object) {
    if (!builtins_) builtins_ = std::make_unique<BuiltinMaps>();
    builtins_->objects[key] = object;
}

void Context::register_built_in_object(const std::string& name, Object* object) {
    root_built_in_object(name, object);

    if (global_object_) {
        Value binding_value;
        if (object->is_function()) {
            Function* func_ptr = static_cast<Function*>(object);
            binding_value = Value(func_ptr);
        } else {
            binding_value = Value(object);
        }
        PropertyDescriptor desc(binding_value, PropertyAttributes::BuiltinFunction);
        global_object_->set_property_descriptor(name, desc);
    }
}

void Context::register_built_in_function(const std::string& name, Function* function) {
    if (!builtins_) builtins_ = std::make_unique<BuiltinMaps>();
    builtins_->functions[name] = function;

    if (global_object_) {
        PropertyDescriptor desc(Value(function), PropertyAttributes::BuiltinFunction);
        global_object_->set_property_descriptor(name, desc);
    }
}

Object* Context::get_built_in_object(const std::string& name) const {
    if (builtins_) {
        auto it = builtins_->objects.find(name);
        if (it != builtins_->objects.end()) return it->second;
    }
    if (builtins_root_ && builtins_root_->builtins_) {
        auto rit = builtins_root_->builtins_->objects.find(name);
        if (rit != builtins_root_->builtins_->objects.end()) return rit->second;
    }
    return nullptr;
}

Function* Context::get_built_in_function(const std::string& name) const {
    if (builtins_) {
        auto it = builtins_->functions.find(name);
        if (it != builtins_->functions.end()) return it->second;
    }
    if (builtins_root_ && builtins_root_->builtins_) {
        auto rit = builtins_root_->builtins_->functions.find(name);
        if (rit != builtins_root_->builtins_->functions.end()) return rit->second;
    }
    return nullptr;
}

std::vector<std::string> Context::get_variable_names() const {
    std::vector<std::string> names;
    
    if (lexical_environment_) {
        auto env_names = lexical_environment_->get_binding_names();
        names.insert(names.end(), env_names.begin(), env_names.end());
    }
    
    return names;
}

std::string Context::debug_string() const {
    std::ostringstream oss;
    oss << "Context(type=" << static_cast<int>(type_)
        << ", state=" << static_cast<int>(state_)
        << ", has_exception=" << has_exception_ << ")";
    return oss.str();
}

bool Context::check_execution_depth() const {
    return execution_depth_ < max_execution_depth_;
}

void Context::initialize_global_context() {
    if (!builtins_) builtins_ = std::make_unique<BuiltinMaps>();
    builtins_->realm = engine_ ? engine_->realm() : nullptr;
    // Set before any builtin exists: each native made from here on names it.
    if (builtins_->realm) builtins_->realm->global_ctx = this;
    global_object_ = ObjectFactory::create_object().release();
    call_->this_value = global_object_ ? Value(global_object_) : Value();

    lexical_environment_ = Environment::create(global_object_, nullptr, 8);
    variable_environment_ = lexical_environment_;

    initialize_built_ins();

    // global_object_ predates Object.prototype's setup above; patch it now.
    if (!global_object_->get_prototype()) {
        Object* object_proto = ObjectFactory::get_object_prototype();
        if (object_proto) global_object_->initialize_prototype(object_proto);
    }

    setup_global_bindings();

    Wasm::register_webassembly_builtins(*this);
}

Function* Context::intrinsic_promise() {
    Realm* realm = g_current_realm;
    return realm ? realm->intrinsic_promise : nullptr;
}

Object* Context::primitive_prototype(PrimitiveKind kind) {
    Realm* realm = g_current_realm;
    return realm ? realm->primitive_protos[static_cast<size_t>(kind)] : nullptr;
}

void Context::capture_primitive_prototypes() {
    // Read off the bindings while they are still pristine -- this runs at the end
    // of initialize_built_ins, before any script. Each realm keeps its own, so
    // `"".constructor === String` holds in a realm whatever other realms exist.
    Realm* realm = this->realm();
    if (!realm) return;
    static const char* names[] = {"String", "Number", "Boolean", "BigInt", "Symbol"};
    for (size_t i = 0; i < static_cast<size_t>(PrimitiveKind::Count); i++) {
        Value ctor = get_binding(names[i]);
        if (!ctor.is_function()) continue;
        Value proto = ctor.as_function()->get_property("prototype");
        if (proto.is_object()) realm->primitive_protos[i] = proto.as_object();
    }
    Value promise_ctor = get_binding("Promise");
    if (promise_ctor.is_function()) realm->intrinsic_promise = promise_ctor.as_function();
}

void Context::initialize_built_ins() {
    Symbol::initialize_well_known_symbols();


    // Object builtin - moved to builtins/object/ObjectBuiltin.cpp
    register_object_builtins(*this);
    register_function_builtins(*this);

    register_bigint_builtins(*this);

    register_symbol_builtins(*this);
    
    Proxy::setup_proxy(*this);
    Reflect::setup_reflect(*this);

    Map::setup_map_prototype(*this);
    Set::setup_set_prototype(*this);
    
    WeakMap::setup_weakmap_prototype(*this);
    WeakSet::setup_weakset_prototype(*this);
    WeakRef::setup_weakref_prototype(*this);
    FinalizationRegistry::setup_finalization_registry_prototype(*this);

    AsyncUtils::setup_async_functions(*this);
    AsyncIterator::setup_async_iterator_prototype(*this);
    AsyncGenerator::setup_async_generator_prototype(*this);
    
    Iterator::setup_iterator_prototype(*this);

    register_iterator_helpers(*this);
    
    Generator::setup_generator_prototype(*this);
    
    register_number_builtins(*this);
    register_boolean_builtins(*this);
    
    register_error_builtins(*this);
    
    register_json_builtins(*this);
    
    register_math_builtins(*this);

    register_intl_builtins(*this);

    register_date_builtins(*this);
    
    // Error subtypes registered in register_error_builtins

    register_regexp_builtins(*this);
    
    register_promise_builtins(*this);

    register_disposable_builtins(*this);

    register_iterator_constructor(*this);

    register_shadow_realm_builtins(*this);

    register_arraybuffer_builtins(*this);
    Proxy::setup_proxy(*this);
    Reflect::setup_reflect(*this);

    // Everything is registered and still pristine here, which is the only
    // moment the intrinsics can be read off the globals honestly.
    capture_primitive_prototypes();
}


void Context::setup_global_bindings() {
    register_global_builtins(*this);

    // Set [[Prototype]] of built-in constructors to Function.prototype so that
    // Object.getPrototypeOf(Array) === Function.prototype etc.
    {
        Value fn_ctor = get_binding("Function");
        if (fn_ctor.is_function()) {
            Value fn_proto = fn_ctor.as_function()->get_property("prototype");
            if (fn_proto.is_object()) {
                Object* fp = fn_proto.as_object();
                static const char* ctors[] = {
                    "Array","Object","String","Number","Boolean","RegExp","Date",
                    "Error","TypeError","RangeError","ReferenceError","SyntaxError",
                    "URIError","EvalError","AggregateError","SuppressedError",
                    "Promise","Map","Set","WeakMap","WeakSet","Symbol","BigInt",
                    "ArrayBuffer","SharedArrayBuffer","DataView","Proxy","Reflect",
                    "Math","JSON","Iterator","Generator",
                    nullptr
                };
                for (int ci = 0; ctors[ci]; ++ci) {
                    Value ctor = get_binding(ctors[ci]);
                    Object* cobj = nullptr;
                    if (ctor.is_function()) cobj = static_cast<Object*>(ctor.as_function());
                    else if (ctor.is_object()) cobj = ctor.as_object();
                    if (cobj) cobj->set_prototype(fp);
                }
            }
        }
    }
}


void Context::setup_test262_helpers() {
    register_test262_builtins(*this);
}


void Context::set_return_value(const Value& value) {
    return_value_ = value;
    has_return_value_ = true;
}

void Context::clear_return_value() {
    return_value_ = Value();
    has_return_value_ = false;
}


void Context::set_break(const std::string& label) {
    has_break_ = true;
    if (label.empty() && !loop_labels_) return;
    ensure_loop_labels().break_label = label;
}

void Context::set_continue(const std::string& label) {
    has_continue_ = true;
    if (label.empty() && !loop_labels_) return;
    ensure_loop_labels().continue_label = label;
}

void Context::clear_break_continue() {
    has_break_ = false;
    has_continue_ = false;
    if (loop_labels_) {
        loop_labels_->break_label.clear();
        loop_labels_->continue_label.clear();
    }
}


Environment::Environment(Type type, Environment* outer)
    : type_(type), outer_environment_(outer), binding_object_(nullptr) {
    if (outer) outer->add_inner();
}

Environment::Environment(Object* binding_object, Environment* outer)
    : type_(Type::Object), outer_environment_(outer), binding_object_(binding_object) {
    if (outer) outer->add_inner();
    if (binding_object && !outer) Object::note_binding_object(binding_object);   // (a global object: a `with` object is never cached)
}

// outer_environment_ is never reassigned after construction, so this pairs
// exactly with the constructors above. Reading the outer here is safe for the
// same reason it is safe anywhere else: nothing frees an environment that
// still has inners (see inner_count_).
Environment::~Environment() {
    if (outer_environment_) outer_environment_->remove_inner();
}

bool Environment::has_binding(const std::string& name) const {
    if (has_own_binding(name)) {
        return true;
    }
    
    if (outer_environment_) {
        return outer_environment_->has_binding(name);
    }
    
    return false;
}

// The engine's own frame bookkeeping, which per spec is not a property of an
// object environment record's binding object. Keeping it in the environment's
// own slots is also what stops every native call from writing to the global
// object. An explicit list, not a __name__ pattern: the synthesised global
// helpers (__pfadd__, __deffield__, __cfi_enter__, ...) match that pattern and
// really do live on the global object, so a pattern would hide them.
// The broader __name__ shape, kept for `with`: an object handed to `with`
// must not let a property called __anything__ shadow the engine's own names.
static bool is_internal_binding_name(const std::string& name) {
    if (name == "this") return true;
    return name.size() > 4 && name[0] == '_' && name[1] == '_' &&
           name[name.size() - 1] == '_' && name[name.size() - 2] == '_';
}

static bool is_internal_env_slot(const std::string& name) {
    return name == "__super__" ||
           name == "__super_is_null__" ||
           name == "__super_is_static__" ||
           name == "__home_object__" ||
           name == "__eval_caller_this__" ||
           name == "__eval_private_names__";
}

// An import resolves where it is read: the slot holds the alias, not a value.
static inline Value resolve_binding_slot(const Environment::BindingSlot& slot) {
    if (!slot.indirect) return slot.value;
    if (Object* o = slot.value.as_object_or_null()) {
        return static_cast<const ImportBindingObject*>(o)->resolve();
    }
    return Value();
}

Value Environment::resolve_indirect_slot(const BindingSlot& slot) { return resolve_binding_slot(slot); }

Value Environment::get_binding(const std::string& name) const {
    return get_binding_with_depth(name, 0);
}

Value Environment::get_binding_with_depth(const std::string& name, int depth) const {
    if (depth > 100) {
        return Value();
    }

    if (has_own_binding(name)) {
        if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
            return binding_object_->get_property(name);
        } else {
            if (const BindingSlot* slot = slots_.find(name)) {
                return resolve_binding_slot(*slot);
            }
        }
    }

    if (outer_environment_) {
        return outer_environment_->get_binding_with_depth(name, depth + 1);
    }
    
    return Value();
}

bool Environment::set_binding(const std::string& name, const Value& value) {
    Collector::write_barrier_env_for(this, value);
    if (has_own_binding(name)) {
        if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
            return binding_object_->set_property(name, value);
        } else {
            if (is_mutable_binding(name)) {
                slots_.get_or_create(name).value = value;
                return true;
            }
            return false;
        }
    }

    if (outer_environment_) {
        return outer_environment_->set_binding(name, value);
    }

    return false;
}

Value Environment::get_binding_direct(const std::string& name, Context* ctx) const {
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
        // GetBindingValue step 2: its own HasProperty check, independent of (and without re-checking @@unscopables like) the HasBinding call that already resolved this environment.
        // A side effect of that earlier @@unscopables  getter (or other code) may have deleted the property in the meantime
        // step 3a: strict mode throws ReferenceError, otherwise return undefined.
        if (!binding_object_->has_property(name)) {
            if (ctx && ctx->is_strict_mode()) {
                ctx->throw_reference_error(name + " is not defined");
            }
            return Value();
        }
        return binding_object_->get_property(name);
    }
    if (const BindingSlot* slot = slots_.find(name)) return resolve_binding_slot(*slot);
    return Value();
}

Value Environment::get_binding_direct_interned(const std::string* key, Context* ctx) const {
    if (type_ == Type::Object && binding_object_) return get_binding_direct(*key, ctx);
    if (const BindingSlot* slot = slots_.find_interned(key)) return resolve_binding_slot(*slot);
    return Value();
}

const PropertyDescriptor* Environment::cacheable_object_dictionary_binding(const std::string& name, bool* writable) const {
    if (type_ != Type::Object || !binding_object_ || is_with_environment_) return nullptr;
    return binding_object_->cacheable_dictionary_data(name, writable);
}

const PropertyDescriptor* Environment::cacheable_object_dictionary_getter(const std::string& name) const {
    if (type_ != Type::Object || !binding_object_ || is_with_environment_) return nullptr;
    return binding_object_->cacheable_dictionary_getter(name);
}

bool Environment::cacheable_object_binding(const std::string& name, uint32_t& slot_index,
                                           bool* writable) const {
    if (type_ != Type::Object || !binding_object_ || is_with_environment_) return false;
    return binding_object_->cacheable_data_slot(name, slot_index, writable);
}

void Context::create_import_binding(const std::string& name, const Value& target) {
    if (Environment* env = get_lexical_environment()) env->create_import_binding(name, target);
}

void Environment::create_import_binding(const std::string& name, const Value& target) {
    Collector::write_barrier_env_for(this, target);
    auto& slot = slots_.get_or_create(name);
    slot.value = target;
    slot.initialized = true;
    slot.mutable_flag = false;
    slot.deletable = false;
    slot.indirect = true;
}

Value* Environment::stable_binding_slot(const std::string& name, bool* writable) {
    if (type_ == Type::Object || is_with_environment_) return nullptr;
    BindingSlot* slot = slots_.find(name);
    if (!slot) return nullptr;
    // An import's address is the alias, not the value it stands for.
    if (slot->indirect) return nullptr;
    // Deletable and uninitialized still disqualify: an erasable slot's address
    // can be reused, and an uninitialized one is in its TDZ. Immutability does
    // not -- the caller is told instead.
    if (slot->deletable) return nullptr;
    if (!slot->initialized) return nullptr;
    if (writable) *writable = slot->mutable_flag;
    return &slot->value;
}

bool Environment::set_binding_direct(const std::string& name, const Value& value, Context* ctx) {
    Collector::write_barrier_env_for(this, value);
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
        // SetMutableBinding step 2-3: strict mode throws if the binding vanished (e.g. a `with` getter deleted it mid-update).
        bool still_exists = binding_object_->has_property(name);
        if (!still_exists && ctx && ctx->is_strict_mode()) {
            ctx->throw_reference_error(name + " is not defined");
            return false;
        }
        return binding_object_->set_property(name, value);
    }
    if (is_mutable_binding(name)) {
        slots_.get_or_create(name).value = value;
        return true;
    }
    return false;
}

bool Environment::set_binding_direct_interned(const std::string* key, const Value& value, Context* ctx) {
    // An object environment defines a property, which needs the text; the
    // string version re-tests the same condition (including the internal-slot
    // escape) and behaves identically.
    if (type_ == Type::Object && binding_object_) return set_binding_direct(*key, value, ctx);
    Collector::write_barrier_env_for(this, value);
    if (BindingSlot* slot = slots_.find_interned(key)) {
        if (!slot->mutable_flag) return false;
        slot->value = value;
        return true;
    }
    // A name this environment does not hold is reported mutable by
    // is_mutable_binding, and the string version then creates it. Keeping that
    // branch matters: dropping it would turn a first write into a silent
    // refusal instead of a binding.
    slots_.get_or_create_interned(key).value = value;
    return true;
}

void Environment::initialize_binding_interned(const std::string* key, const Value& value) {
    Collector::write_barrier_env_for(this, value);
    auto& slot = slots_.get_or_create_interned(key);
    slot.value = value;
    slot.initialized = true;
}

void Environment::force_set_binding(const std::string& name, const Value& value) {
    Collector::write_barrier_env_for(this, value);
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
        binding_object_->set_property(name, value);
    } else {
        auto& slot = slots_.get_or_create(name);
        slot.value = value;
        slot.mutable_flag = true;
        slot.initialized = true;
    }
}

void Environment::create_uninitialized_binding(const std::string& name, bool is_mutable) {
    Collector::write_barrier_env(this);
    if (has_own_binding(name)) return;
    slots_.get_or_create(name) = BindingSlot{Value(), is_mutable, false, false};
}

void Environment::create_global_function_binding(const std::string& name, const Value& value, bool configurable) {
    Collector::write_barrier_env_for(this, value);
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
        PropertyDescriptor existing = binding_object_->get_property_descriptor(name);
        PropertyDescriptor desc;
        if (!binding_object_->has_own_property(name) || existing.is_configurable()) {
            int attrs = PropertyAttributes::Writable | PropertyAttributes::Enumerable;
            if (configurable) attrs |= PropertyAttributes::Configurable;
            desc = PropertyDescriptor(value, static_cast<PropertyAttributes>(attrs));
        } else {
            desc = PropertyDescriptor(value, existing.get_attributes());
        }
        binding_object_->set_property_descriptor(name, desc);
    } else {
        slots_.get_or_create(name) = BindingSlot{value, true, true, true};
    }
}

bool Environment::create_binding_interned(const std::string* key, const Value& value, bool mutable_binding, bool deletable) {
    Collector::write_barrier_env_for(this, value);
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(*key)) {
        return create_binding(*key, value, mutable_binding, true, true);
    }
    // Same refusal as create_binding: an existing binding is not redefined.
    // Never deletable: every caller is seeding a scope the compiler emitted --
    // parameters, function-level vars, a block or a catch parameter -- and the
    // spec creates all of those with CreateMutableBinding(N, false). Only eval
    // code makes a deletable var, and eval is never compiled.
    BindingSlot* slot = slots_.create_interned_if_absent(key);
    if (!slot) return false;
    *slot = BindingSlot{value, mutable_binding, true, deletable};
    return true;
}

void Environment::create_uninitialized_binding_interned(const std::string* key, bool is_mutable) {
    Collector::write_barrier_env(this);
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(*key)) {
        create_uninitialized_binding(*key, is_mutable);
        return;
    }
    // Same refusal as create_uninitialized_binding: re-creating would clear
    // the initialized flag and the const mark of a binding already made.
    if (BindingSlot* slot = slots_.create_interned_if_absent(key)) {
        *slot = BindingSlot{Value(), is_mutable, false, false, /*lexical=*/true};
    }
}

bool Environment::create_binding(const std::string& name, const Value& value, bool mutable_binding, bool deletable, bool enumerable) {
    Collector::write_barrier_env_for(this, value);
    // has_own_binding branches on exactly this condition, so asking it up
    // front cost a second lookup of the same name on the declarative side,
    // where one already tells create_if_absent whether to insert.
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
        // CreateGlobalVarBinding asks for an OWN property: a name the global only has further up its prototype
        // chain (a document's named property) is not a binding to refuse a declaration for.
        if (is_with_environment_ ? has_own_binding(name) : binding_object_->has_own_property(name)) {
            return false;
        }
        int attrs_value = 0;
        if (enumerable) attrs_value |= PropertyAttributes::Enumerable;
        if (mutable_binding) attrs_value |= PropertyAttributes::Writable;
        if (deletable) attrs_value |= PropertyAttributes::Configurable;
        PropertyAttributes attrs = static_cast<PropertyAttributes>(attrs_value);
        PropertyDescriptor desc(value, attrs);
        return binding_object_->set_property_descriptor(name, desc);
    }
    BindingSlot* slot = slots_.create_if_absent(name);
    if (!slot) return false;
    *slot = BindingSlot{value, mutable_binding, true, deletable};
    return true;
}

bool Environment::delete_binding(const std::string& name) {
    if (has_own_binding(name)) {
        if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
            return binding_object_->delete_property(name);
        } else {
            // ES1: Check if binding is deletable (DontDelete attribute)
            BindingSlot* slot = slots_.find(name);
            bool deletable = slot ? slot->deletable : false;

            if (!deletable) {
                return false;
            }

            slots_.erase(name);
            return true;
        }
    }

    return false;
}

bool Environment::is_mutable_binding(const std::string& name) const {
    const BindingSlot* slot = slots_.find(name);
    return slot ? slot->mutable_flag : true;
}

bool Environment::has_mutable_flag(const std::string& name) const {
    return slots_.find(name) != nullptr;
}

bool Environment::is_initialized_binding(const std::string& name) const {
    const BindingSlot* slot = slots_.find(name);
    return slot ? slot->initialized : false;
}

void Environment::initialize_binding(const std::string& name, const Value& value) {
    Collector::write_barrier_env_for(this, value);
    auto& slot = slots_.get_or_create(name);
    slot.value = value;
    slot.initialized = true;
}

std::vector<std::string> Environment::get_binding_names() const {
    std::vector<std::string> names;

    if (type_ == Type::Object && binding_object_) {
        auto keys = binding_object_->get_own_property_keys();
        names.insert(names.end(), keys.begin(), keys.end());
        // An object environment can still hold internal bindings of its own.
        slots_.for_each([&names](const std::string& key, const BindingSlot&) {
            names.push_back(key);
        });
    } else {
        slots_.for_each([&names](const std::string& key, const BindingSlot&) {
            names.push_back(key);
        });
    }

    return names;
}

std::string Environment::debug_string() const {
    std::ostringstream oss;
    oss << "Environment(type=" << static_cast<int>(type_)
        << ", bindings=" << slots_.size() << ")";
    return oss.str();
}

bool Environment::try_get_binding(const std::string& name, Value& out, Context* ctx) const {
    if (type_ != Type::Object || !binding_object_) {
        const BindingSlot* slot = slots_.find(name);
        if (!slot) return false;
        out = slot->value;
        return true;
    }
    // A `with` environment still needs the full HasBinding, @@unscopables and
    // all, before any read -- only an ordinary object environment can be asked
    // once. GetBindingValue's re-check exists because a @@unscopables getter
    // may have deleted the property between the two steps; without a with
    // environment there is nothing to run in between.
    if (is_with_environment_) {
        if (!has_own_binding(name)) return false;
        out = get_binding_direct(name, ctx);
        return true;
    }
    if (binding_object_->try_read_own_data_slot(name, out)) return true;
    if (!binding_object_->has_property(name)) return false;
    out = binding_object_->get_property(name);
    return true;
}

bool Environment::try_get_binding_interned(const std::string* key, Value& out, Context* ctx) const {
    if (type_ != Type::Object || !binding_object_) {
        const BindingSlot* slot = slots_.find_interned(key);
        if (!slot) return false;
        out = resolve_binding_slot(*slot);
        return true;
    }
    return try_get_binding(*key, out, ctx);
}

bool Environment::has_own_binding_interned(const std::string* key) const {
    if (type_ == Type::Object && binding_object_) return has_own_binding(*key);
    return slots_.find_interned(key) != nullptr;
}

bool Environment::has_own_binding(const std::string& name) const {
    if (type_ == Type::Object && binding_object_ && !is_internal_env_slot(name)) {
        if (is_with_environment_ && is_internal_binding_name(name)) return false;
        if (!binding_object_->has_property(name)) return false;
        // ES6 8.1.1.2.1 HasBinding: @@unscopables is only consulted when the
        // withEnvironment flag is set -- i.e. for `with` statement object
        // environments, not ordinary object environments (global object, etc).
        if (!is_with_environment_) return true;
        // ES6: Check Symbol.unscopables (guard against re-entrancy from Proxy get trap)
        Symbol* unscopables_sym = Symbol::get_well_known(Symbol::UNSCOPABLES);
        if (unscopables_sym) {
            static thread_local int unscopables_depth = 0;
            if (unscopables_depth == 0) {
                unscopables_depth++;
                Value unscopables = binding_object_->get_property(unscopables_sym->to_property_key());
                unscopables_depth--;
                if (unscopables.is_object()) {
                    Value blocked = unscopables.as_object()->get_property(name);
                    if (blocked.to_boolean()) return false;
                }
            }
        }
        return true;
    } else {
        return slots_.find(name) != nullptr;
    }
}


namespace ContextFactory {

std::unique_ptr<Context> create_global_context(Engine* engine) {
    return std::make_unique<Context>(engine, Context::Type::Global);
}

std::unique_ptr<Context> create_function_context(Engine* engine, Context* parent, Function* function) {
    // The context's own inherited fields (global_object_, builtins_root_ --
    // see Context::Context) must come from the function's OWN defining realm
    // (closure_context_), not the caller's: OrdinaryCallBindThis's global-this
    // substitution and every builtin lookup during this call must see F's own
    // realm, which can differ from the caller's under Reflect.construct or
    // other.fn.call(...) on a cross-realm function. Falls back to `parent`
    // when the function has no closure_context_ of its own, matching
    // outer_env's own fallback below.
    Context* realm_parent = (function && function->get_closure_context()) ? function->get_closure_context() : parent;
    auto context = std::make_unique<Context>(engine, realm_parent, Context::Type::Function);

    Environment* outer_env;
    if (function && function->get_closure_environment()) {
        // Prefer the lexical environment captured at function-creation time:
        // closure_context_'s lexical_environment_ is a mutable pointer that the
        // context reuses and reassigns as it moves through blocks/statements, so
        // resolving it now (at call time, possibly long after creation) would
        // yield whatever scope the context happens to be in *now* -- not the
        // scope that was active when this closure was created.
        outer_env = function->get_closure_environment();
    } else if (function && function->get_closure_context()) {
        outer_env = function->get_closure_context()->get_lexical_environment();
    } else {
        outer_env = parent->get_lexical_environment();
    }
    if (function && function->is_param_default()) {
        Environment* walk = outer_env;
        while (walk && walk->get_type() == Environment::Type::Declarative) {
            if (!walk->get_outer()) break;
            walk = walk->get_outer();
        }
        if (walk && walk->get_type() != Environment::Type::Declarative) {
            outer_env = walk;
        }
    }

    // The new context's env chain hangs off outer_env and can outlive the
    // current block (fibers, survivor contexts) -- pin the chain.
    if (outer_env) outer_env->mark_escaped();
    // (Made with the room its chunk says it will be given, when it has been compiled: the run reserves that much before it binds anything, and room made
    // without a count would be left for an array of its own.)
    size_t slots = 0;
    if (function) {
        if (const FunctionExecutable* exe = function->get_executable().get()) {
            if (const BytecodeChunk* chunk = exe->bytecode_chunk.get(); chunk && chunk->env_mode && chunk->env)
                slots = std::max<size_t>(chunk->env->env_slot_total, Environment::SlotMap::kDefaultSlots);  // (never less than one made without a count)
        }
    }
    context->set_lexical_environment(Environment::create(Environment::Type::Function, outer_env, slots, 9));
    context->set_variable_environment(context->get_lexical_environment());
    context->set_owned_env(context->get_lexical_environment());

    return context;
}

std::unique_ptr<Context> create_eval_context(Engine* engine, Context* parent) {
    auto context = std::make_unique<Context>(engine, parent, Context::Type::Eval);

    if (parent->get_lexical_environment()) parent->get_lexical_environment()->mark_escaped();
    context->set_lexical_environment(parent->get_lexical_environment());
    context->set_variable_environment(parent->get_variable_environment());

    return context;
}

std::unique_ptr<Context> create_module_context(Engine* engine) {
    auto context = std::make_unique<Context>(engine, Context::Type::Module);
    
    context->set_lexical_environment(Environment::create(Environment::Type::Module, nullptr, 0, 10));
    context->set_variable_environment(context->get_lexical_environment());
    
    return context;
}

}


void Context::push_block_scope(size_t slots) {
    lexical_environment_ = Environment::create(Environment::Type::Declarative, lexical_environment_, slots, 11);
}

void Context::pop_block_scope() {
    if (lexical_environment_ && lexical_environment_->get_outer()) {
        Environment* popped = lexical_environment_;
        lexical_environment_ = popped->get_outer();
        // Captured chains were pinned via mark_escaped(); an unescaped env is
        // dead the moment it's popped. An escaped one (e.g. a for-loop's
        // per-iteration `let` scope captured by a closure) can't be freed
        // yet -- hand it to the survivor pool instead (see ~Context's
        // identical pattern).
        if (!popped->is_escaped()) {
            Collector::release_env(popped);
        } else if (engine_) {
            engine_->add_survivor_environment(popped);
        }
    }
}

void Context::push_dispose_scope() {
    if (!dispose_scope_stack_) dispose_scope_stack_ = std::make_unique<std::vector<std::vector<DisposableResource>>>();
    dispose_scope_stack_->push_back({});
}

void Context::add_disposable_resource(const Value& resource, const Value& method, bool is_async_dispose) {
    if (dispose_scope_stack_ && !dispose_scope_stack_->empty()) {
        dispose_scope_stack_->back().push_back({resource, method, is_async_dispose});
    }
}

bool await_value(Context& ctx, const Value& value, Value& out_result) {
    AsyncGenerator* async_gen = AsyncGenerator::get_current();
    AsyncExecutor* exec = AsyncExecutor::get_current();
    bool in_gen_fiber = async_gen && async_gen->fiber_->co != nullptr;
    bool in_exec_fiber = !in_gen_fiber && exec && exec->fiber_->co != nullptr;

    Context* gctx = nullptr;
    if (in_gen_fiber) {
        gctx = async_gen->get_outer_context() ? async_gen->get_outer_context() : async_gen->get_generator_context();
    } else if (in_exec_fiber) {
        gctx = exec->engine_ ? exec->engine_->get_current_context() : exec->exec_context_;
    }

    Promise* awaited_promise = nullptr;
    Value settled_val;
    bool settled_throw = false;
    bool is_pending = false;
    Value wrapped_keepalive;

    if (AsyncUtils::is_promise(value)) {
        // Await -> PromiseResolve(%Promise%, value) reads value.constructor;
        // a throwing getter makes the whole Await complete abruptly.
        Context* prev_cc = Object::current_context_;
        Object::current_context_ = &ctx;
        value.as_object()->get_property("constructor");
        Object::current_context_ = prev_cc;
        if (ctx.has_exception()) {
            out_result = ctx.get_exception();
            ctx.clear_exception();
            return true;
        }
        awaited_promise = static_cast<Promise*>(value.as_object());
    } else if (AsyncUtils::is_thenable(value)) {
        auto wrapped_obj = ObjectFactory::create_promise(gctx);
        Promise* wrapped_raw = static_cast<Promise*>(wrapped_obj.get());
        auto res_fn = ObjectFactory::create_native_function("",
            [wrapped_raw](Context&, std::span<const Value> args, Value receiver) -> Value {
                wrapped_raw->fulfill(args.empty() ? Value() : args[0]); return Value();
            }, 1);
        auto rej_fn = ObjectFactory::create_native_function("",
            [wrapped_raw](Context&, std::span<const Value> args, Value receiver) -> Value {
                wrapped_raw->reject(args.empty() ? Value() : args[0]); return Value();
            }, 1);
        // The functions hold the wrapper only in lambda storage, which the collector cannot see, and the thenable may keep
        // them and call them long after.
        res_fn->set_internal_slot("__owner_", Value(wrapped_raw));
        rej_fn->set_internal_slot("__owner_", Value(wrapped_raw));
        wrapped_raw->set_internal_slot("__tr_", Value(res_fn.release()));
        wrapped_raw->set_internal_slot("__tj_", Value(rej_fn.release()));
        Object* thenable_obj = value.as_object();
        Value then_val = thenable_obj->get_property("then");
        if (then_val.is_function()) {
            Value r = wrapped_raw->get_internal_slot("__tr_");
            Value j = wrapped_raw->get_internal_slot("__tj_");
            AsyncUtils::call_thenable_job(gctx ? gctx : &ctx, then_val.as_function(), value, r, j, wrapped_raw);
        }
        awaited_promise = wrapped_raw;
        wrapped_keepalive = Value(wrapped_obj.release());
    }

    if (awaited_promise) {
        if (awaited_promise->get_state() == PromiseState::FULFILLED) {
            settled_val = awaited_promise->take_settled_value();
        } else if (awaited_promise->get_state() == PromiseState::REJECTED) {
            settled_val = awaited_promise->take_settled_value();
            settled_throw = true;
        } else {
            is_pending = true;
        }
    } else {
        settled_val = value;
    }

    if (in_gen_fiber) {
        if (is_pending) {
            auto self = async_gen;
            auto on_f = ObjectFactory::create_native_function("",
                [self, gctx](Context&, std::span<const Value> args, Value receiver) -> Value {
                    Value val = args.empty() ? Value() : args[0];
                    self->resume_from_await(val, false);
                    return Value();
                });
            auto on_r = ObjectFactory::create_native_function("",
                [self, gctx](Context&, std::span<const Value> args, Value receiver) -> Value {
                    Value reason = args.empty() ? Value() : args[0];
                    self->resume_from_await(reason, true);
                    return Value();
                });
            if (async_gen->fiber_->weak_capable && awaited_promise->settlers_traced()) {
                on_f->set_internal_slot("__async_", Value(static_cast<Object*>(async_gen)));
                on_r->set_internal_slot("__async_", Value(static_cast<Object*>(async_gen)));
                async_gen->fiber_->held_by_waker = true;
            }
            awaited_promise->then(on_f.release(), on_r.release());
        } else {
            auto self = async_gen;
            Value val = settled_val; bool thr = settled_throw;
            if (gctx) gctx->queue_microtask([self, val, thr]() mutable { self->resume_from_await(val, thr); }, {Value(self), val});
        }
        async_gen->await_result_ = wrapped_keepalive.is_undefined() ? value : wrapped_keepalive;
        async_gen->suspend_reason_ = AsyncGenerator::SuspendReason::Await;
        quanta_fiber_yield(async_gen->fiber_.get());
        if (async_gen->await_is_throw_) {
            out_result = async_gen->await_result_;
            async_gen->await_is_throw_ = false;
            async_gen->await_result_ = Value();
            return true;
        }
        out_result = async_gen->await_result_;
        async_gen->await_result_ = Value();
        return false;
    }

    if (in_exec_fiber) {
        if (is_pending) {
            auto self = exec->shared_from_this();
            auto on_f = ObjectFactory::create_native_function("",
                [self, gctx](Context&, std::span<const Value> args, Value receiver) -> Value {
                    Value val = args.empty() ? Value() : args[0];
                    self->resume(val, false);
                    return Value();
                });
            auto on_r = ObjectFactory::create_native_function("",
                [self, gctx](Context&, std::span<const Value> args, Value receiver) -> Value {
                    Value reason = args.empty() ? Value() : args[0];
                    self->resume(reason, true);
                    return Value();
                });
            if (Object* hold = exec->hold_until_resumed(awaited_promise)) {
                on_f->set_internal_slot("__async_", Value(hold));
                on_r->set_internal_slot("__async_", Value(hold));
            }
            awaited_promise->then(on_f.release(), on_r.release());
        } else {
            auto self = exec->shared_from_this();
            Value val = settled_val; bool thr = settled_throw;
            if (gctx) gctx->queue_microtask([self, val, thr]() mutable { self->resume(val, thr); }, {val});
        }
        exec->await_result_ = wrapped_keepalive.is_undefined() ? value : wrapped_keepalive;
        quanta_fiber_yield(exec->fiber_.get());
        exec->resumed();
        if (exec->await_is_throw_) {
            out_result = exec->await_result_;
            exec->await_is_throw_ = false;
            exec->await_result_ = Value();
            return true;
        }
        out_result = exec->await_result_;
        exec->await_result_ = Value();
        return false;
    }

    // No active fiber (e.g. top-level await context): drain microtasks synchronously, bounded.
    if (awaited_promise && awaited_promise->get_state() == PromiseState::PENDING) {
        Context* top_gctx = ctx.get_engine() ? ctx.get_engine()->get_global_context() : &ctx;
        int spins = 0;
        while (awaited_promise->get_state() == PromiseState::PENDING && spins < 100000) {
            if (!top_gctx || !top_gctx->has_pending_microtasks()) break;
            top_gctx->drain_microtasks();
            spins++;
        }
        if (awaited_promise->get_state() == PromiseState::FULFILLED) {
            settled_val = awaited_promise->take_settled_value();
        } else if (awaited_promise->get_state() == PromiseState::REJECTED) {
            settled_val = awaited_promise->take_settled_value();
            settled_throw = true;
        }
    }
    out_result = settled_val;
    return settled_throw;
}

void Context::run_dispose_resources() {
    if (!dispose_scope_stack_ || dispose_scope_stack_->empty()) return;

    auto resources = std::move(dispose_scope_stack_->back());
    dispose_scope_stack_->pop_back();

    // Capture any existing exception
    bool had_exception = has_exception_;
    Value saved_exception = current_exception_;
    if (had_exception) clear_exception();

    // current_error tracks the "pending" throw completion (starts as the saved body exception)
    Value current_error = had_exception ? saved_exception : Value();
    bool has_current_error = had_exception;

    // Dispose in reverse order (spec: reverse list order)
    for (auto it = resources.rbegin(); it != resources.rend(); ++it) {
        // No method: `await using` still owes its Await(undefined) tick (Dispose step 3); plain `using` skips entirely.
        if (!it->dispose_method.is_function() && !it->is_async_dispose) continue;

        Value call_result;
        if (it->dispose_method.is_function()) {
            Function* fn = it->dispose_method.as_function();
            call_result = fn->call(*this, {}, it->resource_value);
        }

        bool threw = has_exception_;
        Value new_error;
        if (threw) {
            new_error = current_exception_;
            clear_exception();
        } else if (it->is_async_dispose) {
            // `await using` always Awaits the call's result, even a sync Symbol.dispose fallback.
            Value awaited;
            if (await_value(*this, call_result, awaited)) {
                threw = true;
                new_error = awaited;
            }
        }

        if (threw) {
            if (has_current_error) {
                // Spec: create SuppressedError(newError, existingError)
                Value suppressed_ctor = get_global_object()
                    ? get_global_object()->get_property("SuppressedError") : Value();
                if (suppressed_ctor.is_function()) {
                    std::vector<Value> se_args = {new_error, current_error};
                    Value se = suppressed_ctor.as_function()->call(*this, se_args, Value());
                    if (!has_exception_) {
                        current_error = se;
                        has_current_error = true;
                        continue;
                    }
                    clear_exception();
                }
                // Fallback: just use new_error
                current_error = new_error;
            } else {
                current_error = new_error;
            }
            has_current_error = true;
        }
    }

    if (has_current_error) {
        throw_exception(current_error, true);
    }
}

void Context::push_with_scope(Object* obj) {
    // Create object environment for with statement
    Environment* new_env = Environment::create(obj, lexical_environment_, 12);
    new_env->set_with_environment(true);
    lexical_environment_ = new_env;
}

void Context::pop_with_scope() {
    if (lexical_environment_ && lexical_environment_->get_outer()) {
        // Do not delete the with-environment: a closure created inside the
        // with body may have captured this Environment* directly (see
        // Function::closure_environment_), and deleting it here would leave
        // that closure holding a dangling pointer. Block scopes are leaked
        // for the same reason (see BlockStatement::evaluate) and environments
        // are already swept by the collector, so leaking here is
        // consistent.
        lexical_environment_ = lexical_environment_->get_outer();
    }
}

void Context::register_typed_array_constructors() {
    register_typed_array_builtins(*this);
}

void Context::load_bootstrap() {
    // legacy
}

}

