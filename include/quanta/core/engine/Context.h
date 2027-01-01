/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_CONTEXT_H
#define QUANTA_CONTEXT_H

#include "quanta/core/engine/Realm.h"
#include "quanta/core/runtime/Value.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/SmallMapPool.h"
#include <array>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <memory>
#include <functional>

namespace Quanta {

class Engine;
class Realm;
class Function;
class Visitor;
class Environment;
class Error;
class ExecContextScope;

// What belongs to the call that is running rather than to the realm: whose `this` it is, what it was constructed with, how its code is to be read.
// A Context points at the one in force; a call that changes any of it brings its own and puts the pointer back (CallStateScope).
struct CallState {
    Value this_value;
    Value new_target;
    bool strict = false;
    bool arrow = false;                 // an arrow's body: no `arguments`, `super` and new.target of its own
    bool this_needs_super = false;      // derived class constructor: reading `this` before super() throws
    bool in_constructor_call = false;
    CallState* outer = nullptr;         // the one this replaced, for the collector and for the way back
};

class Context {
    friend struct JitEnvLayout;   // the baseline JIT reads lexical_environment_ directly
    friend struct JitCallLayout;  // ... and the flag bits and the file name a direct call of generated code asks of it
public:
    enum class Type {
        Global,
        Function,
        Eval,
        Module
    };

    enum class State {
        Running,
        Suspended,
        Completed,
        Thrown
    };

private:
    Type type_;
    State state_;

    // Packed into one bit-field group instead of scattered among the
    // pointer/Value/container fields below -- measured via mirror struct to
    // beat scattering (each bool otherwise pads out to share a stranded
    // byte with whatever 8-byte-aligned field follows it) by 56 bytes total,
    // and beat grouping at the end of the class instead of here by a
    // further 8 bytes.
    // The flags the call path reads and writes on every call are whole bytes, not
    // bits of the group below: a bit-field store is a load, a mask and a store
    // (and several of them are saved and restored around each call), a byte is
    // one instruction -- and the exception test after every call is one compare
    // instead of a load and a bit test. Nine bytes the packing used to save.
    bool has_exception_ : 1 = false;
    bool has_return_value_ : 1 = false;
    bool has_break_ : 1 = false;
    bool has_continue_ : 1 = false;
    bool super_called_ : 1 = false;
    // Set when a native call reused this exact context (Function.cpp's
    // is_native_ branch), or when this context was captured as a Generator's
    // outer_context_ / an AsyncFunction's Promise::context_ -- both bypass
    // Object::current_context_ entirely. Consulted by ContextSurvivorGuard:
    // together with owned_env_->is_escaped() (the closure-capture signal,
    // via Function::closure_context_/capture_closure_environment's
    // mark_escaped() call), this is the complete "could anything outlive this
    // call and still reach this context" answer -- see ContextSurvivorGuard's
    // doc comment.
    bool exposed_to_escape_ : 1 = false;

    // Set by Function::construct() right before it calls Function::call() on the same
    // function, so call() can tell "I'm the construct invocation" apart from a plain call
    // made from inside that constructor's body (which must see new.target == undefined).
    bool pending_construct_call_ : 1 = false;
    bool in_param_eval_ : 1 = false;
    bool is_direct_eval_call_ : 1 = false;
    bool eval_arguments_conflict_ : 1 = false;
    bool in_class_field_init_ : 1 = false;
    bool last_construct_explicit_return_ : 1 = false;  // see last_construct_explicit_return()
    bool last_super_override_needs_reparent_ : 1 = false;  // see last_super_override_needs_reparent()
    // Owned by the Collector: which major epoch last reached this context
    // through a real edge (not through the survivor pool, which roots its
    // entries unconditionally). A stamp rather than a flag so that opening a
    // major invalidates every context at once, by bumping the epoch, instead
    // of walking the pool to clear it. Eight bits: on wrap a stale stamp can
    // only ever read as "reached", which keeps a context that could have been
    // freed and never frees one that is still held.
    uint8_t gc_major_epoch_ = 0;
    // The collection (minor or major) that last queued this context for tracing, which is what tells a repeat visit from a first one: the same stamp an environment carries. A set keyed
    // by the address of each context cost an insert, a node and a free for every one of the nineteen thousand survivors of a page, in every minor.
    mutable uint32_t gc_seen_cycle_ = 0;

    Environment* lexical_environment_;
    Environment* variable_environment_;
    CallState own_call_;
    CallState* call_ = &own_call_;

    mutable int execution_depth_;
    static const int max_execution_depth_ = 500;

    Object* global_object_;
    Context* builtins_root_ = nullptr;  // the global context owning the builtin maps (always outlives children)
    // Only ever populated on the one Context register_built_in_object()/
    // register_built_in_function() are actually called on (bootstrap, on
    // the global context) -- every other Context resolves through
    // builtins_root_ instead (get_built_in_object()/get_built_in_function()
    // below) and never touches its own copy, so it stays null forever.
    struct BuiltinMaps {
        std::unordered_map<std::string, Object*> objects;
        std::unordered_map<std::string, Function*> functions;
        // RegExp.prototype of this realm, kept here because a regex literal
        // reaches for it on every evaluation and the alternative is two
        // string-keyed lookups.
        Object* regexp_prototype = nullptr;
        // %Array.prototype%, %Object.prototype% and %Map.prototype% of this realm (see Engine::get_realm_intrinsic_prototype, which a page with more than one realm reaches
        // for on every array a Reflect, Proxy or apply call makes).
        Object* intrinsic_protos[3] = {nullptr, nullptr, nullptr};
        // The function every arguments object carries as @@iterator, found
        // once on the first arguments object of this realm and kept here:
        // finding it costs a lookup of `Array` on the global object and two
        // more behind it, per arguments object created.
        Object* arguments_iterator = nullptr;
        Object* arguments_template[2] = {};     // the properties a new arguments object starts with: mapped or sloppy, and strict
        // The realm this global Context is the record of; null on a context
        // that is not a realm's root.
        Realm* realm = nullptr;
        // Set when the realm's Engine is gone and this Context stays on as the
        // record the realm's remaining closures resolve through.
        std::unique_ptr<Realm> owned_realm;
    };
    std::unique_ptr<BuiltinMaps> builtins_;

    Value current_exception_;

    Value return_value_;

    // Lazy, bundled: entirely dead for VM-compiled code (only the legacy
    // tree-walking evaluator touches these, statements.cpp), and even
    // there almost always written as "" (unlabeled loops/breaks/continues)
    // -- only a real `label:` statement ever makes one of these non-empty.
    // Once allocated (by any one field going non-empty), stays allocated
    // for the Context's lifetime -- the tree-walker's common restore-to-
    // previous pattern (set_current_loop_label(prev_loop_label) at loop
    // exit) must not thrash alloc/free every iteration; see
    // ensure_loop_labels() and each setter below.
    struct LoopLabelState {
        std::string break_label;
        std::string continue_label;
        std::string current_loop_label;
        std::string next_statement_label;
    };
    std::unique_ptr<LoopLabelState> loop_labels_;
    LoopLabelState& ensure_loop_labels() {
        if (!loop_labels_) loop_labels_ = std::make_unique<LoopLabelState>();
        return *loop_labels_;
    }

    Object* last_super_override_ = nullptr;  // comparison-only, see last_super_override()
    Environment* owned_env_ = nullptr;  // see set_owned_env()

    // The realm's own persistent GlobalEnvironmentRecord declarative part
    // (Type::Global only; null on every other Context type -- see
    // Program::hoist_lexical_declarations's own doc comment for why a
    // fresh Environment every call was wrong). Set once, by the first
    // top-level Script this realm ever runs, and reused by every one
    // after it, so a later `let x` can correctly collide with an earlier
    // one (test262: global-code/script-decl-lex-lex.js and friends).
    Environment* script_global_lexical_env_ = nullptr;

    Engine* engine_;

    // Invariant for a whole script/module's Context tree (only ever set on
    // a root/module Context, see set_current_filename()'s own call sites),
    // so every child previously paid a full std::string copy (often a heap
    // allocation) at construction just to inherit an unchanging value.
    // Interned via Shape::intern() (same pool, same write-only-on-set
    // discipline -- see that method's own doc comment) so inheriting it is
    // now a plain pointer copy.
    const std::string* current_filename_;

    // Lazy: null unless a tree-walked (non-VM-compiled) function/generator/
    // async call with >=1 parameter actually sets a non-empty name set --
    // see set_eval_param_names()'s own empty-set guard below. VM-compiled
    // ordinary calls (the majority) never touch this at all.
    std::unique_ptr<std::unordered_set<std::string>> eval_param_names_;
    Value import_meta_;

    // Dispose scope stack for 'using' declarations (Explicit Resource
    // Management) -- lazy, since only Contexts whose AST actually contains
    // a using/await using declaration ever touch this (push_dispose_scope()
    // below allocates it on first use).
    struct DisposableResource {
        Value resource_value;     // passed as 'this' to dispose method
        Value dispose_method;     // looked up once at initialization time
        bool is_async_dispose;    // `await using` (vs `using`): Dispose() must Await() the call's result
    };
    std::unique_ptr<std::vector<std::vector<DisposableResource>>> dispose_scope_stack_;

public:
    void gc_trace(Visitor& v) const;

    explicit Context(Engine* engine, Type type = Type::Global);
    explicit Context(Engine* engine, Context* parent, Type type);
    // Never relocated once constructed (nothing repoints a Context anymore --
    // see the call-cost redesign plan for why that used to exist and why it
    // doesn't need to), so there is no move constructor.
    Context(const Context&) = delete;
    Context(Context&&) = delete;
    Context& operator=(const Context&) = delete;
    Context& operator=(Context&&) = delete;
    // Frees no environment: a context can be destroyed after its heap was collected (an Isolate's retired realms), when the cells are already gone. The collector has them.
    ~Context() = default;

    // Pooled: reuses freed blocks instead of round-tripping the allocator
    // on every call (see Context.cpp).
    static void* operator new(size_t size);
    static void operator delete(void* ptr);

    Type get_type() const { return type_; }
    State get_state() const { return state_; }

    // Everything reset_for_call() does not write is still in the state a
    // fresh context would have, so reusing this one cannot leak anything from
    // the call that just finished. Checked before pooling, never assumed:
    // any context that fails simply is not pooled.
    bool is_pristine() const {
        return !builtins_ && !loop_labels_ && !eval_param_names_ && !dispose_scope_stack_ &&
               !owned_env_;
    }
    // The fields a call can observe, back to what the constructor would have
    // produced. Mirrors Context(Engine*, Context*, Type::Function) exactly;
    // the two must be changed together.
    // Inline, and the pool below with it: consecutive calls differ in only
    // what this writes, and reaching it in another translation unit cost a
    // call each way on every JS call for a body the compiler can fold into
    // the caller.
    void reset_for_call(Engine* engine, Context* parent) {
        type_ = Type::Function;
        state_ = State::Running;
        has_exception_ = false; has_return_value_ = false; has_break_ = false;
        has_continue_ = false; super_called_ = false;
        exposed_to_escape_ = false;
        pending_construct_call_ = false; in_param_eval_ = false;
        is_direct_eval_call_ = false; eval_arguments_conflict_ = false;
        in_class_field_init_ = false;
        own_call_ = CallState{};
        own_call_.this_value = parent->call_->this_value;
        call_ = &own_call_;
        global_object_ = parent->global_object_;
        current_exception_ = Value();
        return_value_ = Value();
        import_meta_ = Value();
        engine_ = engine;
        current_filename_ = parent->current_filename_;
        builtins_root_ = parent->builtins_root_ ? parent->builtins_root_ : parent;
    }

    Engine* get_engine() const { return engine_; }
    // For a Context that outlives its Engine (a retired realm's): the Engine that
    // took over its survivors.
    void rebind_engine(Engine* engine) { engine_ = engine; }
    // Takes ownership of the realm this global Context is the record of.
    void adopt_realm(std::unique_ptr<Realm> realm) {
        if (!builtins_) builtins_ = std::make_unique<BuiltinMaps>();
        builtins_->realm = realm.get();
        builtins_->owned_realm = std::move(realm);
    }

    // Microtask queue (Promise/async support): thin forwarders onto EventLoop::
    // instance(), the single job queue shared by every realm on this thread
    // (ECMA-262 HostEnqueuePromiseJob is per-agent, not per-realm) -- kept as
    // Context methods so the existing ctx->queue_microtask(...)/drain_microtasks()
    // call sites throughout Promise.cpp/Async.cpp/etc. don't all need to know
    // about EventLoop directly. Declared here, defined in Context.cpp (which
    // already includes Async.h); Context.h itself does not, to avoid a
    // circular include.
    void queue_microtask(std::function<void()> task, std::vector<Value> keep_alive);
    void drain_microtasks();
    bool has_pending_microtasks() const;
    bool is_in_param_eval() const { return in_param_eval_; }
    void set_in_param_eval(bool v) { in_param_eval_ = v; }
    bool is_direct_eval_call() const { return is_direct_eval_call_; }
    void set_direct_eval_call(bool v) { is_direct_eval_call_ = v; }
    bool is_arrow_function_context() const { return call_->arrow; }
    void set_arrow_function_context(bool v) { call_->arrow = v; }
    bool has_eval_arguments_conflict() const { return eval_arguments_conflict_; }
    void set_eval_arguments_conflict(bool v) { eval_arguments_conflict_ = v; }
    const std::unordered_set<std::string>& get_eval_param_names() const {
        static const std::unordered_set<std::string> kEmpty;
        return eval_param_names_ ? *eval_param_names_ : kEmpty;
    }
    void set_eval_param_names(std::unordered_set<std::string> names) {
        // Leaf stays leaf: this is called unconditionally (even for a
        // zero-parameter function) by every tree-walked/generator/async
        // call, so only allocate when there's genuinely something to store.
        if (names.empty()) { eval_param_names_.reset(); return; }
        eval_param_names_ = std::make_unique<std::unordered_set<std::string>>(std::move(names));
    }
    bool is_in_class_field_init() const { return in_class_field_init_; }
    // Where the optimizing tier reads the call state and the class-field flag (Opt.inc's inline call environment): the byte and the bit of that flag.
    static size_t jit_call_offset();
    static void jit_class_field_init_bit(size_t& byte, uint8_t& mask);
    static void jit_param_eval_bit(size_t& byte, uint8_t& mask);
    // Where exposed_to_escape_ lives (a closure that takes this context marks it): its byte and bit.
    static void jit_exposed_bit(size_t& byte, uint8_t& mask);
    void set_in_class_field_init(bool v) { in_class_field_init_ = v; }
    Value get_import_meta();
    void set_import_meta(const Value& v) { import_meta_ = v; }
    
    const std::string& get_current_filename() const { return *current_filename_; }
    void set_current_filename(const std::string& filename) { current_filename_ = Shape::intern(filename); }
    
    bool is_strict_mode() const { return call_->strict; }
    void set_strict_mode(bool strict) { call_->strict = strict; }

    Object* get_global_object() const { return global_object_; }
    // The global `this` value: the realm's WindowProxy if the host gave it one, otherwise the global object.
    Object* get_global_this() const {
        Realm* r = realm();
        return r && r->global_proxy ? r->global_proxy : global_object_;
    }
    void set_global_object(Object* global);

    Object* get_this_binding() const {
        return (call_->this_value.is_object() || call_->this_value.is_function())
            ? call_->this_value.as_object() : nullptr;
    }
    void set_this_binding(Object* this_obj) {
        call_->this_value = this_obj ? Value(this_obj) : Value();
    }
    // The receiver as it really is, primitive included. `this` is a frame's
    // own state, not a scope-chain binding, so the binding API below routes
    // the name straight here.
    const Value& get_this_value() const { return call_->this_value; }
    void set_this_value(const Value& v) { call_->this_value = v; }
    CallState& call_state() { return *call_; }
    // In force until the matching pop, which comes in the reverse order of the pushes.
    void push_call_state(CallState* next) {
        next->outer = call_;
        call_ = next;
    }
    void pop_call_state() { call_ = call_->outer; }

    Environment* get_lexical_environment() const { return lexical_environment_; }
    // The env created FOR this context (function/eval env); dies with the
    // context in release_owned_env unless a capture marked it escaped.
    // Hands back the environment this context owns -- and any block scope
    // still open inside it -- deciding per environment whether it can be
    // freed or has to be kept for whoever captured it.
    // A context whose environment is gone is reusable,
    // which is what lets a call that needed a real Environment still return
    // its context to the pool.
    void release_owned_env();
    void set_owned_env(Environment* env) { owned_env_ = env; }
    Environment* get_owned_env() const { return owned_env_; }
    void mark_exposed_to_escape() { exposed_to_escape_ = true; }
    bool exposed_to_escape() const { return exposed_to_escape_; }

    // See gc_major_epoch_'s declaration.
    void gc_stamp_major_epoch(uint8_t epoch) { gc_major_epoch_ = epoch; }
    uint32_t gc_seen_cycle() const { return gc_seen_cycle_; }
    void gc_set_seen_cycle(uint32_t cycle) const { gc_seen_cycle_ = cycle; }
    bool gc_reached_since_major(uint8_t epoch) const { return gc_major_epoch_ == epoch; }
    Environment* get_variable_environment() const { return variable_environment_; }
    void set_lexical_environment(Environment* env) { lexical_environment_ = env; }
    void set_variable_environment(Environment* env) { variable_environment_ = env; }
    // See script_global_lexical_env_'s own doc comment.
    Environment* get_script_global_lexical_env() const { return script_global_lexical_env_; }
    void set_script_global_lexical_env(Environment* env) { script_global_lexical_env_ = env; }
    
    void push_block_scope(size_t slots = 0);  // (slots: how many names the scope is made with, when that is known: see Environment::create)
    void pop_block_scope();
    void push_with_scope(class Object* obj);
    void pop_with_scope();
    Environment* find_binding_env(const std::string& name) const;
    // Interned counterparts, for a caller holding the canonical key (see
    // Environment::env_read_step_interned). Both walk the same chain and stop
    // in the same place; only the per-environment probe gets cheaper.
    Environment* find_binding_env_interned(const std::string* key) const;
    bool is_in_tdz_interned(const std::string* key) const;

    // Explicit Resource Management ('using' declaration support)
    void push_dispose_scope();
    void add_disposable_resource(const Value& resource, const Value& method, bool is_async_dispose = false);
    void run_dispose_resources();  // dispose current scope, pop it

    bool has_binding(const std::string& name) const;
    // The realm's %String.prototype% and friends, captured once the builtins
    // are installed. A primitive's property lookup goes through these: the spec
    // reaches for the intrinsic and never for the global String/Number/...
    // binding, which user code can reassign -- and resolving through that
    // binding cost a scope lookup plus a property read on every access.
    enum class PrimitiveKind : uint8_t { String, Number, Boolean, BigInt, Symbol, Count };
    static Object* primitive_prototype(PrimitiveKind kind);
    // The realm this context belongs to: its root global Context's, or the thread's
    // current realm for a context with none.
    Realm* realm() const {
        const Context* root = builtins_root_ ? builtins_root_ : this;
        if (root->builtins_ && root->builtins_->realm) return root->builtins_->realm;
        return g_current_realm;
    }
    // The realm's %Promise%, captured the same way and for the same reason:
    // Promise.resolve's fast path has to know it is dealing with the untouched
    // constructor before it may skip building a capability.
    static Function* intrinsic_promise();
    void capture_primitive_prototypes();

    Value get_binding(const std::string& name) const;
    bool set_binding(const std::string& name, const Value& value);
    std::unordered_map<std::string, Value> snapshot_bindings() const;
    void restore_bindings(const std::unordered_map<std::string, Value>& snapshot);
    bool is_lexical_const(const std::string& name) const;
    bool create_binding(const std::string& name, const Value& value = Value(), bool mutable_binding = true, bool deletable = true, bool enumerable = true);
    void create_binding_force(const std::string& name, const Value& value);
    // An imported name, bound to the exporting module's own binding rather
    // than to a copy of what it held at instantiation.
    void create_import_binding(const std::string& name, const Value& target);
    void create_lexical_binding_force(const std::string& name, const Value& value);
    bool create_var_binding(const std::string& name, const Value& value = Value(), bool mutable_binding = true);
    bool create_lexical_binding(const std::string& name, const Value& value = Value(), bool mutable_binding = true);
    void create_global_function_binding(const std::string& name, const Value& value, bool configurable = false);
    bool delete_binding(const std::string& name);
    bool is_in_tdz(const std::string& name) const;

    
    bool check_execution_depth() const;
    void increment_execution_depth() const { execution_depth_++; }
    void decrement_execution_depth() const { execution_depth_--; }

    bool has_exception() const { return has_exception_; }
    const Value& get_exception() const { return current_exception_; }
    void throw_exception(const Value& exception, bool raw = false);
    void clear_exception();
    
    void throw_error(const std::string& message);
    Value intrinsic_error_constructor(const std::string& name);
    void throw_type_error(const std::string& message);
    // Builds the TypeError using `realm`'s own %TypeError% (10.2.1 [[Call]]:
    // a function throws using its OWN realm, which can differ from the
    // caller's under Reflect.construct/cross-realm getters), then delivers
    // it on `this` (the exception state callers actually check afterward).
    // `realm` is typically a native function's home context, captured at
    // registration time -- see e.g. RegExpBuiltin.cpp's flag getters.
    void throw_type_error_as(Context& realm, const std::string& message);
    // Same as throw_type_error_as, for %SyntaxError% -- see ShadowRealm.
    // prototype.evaluate, whose own thrown errors must come from the
    // ShadowRealm object's OWN creation realm, not the calling context.
    void throw_syntax_error_as(Context& realm, const std::string& message);
    void throw_reference_error(const std::string& message);
    void throw_syntax_error(const std::string& message);
    void throw_range_error(const std::string& message);
    void throw_uri_error(const std::string& message);
    
    bool has_return_value() const { return has_return_value_; }
    const Value& get_return_value() const { return return_value_; }
    void set_return_value(const Value& value);
    void clear_return_value();
    
    bool has_break() const { return has_break_; }
    bool has_continue() const { return has_continue_; }
    const std::string& get_break_label() const {
        static const std::string kEmpty;
        return loop_labels_ ? loop_labels_->break_label : kEmpty;
    }
    const std::string& get_continue_label() const {
        static const std::string kEmpty;
        return loop_labels_ ? loop_labels_->continue_label : kEmpty;
    }
    void set_break(const std::string& label = "");
    void set_continue(const std::string& label = "");
    void clear_break_continue();

    const std::string& get_current_loop_label() const {
        static const std::string kEmpty;
        return loop_labels_ ? loop_labels_->current_loop_label : kEmpty;
    }
    void set_current_loop_label(const std::string& label) {
        if (label.empty() && !loop_labels_) return;
        ensure_loop_labels().current_loop_label = label;
    }

    const std::string& get_next_statement_label() const {
        static const std::string kEmpty;
        return loop_labels_ ? loop_labels_->next_statement_label : kEmpty;
    }
    void set_next_statement_label(const std::string& label) {
        if (label.empty() && !loop_labels_) return;
        ensure_loop_labels().next_statement_label = label;
    }

    bool is_in_constructor_call() const { return call_->in_constructor_call; }
    void set_in_constructor_call(bool value) { call_->in_constructor_call = value; }
    bool was_super_called() const { return super_called_; }
    void set_super_called(bool value) { super_called_ = value; }
    bool this_needs_super() const { return call_->this_needs_super; }
    void set_this_needs_super(bool v) { call_->this_needs_super = v; }
    // Identity of the object super() swapped `this` to (return-override), used
    // only for pointer comparison in Function::construct -- never dereferenced,
    // so it needs no GC trace.
    Object* last_super_override() const { return last_super_override_; }
    void set_last_super_override(Object* o) { last_super_override_ = o; }
    // Whether the most recently completed Function::construct() call (the
    // one a super()/parent call just returned from) resolved via a real
    // `return obj;` statement in that constructor's OWN body, as opposed to
    // falling through to auto-super/this-value propagation -- which native
    // construction is always the equivalent of, having no JS return
    // statement of its own. A caller resets this to false immediately
    // before calling into a parent constructor (native or JS), so a native
    // callee -- which never touches this flag -- correctly leaves it at
    // that default; only Function::construct's own explicit_return
    // overwrites it, right before returning. See Function::construct's
    // re-parenting check for why this distinction matters more than "was
    // the parent native": a default-ctor JS class sitting between a
    // derived class and a native ancestor (`class A extends B {}` with B
    // itself `class B extends Uint8Array {}`, no body) is non-native but
    // still resolves via auto-super all the way down, and needs exactly
    // the same re-parenting a direct native super would.
    bool last_construct_explicit_return() const { return last_construct_explicit_return_; }
    void set_last_construct_explicit_return(bool v) { last_construct_explicit_return_ = v; }
    // Whether the object identified by last_super_override() needs the
    // subclass prototype stomped onto it (computed by the caller as
    // !last_construct_explicit_return(), or !is_native() for a parent
    // invoked via plain call() rather than construct()) -- read later by
    // the OUTER Function::construct, by which point nested calls may have
    // already overwritten last_construct_explicit_return() itself, so the
    // caller must snapshot this derived answer right away rather than
    // leave the outer check to recompute it later.
    bool last_super_override_needs_reparent() const { return last_super_override_needs_reparent_; }
    void set_last_super_override_needs_reparent(bool v) { last_super_override_needs_reparent_ = v; }

    Value get_new_target() const { return call_->new_target; }
    void set_new_target(const Value& val) { call_->new_target = val; }

    void set_pending_construct_call(bool v) { pending_construct_call_ = v; }
    bool has_pending_construct_call() const { return pending_construct_call_; }
    bool consume_pending_construct_call() {
        // Only Function::construct ever sets this, so nearly every call finds
        // it already false and the clear is a write for nothing.
        if (!pending_construct_call_) return false;
        pending_construct_call_ = false;
        return true;
    }

    void register_built_in_object(const std::string& name, Object* object);
    // Roots `object` for the life of the realm without giving it a global name:
    // what a host's interface object needs when script reaches it only through
    // other objects (an iterator class nobody names), and so what would
    // otherwise be swept while the host still holds a raw pointer to it.
    void root_built_in_object(const std::string& key, Object* object);
    void register_built_in_function(const std::string& name, Function* function);
    Object* get_built_in_object(const std::string& name) const;
    Object* regexp_prototype() const;
    Object* cached_intrinsic_prototype(int kind) const;
    void cache_intrinsic_prototype(int kind, Object* proto);
    void set_regexp_prototype(Object* proto);
    Object* arguments_iterator() const;
    void set_arguments_iterator(Object* fn);
    Object* arguments_template(bool poisoned) const;
    void set_arguments_template(bool poisoned, Object* made);
    Function* get_built_in_function(const std::string& name) const;

    void suspend() { state_ = State::Suspended; }
    void resume() { state_ = State::Running; }
    void complete() { state_ = State::Completed; }

    std::vector<std::string> get_variable_names() const;
    std::string debug_string() const;

    void mark_references() const;

    // Garbage collector access

    // Bootstrap loading
    void load_bootstrap();

    // Releases ownership; the cell lives until the collector proves it dead.
    template<typename T>
    T* track(std::unique_ptr<T> obj) {
        return obj.release();
    }

private:
    void initialize_global_context();
    void initialize_built_ins();
    void setup_test262_helpers();
    void setup_global_bindings();
    void register_typed_array_constructors();
};

// A call's own CallState, starting as the caller's, in force until the scope ends.
class CallStateScope {
public:
    explicit CallStateScope(Context& ctx) : ctx_(ctx), state_(ctx.call_state()) { ctx.push_call_state(&state_); }
    ~CallStateScope() { ctx_.pop_call_state(); }
    CallStateScope(const CallStateScope&) = delete;
    CallStateScope& operator=(const CallStateScope&) = delete;

private:
    Context& ctx_;
    CallState state_;
};

/**
 * Stack frame for function calls
 */

/**
 * Environment for variable bindings
 */
class Environment {
    friend struct JitEnvLayout;   // the baseline JIT (Jit.inc) reads binding_object_ and the shadow epoch directly
public:
    enum class Type {
        Declarative,
        Object,
        Function,
        Module,
        Global
    };

public:
    // A binding used to be spread across 4 parallel maps (bindings_/
    // mutable_flags_/initialized_flags_/deletable_flags_), hashing and
    // looking up the same key up to 4 times per binding creation. Default
    // member initializers mirror each old map's "key absent" fallback
    // (is_mutable_binding/is_initialized_binding/the deletable check all
    // read this way) -- get these wrong and a binding whose flags were never
    // explicitly set (see initialize_binding) silently gets the wrong ones.
    // Sixteen bytes: the value, and a word that holds the flags in its top bits and, for a slot that is an entry of a SlotMap, the interned name of the
    // binding in the 48 below them (an address fits in those). A slot copied or assigned takes the value and the flags; the name stays the entry's.
    struct BindingSlot {
        Value value;
        uint64_t name_ : 48;
        uint64_t mutable_flag : 1;   // is_mutable_binding: absent -> mutable
        uint64_t initialized : 1;    // is_initialized_binding: absent -> not yet
        uint64_t deletable : 1;      // ES1 DontDelete: absent -> not deletable
        // Whether the binding came from a let/const (and which). These are
        // facts about one binding, so they belong on it -- they used to live in
        // a pair of name-keyed hash sets, which meant a block with a let paid a
        // set, its bucket array and a copy of every name, on every entry.
        // Object environments keep no slot, so those still use the sets below.
        uint64_t lexical : 1;
        uint64_t const_binding : 1;
        // An import: `value` holds the ImportBindingObject that says which
        // module and which export, and a read resolves through it. The bit
        // keeps the resolution off every ordinary read.
        uint64_t indirect : 1;
        // Where generated code finds the flags: this byte of the slot, these bits of it.
        static constexpr size_t kFlagByte = sizeof(Value) + 6;
        static constexpr uint8_t kMutableBit = 1, kInitializedBit = 2;
        BindingSlot(const Value& v = Value(), bool is_mutable = true, bool init = false, bool can_delete = false, bool is_lexical = false)
            : value(v), name_(0), mutable_flag(is_mutable), initialized(init), deletable(can_delete), lexical(is_lexical), const_binding(0), indirect(0) {}
        BindingSlot(const BindingSlot& o)
            : value(o.value), name_(0), mutable_flag(o.mutable_flag), initialized(o.initialized), deletable(o.deletable), lexical(o.lexical),
              const_binding(o.const_binding), indirect(o.indirect) {}
        BindingSlot& operator=(const BindingSlot& o) {
            value = o.value;
            mutable_flag = o.mutable_flag; initialized = o.initialized; deletable = o.deletable;
            lexical = o.lexical; const_binding = o.const_binding; indirect = o.indirect;
            return *this;
        }
    };
    static_assert(sizeof(BindingSlot) == 2 * sizeof(Value));

    // Like HybridDescriptorMap's inline array (Object.h), but can't copy its
    // migrate-to-overflow-when-full step: stable_binding_slot() hands out a
    // raw Value* that BytecodeChunk::lookup_cache and
    // Function::instance_lookup_cache() cache PERMANENTLY (Op::LdaLookup/
    // StaLookup trust it for the owning chunk/Function's whole lifetime), and
    // migration would silently invalidate that pointer. So: inline and
    // overflow entries, once populated, NEVER move. Erasing an inline entry
    // tombstones it in place instead of compacting (compaction would relocate
    // a survivor). Tombstones ARE reused by later inserts -- safe because
    // stable_binding_slot() refuses deletable bindings, the only kind that
    // can ever be erased, so a tombstoned slot never has a live cached
    // pointer. Re-audit lookup_cache/instance_lookup_cache() before relaxing
    // any of this.
    struct SlotMap {
        // One entry in the object itself; the rest follow it in the same cell, as many as the environment was made with room for (Environment::create):
        // a scope whose names are known (a call's, a loop's or a block's) has exactly those, and one made without a count has kDefaultSlots. Six entries
        // in every environment made a closure over one variable 208 bytes.
        static constexpr size_t kInlineCapacity = 1;
        static constexpr size_t kDefaultSlots = 6;
        // key is interned (Shape::intern(), same pool Shape's own SlotMap/
        // TransitionMap use) instead of a 32-byte embedded std::string --
        // 8 bytes per entry instead. find()/inline_slot() (the get/set hot
        // path) compare against the dereferenced pointee BY VALUE and never
        // intern; only get_or_create()'s insert branch below calls
        // Shape::intern(), once per binding-creation event.
        struct InlineEntry {
            // Null means the entry is free. A populated entry's key always
            // comes from Shape::intern, so it is never null, which makes the
            // pointer both the key and the occupancy flag. (It is in the slot's own second word: see BindingSlot.)
            const std::string* key() const { return reinterpret_cast<const std::string*>(static_cast<uintptr_t>(slot.name_)); }
            void set_key(const std::string* k) { slot.name_ = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k)); }
            // The value is left unconstructed until the entry is taken: every way of taking one assigns
            // `slot = BindingSlot{}` first, and nothing reads a slot whose key is null. An
            // environment is built per call, and writing six empty slots into each of them
            // was most of what building one cost.
            union { BindingSlot slot; };
            InlineEntry() noexcept { static_cast<void>(new (reinterpret_cast<char*>(this) + sizeof(Value)) uint64_t(0)); }
        };
        std::array<InlineEntry, kInlineCapacity> inline_entries;
        // Exact-sized continuation of inline_entries, for an environment whose
        // binding count is known before the first binding exists -- a call
        // environment learns it from its chunk. Sized once and never grown, so
        // the never-move rule above holds for it unchanged. Indices past the
        // inline entries address it directly, which is what lets a binding
        // that would otherwise only ever be reachable by name be reached by
        // index instead.
        // (A function with more names than registers keeps hundreds of them here -- asm.js code does -- so the bound is what a one-byte slot operand can name.)
        static constexpr size_t kMaxReservedSlots = 256;
        // Owned (delete[]d) when it came from reserve(); borrowed when the environment is a heap cell that carries its extra entries after itself (adopt_trailing).
        InlineEntry* ext = nullptr;
        uint16_t ext_capacity = 0;
        bool ext_owned = false;
        // A scope with many bindings -- a function with hundreds of variables, as an obfuscated script's virtual machine is -- found a name by reading its
        // entries one by one: a lookup that missed read them all, and refilling a closure's lookup cache walks the chain asking each scope. Past
        // kIndexMin extension entries, a scope asked a few times gets an index of its extension's keys (open addressing on the interned pointer:
        // 0 free, kIndexGone an erased key, otherwise the entry's position + 1), kept by every change of a key below.
        // (Only ever made by a lookup, never present while a fresh scope is seeded: what lays a scope out without these methods -- a seed plan, the
        // optimizing tier's image of one -- writes its keys before anything asks it.)
        // (The index lives beside the overflow map, in the same allocation: an environment stays the size of its allocator bin.)
        static constexpr uint16_t kIndexMin = 24, kIndexGone = 0xFFFF;
        uint8_t scans_ = 0;
        SlotMap() = default;
        SlotMap(const SlotMap&) = delete;
        SlotMap& operator=(const SlotMap&) = delete;
        ~SlotMap() { if (ext_owned) delete[] ext; }
        static size_t index_hash(const std::string* key) {
            uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(key)) >> 3;
            x *= 0x9E3779B97F4A7C15ull;
            return static_cast<size_t>(x >> 40);
        }
        int32_t index_find(const std::string* key) const {
            const uint16_t* index_ = overflow->index.get();
            const size_t index_mask_ = overflow->index_mask;
            for (size_t h = index_hash(key) & index_mask_;; h = (h + 1) & index_mask_) {
                const uint16_t v = index_[h];
                if (v == 0) return -1;
                if (v != kIndexGone && ext[v - 1].key() == key) return v - 1;
            }
        }
        bool indexed() const { return overflow && overflow->index; }
        void index_insert(const InlineEntry* e) {
            if (!indexed() || e < ext || e >= ext + ext_capacity) return;
            uint16_t* index_ = overflow->index.get();
            const size_t index_mask_ = overflow->index_mask;
            const uint16_t pos = static_cast<uint16_t>(e - ext);
            for (size_t h = index_hash(e->key()) & index_mask_;; h = (h + 1) & index_mask_) {
                if (index_[h] == 0 || index_[h] == kIndexGone) { index_[h] = static_cast<uint16_t>(pos + 1); return; }
            }
        }
        void index_erase(const InlineEntry* e) {
            if (!indexed() || e < ext || e >= ext + ext_capacity || !e->key()) return;
            uint16_t* index_ = overflow->index.get();
            const size_t index_mask_ = overflow->index_mask;
            const uint16_t pos = static_cast<uint16_t>(e - ext);
            for (size_t h = index_hash(e->key()) & index_mask_;; h = (h + 1) & index_mask_) {
                if (index_[h] == 0) return;
                if (index_[h] == pos + 1) { index_[h] = kIndexGone; return; }
            }
        }
        void index_build();
        // The environment owning this map is a cell the sweep may free without running destructors; anything this map allocates for itself tells the sweep not to.
        static void note_owner_impure(const void* map);
        void adopt_trailing(InlineEntry* memory, size_t count) {
            scans_ = 0;
            for (size_t i = 0; i < count; i++) new (memory + i) InlineEntry();
            ext = memory;
            ext_capacity = static_cast<uint16_t>(count);
        }
        void ensure_overflow();

        // Must run before the first binding exists: an entry's address
        // outlives every cached pointer into it, so the inline entries stay
        // where they are and this only ever appends storage after them.
        void reserve(size_t total) {
            if (total > kMaxReservedSlots) total = kMaxReservedSlots;     // the first ones by index, the rest by name
            if (total <= kInlineCapacity + ext_capacity) return;
            // (An environment made without a count has the room after it that one made with kDefaultSlots has: past that, while none of it is bound, the
            // room is an array of its own instead, as it was for every environment before they carried their entries after themselves.)
            if (ext_owned) return;
            for (uint16_t i = 0; i < ext_capacity; i++) if (ext[i].key()) return;
            ext_capacity = static_cast<uint16_t>(total - kInlineCapacity);
            ext = new InlineEntry[ext_capacity];
            ext_owned = true;
            note_owner_impure(this);
        }

        InlineEntry* entry_at(size_t index) {
            if (index < kInlineCapacity) return &inline_entries[index];
            const size_t e = index - kInlineCapacity;
            return e < ext_capacity ? &ext[e] : nullptr;
        }
        // Keyed by the interned pointer, like the inline entries: every name
        // that reaches an insert below goes through Shape::intern first, so
        // equal names are the same pointer and the map hashes 8 bytes instead
        // of the string's contents. The spill path is where a scope with many
        // bindings does all of its lookups, so hashing the text there was the
        // dominant cost of a deep scope.
        using OverflowMap = std::unordered_map<const std::string*, BindingSlot,
                                                std::hash<const std::string*>,
                                                std::equal_to<const std::string*>,
                                                SmallMapAllocator<std::pair<const std::string* const, BindingSlot>>>;
        struct OverflowHolder : OverflowMap {
            std::unique_ptr<uint16_t[]> index;      // the extension's index (see kIndexMin), when there is one
            size_t index_mask = 0;
        };
        std::unique_ptr<OverflowHolder> overflow;

        BindingSlot* find(const std::string& name) {
            // A large scope is asked by its interned key, which its index answers: every key here comes from Shape::intern, so a name the pool
            // has never seen is bound nowhere in it. (A scan compared the text of thousands of names, one memcmp each, to find one.)
            if (ext_capacity >= kIndexMin) {
                const std::string* key = Shape::intern_existing(name);
                return key ? find_interned(key) : nullptr;
            }
            for (auto& e : inline_entries) {
                if (e.key() && *e.key() == name) return &e.slot;
            }
            for (uint16_t i = 0; i < ext_capacity; i++) {
                if (ext[i].key() && *ext[i].key() == name) return &ext[i].slot;
            }
            if (overflow) {
                // Every overflow key is interned, so a name the pool has never
                // seen cannot be bound here. Asking without inserting keeps an
                // unbound lookup (a miss walking the scope chain) from pinning
                // the string in the pool forever.
                if (const std::string* key = Shape::intern_existing(name)) {
                    auto it = overflow->find(key);
                    if (it != overflow->end()) return &it->second;
                }
            }
            return nullptr;
        }
        const BindingSlot* find(const std::string& name) const {
            return const_cast<SlotMap*>(this)->find(name);
        }

        // Insert-if-absent-then-return-reference, mirroring unordered_map::
        // operator[]'s semantics (the call sites all rely on this).
        // get_or_create, except it reports whether the name was already
        // bound instead of handing back the existing slot. Creating a binding
        // asked that question first and then let get_or_create look the same
        // name up a second time; one lookup answers both.
        BindingSlot* create_if_absent(const std::string& name) {
            if (find(name)) return nullptr;
            if (InlineEntry* e = free_entry()) {
                e->set_key(Shape::intern(name));
                e->slot = BindingSlot{};
                index_insert(e);
                return &e->slot;
            }
            ensure_overflow();
            return &(*overflow)[Shape::intern(name)];
        }

        // The caller already holds the interned key, so both the inline
        // entries and the overflow map match by pointer: every side comes
        // from Shape::intern, where equal strings are the same pointer.
        BindingSlot* find_interned(const std::string* key) {
            for (auto& e : inline_entries) {
                if (e.key() == key) return &e.slot;
            }
            if (indexed()) {
                const int32_t at = index_find(key);
                if (at >= 0) return &ext[at].slot;
            } else if (ext_capacity) {
                for (uint16_t i = 0; i < ext_capacity; i++) {
                    if (ext[i].key() == key) return &ext[i].slot;
                }
                if (ext_capacity >= kIndexMin && ++scans_ >= 4) index_build();
            }
            if (overflow) {
                auto it = overflow->find(key);
                if (it != overflow->end()) return &it->second;
            }
            return nullptr;
        }

        const BindingSlot* find_interned(const std::string* key) const {
            return const_cast<SlotMap*>(this)->find_interned(key);
        }

        // Creates the binding unless `key` is already bound, answering with its
        // fresh slot or null. A scope being seeded asks this once per name and
        // used to pay three scans of the entries for it: one to find the name,
        // another inside get_or_create_interned to find it again, and a third
        // for a free entry. One pass sees both the name and the first free
        // entry. The overflow map is consulted even when a free entry turns
        // up, since a name only lands there once the entries were full and an
        // erase can have freed one since.
        BindingSlot* create_interned_if_absent(const std::string* key) {
            InlineEntry* free_entry_found = nullptr;
            for (auto& e : inline_entries) {
                if (e.key() == key) return nullptr;
                if (!e.key() && !free_entry_found) free_entry_found = &e;
            }
            for (uint16_t i = 0; i < ext_capacity; i++) {
                if (ext[i].key() == key) return nullptr;
                if (!ext[i].key() && !free_entry_found) free_entry_found = &ext[i];
            }
            if (overflow && overflow->find(key) != overflow->end()) return nullptr;
            if (free_entry_found) {
                free_entry_found->set_key(key);
                free_entry_found->slot = BindingSlot{};
                index_insert(free_entry_found);
                return &free_entry_found->slot;
            }
            ensure_overflow();
            return &(*overflow)[key];
        }

        BindingSlot& get_or_create_interned(const std::string* key) {
            if (BindingSlot* existing = find_interned(key)) return *existing;
            if (InlineEntry* e = free_entry()) {
                e->set_key(key);
                e->slot = BindingSlot{};
                index_insert(e);
                return e->slot;
            }
            ensure_overflow();
            return (*overflow)[key];
        }

        BindingSlot& get_or_create(const std::string& name) {
            if (BindingSlot* existing = find(name)) return *existing;
            if (InlineEntry* e = free_entry()) {
                e->set_key(Shape::intern(name));
                e->slot = BindingSlot{};
                index_insert(e);
                return e->slot;
            }
            ensure_overflow();
            return (*overflow)[Shape::intern(name)];
        }

        // Bytes this map owns outside the environment object itself. The GC
        // budget is charged with it, since none of it lives in the cell heap.
        size_t side_bytes() const {
            return ext_capacity * sizeof(InlineEntry) + (indexed() ? (overflow->index_mask + 1) * sizeof(uint16_t) : 0);
        }

        // First free entry across both regions, or null when both are full and
        // the caller has to fall back to the overflow map.
        InlineEntry* free_entry() {
            for (auto& e : inline_entries) if (!e.key()) return &e;
            for (uint16_t i = 0; i < ext_capacity; i++) if (!ext[i].key()) return &ext[i];
            return nullptr;
        }

        // Tombstones (never compacts -- see class doc comment). Overflow
        // erase is ordinary unordered_map::erase: safe unchanged, since
        // erasing one node never moves another node's address.
        bool erase(const std::string& name) {
            for (size_t i = 0; i < kInlineCapacity + ext_capacity; i++) {
                InlineEntry* e = entry_at(i);
                if (e->key() && *e->key() == name) {
                    index_erase(e);
                    e->slot = BindingSlot{};
                    e->set_key(nullptr);
                    return true;
                }
            }
            if (!overflow) return false;
            const std::string* key = Shape::intern_existing(name);
            return key && overflow->erase(key) > 0;
        }

        size_t size() const {
            size_t n = 0;
            for (const auto& e : inline_entries) if (e.key()) n++;
            for (uint16_t i = 0; i < ext_capacity; i++) if (ext[i].key()) n++;
            if (overflow) n += overflow->size();
            return n;
        }

        template <typename Fn>
        void for_each(Fn&& fn) const {
            for (const auto& e : inline_entries) {
                if (e.key()) fn(*e.key(), e.slot);
            }
            for (uint16_t i = 0; i < ext_capacity; i++) {
                if (ext[i].key()) fn(*ext[i].key(), ext[i].slot);
            }
            if (overflow) {
                for (const auto& kv : *overflow) fn(*kv.first, kv.second);
            }
        }
    };

private:
    Type type_;
    // The seed plan this environment was laid out by (a call environment filled by index: Environment::register_layout's id), 0 for any other. Its entries
    // never move and the seeded ones are never deleted, so the id says which key every planned entry holds for as long as the environment lives: the
    // optimizing tier reads a variable of an enclosing scope after one test of it, not a test of the entry's key at every read. (In the padding after type_.)
    uint32_t layout_id_ = 0;
    Environment* outer_environment_;
    SlotMap slots_;
    // Lazy, bundled: only the specific Environment hosting a let/const/
    // named-class declaration at its own top level ever populates either
    // set (mark_lexical_declaration()/mark_const_binding() below) -- empty
    // for every var-only function env, plain block/loop/if body with no
    // top-level lexical declaration, with-environment, and catch-clause
    // environment.
    struct LexicalNames {
        std::unordered_set<std::string> lexical;
        std::unordered_set<std::string> const_binding; // tracks const declarations in Object envs
    };
    std::unique_ptr<LexicalNames> lexical_names_;
    Object* binding_object_;
    bool is_with_environment_ = false; // ES6 8.1.1.2.1 HasBinding: only `with` object environments consult @@unscopables
    bool is_closure_boundary_ = false; // marks script-level env: stop snapshot loops here
    // A scope this call built and the next call will build again -- a complex
    // parameter list's own scope. A binding found here must never reach a
    // lookup cache: the cache outlives the call, the scope does not.
    bool is_per_call_scope_ = false;
    bool escaped_ = false;  // see is_escaped()
    bool referenced_ = false;  // see mark_referenced()
    // How many live environments name this one as their outer_environment_.
    // An environment must outlive every one of them: the marker follows that
    // link (Environment::gc_trace) and so does every scope-chain walk, and the
    // scope-exit paths do NOT guarantee inner-before-outer -- release_owned_env frees
    // owned_env_ even when block scopes opened inside the call were abandoned
    // rather than popped (an abrupt return/throw), and those keep pointing at
    // it. Counting them is what makes the abandoned ones a leak, which is what
    // they already were, instead of a dangling read.
    //
    // Saturates at 255 instead of widening: the count only ever gates "may
    // this be freed without asking the collector", so a stuck-high count
    // costs an environment that is kept, never one that is freed early. One
    // byte is also what keeps sizeof(Environment) in its allocator bin.
    static constexpr uint8_t kInnerCountMax = 255;
    uint8_t inner_count_ = 0;
private:
    void add_inner() { if (inner_count_ != kInnerCountMax) inner_count_++; }
    void remove_inner() { if (inner_count_ != kInnerCountMax) inner_count_--; }

public:
    void gc_trace(Visitor& v) const;
    // The same edges for a visitor that takes them without a virtual call between them (the collector's marking visitors).
    template <class V>
    void trace_fast(V& v) const {
        for (const auto& e : slots_.inline_entries) if (e.key()) v.edge_value(e.slot.value);
        for (uint16_t i = 0; i < slots_.ext_capacity; i++) if (slots_.ext[i].key()) v.edge_value(slots_.ext[i].slot.value);
        if (slots_.overflow) for (const auto& kv : *slots_.overflow) v.edge_value(kv.second.value);
        if (binding_object_) v.edge_object(binding_object_);
        if (outer_environment_) v.edge_environment(outer_environment_);
    }

    Environment(Type type, Environment* outer = nullptr);
    Environment(Object* binding_object, Environment* outer = nullptr);
    ~Environment();

    static void* operator new(size_t, void* where) { return where; }
    static void operator delete(void*, void*) {}

    // A new environment: a cell of the active heap when cells are on (QUANTA_ENV_CELLS), else the pooled C++ object it has always been.
    // `total_slots`: how many bindings the scope will hold, when known before the first one exists (a call environment learns it from its chunk); a cell carries the entries past
    // the inline ones after itself.
    static Environment* create(Type type, Environment* outer = nullptr, size_t total_slots = 0, int site = 0);
    static Environment* create(Object* binding_object, Environment* outer = nullptr, int site = 0);
    bool is_cell() const { return true; }

    Type get_type() const { return type_; }
    Environment* get_outer() const { return outer_environment_; }
    Object* get_binding_object() const { return binding_object_; }
    // Whether no binding has been made here (nor is there an object whose properties would be bindings).
    bool has_no_bindings() const {
        if (binding_object_ || slots_.overflow) return false;
        for (const auto& e : slots_.inline_entries) if (e.key()) return false;
        for (uint16_t i = 0; i < slots_.ext_capacity; i++) if (slots_.ext[i].key()) return false;
        return true;
    }
    bool is_with_environment() const { return is_with_environment_; }
    // has_own_binding followed by is_initialized_binding asks slots_ for the
    // same name twice, and the TDZ check on every uncached name read did
    // exactly that. Declarative environments only: for them has_own_binding
    // IS this lookup, so folding the two changes nothing but the count.
    // Returns false when the environment does not own `name`; the caller must
    // then keep walking outward, since the answer belongs to the NEAREST
    // owner and nothing further in.
    // Whether the binding this environment holds for `name` is a declarative
    // one that cannot be read yet. The dead zone belongs to the binding a
    // reference RESOLVED to, so it is asked of that environment -- asking the
    // chain instead walks past object environments that already ended the
    // search, and re-walking is not an option either, since an object
    // environment's HasBinding is observable and must fire exactly once.
    bool binding_in_tdz(const std::string& name) const {
        bool in_tdz = false;
        return declarative_binding_tdz(name, in_tdz) && in_tdz;
    }
    bool declarative_binding_tdz(const std::string& name, bool& in_tdz) const {
        if (type_ == Type::Object) return false;
        const BindingSlot* slot = slots_.find(name);
        if (!slot) return false;
        in_tdz = !slot->initialized;
        return true;
    }
    // Interned counterpart, for a caller holding the canonical key already
    // (BytecodeChunk::names). Only the declarative branch differs: matching an
    // inline entry is a pointer compare rather than a byte compare, which is
    // what most of a chain walk spends its time on -- more than half of these
    // answer "not here" and exist only to move one level out.
    bool declarative_binding_tdz_interned(const std::string* key, bool& in_tdz) const {
        if (type_ == Type::Object) return false;
        const BindingSlot* slot = slots_.find_interned(key);
        if (!slot) return false;
        in_tdz = !slot->initialized;
        return true;
    }
    // The value an import stands for: the slot of an import holds an alias (an ImportBindingObject), which a read resolves.
    static Value resolve_indirect_slot(const BindingSlot& slot);
    // stable_binding_slot() of a declarative environment by the interned key, in one lookup: `bound` says whether the name is this environment's at all.
    // Where a slot stable_binding_slot_interned answered sits among the inline and reserved entries (SlotMap::entry_at), or -1 (an overflow entry).
    int32_t binding_entry_index(const Value* v) const {
        for (size_t i = 0; i < SlotMap::kInlineCapacity; i++)
            if (slots_.inline_entries[i].key() && &slots_.inline_entries[i].slot.value == v) return static_cast<int32_t>(i);
        if (slots_.ext && v >= &slots_.ext[0].slot.value && v <= &slots_.ext[slots_.ext_capacity - 1].slot.value) {
            const size_t e = static_cast<size_t>(reinterpret_cast<const char*>(v) - reinterpret_cast<const char*>(&slots_.ext[0].slot.value)) / sizeof(SlotMap::InlineEntry);
            if (e < slots_.ext_capacity && &slots_.ext[e].slot.value == v) return static_cast<int32_t>(SlotMap::kInlineCapacity + e);
        }
        return -1;
    }
    // stable_binding_slot_interned's answer for the binding at entry `index`, when that entry holds `key`; null otherwise (bound then says whether it holds it).
    Value* stable_binding_slot_at(uint32_t index, const std::string* key, bool& bound, bool& writable) {
        SlotMap::InlineEntry* e = slots_.entry_at(index);
        bound = e && e->key() == key;
        if (!bound) return nullptr;
        BindingSlot* slot = &e->slot;
        if (slot->indirect || slot->deletable || !slot->initialized) return nullptr;
        writable = slot->mutable_flag;
        return &slot->value;
    }
    // Whether one of the inline entries holds `key` (the quick half of a lookup, without the reserved entries' scan).
    bool binds_inline(const std::string* key) const {
        for (const auto& e : slots_.inline_entries) if (e.key() == key) return true;
        return false;
    }
    Value* stable_binding_slot_interned(const std::string* key, bool& bound, bool& writable) {
        BindingSlot* slot = slots_.find_interned(key);
        bound = slot != nullptr;
        if (!slot || slot->indirect || slot->deletable || !slot->initialized) return nullptr;
        writable = slot->mutable_flag;
        return &slot->value;
    }
    // What a read needs from one environment, in a single lookup: the two
    // chain walks it replaces asked for the binding's value and its TDZ state
    // separately, and landed on the same slot both times.
    //
    // The two walks did NOT stop in the same place, and this keeps that
    // difference: an object environment answers only the value question,
    // because a declarative binding further out still decides whether the
    // name is readable at all. Callers therefore keep walking past a 3.
    enum EnvRead { kNotBound = 0, kValue = 1, kTdz = 2, kObjectValue = 3 };
    int env_read_step(const std::string& name, Value& out, Context* ctx) const {
        if (type_ != Type::Object) {
            const BindingSlot* s = slots_.find(name);
            if (!s) return kNotBound;
            if (!s->initialized) return kTdz;
            out = s->indirect ? resolve_indirect_slot(*s) : s->value;
            return kValue;
        }
        if (!has_own_binding(name)) return kNotBound;
        out = get_binding_direct(name, ctx);
        return kObjectValue;
    }
    // Interned counterpart of the above. An object environment has no interned
    // form -- it questions a real object, which needs the text -- so that
    // branch hands *key to the same string path and answers identically.
    // The whole walk when it stays declarative: the first environment that
    // binds the name answers, and anything else -- an object environment on
    // the way (whose lookup can run a proxy trap, so it must not be touched
    // twice), a hole, a name that is nowhere -- refuses and leaves the full
    // handler to redo it from the start.
    bool try_read_declarative_chain(const std::string* key, Value& out) const {
        for (const Environment* e = this; e; e = e->outer_environment_) {
            if (e->type_ == Type::Object) return false;
            const BindingSlot* s = e->slots_.find_interned(key);
            if (!s) continue;
            if (!s->initialized) return false;
            out = s->indirect ? resolve_indirect_slot(*s) : s->value;
            return true;
        }
        return false;
    }

    // The declarative counterpart for an assignment (StaEnv): false for anything the full handler has to decide (an object environment on the way, a hole, a constant, a name found nowhere).
    bool try_write_declarative_chain(const std::string* key, const Value& value);

    int env_read_step_interned(const std::string* key, Value& out, Context* ctx) const {
        if (type_ != Type::Object) {
            const BindingSlot* s = slots_.find_interned(key);
            if (!s) return kNotBound;
            if (!s->initialized) return kTdz;
            out = s->indirect ? resolve_indirect_slot(*s) : s->value;
            return kValue;
        }
        if (!has_own_binding(*key)) return kNotBound;
        out = get_binding_direct(*key, ctx);
        return kObjectValue;
    }
    void set_with_environment(bool value) { is_with_environment_ = value; }
    bool is_closure_boundary() const { return is_closure_boundary_; }
    bool is_per_call_scope() const { return is_per_call_scope_; }
    void mark_per_call_scope() { is_per_call_scope_ = true; }
    void mark_closure_boundary() { is_closure_boundary_ = true; }

    // Escape tracking: a block-scope env that was never captured (by a closure's
    // closure_environment_, a child context's outer chain, or an eval env) can be
    // deleted on pop instead of leaking. Marking walks the outer chain so every
    // env reachable from a captured one is pinned too.
    bool is_escaped() const { return escaped_; }
    // True when no pointer to this environment was ever stored anywhere that
    // outlives the scope that made it, which makes it unreachable without
    // asking the collector.
    //
    // The direction matters: this is only ever used to take a faster path when
    // it proves nothing happened. A missing mark_referenced() would free a live
    // environment, so EVERY site that stores an Environment* beyond its scope
    // has to call one of the two marks below. Today that is: a closure taking
    // closure_environment_ (Function.cpp's capture_closure_environment, which
    // covers all three Function constructors and therefore every generator/
    // async/class-method form that delegates to them), either survivor pool
    // (Engine::add_survivor_environment/add_survivor_context), a context's
    // outer chain (ContextFactory), the VM's per-name outer-variable cache
    // (BytecodeChunk::LookupCacheEntry::env). The collector's own two holders
    // answer separately, through gc_in_remembered_ -- theirs expire at the next
    // collection rather than lasting the environment's life.
    bool provably_unreachable() const { return !referenced_ && inner_count_ == 0; }
    bool has_inner_environments() const { return inner_count_ != 0; }
    // A pointer to this environment is being stored somewhere that outlives the
    // scope holding it. Anything reachable OUTWARD from here is reachable
    // through it too, so the whole outer chain is marked; stopping at the first
    // already-marked environment keeps the walk amortized O(1).
    void mark_referenced() {
        for (Environment* e = this; e && !e->referenced_; e = e->outer_environment_) {
            e->referenced_ = true;
        }
    }
    // Stronger than mark_referenced: the holder is one the scope-exit paths
    // must not even queue for the collector to adjudicate (see
    // Context::pop_block_scope), so the chain is pinned outright.
    void mark_escaped() {
        mark_referenced();
        for (Environment* e = this; e && !e->escaped_; e = e->outer_environment_) {
            e->escaped_ = true;
        }
    }

    bool has_binding(const std::string& name) const;
    Value get_binding(const std::string& name) const;
    Value get_binding_with_depth(const std::string& name, int depth) const;
    bool set_binding(const std::string& name, const Value& value);
    Value get_binding_direct(const std::string& name, Context* ctx = nullptr) const;
    // Address-stable storage pointer for an initialized, mutable,
    // non-deletable declarative binding (unordered_map nodes never move).
    // Backbone of the VM's outer-variable cache; null when any guard fails.
    // Address-stable slot for the lookup cache. Immutable bindings qualify --
    // their address is as stable as any other and their value never moves --
    // so `writable` reports back whether a store may go through the pointer.
    // Bumped when a binding is force-created in a scope that running code may
    // already have resolved past. Only the lookup caches read it; see
    // BytecodeChunk::LookupCacheEntry::shadow_epoch.
    static uint32_t binding_shadow_epoch() { return s_binding_shadow_epoch; }
    // (The optimizing tier's checks of it compiled to no-ops are patched by the hook: see Object::epoch_moved_hook_.)
    static void bump_binding_shadow_epoch() { ++s_binding_shadow_epoch; if (Object::epoch_moved_hook_) Object::epoch_moved_hook_(); }

    Value* stable_binding_slot(const std::string& name, bool* writable = nullptr);
    static uint32_t s_binding_shadow_epoch;
    // The object-environment counterpart: the shape slot index a plain own data
    // property of this environment's binding object lives at, for LdaLookup's
    // cache. False for anything the general path has to serve.
    const PropertyDescriptor* cacheable_object_dictionary_binding(const std::string& name, bool* writable = nullptr) const;
    // The same for an accessor of the binding object (Object::cacheable_dictionary_getter).
    const PropertyDescriptor* cacheable_object_dictionary_getter(const std::string& name) const;
    bool cacheable_object_binding(const std::string& name, uint32_t& slot_index,
                                  bool* writable = nullptr) const;
    // Guarded direct-index access to slots_'s inline array, backing
    // Op::LdaEnvSlot/StaEnvSlot/StaEnvSlotInit. The compiler's predicted
    // index can be wrong (see BytecodeCompiler.h's EnvSlotInfo for why), so
    // this re-validates by name: returns null unless the entry at that index
    // is populated AND its key equals `name`. A null return means "fall back
    // to the name-based path," never "this binding doesn't exist."
    SlotMap::InlineEntry* inline_slot(size_t index, const std::string& name) {
        SlotMap::InlineEntry* e = slots_.entry_at(index);
        if (e && e->key() && *e->key() == name) return e;
        return nullptr;
    }
    // Interned counterpart. An inline entry's key is always interned (every
    // insert path runs it through Shape::intern), so re-validating a predicted
    // index against an already-interned key is one pointer compare and means
    // exactly what the byte compare above means.
    SlotMap::InlineEntry* inline_slot_interned(size_t index, const std::string* key) {
        SlotMap::InlineEntry* e = slots_.entry_at(index);
        if (e && e->key() == key) return e;
        return nullptr;
    }
    // Sizes the slot storage to the binding count this environment is known
    // to reach, before any of them exists. Called with what the chunk
    // declares, so every declared binding gets an index instead of spilling
    // into the hash map. Sized once, never grown.
    void reserve_slots(size_t total) { slots_.reserve(total); }
    // Whether this is a call's environment with nothing bound yet that reserve_slots(total) would give an array of its own.
    bool needs_room_apart(size_t total) const {
        return type_ == Type::Function && !slots_.overflow && !slots_.inline_entries[0].key() && !slots_.ext_owned && !lexical_names_ && !binding_object_ &&
               std::min(total, SlotMap::kMaxReservedSlots) > SlotMap::kInlineCapacity + slots_.ext_capacity;
    }
    // Whether this is a declarative environment that has nothing bound yet and room for `n`
    // bindings in its entries, so that seed_binding can lay them down by index.
    // The optimizing tier makes a call environment in place (Opt.inc, K::NewEnv): a copy of an image of a fresh one, seeded, with its outer patched in.
    // build_image lays that image out the way create() and seed() would (outer null, the trailing entries' pointer as an offset from the cell); the
    // offsets are the fields the copy then writes.
    static bool build_image(size_t total_slots, size_t seeds, void (*seed)(Environment*, const void*), const void* arg, std::vector<uint64_t>& out);
    static size_t jit_outer_offset();
    static size_t jit_layout_id_offset();
    uint32_t layout_id() const { return layout_id_; }
    // (An environment that carries its entries after itself, as Environment::create makes them, has each at a fixed distance from it, and nothing replaces that room
    // once the plan has bound it. One made before its chunk was compiled, whose room was made apart afterwards -- the first call's -- has the same
    // layout with kFarEntries: its entries are found through the pointer to them.)
    static constexpr uint32_t kFarEntries = 0x80000000u;
    void stamp_layout(uint32_t id) { layout_id_ = slots_.ext_capacity == 0 || slots_.ext == reinterpret_cast<SlotMap::InlineEntry*>(this + 1) ? id : id | kFarEntries; }
    // A seed plan's keys and, per entry, what never changes about its binding (bit 0: initialized from the start, a parameter's or a var's; bit 1: mutable):
    // registered once per plan, kept for the life of the process (an environment can outlive its chunk), and named by an id no other plan ever gets.
    struct LayoutRecord { std::vector<const std::string*> keys; std::vector<uint8_t> flags; };
    static uint32_t register_layout(std::vector<const std::string*> keys, std::vector<uint8_t> flags);
    static const LayoutRecord* layout_record(uint32_t id);
    static size_t jit_ext_offset();
    static size_t jit_escaped_offset();
    static size_t jit_referenced_offset();
    static size_t jit_inner_count_offset();
    bool fresh_with_room(size_t n) const {
        return type_ != Type::Object && !slots_.overflow && !slots_.inline_entries[0].key() &&
               n <= SlotMap::kInlineCapacity + slots_.ext_capacity;
    }
    // How many entries a fresh environment (as above) can lay down by index: every one it was given room for, which for a scope of more names than a slot
    // operand can name is SlotMap::kMaxReservedSlots. 0 when it is not fresh.
    size_t fresh_room() const {
        return type_ != Type::Object && !slots_.overflow && !slots_.inline_entries[0].key() ? SlotMap::kInlineCapacity + slots_.ext_capacity : 0;
    }
    // Binds `key` in entry `index` with no lookup. Only on an environment fresh_with_room says
    // yes to, with distinct keys; no write barrier, since an environment nothing has traced
    // yet needs none (see Collector::write_barrier_env).
    void seed_binding(size_t index, const std::string* key, const BindingSlot& slot) {
        SlotMap::InlineEntry* e = slots_.entry_at(index);
        e->set_key(key);
        e->slot = slot;
        slots_.index_insert(e);
    }
    // What this environment costs in real memory: the object plus whatever its
    // slot storage allocated alongside it. The survivor path charges this
    // toward the collector's budget, which only ever saw the object before.
    size_t footprint_bytes() const { return sizeof(Environment) + slots_.side_bytes(); }
    bool set_binding_direct(const std::string& name, const Value& value, Context* ctx = nullptr);
    Environment* find_binding_env(const std::string& name);
    bool create_binding(const std::string& name, const Value& value = Value(), bool mutable_binding = true, bool deletable = true, bool enumerable = true);
    void create_import_binding(const std::string& name, const Value& target);
    void force_set_binding(const std::string& name, const Value& value);
    bool delete_binding(const std::string& name);
    // Every binding of this scope, for the scope of a page that was left.
    void drop_all_bindings() {
        std::vector<std::string> names;
        slots_.for_each([&names](const std::string& name, const BindingSlot&) { names.push_back(name); });
        for (const std::string& name : names) slots_.erase(name);
    }

    bool is_mutable_binding(const std::string& name) const;
    bool has_mutable_flag(const std::string& name) const;
    bool is_initialized_binding(const std::string& name) const;
    void initialize_binding(const std::string& name, const Value& value);

    std::vector<std::string> get_binding_names() const;
    std::string debug_string() const;

    void mark_references() const;

    bool has_own_binding(const std::string& name) const;
    // has_own_binding + get_binding_direct in one pass. A chain walk that then
    // re-reads the winning environment asks an object environment the same
    // question up to three times (HasBinding, GetBindingValue's own re-check,
    // then the Get), each a hash on the global object. Returns false when this
    // environment does not bind `name` at all, leaving `out` untouched.
    bool try_get_binding(const std::string& name, Value& out, Context* ctx) const;
    bool has_lexical_declaration(const std::string& name) const {
        if (const BindingSlot* s = slots_.find(name)) return s->lexical;
        return lexical_names_ && lexical_names_->lexical.count(name) > 0;
    }
    void mark_lexical_declaration(const std::string& name) {
        if (BindingSlot* s = slots_.find(name)) { s->lexical = true; return; }
        if (!lexical_names_) { lexical_names_ = std::make_unique<LexicalNames>(); SlotMap::note_owner_impure(this); }
        lexical_names_->lexical.insert(name);
    }
    bool is_const_binding(const std::string& name) const {
        if (const BindingSlot* s = slots_.find(name)) return s->const_binding;
        return lexical_names_ && lexical_names_->const_binding.count(name) > 0;
    }
    void mark_const_binding(const std::string& name) {
        if (BindingSlot* s = slots_.find(name)) { s->const_binding = true; return; }
        if (!lexical_names_) { lexical_names_ = std::make_unique<LexicalNames>(); SlotMap::note_owner_impure(this); }
        lexical_names_->const_binding.insert(name);
    }
    void create_global_function_binding(const std::string& name, const Value& value, bool configurable = false);
    void create_uninitialized_binding(const std::string& name, bool is_mutable = true);
    // Same as the two above for a declarative environment, given the key
    // already interned (see BytecodeChunk::EnvBundle::env_param_keys). An
    // object environment has no interned form -- it defines a property, which
    // needs the name itself -- so those fall through to the string versions.
    bool create_binding_interned(const std::string* key, const Value& value, bool mutable_binding, bool deletable = false);
    void create_uninitialized_binding_interned(const std::string* key, bool is_mutable);

    // Interned counterparts of the lookups/writes above, all following the same
    // rule as env_read_step_interned: the declarative branch matches by
    // pointer, the object branch hands *key to the string version unchanged.
    Value get_binding_direct_interned(const std::string* key, Context* ctx = nullptr) const;
    bool set_binding_direct_interned(const std::string* key, const Value& value, Context* ctx = nullptr);
    void initialize_binding_interned(const std::string* key, const Value& value);
    bool try_get_binding_interned(const std::string* key, Value& out, Context* ctx) const;
    bool has_own_binding_interned(const std::string* key) const;
};

// Suspends the current async fiber until `value` settles (mirrors AwaitExpression::evaluate);
// returns true and sets out_result to the rejection reason if it rejected, else the fulfilled value.
bool await_value(Context& ctx, const Value& value, Value& out_result);

/**
 * Context factory for creating specialized contexts
 */
namespace ContextFactory {
    std::unique_ptr<Context> create_global_context(Engine* engine);
    std::unique_ptr<Context> create_function_context(Engine* engine, Context* parent, Function* function);
    std::unique_ptr<Context> create_eval_context(Engine* engine, Context* parent);
    std::unique_ptr<Context> create_module_context(Engine* engine);
}

// RAII guard: on scope exit, transfers a still-owned function context to the
// Engine's survivor pool instead of letting its unique_ptr free it.
//
// A closure created anywhere inside the call (e.g. a default-parameter
// expression, even one that never finishes because it throws) captures this
// context as its Function::closure_context_. That closure is a GC cell whose
// lifetime is decided by reachability, not by this call's C++ stack frame --
// if the call takes an early-return/abrupt-completion path, deleting the
// context out from under a closure that already escaped is a dangling
// reference the next collection cycle will read.
//
// A no-op when the ptr has already been moved elsewhere (the ordinary
// success path transfers ownership into the created Function/Generator
// object itself, which is a proper GC cell -- no separate pinning needed).
//
// Also a no-op (context destructs normally, no pool registration) when
// NOTHING could have captured a reference to it: no closure captured its
// owned_env_ (checked via Environment::is_escaped(), the same signal
// capture_closure_environment()/Function::set_closure_environment() already
// set whenever this context becomes a Function::closure_context_), AND
// nothing marked it exposed_to_escape() (native calls reusing this exact
// context, or this context becoming a Generator's outer_context_ / an
// AsyncFunction's Promise::context_). If a future change ever stores a
// Context* into a longer-lived structure through some OTHER path than these,
// it must also call mark_exposed_to_escape() or this skip becomes unsafe.
// A function call's context is identical from one call to the next except for
// a handful of fields, so a returning call hands its context back to be used
// again rather than destroying it and building a new one over the same bytes.
// Only a context that is provably done can be reused -- see is_pristine() --
// and only one that provably cannot be reached from anywhere else, which is
// the exact condition ContextSurvivorGuard already decides.
// A plain array rather than a vector, because the cap is fixed and release()
// already refuses anything past it. Trivially constructible, so no per-access
// guard, no at-exit registration and no end-minus-begin size computation --
// and this pool is touched twice on every call.
inline constexpr size_t kCallContextPoolCap = 64;
inline constinit thread_local Context* g_call_context_pool[kCallContextPoolCap] = {};
inline constinit thread_local size_t g_call_context_pool_len = 0;

class CallContextPool {
public:
    // Constructed and reset, ready for a call whose parent is `parent`.
    static Context* acquire(Engine* engine, Context* parent) {
        if (g_call_context_pool_len > 0) {
            Context* c = g_call_context_pool[--g_call_context_pool_len];
            c->reset_for_call(engine, parent);
            return c;
        }
        return make_context(engine, parent);
    }
    // The pool being empty is a cold start, so building one stays out of line.
    static Context* make_context(Engine* engine, Context* parent);
    // Takes the context back if it can, destroys or hands it to the engine's
    // survivor pool if it cannot. Inline for the same reason acquire is: this
    // runs on every call, and both branches it cannot take inline -- Engine is
    // only forward-declared here, and destroying a Context needs its
    // destructor -- are the ones a returning call almost never reaches.
    static void release(Context* ctx, Engine* engine) {
        if (!ctx) return;
        // Exactly ContextSurvivorGuard's condition: anything that could still
        // be reached from elsewhere is handed over instead of reused.
        Environment* owned = ctx->get_owned_env();
        if (ctx->exposed_to_escape() || (owned && owned->is_escaped())) {
            hand_to_survivors(ctx, engine);
            return;
        }
        // Owning an environment is what kept a call like this out of the pool.
        // Nothing captured it -- that was the question just answered above --
        // so handing it back here is exactly what the destructor was about to
        // do, and leaves a context the next call can take as-is.
        if (owned) ctx->release_owned_env();
        if (ctx->is_pristine() && g_call_context_pool_len < kCallContextPoolCap) {
            g_call_context_pool[g_call_context_pool_len++] = ctx;
            return;
        }
        destroy(ctx);
    }
    static void hand_to_survivors(Context* ctx, Engine* engine);
    static void destroy(Context* ctx);
    static void drain();   // engine teardown
};

struct ContextSurvivorGuard {
    std::unique_ptr<Context>& ptr;
    Engine* eng;
    ContextSurvivorGuard(std::unique_ptr<Context>& p, Engine* e) : ptr(p), eng(e) {}
    // Defined in Context.cpp: Engine is only forward-declared here.
    ~ContextSurvivorGuard();
};

}

#endif
