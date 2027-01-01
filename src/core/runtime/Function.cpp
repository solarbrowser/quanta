/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/runtime/StackFloor.h"
#include <span>
#include "quanta/core/runtime/Object.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/core/engine/CallStack.h"
#include "quanta/core/vm/BytecodeCompiler.h"
#include "quanta/core/vm/Interpreter.h"
#include "quanta/core/runtime/Async.h"
#include "quanta/core/runtime/Generator.h"
#include "quanta/parser/AST.h"
#include "quanta/parser/ScriptUnit.h"
#include <optional>
#include <sstream>
#include <iostream>
#include <chrono>
#include <unordered_set>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#define UNLIKELY_NATIVE(x) (__builtin_expect(!!(x), 0))
#define LIKELY_NATIVE(x) (__builtin_expect(!!(x), 1))

namespace {
// A key longer than a string's inline capacity, so spelling it at the call site
// built a heap string for every call of an arrow function just to look it up.
const std::string kArrowNewTargetKey = "__arrow_new_target__";
const std::string kBoundTargetKey = "__bound_target__";
}

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <xmmintrin.h>
#include "quanta/core/runtime/Symbol.h"
#endif

namespace Quanta {

namespace {
// std::optional for the scopes a call sets up only sometimes, with its storage zeroed. A disengaged std::optional leaves
// its bytes as the stack held them, and a frame that calls into script stays on the stack for as long as that script
// runs: the stack scan, which is conservative, then reads whatever pointer last lay there as a root for the whole time
// -- in Octane's Splay a node unlinked long ago, which held on to a growing heap of older ones (see GcEntry in
// Collector.cpp).
template <class T>
class ZeroedOptional {
public:
    ZeroedOptional() = default;
    ZeroedOptional(const ZeroedOptional&) = delete;
    ZeroedOptional& operator=(const ZeroedOptional&) = delete;
    ~ZeroedOptional() { if (on_) reinterpret_cast<T*>(buf_)->~T(); }
    template <class... A> void emplace(A&&... a) { new (buf_) T(std::forward<A>(a)...); on_ = true; }
private:
    alignas(T) unsigned char buf_[sizeof(T)] = {};
    bool on_ = false;
};
}


// IsAnonymousFunctionDefinition, for the NamedEvaluation a default parameter
// performs on its initializer.
static bool is_anon_func_def(const ASTNode* node) {
    if (!node) return false;
    auto t = node->get_type();
    return t == ASTNode::Type::FUNCTION_EXPRESSION ||
           t == ASTNode::Type::ARROW_FUNCTION_EXPRESSION ||
           t == ASTNode::Type::ASYNC_FUNCTION_EXPRESSION ||
           t == ASTNode::Type::CLASS_DECLARATION;
}
    class Engine;
    class JITCompiler;
}

namespace Quanta {

// closure_context_ is stored for the Function's whole life and read by the
// tracer (Function::trace_default) and by every arrow's `this`/`super` lookup,
// so the Context has to outlive the call that created the closure. Saying so
// here, at the one place the pointer is taken, is what makes it unconditional:
// the survivor guard reads this off the environment instead, and the
// environment's own signal is deliberately deferred by mark_escaped_now=false
// and simply never arrives for generator/async class methods -- which left a
// live closure pointing at a freed Context.
// `capture_free` is the compiler's answer, and only where it actually asked:
// nothing inside this closure can name anything outside it. Then there is no
// context to keep -- the two places that read one are an arrow's super/this
// (this is never an arrow) and the fallback for an outer environment, which
// the environment below supplies directly.
//
// What such a closure keeps instead is its realm's global Context, which is never freed
// before the realm is and costs nothing to hold: a call finds the realm to run in
// through it, which the caller's own Context cannot say once the two differ.
static Context* capture_closure_context(Context* closure_context, bool capture_free) {
    if (capture_free) {
        Realm* realm = closure_context ? closure_context->realm() : nullptr;
        return realm ? realm->global_ctx : nullptr;
    }
    if (closure_context) closure_context->mark_exposed_to_escape();
    return closure_context;
}

// A closure pins its captured environment chain: pop_block_scope deletes
// unescaped block envs, so the capture must mark the chain first -- unless
// the caller has already proven (closure_needs_outer_environment) that
// nothing inside this specific closure can ever observe it, in which case
// mark_escaped_now=false defers that decision to an explicit, later
// Function::mark_closure_environment_escaped() call (or none at all).
static Environment* capture_closure_environment(Context* closure_context,
                                                bool mark_escaped_now = true,
                                                bool capture_free = false) {
    if (!closure_context) return nullptr;
    Environment* env = closure_context->get_lexical_environment();
    if (!env) return nullptr;
    if (capture_free) {
        // The scopes between here and the outermost one are not part of what
        // this closure can see, so it does not hold them. The outermost one it
        // does keep: a call still has to stand on a chain, and that one is the
        // global environment, which outlives every closure anyway. Which is
        // the whole saving -- what was pinned was the call frame that happened
        // to be running when the literal was evaluated, once per closure.
        while (env->get_outer()) env = env->get_outer();
        env->mark_referenced();
        return env;
    }
    // Either way the pointer is stored in closure_environment_ and read by the
    // tracer, so the chain stops being provably unreachable. mark_escaped is
    // the stronger claim (never free it on scope exit); when the caller has
    // proven this closure cannot observe the environment, only the weaker one
    // is made and the collector still gets to adjudicate.
    env->mark_referenced();
    if (mark_escaped_now) env->mark_escaped();
    return env;
}

// Duplicate parameter names share one binding; only the last occurrence is live-mapped.
// Shared by setup_mapped_arguments() and the pre-pass seeding raw element values.
static bool param_gets_mapped_accessor(const ParamNames& names, size_t mi) {
    const std::string& pname = names[mi];
    if (pname.empty() || pname[0] == '_') return false;
    for (size_t later = mi + 1; later < names.size(); later++) {
        if (names[later] == pname) return false;
    }
    return true;
}

Function::Function(const std::string& name,
                   const std::vector<std::string>& params,
                   std::unique_ptr<ASTNode> body,
                   Context* closure_context,
                   bool create_prototype)
    : Object(ObjectType::Function),
      closure_context_(capture_closure_context(closure_context, /*capture_free=*/false)),
      closure_environment_(capture_closure_environment(closure_context, /*mark_escaped_now=*/false)),
      prototype_(nullptr), is_native_(false), is_constructor_(create_prototype), is_arrow_(false), is_class_constructor_(false), is_strict_(false), is_param_default_(false) {
    auto exe = make_executable_ref();
    exe->name = name;  // fresh executable, guaranteed empty -- no compare needed
    exe->parameters = params;
    exe->adopt_body(std::move(body));

    // Deferred: the object, and the 304-byte descriptor block its own
    // "constructor" entry needs, are built the first time anything asks for
    // them. Most functions are never used as constructors and never have
    // .prototype read, so most never pay for either. See ensure_prototype().
    prototype_pending_ = create_prototype;

    // "name"/"length" are lazy -- see the class-header comment on
    // name_deleted_/length_deleted_. exe->declared_length mirrors this
    // constructor's own former eager-descriptor value exactly.
    exe->declared_length = params.size();
    executable_ = std::move(exe);

    // [[Prototype]] (not the .prototype property above): direct construction sites that bypass
    // ObjectFactory::create_js_function would otherwise leave this null.
    // This function is still being constructed, so no site can have cached a
    // lookup through its chain -- see initialize_prototype. Going through
    // set_prototype here retired every prototype cache entry in the engine
    // once per function created.
    if (Object* func_proto = ObjectFactory::get_function_prototype()) {
        initialize_prototype_of_new(func_proto);
    }
}

Function::Function(const std::string& name,
                   std::vector<std::unique_ptr<Parameter>> params,
                   std::unique_ptr<ASTNode> body,
                   Context* closure_context,
                   bool create_prototype)
    : Object(ObjectType::Function),
      closure_context_(capture_closure_context(closure_context, /*capture_free=*/false)),
      closure_environment_(capture_closure_environment(closure_context, /*mark_escaped_now=*/false)),
      prototype_(nullptr), is_native_(false), is_constructor_(create_prototype), is_arrow_(false), is_class_constructor_(false), is_strict_(false), is_param_default_(false) {
    auto exe = make_executable_ref();
    exe->name = name;  // fresh executable, guaranteed empty -- no compare needed
    for (auto& param : params) {
        if (param) exe->add_parameter_owned(std::move(param));
    }
    exe->adopt_body(std::move(body));

    // Deferred: the object, and the 304-byte descriptor block its own
    // "constructor" entry needs, are built the first time anything asks for
    // them. Most functions are never used as constructors and never have
    // .prototype read, so most never pay for either. See ensure_prototype().
    prototype_pending_ = create_prototype;

    // "name"/"length" are lazy -- see the class-header comment. ES6: length =
    // number of params before first rest or default.
    size_t formal_length = 0;
    for (size_t i = 0; i < exe->param_count(); i++) {
        if (exe->param_is_rest(i) || exe->param_has_default(i)) break;
        formal_length++;
    }
    exe->declared_length = formal_length;
    executable_ = std::move(exe);

    // [[Prototype]] (not the .prototype property above): direct construction sites that bypass
    // ObjectFactory::create_js_function would otherwise leave this null.
    // This function is still being constructed, so no site can have cached a
    // lookup through its chain -- see initialize_prototype. Going through
    // set_prototype here retired every prototype cache entry in the engine
    // once per function created.
    if (Object* func_proto = ObjectFactory::get_function_prototype()) {
        initialize_prototype_of_new(func_proto);
    }
}

void Function::borrow_body_from(const ExecutableRef<ScriptUnit>& unit, ASTNode* body) {
    // Only ever called right after construction, on an executable this
    // function is still the sole owner of -- a decl site that shares its
    // executable with siblings already has its body installed.
    if (!executable_) return;
    const_cast<FunctionExecutable*>(executable_.get())->borrow_body(unit, body);
}

Function::Function(const std::string& name,
                   ExecutableRef<const FunctionExecutable> executable,
                   Context* closure_context,
                   bool create_prototype,
                   bool capture_free,
                   bool context_free)
    : Object(ObjectType::Function), executable_(std::move(executable)),
      closure_context_(capture_closure_context(closure_context, capture_free || context_free)),
      closure_environment_(capture_closure_environment(closure_context, /*mark_escaped_now=*/false,
                                                       capture_free)),
      prototype_(nullptr), is_native_(false), is_constructor_(create_prototype), is_arrow_(false), is_class_constructor_(false), is_strict_(false), is_param_default_(false) {
    // executable_ may already be shared with sibling instances from the same
    // decl site -- populate its name once, or fall back to a per-instance
    // override if a sibling already claimed a different one (see
    // assign_decl_site_name's own doc comment).
    assign_decl_site_name(name);
    // Deferred: the object, and the 304-byte descriptor block its own
    // "constructor" entry needs, are built the first time anything asks for
    // them. Most functions are never used as constructors and never have
    // .prototype read, so most never pay for either. See ensure_prototype().
    prototype_pending_ = create_prototype;

    // Spec length is set explicitly by the caller via set_declared_length()
    // (writes through to executable_->declared_length) -- it depends on
    // which parameter came from the shared executable's cached spec length,
    // not derivable generically here.

    // This function is still being constructed, so no site can have cached a
    // lookup through its chain -- see initialize_prototype. Going through
    // set_prototype here retired every prototype cache entry in the engine
    // once per function created.
    if (Object* func_proto = ObjectFactory::get_function_prototype()) {
        initialize_prototype_of_new(func_proto);
    }
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
size_t Function::jit_arrow_this_offset() { return offsetof(Function, arrow_this_); }
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

void Function::jit_closure_bits(size_t& strict_byte, uint8_t& strict_mask, size_t& empty_byte, uint8_t& empty_mask) {
    // A bit-field has no offset to take: the flag is set on a zeroed copy of the layout, and the byte that changed is it (Context::jit_class_field_init_bit).
    auto find = [](auto set, size_t& byte, uint8_t& mask) {
        alignas(Function) unsigned char a[sizeof(Function)] = {}, b[sizeof(Function)] = {};
        set(reinterpret_cast<Function*>(b));
        byte = 0; mask = 0;
        for (size_t i = 0; i < sizeof(Function); i++) if (a[i] != b[i]) { byte = i; mask = static_cast<uint8_t>(a[i] ^ b[i]); break; }
    };
    find([](Function* f) { f->is_strict_ = true; }, strict_byte, strict_mask);
    find([](Function* f) { f->name_is_empty_ = true; }, empty_byte, empty_mask);
}

// Whether the closure about to be made takes private names from its maker: instantiate_closure's own test (the function on top of the call stack, which
// has some). Once any class has handed out private names, a closure made by code that has none is still a plain one.
void Function::jit_private_brands_path(size_t& data_off, size_t& slots_off, size_t& brands_off) {
    static_assert(sizeof(std::unique_ptr<ClassSlots>) == sizeof(void*), "a unique pointer is the pointer");
    data_off = offsetof(Function, instance_data_);
    slots_off = offsetof(NonNativeInstanceData, class_slots);
    brands_off = offsetof(ClassSlots, private_brands);
}

bool Function::maker_has_private_brands() {
    CallStack& cs = CallStack::instance();
    if (cs.depth() == 0) return false;
    const Function* creator = cs.top().function_ptr;
    return creator && creator->private_brands();
}

// make_plain_closure's state 4: a named function expression, whose scope is one of its own (made fresh for each closure, as instantiate_closure makes
// it) holding its name, over the scope it is made in.
Function* Function::make_self_named_closure(Context& ctx, const ClosureTemplate& tpl, Environment* env, bool ctx_is_borrowed) {
    if (!env || (any_private_brands_ && maker_has_private_brands())) return nullptr;
    if (ctx.is_in_param_eval()) return nullptr;
    FunctionExecutable* exe = tpl.executable.get();
    if (exe->name.empty()) exe->name = tpl.name;
    else if (exe->name != tpl.name) return nullptr;
    if (exe->outer_scope_chain != tpl.outer_scope_chain) exe->outer_scope_chain = tpl.outer_scope_chain;
    exe->needs_self_binding = true;
    exe->declared_length = tpl.declared_length;
    const bool context_free = ctx_is_borrowed && !tpl.needs_own_context();
    Context* cc = capture_closure_context(&ctx, context_free);
    env->mark_referenced();
    if (tpl.needs_outer_env) env->mark_escaped();
    Environment* own = Environment::create(Environment::Type::Declarative, env, 0, 5);
    Function* fn = new (Object::PureTag{}) Function(PlainClosureTag{}, tpl.executable.get(), cc, own, true);
    fn->name_is_empty_ = false;
    own->create_binding(tpl.name, Value(fn), false, false, false);
    if (ctx.is_strict_mode() || tpl.body_is_strict) fn->is_strict_ = true;
    return fn;
}

Function* Function::make_plain_closure(Context& ctx, const ClosureTemplate& tpl, Environment* env,
                                       bool ctx_is_borrowed, const Value* inlined_this) {
    if (tpl.plain_closure_state != 1) {
        if (tpl.plain_closure_state == 2) return nullptr;
        if (tpl.plain_closure_state == 0) {
            // QUANTA_PLAIN_CLOSURE=0: every closure is made by instantiate_closure.
            static const bool enabled = [] { const char* e = std::getenv("QUANTA_PLAIN_CLOSURE"); return !e || e[0] != '0'; }();
            // QUANTA_PLAIN_ARROW=0: arrows are made by instantiate_closure.
            static const bool arrows = [] { const char* e = std::getenv("QUANTA_PLAIN_ARROW"); return !e || e[0] != '0'; }();
            if (!enabled) { tpl.plain_closure_state = 2; return nullptr; }
            // QUANTA_PLAIN_SELF_NAMED=0: a named function expression is made by instantiate_closure.
            static const bool self_named_ok = [] { const char* e = std::getenv("QUANTA_PLAIN_SELF_NAMED"); return !e || e[0] != '0'; }();
            const bool base = tpl.executable && !tpl.is_async && !tpl.is_generator && !tpl.has_direct_eval && !tpl.is_class_element;
            const bool common = base && !tpl.needs_self_binding;
            const bool plain = common && !tpl.is_arrow &&
                               (tpl.form == ClosureTemplate::Form::FunctionExpr ||
                                tpl.form == ClosureTemplate::Form::Declaration);
            // A named function expression (`var f = function g() {}`): the same closure, in a scope of its own that binds its name to it, which
            // instantiate_closure makes the same way (state 4, with no image for the optimizing tier: that one copies a closure that has no such scope).
            const bool self_named = self_named_ok && base && tpl.needs_self_binding && !tpl.is_arrow && !tpl.capture_free && !tpl.name.empty() &&
                                    tpl.form == ClosureTemplate::Form::FunctionExpr;
            // A sync arrow is the same closure with the `this` of the code that makes it: state 3, which has no image for
            // the optimizing tier (that copies one closure's bytes, and an arrow's `this` is its own).
            const bool arrow = arrows && common && tpl.is_arrow && tpl.form == ClosureTemplate::Form::Arrow;
            tpl.plain_closure_state = plain ? 1 : arrow ? 3 : self_named ? 4 : 2;
            if (!plain && !arrow && !self_named) return nullptr;
        }
        if (tpl.plain_closure_state == 3) return make_plain_arrow(ctx, tpl, env, ctx_is_borrowed, inlined_this);
        if (tpl.plain_closure_state == 4) return make_self_named_closure(ctx, tpl, env, ctx_is_borrowed);
    }
    // (What instantiate_closure leaves to the general path: the private names a closure takes from its maker, and the
    // flag a function expression in a parameter default carries.)
    if (!env || (any_private_brands_ && maker_has_private_brands())) return nullptr;
    if (tpl.form == ClosureTemplate::Form::FunctionExpr && ctx.is_in_param_eval()) return nullptr;
    FunctionExecutable* exe = tpl.executable.get();
    // The name: assign_decl_site_name's two cases that keep no per-instance override.
    bool name_empty = tpl.name.empty();
    if (!name_empty) {
        if (exe->name.empty()) exe->name = tpl.name;
        else if (exe->name != tpl.name) return nullptr;
    }
    if (exe->outer_scope_chain != tpl.outer_scope_chain) exe->outer_scope_chain = tpl.outer_scope_chain;
    exe->needs_self_binding = false;
    exe->declared_length = tpl.declared_length;
    const bool context_free = tpl.capture_free || (ctx_is_borrowed && !tpl.needs_own_context());
    Context* cc = capture_closure_context(&ctx, context_free);
    Environment* ce = env;
    if (tpl.capture_free) {
        while (ce->get_outer()) ce = ce->get_outer();
    }
    ce->mark_referenced();
    Function* fn = new (Object::PureTag{}) Function(PlainClosureTag{}, tpl.executable.get(), cc, ce,
                                !tpl.is_method_shorthand);
    fn->name_is_empty_ = name_empty;
    if (tpl.needs_outer_env) ce->mark_escaped();
    // The optimizing tier's image of this closure (ClosureTemplate::jit_image): taken from the first one, before anything else can touch it, where the next
    // ones differ from it only in the scope they capture and the strictness of the code that makes them.
    // (Taken whoever made this one: the context word is the one a closure made from generated code has, the realm's own context, the code's context being one
    // it borrows -- helper_new_closure's case.)
    if (!tpl.jit_image && ctx.realm() && ctx.realm() == g_current_realm && ctx.realm()->global_ctx) {
        static_assert(sizeof(Function) % 8 == 0 && sizeof(Function) / 8 + 1 == kClosureImageWords, "the image is the function's words and its realm");
        auto img = std::make_unique<uint64_t[]>(kClosureImageWords);
        std::memcpy(img.get(), static_cast<const void*>(fn), sizeof(Function));
        size_t sb, eb;
        uint8_t sm, em;
        jit_closure_bits(sb, sm, eb, em);
        reinterpret_cast<unsigned char*>(img.get())[sb] &= static_cast<uint8_t>(~sm);
        img[offsetof(Function, closure_context_) / 8] = reinterpret_cast<uint64_t>(ctx.realm()->global_ctx);
        img[kClosureImageWords - 1] = reinterpret_cast<uint64_t>(ctx.realm());
        tpl.jit_image = std::move(img);
    }
    if (ctx.is_strict_mode() || tpl.body_is_strict) fn->is_strict_ = true;
    return fn;
}

// instantiate_closure's work for a sync arrow, in place, as make_plain_closure does it for a plain function: no prototype of
// its own, the `this` of the code that makes it, and nothing the general path keeps in internal slots (an arrow made in a
// class field initializer, or where new.target has a value, goes there).
Function* Function::make_plain_arrow(Context& ctx, const ClosureTemplate& tpl, Environment* env, bool ctx_is_borrowed,
                                     const Value* inlined_this) {
    if (!env || (any_private_brands_ && maker_has_private_brands())) return nullptr;
    if (ctx.is_in_class_field_init() || (!inlined_this && !ctx.get_new_target().is_undefined())) return nullptr;
    FunctionExecutable* exe = tpl.executable.get();
    bool name_empty = tpl.name.empty();
    if (!name_empty) {
        if (exe->name.empty()) exe->name = tpl.name;
        else if (exe->name != tpl.name) return nullptr;
    }
    if (exe->outer_scope_chain != tpl.outer_scope_chain) exe->outer_scope_chain = tpl.outer_scope_chain;
    exe->needs_self_binding = false;
    exe->declared_length = tpl.declared_length;
    const bool context_free = tpl.capture_free || (ctx_is_borrowed && !tpl.needs_own_context());
    Context* cc = capture_closure_context(&ctx, context_free);
    Environment* ce = env;
    if (tpl.capture_free) {
        while (ce->get_outer()) ce = ce->get_outer();
    }
    ce->mark_referenced();
    Function* fn = new (Object::PureTag{}) Function(PlainClosureTag{}, tpl.executable.get(), cc, ce, false);
    fn->name_is_empty_ = name_empty;
    if (tpl.needs_outer_env) ce->mark_escaped();
    fn->is_arrow_ = true;
    fn->set_arrow_this(inlined_this ? *inlined_this : ctx.get_this_value());
    // The optimizing tier's image of this arrow (ClosureTemplate::jit_arrow_image): as make_plain_closure's, with its `this` and its context left to
    // the code that copies it (the context word is the realm's own, for a maker whose context is borrowed and a template that takes none of its own).
    if (!tpl.jit_arrow_image && ctx.realm() && ctx.realm() == g_current_realm && ctx.realm()->global_ctx) {
        static_assert(sizeof(Function) % 8 == 0 && sizeof(Function) / 8 + 1 == kClosureImageWords, "the image is the function's words and its realm");
        auto img = std::make_unique<uint64_t[]>(kClosureImageWords);
        std::memcpy(img.get(), static_cast<const void*>(fn), sizeof(Function));
        size_t sb, eb;
        uint8_t sm, em;
        jit_closure_bits(sb, sm, eb, em);
        reinterpret_cast<unsigned char*>(img.get())[sb] &= static_cast<uint8_t>(~sm);
        img[offsetof(Function, closure_context_) / 8] = reinterpret_cast<uint64_t>(ctx.realm()->global_ctx);
        const Value undef;
        std::memcpy(reinterpret_cast<unsigned char*>(img.get()) + offsetof(Function, arrow_this_), &undef, sizeof(Value));
        img[kClosureImageWords - 1] = reinterpret_cast<uint64_t>(ctx.realm());
        tpl.jit_arrow_image = std::move(img);
    }
    if (ctx.is_strict_mode() || tpl.body_is_strict) fn->is_strict_ = true;
    return fn;
}

Function::Function(PlainClosureTag, const FunctionExecutable* executable, Context* closure_context,
                   Environment* closure_environment, bool create_prototype)
    : Object(ObjectType::Function), closure_context_(closure_context),
      closure_environment_(closure_environment), prototype_(nullptr), is_native_(false),
      is_constructor_(create_prototype), is_arrow_(false), is_class_constructor_(false), is_strict_(false),
      is_param_default_(false) {
    executable->pin_for_closures();
    executable_.adopt_uncounted(executable);
    executable_uncounted_ = true;
    prototype_pending_ = create_prototype;
    if (Object* func_proto = ObjectFactory::get_function_prototype()) initialize_prototype_of_new(func_proto);
}

Function::Function(const std::string& name,
                   std::function<Value(Context&, std::span<const Value>, Value)> native_fn,
                   bool create_prototype)
    : Object(ObjectType::Function), closure_context_(current_realm().global_ctx), closure_environment_(nullptr),
      prototype_(nullptr), is_native_(true), is_constructor_(create_prototype), is_arrow_(false),
      is_class_constructor_(false), is_strict_(false), is_param_default_(false),
      instance_data_(new NativeFunctionData{.fn = std::move(native_fn), .declared_length = 0, .name = name})
 {
    if (create_prototype) {
        auto proto = ObjectFactory::create_object();
        prototype_ = proto.release();
        PropertyDescriptor prototype_desc(Value(prototype_), PropertyAttributes::None);
        this->set_property_descriptor("prototype", prototype_desc);
    }

    // "name"/"length" are lazy -- see the class-header comment.
    // native_data()->declared_length defaults to 0 (already set above).
}

Function::Function(const std::string& name,
                   std::function<Value(Context&, std::span<const Value>, Value)> native_fn,
                   uint32_t arity,
                   bool create_prototype)
    : Object(ObjectType::Function), closure_context_(current_realm().global_ctx), closure_environment_(nullptr),
      prototype_(nullptr), is_native_(true), is_constructor_(create_prototype), is_arrow_(false),
      is_class_constructor_(false), is_strict_(false), is_param_default_(false),
      instance_data_(new NativeFunctionData{.fn = std::move(native_fn), .declared_length = arity, .name = name})
 {
    if (create_prototype) {
        auto proto = ObjectFactory::create_object();
        prototype_ = proto.release();
        PropertyDescriptor prototype_desc(Value(prototype_), PropertyAttributes::None);
        this->set_property_descriptor("prototype", prototype_desc);
    }

    // "name"/"length" are lazy -- see the class-header comment.
}

Function::Function(const std::string& name,
                   std::function<Value(Context&, std::span<const Value>, Value,
                                        bool, Value)> construct_fn,
                   uint32_t arity,
                   bool create_prototype)
    : Object(ObjectType::Function), closure_context_(current_realm().global_ctx), closure_environment_(nullptr),
      prototype_(nullptr), is_native_(true), is_constructor_(create_prototype), is_arrow_(false),
      is_class_constructor_(false), is_strict_(false), is_param_default_(false),
      has_construct_native_(true),
      instance_data_(new NativeFunctionData{
          .construct_fn = std::move(construct_fn), .declared_length = arity, .name = name})
 {
    if (create_prototype) {
        auto proto = ObjectFactory::create_object();
        prototype_ = proto.release();
        PropertyDescriptor prototype_desc(Value(prototype_), PropertyAttributes::None);
        this->set_property_descriptor("prototype", prototype_desc);
    }

    // "name"/"length" are lazy -- see the class-header comment.
}

void Function::note_owns_data() const { Heap::note_impure(this); }

Function::~Function() {
    if (executable_uncounted_) executable_.forget_uncounted();
    if (!instance_data_) return;
    if (is_native_) delete static_cast<NativeFunctionData*>(instance_data_);
    else delete static_cast<NonNativeInstanceData*>(instance_data_);
}

void Function::setup_mapped_arguments(Context& fn_ctx, std::span<const Value> args, Object* arguments_obj, Environment* call_env) {
    const FunctionExecutable* exe = executable_.get();
    static const ParamNames kNone;
    const ParamNames& param_names = exe ? exe->parameters : kNone;
    // ES5 10.6 / ES6 9.4.4: mapped arguments only for simple, non-strict parameter lists.
    bool is_simple_params = true;
    for (size_t i = 0; exe && i < exe->param_count(); i++) {
        if (exe->param_has_default(i) || exe->param_is_rest(i) || exe->param_has_pattern(i)) {
            is_simple_params = false; break;
        }
    }
    if (fn_ctx.is_strict_mode() || param_names.empty() || !is_simple_params) return;

    // The arguments object is still being built (see build_arguments_object).
    Object::DescriptorEpochHold no_epoch_bump;
    size_t map_count = std::min(args.size(), param_names.size());
    // fn_ctx itself does NOT outlive the accessors once the arguments object
    // escapes this call (e.g. `args = arguments;` then read later): fn_ctx is
    // popped from the exec-context stack when this call returns and becomes
    // GC-invisible, but a raw Context* capture doesn't know that. Capture the
    // Environment instead -- the same object Context::get/set_binding just
    // delegate to -- and pin it via the standard closure_environment_
    // mechanism (Function::trace already visits it), exactly like a real JS
    // closure capturing its defining scope.
    // (A stackless frame's environment is its own, not the context's.)
    if (call_env) call_env->mark_escaped();
    Environment* env_ptr = call_env ? call_env : capture_closure_environment(&fn_ctx);
    for (size_t mi = 0; mi < map_count; mi++) {
        if (!param_gets_mapped_accessor(param_names, mi)) continue;
        auto name = std::make_shared<std::string>(param_names[mi]);
        auto getter_fn = ObjectFactory::create_native_function("get",
            [env_ptr, name](Context& ctx, std::span<const Value>, Value) -> Value {
                (void)ctx;
                return env_ptr ? env_ptr->get_binding(*name) : Value();
            });
        getter_fn->set_closure_environment(env_ptr);
        // Mark getter so get_property_descriptor can synthesize a DATA descriptor.
        // A C++-only private-field write, not a JS-visible property: a plain
        // property here would let any script forge trust onto its own
        // accessor (or, via Function.prototype, onto every function at once).
        getter_fn->is_mapped_arguments_accessor_ = true;
        auto setter_fn = ObjectFactory::create_native_function("set",
            [env_ptr, name](Context& ctx, std::span<const Value> a, Value this_value) -> Value {
                (void)ctx;
                if (!a.empty() && env_ptr) env_ptr->set_binding(*name, a[0]);
                return Value();
            });
        setter_fn->set_closure_environment(env_ptr);
        PropertyDescriptor map_desc;
        map_desc.set_getter(getter_fn.get());
        map_desc.set_setter(setter_fn.get());
        map_desc.set_enumerable(true);
        map_desc.set_configurable(true);
        getter_fn.release(); setter_fn.release();
        arguments_obj->set_property_descriptor(std::to_string(mi), map_desc);
    }
}

Value Function::make_arguments_object(Context& fn_ctx, Environment* call_env, std::span<const Value> args) {
    auto arguments_obj = build_arguments_object(fn_ctx, args);
    setup_mapped_arguments(fn_ctx, args, arguments_obj.get(), call_env);
    return Value(arguments_obj.release());
}

void Function::create_arguments_object(Context& fn_ctx, std::span<const Value> args) {
    auto arguments_obj = build_arguments_object(fn_ctx, args);
    setup_mapped_arguments(fn_ctx, args, arguments_obj.get());
    fn_ctx.create_binding("arguments", Value(arguments_obj.release()), true, false);
}

std::unique_ptr<Object> Function::build_arguments_object(Context& fn_ctx, std::span<const Value> args, bool plain_elements) {
    // ES6 9.4.4.6/9.4.4.7: arguments[Symbol.iterator] must be %ArrayPrototype%.values.
    // Found before anything is defined: the first lookup can run script.
    Value arr_iter_fn;
    if (Object* cached = fn_ctx.arguments_iterator()) {
        arr_iter_fn = cached->is_function() ? Value(static_cast<Function*>(cached)) : Value(cached);
    } else {
        Object* global = fn_ctx.get_global_object();
        if (global) {
            Value arr_val = global->get_property("Array");
            if (arr_val.is_function()) {
                Value arr_proto = arr_val.as_function()->get_property("prototype");
                if (arr_proto.is_object()) {
                    arr_iter_fn = arr_proto.as_object()->get_property(Symbol::ITERATOR);
                }
            }
        }
        if (arr_iter_fn.is_function()) fn_ctx.set_arguments_iterator(arr_iter_fn.as_function());
    }
    Object::DescriptorEpochHold no_epoch_bump;
    const FunctionExecutable* exe = executable_.get();
    static const ParamNames kNoNames;
    const ParamNames& param_names = exe ? exe->parameters : kNoNames;
    // Room for every argument in the cell up front: they are all about to be written.
    auto arguments_obj = ObjectFactory::create_array_with_room(static_cast<uint32_t>(args.size()));
    if (!args.empty()) arguments_obj->set_length(static_cast<uint32_t>(args.size()));
    // Elements for non-mapped indices; mapped ones get accessor descriptors below.
    // Only skip elements for simple param lists (no defaults/rest/destructuring).
    bool has_non_simple_params = false;
    if (exe) {
        for (size_t i = 0; i < exe->param_count(); i++) {
            if (exe->param_has_default(i) || exe->param_is_rest(i) || exe->param_has_pattern(i)) {
                has_non_simple_params = true; break;
            }
        }
    }
    bool pre_simple = !fn_ctx.is_strict_mode() && !param_names.empty() && !has_non_simple_params;
    size_t map_count_pre = pre_simple ? std::min(args.size(), param_names.size()) : 0;
    const bool all_plain = plain_elements || map_count_pre == 0;
    if (all_plain && args.size() <= 0xFFFFFFFFu) {
        arguments_obj->fill_fresh_elements(args.data(), static_cast<uint32_t>(args.size()));
    } else {
        for (size_t i = 0; i < args.size(); i++) {
            if (!plain_elements && i < map_count_pre && param_gets_mapped_accessor(param_names, i)) continue; // will be set via accessor
            arguments_obj->set_element(i, args[i]);
        }
    }
    if (all_plain && !arguments_obj->has_own_descriptors_or_order()) {
        // Nothing was ever recorded under "length" on a fresh array (its length lives in the header): there is nothing to remove.
        arguments_obj->set_type(Object::ObjectType::Arguments);
    } else {
        // Stop being an Array first: an array's length is virtual and reads as
        // non-configurable, so installing the configurable one Arguments needs
        // would be rejected as an attempt to relax it.
        arguments_obj->set_type(Object::ObjectType::Arguments);
        arguments_obj->remove_own_property("length");
    }
    // ES5: Arguments object [[Class]] is "Arguments"
    arguments_obj->set_type(Object::ObjectType::Arguments);
    // Arguments should inherit from Object.prototype, not Array.prototype
    Object* obj_proto = ObjectFactory::get_object_prototype();
    if (obj_proto) {
        arguments_obj->initialize_prototype(obj_proto);
    }

    const bool poisoned = fn_ctx.is_strict_mode() || has_non_simple_params;
    Object* shared = fn_ctx.arguments_template(poisoned);
    if (LIKELY_NATIVE(shared != nullptr)) {
        arguments_obj->copy_fresh_properties(*shared);
        arguments_obj->set_fresh_value(0, Value(static_cast<double>(args.size())));
        if (!poisoned) arguments_obj->set_fresh_value(2, Value(this));
        return arguments_obj;
    }
    auto define_all = [&](Object* target) {
    {
        PropertyDescriptor len_desc(Value(static_cast<double>(args.size())),
            static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));
        target->define_fresh_property("length", len_desc);
    }
    {
        PropertyDescriptor iter_desc(arr_iter_fn,
            static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));
        iter_desc.set_enumerable(false);
        target->define_fresh_property(Symbol::ITERATOR, iter_desc);
    }

    // 10.4.4.7 CreateUnmappedArgumentsObject: 'callee' is the poison-pill
    // %ThrowTypeError% accessor whenever the arguments object is UNMAPPED --
    // strict mode code, OR (regardless of strictness) a non-simple parameter
    // list, since CreateMappedArgumentsObject is spec'd to never run for one.
    if (fn_ctx.is_strict_mode() || has_non_simple_params) {
        // %ThrowTypeError% is defined ONCE PER REALM: fn_ctx's own realm has one,
        // bound at registration time (FunctionBuiltin.cpp).
        Realm* realm = fn_ctx.realm();
        Function* realm_thrower = realm ? static_cast<Function*>(realm->throw_type_error) : nullptr;
        if (!realm_thrower) {
            auto thrower = ObjectFactory::create_native_function("ThrowTypeError",
                [](Context& ctx, std::span<const Value> args, Value this_value) -> Value {
                    (void)args;
                    ctx.throw_type_error("'callee' may not be accessed on strict mode arguments");
                    return Value();
                });
            // %ThrowTypeError% must be non-extensible with non-configurable, non-writable properties
            PropertyDescriptor len_desc(Value(0.0), PropertyAttributes::None);
            len_desc.set_configurable(false); len_desc.set_writable(false); len_desc.set_enumerable(false);
            thrower->set_property_descriptor("length", len_desc);
            PropertyDescriptor name_desc(Value(std::string("")), PropertyAttributes::None);
            name_desc.set_configurable(false); name_desc.set_writable(false); name_desc.set_enumerable(false);
            thrower->set_property_descriptor("name", name_desc);
            thrower->prevent_extensions();
            realm_thrower = thrower.release();
            if (realm) realm->throw_type_error = realm_thrower;
        }

        PropertyDescriptor callee_desc;
        callee_desc.set_getter(realm_thrower);
        callee_desc.set_setter(realm_thrower);
        callee_desc.set_configurable(false);
        callee_desc.set_enumerable(false);
        target->define_fresh_property("callee", callee_desc);
        // 'caller' is NOT added as own property in strict mode (ES2017 spec)
    } else {
        // ES5 10.6 step 13.a: callee is {writable:true, enumerable:false, configurable:true}
        PropertyDescriptor callee_desc(Value(this), PropertyAttributes::BuiltinFunction);
        target->define_fresh_property("callee", callee_desc);
    }
    };
    define_all(arguments_obj.get());
    if (arr_iter_fn.is_function()) {
        auto made = ObjectFactory::create_object();
        define_all(made.get());
        if (!poisoned) made->set_fresh_value(2, Value());      // (the template holds no function alive)
        fn_ctx.set_arguments_template(poisoned, made.release());
    }
    return arguments_obj;
}

bool Function::has_closure_props() const {
    return has_closure_props_hint_;
}

Function* Function::construct_body() {
    Function* f = this;
    for (int depth = 0; depth < 8; depth++) {
        if (f->is_native_ || !f->is_class_constructor_ || !f->is_derived_ctor() || !f->is_default_ctor() || f->field_initializers() || !f->pm_brand_slot().empty() ||
            !f->has_empty_default_body() || !f->class_slots().super_ctor) break;
        f = f->class_slots().super_ctor;
    }
    return f;
}

bool Function::derived_frame_ok() const {
    if (is_native_ || !executable_ || !executable_->fast_gate || get_function_kind() != FunctionKind::Plain) return false;
    if (!is_class_constructor_ || !is_derived_ctor() || is_default_ctor() || field_initializers() || !pm_brand_slot().empty()) return false;
    const BytecodeChunk& chunk = *executable_->bytecode_chunk;
    if (chunk.has_nested_closures || chunk.needs_own_context) return false;
    Function* parent = class_slots().super_ctor;
    return parent && parent->construct_body()->super_frame_parent();
}

bool Function::param_is_rest(size_t i) const {
    return executable_ && i < executable_->param_count() && executable_->param_is_rest(i);
}

const std::vector<std::unique_ptr<Parameter>>& Function::get_parameter_objects() const {
    static const std::vector<std::unique_ptr<Parameter>> empty;
    return executable_ ? executable_->parameter_objects() : empty;
}

size_t Function::get_arity() const { return get_parameters().size(); }

const Parameter* Function::parameter_node(size_t i) const { return executable_ ? executable_->parameter_node(i) : nullptr; }

const ParamNames& Function::get_parameters() const {
    static const ParamNames empty;
    return executable_ ? executable_->parameters : empty;
}

// A destructuring parameter names its own bindings, which have to exist in the
// function's scope before the pattern runs: evaluate_with_value assigns, and an
// assignment with nothing to assign to walks out to whatever else carries that
// name. Same order the catch clause uses for its parameter.
static void declare_pattern_parameter_names(Context& function_context, ASTNode* pattern) {
    auto* destr = dynamic_cast<DestructuringAssignment*>(pattern);
    if (!destr) return;
    std::vector<std::string> bound;
    destr->collect_bound_names(bound);
    for (const auto& n : bound) {
        if (!n.empty()) function_context.create_lexical_binding(n, Value(), true);
    }
}

// The Context a native of another realm was handed by its caller. The native runs in its
// own realm but on this one, which belongs to the caller's, so a script function it calls
// back must not run on it either (see call_native_in_realm).
static constinit thread_local const Context* g_borrowed_ctx = nullptr;

bool Function::is_borrowed_ctx(const Context* ctx) { return ctx == g_borrowed_ctx; }

Value Function::call(Context& ctx, const std::vector<Value>& args, Value this_value) {
    switch (get_function_kind()) {
        case FunctionKind::Async: return static_cast<AsyncFunction*>(this)->call(ctx, args, this_value);
        case FunctionKind::Generator: return static_cast<GeneratorFunction*>(this)->call(ctx, args, this_value);
        case FunctionKind::AsyncGenerator: return static_cast<AsyncGeneratorFunction*>(this)->call(ctx, args, this_value);
        default:
            if (is_native_) return call_native_rooted(ctx, args, this_value);
            return call_default_impl(ctx, args, this_value, &args);
    }
}

Value Function::call_default(Context& ctx, const std::vector<Value>& args, Value this_value) {
    if (is_native_) return call_native_rooted(ctx, args, this_value);
    return call_default_impl(ctx, args, this_value, &args);
}

// Out of line, so that the check in call_fast_gate costs a function that is not a leaf
// one byte test and no extra saved registers: this call is what gave the prologue more to
// save, about ten instructions on every call of the benchmarks that have no leaf calls.
[[gnu::noinline]] static bool answer_leaf_call(const FunctionExecutable& exe, const Value& this_value, Value& out) {
    return VM::try_leaf_call(*exe.bytecode_chunk, this_value, out);
}

// Straight from a call handler for a callee whose gate is open: fast_callable()
// has said it is a plain compiled function with the register-mode gate, and what
// is left of the general entry's prologue is done here -- consuming a pending
// construct flag, the depth and stack limits, the call-stack frame -- before the
// shared body. An arrow whose enclosing derived constructor has not called
// super yet is the one case the gate's own condition leaves to the general
// entry, and nothing has been touched when it is sent there.
Value Function::call_fast_gate(Context& ctx, std::span<const Value> args, Value this_value) {
    if (UNLIKELY_NATIVE(is_arrow_ && closure_context_ && closure_context_->this_needs_super())) {
        return call_default_impl(ctx, args, this_value, nullptr);
    }
    // A call that is not a construction has no new.target of its own (an arrow's captured one is set further on): not the caller's.
    std::optional<CallStateScope> no_new_target;
    const bool constructing = ctx.consume_pending_construct_call();
    if (!constructing && !is_native_ && !ctx.call_state().new_target.is_undefined()) {
        no_new_target.emplace(ctx);
        ctx.set_new_target(Value());
    }
    // A body that only returns a constant, `this` or one of its data properties needs
    // neither a frame nor a call-stack entry: nothing in it can throw, call or be
    // observed (see VM::try_leaf_call for exactly what it takes). Not for an arrow,
    // whose `this` is the enclosing one and not the receiver passed here.
    if (UNLIKELY_NATIVE(executable_->fast_leaf) && !is_arrow_) {
        Value result;
        if (answer_leaf_call(*executable_, this_value, result)) return result;
    }
    CallStack& stack = CallStack::instance();
    if (stack.depth() >= CallStack::MAX_STACK_DEPTH || thread_stack_low()) {
        ctx.throw_range_error("Maximum call stack size exceeded");
        return Value();
    }
    if (const char* floor = current_stack_floor()) {
        const char probe = 0;
        if (&probe < floor) {
            ctx.throw_range_error("Maximum call stack size exceeded");
            return Value();
        }
    }
    // The one way in, the interpreter's own; what it does not take is the general path's.
    Value result;
    if (VM::gate_call_stackless(ctx, this, this_value, args.data(), static_cast<uint32_t>(args.size()), constructing, result)) return result;
    if (constructing) ctx.set_pending_construct_call(true);
    return call_default_impl(ctx, args, this_value, nullptr);
}

Value Function::call_default_impl(Context& ctx, std::span<const Value> args, Value this_value,
                                  const std::vector<Value>* args_vec, bool own_context) {
    if (Realm* foreign = foreign_realm(); UNLIKELY_NATIVE(foreign)) {
        return call_default_impl_in_realm(foreign, ctx, args, this_value, args_vec);
    }
    own_context = own_context || &ctx == g_borrowed_ctx;
    // A vector's storage is malloc'd and invisible to the stack scan, so it
    // has to be rooted for the whole call. Register-resident arguments are
    // already covered by the caller's own frame and need nothing.
    ZeroedOptional<ValueVectorRoot> args_root;
    if (args_vec) args_root.emplace(args_vec);
    // Consumed immediately so a nested call triggered from inside this invocation
    // (e.g. a native function calling another function) doesn't inherit it.
    bool is_construct_invocation = ctx.consume_pending_construct_call();
    ZeroedOptional<CallStateScope> no_new_target;      // (as in call_fast_gate)
    if (!is_construct_invocation && !own_context && !is_native_ && !ctx.call_state().new_target.is_undefined()) {
        no_new_target.emplace(ctx);
        ctx.set_new_target(Value());
    }
    CallStack& stack = CallStack::instance();
    // Runaway recursion has to become a catchable error before it becomes a
    // segfault: past this depth the C++ stack under the interpreter is nearly
    // spent, and nothing below here would get the chance to report it.
    if (stack.depth() >= CallStack::MAX_STACK_DEPTH || thread_stack_low()) {
        ctx.throw_range_error("Maximum call stack size exceeded");
        return Value();
    }
    // A frame count is only a stand-in for how much stack is left, and it is
    // calibrated for the thread's. A generator or async function runs on a
    // fiber whose stack is a fraction of that, so the count runs out long
    // after the stack does and the process dies instead of reporting
    // anything. Where the stack's own end is known, ask it.
    if (const char* floor = current_stack_floor()) {
        const char probe = 0;
        if (&probe < floor) {
            ctx.throw_range_error("Maximum call stack size exceeded");
            return Value();
        }
    }
    // Resolve the fast-path gating states as early as possible (before any
    // Context exists) so a Function called for the first time -- e.g. a
    // closure recreated fresh on every call of its enclosing function, then
    // invoked exactly once -- can still qualify below, instead of being
    // permanently confined to the slow path that only ever resolves these on
    // a "next" call that never comes. Only possible once bytecode_chunk_ is
    // already attached (true for shared/pre-attached chunks); the slow-path
    // resolutions further down remain as the fallback for a chunk that
    // compiles for the first time later in this same call.
    //
    // A set fast_gate already means both resolved, so a warm call skips the
    // block outright instead of re-asking two questions it settled on its
    // first trip through. self_name_state used to be a third one here, but
    // it no longer has anything to do with this gate (see its own doc
    // comment) -- resolving it eagerly bought nothing but a chunk->names
    // scan for a function that may never reach call_tree_walker, the only
    // place left that reads it.
    if (executable_ && !executable_->fast_gate && executable_->bytecode_chunk) {
        if (executable_->strict_directive_state < 0) {
            // A concise arrow body is an expression, which cannot carry a
            // directive prologue -- resolved, not skipped, or the gate below
            // never opens for one. Read off the executable rather than the
            // tree: body_has_use_strict was taken when the body was attached.
            executable_->strict_directive_state =
                (!is_strict_ && executable_->body_has_use_strict) ? 1 : 0;
            executable_->recompute_fast_gate();
        }
        if (executable_->closure_props_state < 0) {
            executable_->closure_props_state = has_closure_props() ? 1 : 0;
            executable_->recompute_fast_gate();
        }
    }

    // A plain compiled body is entered the way the interpreter enters it. What that does not take -- another realm, a context not its own, a body not yet
    // judged -- goes on below.
    if (executable_ && (executable_->fast_gate || executable_->fast_env_gate) && !own_context && (!is_class_constructor_ || (is_construct_invocation && !is_derived_ctor()))) {
        Value result;
        if (VM::gate_call_stackless(ctx, this, this_value, args.data(), static_cast<uint32_t>(args.size()), is_construct_invocation, result)) return result;
    }
    if (is_class_constructor_ && is_construct_invocation && !own_context && derived_frame_ok()) {
        Value result;
        if (VM::construct_derived_stackless(ctx, this, this_value, args.data(), static_cast<uint32_t>(args.size()), result)) return result;
    }
    CallStackFrameGuard frame_guard(stack, &ctx.get_current_filename(), this);

    // Class constructors must be called with new
    // Only a class declaration's constructor carries this, and that is always
    // compiled function code, so the native entry has no reason to ask.
    if (is_class_constructor_ && !ctx.is_in_constructor_call()) {
        // 10.2.1 [[Call]] throws using the CLASS'S OWN realm (calleeContext.Realm
        // = F.[[Realm]]), not the caller's -- closure_context_ is the class's own
        // defining context, always available for compiled class code, so this is
        // free (same cost as throwing on ctx) and correct whether or not the
        // caller is cross-realm.
        ctx.throw_type_error_as(closure_context_ ? *closure_context_ : ctx,
            "Class constructor " + get_name() + " cannot be invoked without 'new'");
        return Value();
    }

    
    return call_tree_walker(ctx, args, this_value);
}

// Out of line for the same reason as call_tree_walker below.
namespace {

// Only an eval native takes these, and each one builds a std::string and can
// throw. Left inline they hand every builtin call the stack layout and the
// unwind edges that work needs, for a branch it does not take.
[[gnu::noinline, gnu::cold]] bool save_eval_caller_this(Context& ctx, const Value& caller_this) {
    if (ctx.has_binding("__eval_caller_this__")) return false;
    ctx.create_binding("__eval_caller_this__", caller_this, true);
    return true;
}

// Whether a pure native (Function::pure_native_) may take its short path for this call:
// every argument a number, string, boolean, undefined or null, so that nothing in
// the call can run script (ToPrimitive) or throw (a Symbol or BigInt where a number
// is wanted), and a receiver the native can read without either.
inline bool pure_native_call_ok(std::span<const Value> args, const Value& this_value, bool needs_string_receiver) {
    for (const Value& a : args) {
        if (a.is_object() || a.is_function() || a.is_symbol() || a.is_bigint()) return false;
    }
    return !needs_string_receiver || this_value.is_string();
}

[[gnu::noinline, gnu::cold]] Value throw_call_stack_exceeded(Context& ctx) {
    ctx.throw_range_error("Maximum call stack size exceeded");
    return Value();
}

[[gnu::noinline, gnu::cold]] Value throw_class_ctor_without_new(Context& ctx, const std::string& name) {
    ctx.throw_exception(Value("TypeError: Class constructor " + name +
                              " cannot be invoked without 'new'"));
    return Value();
}

[[gnu::noinline, gnu::cold]] void drop_eval_caller_this(Context& ctx) {
    try { ctx.delete_binding("__eval_caller_this__"); } catch (...) {}
}

}

// Entered directly rather than through call_default_impl. That function is
// built for a JS body -- a closure environment, the bytecode gates, the
// argument binding -- and a native reaches none of it, yet paid its prologue
// and its frame to walk past all of it. What a native does need from there is
// short enough to stand here: the two recursion guards, a stack frame, and the
// pending-construct flag, in the order that function had them.
// A vector's storage is malloc'd and invisible to the stack scan, so it has to
// be rooted for the whole call. Only a caller that arrived with one needs this,
// which a register-mode call never does -- its arguments are covered by its own
// frame -- so the root lives out here rather than as a branch inside every call.
Value Function::call_native_rooted(Context& ctx, const std::vector<Value>& args_vec,
                                   Value this_value) {
    ValueVectorRoot args_root(&args_vec);
    return call_native(ctx, args_vec, this_value);
}

inline Realm* Function::foreign_realm() const {
    Realm* running = g_current_realm;
    if (is_native_) {
        // A native's closure context is its realm's global Context.
        Context* home = closure_context_;
        return home && (!running || home != running->global_ctx) ? home->realm() : nullptr;
    }
    // Code belongs to the realm that parsed it, which the executable it shares with
    // its siblings records; reading it costs no more than the executable already does.
    Realm* own = executable_ ? executable_->owner_realm() : nullptr;
    return own != running ? own : nullptr;
}

bool Function::runs_in_foreign_realm() const { return foreign_realm() != nullptr; }

Value Function::call_default_impl_in_realm(Realm* realm, Context& ctx, std::span<const Value> args,
                                           Value this_value, const std::vector<Value>* args_vec) {
    RealmScope scope(realm);
    return call_default_impl(ctx, args, this_value, args_vec, /*own_context=*/true);
}

Value Function::call_native_in_realm(Realm* realm, Context& ctx, std::span<const Value> args,
                                     Value this_value) {
    struct Borrow {
        const Context* previous;
        explicit Borrow(const Context* c) : previous(g_borrowed_ctx) { g_borrowed_ctx = c; }
        ~Borrow() { g_borrowed_ctx = previous; }
    } borrow(&ctx);
    RealmScope scope(realm);
    return call_native(ctx, args, this_value);
}

bool Function::call_pure_native(Context& ctx, std::span<const Value> args, const Value& this_value, Value& out) {
    if (!pure_native_ || has_construct_native_ ||
        !pure_native_call_ok(args, this_value, pure_native_string_receiver_)) {
        return false;
    }
    Context* prev_context = Object::current_context_;
    Object::current_context_ = &ctx;
    out = native_data()->fn(ctx, args, this_value);
    Object::current_context_ = prev_context;
    return true;
}

[[gnu::noinline]] Value Function::call_native(Context& ctx, std::span<const Value> args,
                                              Value this_value) {
    // A native runs in the realm it was made in; its closure context is that realm's
    // global Context (see the native constructors).
    if (Realm* foreign = foreign_realm(); UNLIKELY_NATIVE(foreign)) {
        return call_native_in_realm(foreign, ctx, args, this_value);
    }
    // Consumed immediately so a nested call triggered from inside this
    // invocation doesn't inherit it.
    const bool is_construct_invocation = ctx.consume_pending_construct_call();
    if (pure_native_ && !is_construct_invocation) {
        Value result;
        if (call_pure_native(ctx, args, this_value, result)) return result;
    }
    CallStack& stack = CallStack::instance();
    if (stack.depth() >= CallStack::MAX_STACK_DEPTH || thread_stack_low()) return throw_call_stack_exceeded(ctx);
    // A frame count is only a stand-in for how much stack is left, and it is
    // calibrated for the thread's. Where the stack's own end is known, ask it.
    if (const char* floor = current_stack_floor()) {
        const char probe = 0;
        if (&probe < floor) return throw_call_stack_exceeded(ctx);
    }
    CheckedDepthFrameGuard frame_guard(stack, &ctx.get_current_filename(), this);

    // A native is handed its receiver, so the context's `this` is left alone:
    // it still holds the caller's, which is what a direct eval inside a native
    // has to inherit.
    bool saved_caller_this = false;
    if (UNLIKELY_NATIVE(is_eval_native_ && !ctx.get_this_value().is_undefined())) {
        saved_caller_this = save_eval_caller_this(ctx, ctx.get_this_value());
    }

    // ctx is reused as-is (no fresh Context for natives) -- if native_data()->fn
    // stashes current_context_ somewhere long-lived (Promise's own ctor,
    // setTimeout), it's THIS context that would leak. ContextSurvivorGuard
    // consults this instead of registering unconditionally.
    if (native_captures_ctx_) ctx.mark_exposed_to_escape();
    Context* prev_context = Object::current_context_;
    Object::current_context_ = &ctx;
    // A native takes a view of the arguments wherever they already are.
    //
    // A plain call has to see new.target as undefined, and the context is
    // shared with the caller, so a native invoked from inside a constructor
    // body would otherwise inherit that constructor's. Only a construct
    // invocation ever puts anything there, so an ordinary call finds it
    // already undefined and has nothing to clear -- and nothing that has to
    // survive the call in order to be put back.
    Value result;
    if (LIKELY_NATIVE(!has_construct_native_)) {
        if (UNLIKELY_NATIVE(!is_construct_invocation && !ctx.get_new_target().is_undefined())) {
            const Value caller_new_target = ctx.get_new_target();
            ctx.set_new_target(Value());
            result = native_data()->fn(ctx, args, this_value);
            ctx.set_new_target(caller_new_target);
        } else {
            result = native_data()->fn(ctx, args, this_value);
        }
    } else {
        // Construct-aware native: hand is_construct/new_target in explicitly
        // instead of leaving the native to read ctx.is_in_constructor_call()/
        // ctx.get_new_target() itself. ctx's own ambient fields are still
        // scrubbed/restored around the call exactly as the plain-native path
        // above -- something this native transitively calls (an un-migrated
        // native, a getter, Function::construct() for a bound function) may
        // still legitimately read them ambiently and must see the same
        // plain-call-vs-construct truth it always has.
        const Value new_target_for_native = is_construct_invocation ? ctx.get_new_target() : Value();
        if (UNLIKELY_NATIVE(!is_construct_invocation && !ctx.get_new_target().is_undefined())) {
            const Value caller_new_target = ctx.get_new_target();
            ctx.set_new_target(Value());
            result = native_data()->construct_fn(ctx, args, this_value, is_construct_invocation, new_target_for_native);
            ctx.set_new_target(caller_new_target);
        } else {
            result = native_data()->construct_fn(ctx, args, this_value, is_construct_invocation, new_target_for_native);
        }
    }
    Object::current_context_ = prev_context;



    if (UNLIKELY_NATIVE(saved_caller_this)) drop_eval_caller_this(ctx);

    return result;
}

namespace {
// What a compile of a function body is given besides the tree and the scopes around it, written out so two compiles can be compared.
std::string chunk_inputs_key(bool arrow, bool strict, bool outer_with, bool self_binding, size_t params,
                             const EnvSlotHazards& h) {
    std::string k;
    k.reserve(16 + h.self_name.size());
    k.push_back(static_cast<char>((arrow ? 1 : 0) | (strict ? 2 : 0) | (outer_with ? 4 : 0) | (self_binding ? 8 : 0) |
                                  (h.home_object ? 16 : 0) | (h.super_ctor ? 32 : 0) | (h.is_static_method ? 64 : 0)));
    k.push_back(static_cast<char>((h.super_is_null ? 1 : 0) | (h.private_brands ? 2 : 0) | (h.self_name_slot ? 4 : 0)));
    k.append(std::to_string(params));
    k.push_back(':');
    k.append(std::to_string(h.closure_slot_count));
    k.push_back(':');
    k.append(h.self_name);
    return k;
}

// Whether two chains of enclosing scopes say the same thing: the compile reads names, slots and hops out of them, never which object it is.
bool same_scope_chain(const ClosureScopeChain* a, const ClosureScopeChain* b) {
    while (a || b) {
        if (a == b) return true;
        if (!a || !b) return false;
        if (a->entry_hop != b->entry_hop || a->child_has_self_name_wrapper != b->child_has_self_name_wrapper ||
            a->owner_has_env != b->owner_has_env || a->dynamic != b->dynamic) return false;
        const ClosureNameTable* na = a->names.get();
        const ClosureNameTable* nb = b->names.get();
        if (na != nb) {
            if (!na || !nb || na->chars != nb->chars || na->entries.size() != nb->entries.size()) return false;
            for (size_t i = 0; i < na->entries.size(); i++) {
                const auto& x = na->entries[i];
                const auto& y = nb->entries[i];
                if (x.offset != y.offset || x.length != y.length || x.slot != y.slot || x.exposed != y.exposed || x.depth != y.depth) return false;
            }
        }
        a = a->outer.get();
        b = b->outer.get();
    }
    return true;
}
}  // namespace

// A register-mode call never reaches this, so it is not part of that call's
// function. Safe to split because it reads nothing the caller's prologue
// produced: the frame guard and the argument root stay live there across it.
[[gnu::noinline]] Value Function::call_tree_walker(Context& ctx, std::span<const Value> args,
                                                  Value this_value) {
    // Only the tree-walker below reads these. They used to be computed in the
    // prologue, on the wrong side of the fast-path gate: get_parameter_objects
    // carries a static-init guard and body_ is dead there.
    // The names shadow the old members so the slow path reads unchanged --
    // both are decl-site data living on the shared executable_.
    const auto& parameter_objects_ = get_parameter_objects();
    ASTNode* ast = ast_body();
    // A body that is still deferred after being asked for did not rebuild.
    // The one way that happens is running out of stack partway through it,
    // which is an error the caller has to see: without this the function is
    // indistinguishable from one with an empty body and quietly answers
    // undefined.
    if (!ast && executable_ && executable_->body_is_deferred()) {
        ctx.throw_syntax_error("Maximum expression nesting exceeded");
        return Value();
    }
    ASTNode* body_ = ast;

    Context* parent_context = &ctx;
    auto function_context_ptr = ContextFactory::create_function_context(ctx.get_engine(), parent_context, this);
    Context& function_context = *function_context_ptr;
    ExecContextScope gc_frame(&function_context);

    // Transfer to Engine's survivor pool on return instead of destroying it --
    // see ContextSurvivorGuard's doc comment for why an abrupt exit path still
    // needs this.
    Engine* fn_engine = ctx.get_engine();
    ContextSurvivorGuard survivor_guard(function_context_ptr, fn_engine);

    // Propagate new.target into function scope
    if (ctx.is_in_constructor_call() && !ctx.get_new_target().is_undefined()) {
        function_context.set_new_target(ctx.get_new_target());
    }

    // Arrow functions capture new.target from enclosing scope
    if (is_arrow_ && has_internal_slot(kArrowNewTargetKey)) {
        function_context.set_new_target(get_internal_slot(kArrowNewTargetKey));
    }
    // A freshly constructed Context already defaults this bitfield to false
    // (Context.h's in-class initializer) -- only an actual arrow needs the
    // write, same reasoning as the fast-path sites above.
    if (is_arrow_) function_context.set_arrow_function_context(true);

    // Arrows share the enclosing derived constructor's this-TDZ state: `this`
    // (and a second super()) inside an arrow must throw while the creating
    // constructor hasn't finished super() yet. Copied back after the body runs.
    if (is_arrow_ && closure_context_) {
        function_context.set_this_needs_super(closure_context_->this_needs_super());
        function_context.set_super_called(closure_context_->was_super_called());
    }
    // Field-initializer arrows re-arm the direct-eval `arguments` ban (see
    // ArrowFunctionExpression::evaluate); nested arrows re-mark themselves
    // from this flag at their own creation.
    if ((is_arrow_ && this->has_own_property("__in_cfi__")) || is_field_initializer()) {
        function_context.set_in_class_field_init(true);
    }

    // Check for strict mode BEFORE setting up 'this' binding
    if (is_strict_) {
        function_context.set_strict_mode(true);
    }
    if (ast && ast->get_type() == ASTNode::Type::BLOCK_STATEMENT) {
        if (executable_->strict_directive_state < 0) {
            bool was_strict = function_context.is_strict_mode();
            BlockStatement* block = static_cast<BlockStatement*>(ast);
            block->check_use_strict_directive(function_context);
            executable_->strict_directive_state =
                (!was_strict && function_context.is_strict_mode()) ? 1 : 0;
            executable_->recompute_fast_gate();
        } else if (executable_->strict_directive_state == 1) {
            function_context.set_strict_mode(true);
        }
    }

    Value actual_this = this_value;

    // Arrow functions use their lexical this, ignoring the passed this_value
    if (is_arrow_ && has_arrow_this_) {
        actual_this = arrow_this_;
    }

    bool is_strict_now = function_context.is_strict_mode();
    bool this_is_nullish = this_value.is_undefined() || this_value.is_null();
    if (!is_arrow_ && !is_strict_now) {
        if (this_is_nullish) {
            Object* global = function_context.get_global_this();
            if (global) {
                actual_this = Value(global);
            }
        } else if (!this_value.is_object() && !this_value.is_function()) {
            // Same cross-TU-call skip as the register-fast path above: an
            // already-object `this` (the common case) needs no boxing.
            actual_this = ObjectFactory::box_primitive_this_sloppy(function_context, this_value);
        }
    }

    if (actual_this.is_object() || actual_this.is_function()) {
        Object* this_obj = actual_this.is_object() ? actual_this.as_object() : actual_this.as_function();
        function_context.set_this_binding(this_obj);
    }

    // Track uninitialized this for derived constructors (for super[expr] check).
    // `extends null` is still ConstructorKind "derived": this stays uninitialized
    // (its super() always throws TypeError, so it can never become initialized).
    if (is_class_constructor_) {
        if (!is_default_ctor() && is_derived_ctor()) {
            function_context.set_this_needs_super(true);
            function_context.set_super_called(false);
        }
    }
    // What the context says on entry: an arrow made after its constructor's super() starts out with that flag set, and
    // must not hand it on to whoever calls it later (a constructor of another class still before its own super()).
    const bool super_called_on_entry = function_context.was_super_called();

    // Register-mode VM frames take `this` as a run() parameter (Op::LdaThis),
    // so the per-call binding insert -- and the hash-map growth it forces in
    // the fresh Environment -- is skipped. First call (chunk not compiled
    // yet) and every non-VM path still bind normally.
    bool vm_register_fast = !executable_->vm_incompatible && executable_->bytecode_chunk &&
                            !executable_->bytecode_chunk->env_mode && !function_context.this_needs_super();
    if (!vm_register_fast) {
        if (!function_context.create_binding("this", actual_this, true)) {
            // Binding already exists -- force update
            function_context.set_binding("this", actual_this);
        }
    }

    // A named class's own name is bound as an immutable self-reference inside its
    // methods (__closure_const_<name>) since the class's name binding doesn't exist
    // in scope yet when its methods are created -- see ClassDeclaration::evaluate.
    // Everything else resolves through closure_environment_, no materialization needed.
    // Counted (not just found_any) so a compile() about to happen below can
    // tell the compiler's slot predictor how many of these landed ahead of
    // params/locals in this same Environment -- see EnvSlotHazards.
    int closure_slot_count = 0;
    if (executable_->closure_props_state != 0) {
        auto prop_keys = this->get_internal_property_keys();
        bool found_any = false;
        for (const auto& key : prop_keys) {
            if (key.length() > 10 && key.substr(0, 10) == "__closure_" && key.substr(0, 16) != "__closure_const_") {
                found_any = true;
                std::string var_name = key.substr(10);
                if (this->has_property("__closure_const_" + var_name)) {
                    Value closure_value = this->get_property(key);
                    Environment* fn_lex = function_context.get_lexical_environment();
                    if (!fn_lex || !fn_lex->has_own_binding(var_name)) {
                        function_context.create_lexical_binding(var_name, closure_value, false);
                        closure_slot_count++;
                    }
                }
            }
        }
        if (executable_->closure_props_state < 0) {
            executable_->closure_props_state = found_any ? 1 : 0;
            executable_->recompute_fast_gate();
        }
    }

    // Super/private-brand bindings must exist before the VM branch too: the
    // opcodes for super.x and #private access resolve them by ordinary
    // environment lookup, same as the tree-walker path below.
    const ClassSlots& slots = class_slots();
    // The names are interned once: create_binding interned (hashed) each of them for every call.
    static const std::string* const k_home_object = Shape::intern("__home_object__");
    static const std::string* const k_super = Shape::intern("__super__");
    static const std::string* const k_super_is_static = Shape::intern("__super_is_static__");
    static const std::string* const k_super_is_null = Shape::intern("__super_is_null__");
    if (slots.home_object || slots.super_ctor || slots.super_is_null) {
        if (Environment* bind_env = function_context.get_variable_environment()) {
            if (slots.home_object) bind_env->create_binding_interned(k_home_object, Value(slots.home_object), false);
            if (slots.super_ctor) {
                bind_env->create_binding_interned(k_super, Value(slots.super_ctor), false);
                // member.cpp's super lookup needs to know if this is a static method (resolves on the parent constructor itself) or an instance method (resolves on its .prototype).
                if (slots.is_static_method) bind_env->create_binding_interned(k_super_is_static, Value(true), false);
            }
            if (slots.super_is_null) bind_env->create_binding_interned(k_super_is_null, Value(true), false);
        }
    }
    if (!vm_register_fast && slots.private_brands) {
        function_context.create_binding("__eval_private_names__", Value(slots.private_brands), false);
    }

    // VM execution branches off BEFORE parameter/arguments materialization:
    // compiled functions read parameters from registers and reject any use of
    // `arguments`/`this`/`eval`, so the whole binding ceremony below is dead
    // weight for them (it dominated call-heavy benchmarks, e.g. fib). Derived
    // constructors ARE compiled -- Op::LdaThis carries its own this-TDZ check.
    // A concise arrow body is an expression, and the compiler now takes one
    // (as an implicit return), so the shape of the body no longer decides
    // whether a function is compiled at all.
    if (!executable_->vm_incompatible && ast) {
        if (!executable_->bytecode_chunk) {
            // A `with` environment in the captured scope chain makes write-
            // reference resolution order observable: the target is bound (and
            // SetMutableBinding HasProperty-checked) BEFORE the RHS runs,
            // which a plain Op::StaLookup does not do. The chain is fixed at
            // closure creation, so one check decides for good.
            bool outer_with = false;
            for (Environment* e = function_context.get_lexical_environment(); e; e = e->get_outer()) {
                if (e->is_with_environment()) { outer_with = true; break; }
            }
            // Everything call_tree_walker will insert into this call's own
            // Environment ahead of params/locals is already stable by now
            // (this compile() only ever runs lazily, on first call, strictly
            // after any class construction that produces slots/closure_props
            // -- see EnvSlotHazards). self_name_slot mirrors self_name_state's
            // own runtime check (Function.cpp below), just evaluated here
            // too, alongside it, for the compiler's benefit.
            const std::string& self_name = get_name();
            EnvSlotHazards hazards;
            hazards.closure_slot_count = closure_slot_count;
            hazards.home_object = slots.home_object != nullptr;
            hazards.super_ctor = slots.super_ctor != nullptr;
            hazards.is_static_method = slots.is_static_method;
            hazards.super_is_null = slots.super_is_null;
            hazards.private_brands = slots.private_brands != nullptr;
            hazards.self_name_slot = executable_->needs_self_binding && !self_name.empty() && self_name != "<anonymous>" &&
                                      !function_context.has_binding(self_name) &&
                                      BytecodeCompiler::references_identifier(ast, self_name);
            if (executable_->needs_self_binding && self_name != "<anonymous>") hazards.self_name = self_name;
            // A body several realms read from the same tree compiles to the same chunk in each: the first compile of it is kept, without
            // anything of its realm (ScriptUnit::ChunkDonor), and the others copy it (BytecodeChunk::copy_unrun) when they would compile it
            // from the same inputs.
            static const bool share_chunks = [] { const char* e = std::getenv("QUANTA_SHARE_CHUNKS"); return !e || e[0] != '0'; }();
            const bool is_strict_here = is_strict_ || executable_->fast_strict;
            ScriptUnit* donor_unit = nullptr;
            std::string inputs;
            if (share_chunks && executable_->body_in_shared_unit()) {
                donor_unit = const_cast<ScriptUnit*>(executable_->script_unit());
                inputs = chunk_inputs_key(is_arrow_, is_strict_here, outer_with, executable_->needs_self_binding,
                                          executable_->param_list().size(), hazards);
                const ScriptUnit::ChunkDonor* donor = donor_unit->chunk_donor(ast);
                if (donor && donor->inputs == inputs && same_scope_chain(donor->chain.get(), executable_->outer_scope_chain.get())) {
                    executable_->bytecode_chunk = donor->chunk->copy_unrun(donor->chunk->uses_lookup_cache, /*make_executables=*/true);
                    if (executable_->bytecode_chunk) donor_unit = nullptr;  // copied: nothing to lend
                }
            }
            if (!executable_->bytecode_chunk) {
                executable_->bytecode_chunk =
                    BytecodeCompiler::compile(ast, executable_->param_list(), /*suspendable=*/false, is_arrow_,
                                              is_strict_here,
                                              /*env_bound=*/nullptr, outer_with,
                                              /*allow_arguments=*/false,
                                              executable_->body_scope_info(),
                                              executable_->outer_scope_chain,
                                              executable_->needs_self_binding,
                                              &hazards);
                if (donor_unit && executable_->bytecode_chunk && !donor_unit->chunk_donor(ast)) {
                    ScriptUnit::ChunkDonor donor;
                    donor.chunk = executable_->bytecode_chunk->copy_unrun(executable_->bytecode_chunk->uses_lookup_cache,
                                                                          /*make_executables=*/false);
                    donor.inputs = std::move(inputs);
                    donor.chain = executable_->outer_scope_chain;
                    donor_unit->set_chunk_donor(ast, std::move(donor));
                }
            }
            executable_->recompute_fast_gate();
            if (executable_->bytecode_chunk) {
                // The chunk's constants (new, unmarked cells) are only reachable
                // through this Function's trace(). If this Function already
                // survived an earlier GC cycle (sticky mark bit = "old"), a
                // minor collection won't re-trace it without this barrier,
                // leaving the constants permanently unmarked -- a real
                // dangling-pointer bug once sweep runs, not just a diagnostic.
                Collector::write_barrier(this);
                // Other closures of this executable, and the executable's own
                // entry in the root list, are not covered by that barrier: the
                // list skips an executable it already traced this major unless
                // told something changed, and a chunk compiled after that trace
                // is exactly that -- its constants would otherwise be swept while
                // the chunk lives on.
                executable_->mark_feedback_dirty();
                // The tree it was read back for has become bytecode, and can
                // go unless something still points into it: AST nodes the
                // chunk kept for itself, or a function written inside it whose
                // executable borrows its body out of the same tree. A literal
                // that kept a range instead borrows nothing, which is what
                // most of them do now -- so asking is worth more than assuming
                // that any closure at all means the tree is pinned.
                const BytecodeChunk* built = executable_->bytecode_chunk.get();
                bool pinned = built->keeps_ast_nodes();
                if (!pinned && built->closures) {
                    for (const auto& t : *built->closures) {
                        if (t.executable && t.executable->borrows_body()) { pinned = true; break; }
                    }
                }
                if (!pinned) executable_->release_rebuilt_body();
                static const bool disasm = [] {
                    const char* env = std::getenv("QUANTA_VM_DISASM");
                    return env && env[0] == '1';
                }();
                if (disasm) {
                    std::fprintf(stderr, "%s", disassemble_chunk(*executable_->bytecode_chunk, get_name()).c_str());
                }
            } else {
                executable_->vm_incompatible = true;
                executable_->recompute_fast_gate();
            }
        }
        if (executable_->bytecode_chunk) {
            // Named function expressions still need their self-reference
            // binding for recursion through LdaLookup -- but only if the
            // compiled body mentions the name at all (checked once).
            if (executable_->self_name_state < 0) {
                executable_->self_name_state = 0;
                const std::string& self_name = get_name();
                if (executable_->needs_self_binding && !self_name.empty() && self_name != "<anonymous>") {
                    for (const auto& n : executable_->bytecode_chunk->names) {
                        if (*n == self_name) { executable_->self_name_state = 1; break; }
                    }
                }
                executable_->recompute_fast_gate();
            }
            if (executable_->self_name_state == 1) {
                if (!function_context.has_binding(get_name())) {
                    function_context.create_binding(get_name(), Value(this), false);
                } else {
                    // The captured chain already provides the name (function
                    // declarations): fast calls don't need the self-binding.
                    executable_->self_name_state = 2;
                    executable_->recompute_fast_gate();
                }
            }
            // Arrows resolve `arguments` lexically -- only a real function
            // materializes its own. The mapped accessors read the parameter
            // bindings lazily, so creating this before run() binds them is fine.
            if (executable_->bytecode_chunk->needs_arguments && !is_arrow_) {
                create_arguments_object(function_context, args);
            }
            // A body compiled in register mode keeps nothing in the scope the general path made for the call: while that scope is still empty (no
            // `arguments`, no binding of the function's own name), it runs in the scope its function closed over, as every other way into such a body
            // runs it. Its reads of outer names were compiled for that chain: through the empty scope each one missed its slot and walked by name.
            static const bool keep_empty_scope = std::getenv("QUANTA_KEEP_CALL_SCOPE") != nullptr;
            if (!keep_empty_scope && !executable_->bytecode_chunk->env_mode && !is_class_constructor_ && get_function_kind() == FunctionKind::Plain) {
                Environment* le = function_context.get_lexical_environment();
                if (le && le == function_context.get_variable_environment() && le->get_type() == Environment::Type::Function && le->get_outer() &&
                    le->get_outer() == get_closure_environment() && le->has_no_bindings()) {
                    function_context.set_lexical_environment(le->get_outer());
                    function_context.set_variable_environment(le->get_outer());
                }
            }
            Context* prev_context = Object::current_context_;
            Object::current_context_ = &function_context;
            // Same condition vm_register_fast decided above, for the same
            // reason: a derived constructor's `this` is not fixed for the
            // call the way every other function's is, since perform_super_call
            // rebinds it (BindThisValue, possibly to a different object
            // entirely) partway through. Handing LdaThis a snapshot taken
            // here, before that runs, would let a post-super() read of `this`
            // see a stale value forever -- LdaThis caches its first answer
            // for the rest of the frame and never asks again. nullptr makes
            // it resolve through the binding this_needs_super() already
            // required a moment ago, which perform_super_call's own
            // ctx.set_binding("this", ...) keeps current.
            Value vm_result = VM::run(*executable_->bytecode_chunk, function_context, args,
                                      vm_register_fast ? &actual_this : nullptr, this);
            Object::current_context_ = prev_context;

            // Propagate super_called flag to parent context (mirrors the
            // tree-walker path below) -- Function::construct() checks this
            // on its own ctx after call() returns.
            if (function_context.was_super_called() && !super_called_on_entry) {
                ctx.set_super_called(true);
                if (function_context.last_super_override()) {
                    ctx.set_last_super_override(function_context.last_super_override());
                    ctx.set_last_super_override_needs_reparent(function_context.last_super_override_needs_reparent());
                }
                if (is_arrow_ && closure_context_ && closure_context_->this_needs_super()) {
                    closure_context_->set_super_called(true);
                    closure_context_->set_this_needs_super(false);
                }
            }

            if (function_context.has_exception()) {
                ctx.throw_exception(function_context.get_exception(), true);
                return Value();
            }

            // For class constructors: if super() updated this to a new object,
            // return it so Function::construct() can use the correct object
            // (mirrors the tree-walker path below). Only an undefined completion
            // (implicit fallthrough, or explicit `return;`/`return undefined;`)
            // falls back to this -- any other explicit return (including a bare
            // primitive like `return 0;`) must reach Function::construct() as-is
            // so its own "derived constructors may only return object or
            // undefined" TypeError check still fires.
            if (is_class_constructor_ && vm_result.is_undefined()) {
                Object* final_this = function_context.get_this_binding();
                if (final_this && actual_this.is_object() && final_this != actual_this.as_object()) {
                    return Value(final_this);
                }
            }
            return vm_result;
        }
    }

    // The body is compiled or it does not run: there is no second engine to
    // hand it to. A refusal here is a gap in the compiler, and saying so is
    // the only way it stays visible.
    ctx.throw_type_error("Internal: function body could not be compiled");
    return Value();
}

// "name"/"length" are lazy (see the class-header comment on
// name_deleted_/length_deleted_, and get_declared_length()): synthesizes the
// spec-correct descriptor {value, writable:false, enumerable:false,
// configurable:true} on demand, without ever touching descriptors_/shape --
// mirrors get_property's own fallback so introspection (getOwnPropertyDescriptor,
// hasOwnProperty via the caller, defineProperty's merge logic) sees a
// descriptor consistent with what a plain read would return, at zero
// allocation cost for the common (never introspected) case.
PropertyDescriptor Function::get_property_descriptor(const std::string& key) const {
    auto* d = descriptors();
    if (key == "name" && !name_deleted_ && !(d && d->count("name"))) {
        const std::string& n = get_name();
        return PropertyDescriptor(Value(n == "<arrow>" ? std::string("") : n), PropertyAttributes::Configurable);
    }
    if (key == "length" && !length_deleted_ && !(d && d->count("length")) && !has_shape_slot("length")) {
        return PropertyDescriptor(Value(static_cast<double>(get_declared_length())), PropertyAttributes::Configurable);
    }
    // Same treatment for "prototype", whose object the constructors keep in
    // prototype_ without an entry of its own: {writable, not enumerable, not
    // configurable} per ES5 13.2. A native constructor's is non-writable and
    // does get a real entry, which the check above hands back instead.
    if (key == "prototype" && (prototype_ || prototype_pending_) &&
        !(d && d->count("prototype")) && !has_shape_slot("prototype")) {
        PropertyDescriptor pd(Value(ensure_prototype()), PropertyAttributes::Writable);
        pd.set_enumerable(false);
        pd.set_configurable(false);
        return pd;
    }
    return Object::get_property_descriptor_default(key);
}

// Configurable:true, so `delete` always succeeds. Two cases: never
// materialized (nothing really stored, just flip the flag), or already
// materialized (e.g. a builtin whose "length" was overridden post-construction
// via set_property_descriptor, see that override below) -- there IS a real
// descriptors_/shape entry to erase via Object::delete_property, but the
// flag must ALSO be set afterward, or has_own_property/get_property_descriptor
// would see "no real entry" post-erase and incorrectly treat the property as
// virtually-present-again instead of genuinely, permanently gone.
bool Function::delete_property(const std::string& key) {
    auto* d = descriptors();
    if (key == "name") {
        if (!name_deleted_ && !(d && d->count("name"))) {
            name_deleted_ = true;
            return true;
        }
        bool ok = Object::delete_property_default(key);
        if (ok) name_deleted_ = true;
        return ok;
    }
    if (key == "length") {
        if (!length_deleted_ && !(d && d->count("length")) && !has_shape_slot("length")) {
            length_deleted_ = true;
            return true;
        }
        bool ok = Object::delete_property_default(key);
        if (ok) length_deleted_ = true;
        return ok;
    }
    return Object::delete_property_default(key);
}

// The one case that must NOT stay purely synthesized: any real definition
// request (Object.defineProperty, or the ~56 call sites across the builtins
// that construct a native function then immediately override its "length")
// needs persistent state to redefine against. Materializes first (running
// the exact same install Function's constructors used to run eagerly, shape
// slot included) so the second call below finds an existing property and
// takes Object::set_property_descriptor's normal "redefine" path -- callers
// need no changes.
bool Function::set_property_descriptor(const std::string& key, const PropertyDescriptor& desc) {
    auto* d = descriptors();
    if (key == "name" && !name_deleted_ && !(d && d->count("name"))) {
        const std::string& n = get_name();
        PropertyDescriptor mat(Value(n == "<arrow>" ? std::string("") : n), PropertyAttributes::Configurable);
        Object::set_property_descriptor_default("name", mat);
    } else if (key == "length" && !length_deleted_ && !(d && d->count("length")) && !has_shape_slot("length")) {
        PropertyDescriptor mat(Value(static_cast<double>(get_declared_length())), PropertyAttributes::Configurable);
        Object::set_property_descriptor_default("length", mat);
    } else if (key == "prototype" && (prototype_ || prototype_pending_) &&
               !(d && d->count("prototype")) && !has_shape_slot("prototype")) {
        PropertyDescriptor mat(Value(ensure_prototype()), PropertyAttributes::Writable);
        mat.set_enumerable(false);
        mat.set_configurable(false);
        Object::set_property_descriptor_default("prototype", mat);
    }
    return Object::set_property_descriptor_default(key, desc);
}

Value Function::get_property(const std::string& key) const {
    // Strict functions poison-pill their own `arguments`/`caller` properties
    // (spec: %ThrowTypeError% accessors); sloppy functions keep returning
    // undefined for compatibility.
    if ((key == "arguments" || key == "caller") &&
        is_strict_ && !is_native_ && !has_own_property(key)) {
        if (current_context_) {
            current_context_->throw_type_error(
                "'caller' and 'arguments' may not be accessed on strict mode functions");
        }
        return Value();
    }
    if (key == "name") {
        if (auto* d = descriptors()) {
            auto* it = d->find("name");
            if (it) {
                if (it->is_data_descriptor()) {
                    Value v = it->get_value();
                    if (v.is_string() && v.to_string() == "<arrow>") return Value(std::string(""));
                    return v;
                }
                if (it->is_accessor_descriptor()) {
                    Object* getter = it->get_getter();
                    if (getter && current_context_) {
                        Function* gfn = as_function(getter);
                        if (gfn) return gfn->call(*current_context_, {}, Value(const_cast<Function*>(this)));
                    }
                    return Value();
                }
            }
        }
        const std::string& n = get_name();
        return Value(n == "<arrow>" ? std::string("") : n);
    }
    if (key == "length") {
        auto* d = descriptors();
        if (d && d->count("length")) {
            const PropertyDescriptor* stored = d->find("length");
            PropertyDescriptor desc = stored ? *stored : PropertyDescriptor();
            if (desc.is_data_descriptor()) return desc.get_value();
            if (desc.is_accessor_descriptor()) {
                Object* getter = desc.get_getter();
                if (getter && current_context_) {
                    Function* gfn = as_function(getter);
                    if (gfn) return gfn->call(*current_context_, {}, Value(const_cast<Function*>(this)));
                }
                return Value();
            }
        }
        if (const Value* slot = find_shape_slot("length")) {
            return *slot;
        }
        if (length_deleted_) return Value(0.0);
        return Value(static_cast<double>(get_declared_length()));
    }
    if (key == "prototype") {
        if (prototype_ || prototype_pending_) return Value(ensure_prototype());
        Value base_val = get_own_property(key);
        if (!base_val.is_undefined()) return base_val;
        return Value();
    }

    Value result = get_own_property(key);
    if (!result.is_undefined() || has_own_property(key)) {
        return result;
    }
    // A setter-only own accessor must return undefined here, not fall through to an
    // inherited getter for the same key.
    if (auto* d = descriptors()) {
        auto* it = d->find(key);
        if (it && it->is_accessor_descriptor()) {
            return Value();
        }
    }

    // Lazy initialization: if our internal prototype is not set yet,
    // try to get Function.prototype (may be available now even if it wasn't during construction)
    Object* current = get_prototype();
    if (!current) {
        Object* func_proto = ObjectFactory::get_function_prototype();
        if (func_proto) {
            const_cast<Function*>(this)->set_prototype(func_proto);
            current = func_proto;
        }
    }

    while (current) {
        if (auto* d = current->descriptors()) {
            auto* desc_it = d->find(key);
            if (desc_it) {
                const PropertyDescriptor& desc = *desc_it;
                if (desc.is_accessor_descriptor() && desc.has_getter()) {
                    Function* getter_fn = as_function(desc.get_getter());
                    if (getter_fn && current_context_) {
                        return getter_fn->call(*current_context_, {}, Value(const_cast<Function*>(this)));
                    }
                }
            }
        }
        Value result = current->get_own_property(key);
        if (!result.is_undefined()) {
            return result;
        }
        current = current->get_prototype();
    }

    return Value();
}

Object* Function::ensure_prototype() const {
    if (prototype_) return prototype_;
    if (!prototype_pending_) return nullptr;
    prototype_pending_ = false;
    Function* self = const_cast<Function*>(this);
    auto proto = ObjectFactory::create_object();
    // MakeConstructor's own default (OrdinaryObjectCreate(%Object.prototype%))
    // uses THIS function's own realm, not whichever realm the thread_local
    // cache in create_object() happens to hold once 2+ realms exist.
    // closure_context_ is null for native functions, so this only fires for
    // JS-source functions/classes -- free in the single/no-realm case.
    if (closure_context_ && Engine::multi_engine()) {
        if (Object* realm_proto = Engine::get_realm_intrinsic_prototype(closure_context_, "Object")) {
            proto->initialize_prototype_of_new(realm_proto);
        }
    }
    Collector::write_barrier(self);
    self->prototype_ = proto.release();
    // ES5 13.2: .prototype.constructor is {writable:true, enumerable:false, configurable:true}
    PropertyDescriptor ctor_desc(Value(self), static_cast<PropertyAttributes>(
        PropertyAttributes::Writable | PropertyAttributes::Configurable));
    // The object is new and nothing has read it: no cache can hold anything about it, so its first descriptor has nothing to retire. (Every function
    // whose .prototype was touched moved the epoch, which retired every cache and compiled unit that checks it.)
    {
        Object::DescriptorEpochHold fresh_object;
        self->prototype_->set_property_descriptor("constructor", ctor_desc);
    }
    return prototype_;
}

void Function::set_function_prototype(Object* proto) {
    Collector::write_barrier(this);
    prototype_pending_ = false;
    prototype_ = proto;
    if (!proto) remove_own_property("prototype");
}

void Function::set_closure_environment(Environment* env) {
    Collector::write_barrier(this);
    if (env) env->mark_escaped();
    closure_environment_ = env;
}

void Function::mark_closure_environment_escaped() const {
    if (closure_environment_) closure_environment_->mark_escaped();
}

void Function::set_name(const std::string& name) {
    if (executable_) assign_decl_site_name(name);
    else if (auto* nd = native_data()) nd->name = name;
    // Force-update the name in descriptors (bypasses writable check)
    // But don't overwrite if the descriptor was explicitly set to a function (e.g. static name())
    if (auto* d = descriptors()) {
        auto* it = d->find("name");
        if (it && it->is_data_descriptor()) {
            if (!it->get_value().is_function()) {
                *it = PropertyDescriptor(Value(get_name()), it->get_attributes());
            }
        }
    }
}

std::vector<std::string> Function::get_internal_property_keys() const {
    return Object::get_own_property_keys_default();
}

std::vector<std::string> Function::get_own_property_keys() const {
    // Object::get_own_property_keys_default() already sorts array-index keys first
    // (ascending), then strings in creation order, then symbols -- that ordering must
    // be preserved even when the function also has integer-named static members (e.g.
    // `static [1](){}`). Only the STRING portion gets length/name/prototype pulled to
    // its front here.
    auto all = Object::get_own_property_keys_default();
    // "length"/"name" won't be in the base result when virtually present
    // (lazy, not yet materialized) -- inject them so the priority loop below
    // still surfaces them (Object.getOwnPropertyNames/Reflect.ownKeys must
    // see them; they're non-enumerable so Object.keys/for-in still won't).
    auto* d = descriptors();
    if (!length_deleted_ && !(d && d->count("length")) && !has_shape_slot("length")) {
        all.push_back("length");
    }
    if (!name_deleted_ && !(d && d->count("name"))) {
        all.push_back("name");
    }
    if ((prototype_ || prototype_pending_) && !(d && d->count("prototype")) &&
        !has_shape_slot("prototype")) {
        all.push_back("prototype");
    }
    std::vector<std::string> result;
    result.reserve(all.size());

    size_t i = 0;
    for (; i < all.size(); i++) {
        uint32_t idx;
        if (!is_array_index(all[i], &idx)) break;
        result.push_back(all[i]);
    }

    static const char* const kPriority[] = { "length", "name", "prototype" };
    for (const char* pkey : kPriority) {
        for (size_t j = i; j < all.size(); j++) {
            if (all[j] == pkey) { result.push_back(all[j]); break; }
        }
    }
    for (; i < all.size(); i++) {
        const auto& k = all[i];
        if (k == "length" || k == "name" || k == "prototype") continue;
        result.push_back(k);
    }
    return result;
}

bool Function::set_property(const std::string& key, const Value& value, PropertyAttributes attrs) {
    Collector::write_barrier(this);
    if (key == "prototype") {
        if (attrs == PropertyAttributes::Default) {
            if (auto* d = descriptors()) {
                auto* it = d->find("prototype");
                if (it && it->is_data_descriptor() && !it->is_writable()) {
                    return false;
                }
            }
        }
        if (value.is_object()) {
            prototype_pending_ = false;
            prototype_ = value.as_object();
            Object::delete_property_default(key);
            return true;
        }
        if (value.is_function()) {
            prototype_pending_ = false;
            prototype_ = value.as_function();
            Object::delete_property_default(key);
            return true;
        }
        // A non-object value clears prototype_, but the property is still this
        // function's own: without an entry of its own the write would walk the
        // chain and hand itself to an accessor inherited from
        // Function.prototype, which ES5 13.2 step 18 forbids.
        prototype_pending_ = false;
        prototype_ = nullptr;
        if (attrs == PropertyAttributes::Default && !(descriptors() && descriptors()->count(key)) &&
            !has_shape_slot(key)) {
            PropertyDescriptor own(value, PropertyAttributes::Writable);
            own.set_enumerable(false);
            own.set_configurable(false);
            Object::set_property_descriptor_default(key, own);
            return true;
        }
        return Object::set_property_default(key, value, attrs);
    }

    bool ok = Object::set_property_default(key, value, attrs);
    if (ok && key.size() > 10 && key.compare(0, 10, "__closure_") == 0 &&
        key.compare(0, 16, "__closure_const_") != 0) {
        has_closure_props_hint_ = true;
    }
    return ok;
}

bool Function::super_call_reads_new_target() const {
    if (!is_derived_ctor() || is_default_ctor()) return false;
    const Function* super = super_constructor();
    return super && super->is_native() && super->takes_new_target();
}

namespace {
// These flags live on the shared Context, so a `new` evaluated inside a
// constructor body clears the ones belonging to the frame that is still
// running: `new Map()` after `super()` left the enclosing derived
// constructor looking like it had never called super at all. new.target
// is saved for the same reason by the constructors; these five are its
// neighbours.
struct ConstructFlagsGuard {
    Context& ctx;
    bool super_called;
    bool in_constructor_call;
    Object* super_override;
    bool super_override_needs_reparent;
    bool construct_explicit_return;
    explicit ConstructFlagsGuard(Context& c)
        : ctx(c), super_called(c.was_super_called()), in_constructor_call(c.is_in_constructor_call()),
          super_override(c.last_super_override()),
          super_override_needs_reparent(c.last_super_override_needs_reparent()),
          construct_explicit_return(c.last_construct_explicit_return()) {}
    ~ConstructFlagsGuard() {
        ctx.set_super_called(super_called);
        ctx.set_in_constructor_call(in_constructor_call);
        ctx.set_last_super_override(super_override);
        ctx.set_last_super_override_needs_reparent(super_override_needs_reparent);
        ctx.set_last_construct_explicit_return(construct_explicit_return);
    }
};
}

// `new F(...)` for the commonest F: a base constructor (a plain function or a
// class with no superclass) that is not a default constructor, called with no
// new.target in flight. The general construct() below resolves a prototype
// through new.target, has a branch for every shape of derived class and
// auto-super, and swaps results back and forth; none of which can happen
// here, and the straight line it leaves is a third of the instructions.
// Anything that would take another road -- a prototype that is not an object,
// an exception before the body runs -- is either decided before a single
// side effect (returns false) or ends exactly as the general form does.
bool Function::new_target_is_self_or_none(const Context& ctx) const {
    const Value& nt = ctx.get_new_target();
    return nt.is_undefined() || (nt.is_function() && nt.as_function() == this);
}

Object* Function::new_construct_object(Object* pending_proto) {
    const uint32_t construct_slot_hint = get_construct_slot_hint();
    std::unique_ptr<Object> new_object;
    if (construct_slot_hint <= Object::kInlineCtorSlots) {
        new_object = ObjectFactory::create_object_with_slots(construct_room(construct_slot_hint));
    } else {
        new_object = ObjectFactory::create_object();
        new_object->reserve_property_slots(construct_slot_hint);
    }
    new_object->initialize_prototype_of_new(pending_proto);
    return new_object.release();
}

bool Function::construct_plain(Context& ctx, std::span<const Value> args, Value& out) {
    const Value proto_value = constructor_prototype();
    Object* pending_proto = proto_value.is_function() ? static_cast<Object*>(proto_value.as_function())
                          : proto_value.is_object()   ? proto_value.as_object() : nullptr;
    if (!pending_proto) return false;

    // See the general construct() for what the hint is.
    const uint32_t construct_slot_hint = get_construct_slot_hint();
    std::unique_ptr<Object> new_object;
    if (construct_slot_hint <= Object::kInlineCtorSlots) {
        new_object = ObjectFactory::create_object_with_slots(construct_room(construct_slot_hint));
    } else {
        new_object = ObjectFactory::create_object();
        new_object->reserve_property_slots(construct_slot_hint);
    }
    new_object->initialize_prototype_of_new(pending_proto);
    const Value this_value(new_object.get());

    initialize_base_instance(ctx, new_object.get());
    if (ctx.has_exception()) { out = Value(); return true; }

    ConstructFlagsGuard construct_flags_guard(ctx);
    ctx.set_in_constructor_call(true);
    ctx.set_super_called(false);
    const Value old_new_target = ctx.get_new_target();
    if (old_new_target.is_undefined()) ctx.set_new_target(Value(static_cast<Object*>(this)));
    ctx.set_last_super_override(nullptr);
    ctx.set_last_super_override_needs_reparent(false);
    ctx.set_pending_construct_call(true);
    const Value result = call_register_args(ctx, args, this_value);
    ctx.set_in_constructor_call(false);
    ctx.set_new_target(old_new_target);

    if (ctx.has_exception()) { out = Value(); return true; }

    const bool explicit_return = result.is_object() || result.is_function();
    if (explicit_return && result.as_object() != new_object.get()) {
        // An explicit `return obj` is used as it is; the prototype fix-up is
        // for an object that came back with none (see construct()).
        Object* ret_obj = result.as_object();
        if (!ret_obj->get_prototype_raw()) ret_obj->set_prototype(pending_proto);
        ctx.set_last_construct_explicit_return(!is_native());
        new_object.release();
        out = result;
        return true;
    }
    learn_construct_slot_hint(new_object.get());
    out = Value(new_object.release());
    return true;
}

Value Function::construct(Context& ctx, const std::vector<Value>& args) {
    ValueVectorRoot args_root(&args);
    return construct(ctx, std::span<const Value>(args));
}

// The entry is only the choice of road, kept small so that a plain `new` does not pay the
// general road's frame (it saves and restores most of the registers, for branches a base
// constructor never takes).
Value Function::construct(Context& ctx, std::span<const Value> args) {
    // Check if this function is a constructor
    if (UNLIKELY_NATIVE(!is_constructor_)) {
        ctx.throw_exception(Value("TypeError: " + (get_name().empty() ? std::string("(intermediate value)") : get_name()) + " is not a constructor"));
        return Value();
    }
    // new.target is this function already when the `new` came from the VM, which
    // names the callee there before it calls in; undefined from native callers.
    // Anything else is a Reflect.construct or a super() chain with its own.
    if (LIKELY_NATIVE(!is_native_ && executable_ && executable_->fast_gate &&
                      get_function_kind() == FunctionKind::Plain && !is_derived_ctor() &&
                      !is_default_ctor() && new_target_is_self_or_none(ctx))) {
        Value built;
        if (construct_plain(ctx, args, built)) return built;
    }
    return construct_general(ctx, args);
}

// A default constructor whose body is the empty block the compiler makes for a class without one (make_default_class_constructor_executable). The tree-walking
// class definition puts its field initialisers into that body instead, so the body is looked at, not assumed.
bool Function::has_empty_default_body() const {
    if (!executable_ || executable_->body_is_deferred()) return false;
    const ASTNode* body = executable_->ensure_body();
    return body && body->get_type() == ASTNode::Type::BLOCK_STATEMENT && static_cast<const BlockStatement*>(body)->statement_count() == 0;
}

[[gnu::noinline]] Value Function::construct_general(Context& ctx, std::span<const Value> args) {
    // The prototype is resolved before the object exists, so nothing runs
    // between allocating it and giving it one -- which is what lets the
    // install below skip a barrier it could have nothing to do.
    Value constructor_prototype = this->constructor_prototype();
    // GetPrototypeFromConstructor: initial prototype comes from new.target, which may already differ from `this`.
    Value initial_proto = constructor_prototype;
    Value existing_new_target = ctx.get_new_target();
    if (!existing_new_target.is_undefined()) {
        Object* nt_obj = existing_new_target.is_function() ? static_cast<Object*>(existing_new_target.as_function())
                        : existing_new_target.is_object() ? existing_new_target.as_object() : nullptr;
        if (nt_obj && nt_obj != static_cast<Object*>(this)) {
            Value nt_proto = nt_obj->get_property("prototype");
            if (nt_proto.is_object() || nt_proto.is_function()) {
                initial_proto = nt_proto;
            } else if (Object* realm_default =
                           Engine::realm_intrinsic_prototype_for(nt_obj, "Object")) {
                // GetPrototypeFromConstructor's own fallback: new.target's
                // "prototype" isn't an object, so the default comes from
                // new.target's OWN realm (GetFunctionRealm), not this
                // constructor's -- they can differ under Reflect.construct
                // with a cross-realm newTarget. Falls through to this
                // constructor's own default below if new.target's realm
                // can't be found (e.g. new.target isn't a real constructor
                // from any live realm at all). Ordinary functions' [[Construct]]
                // (10.2.2) always uses %Object.prototype% as intrinsicDefaultProto,
                // regardless of this constructor's own name -- unlike the
                // per-builtin construct paths (Date/Error/...), which pass
                // their own class name and are not this generic path.
                initial_proto = Value(realm_default);
            }
        }
    }
    Object* pending_proto = nullptr;
    if (initial_proto.is_object() || initial_proto.is_function()) {
        Object* proto_obj = initial_proto.is_function()
            ? static_cast<Object*>(initial_proto.as_function())
            : initial_proto.as_object();
        pending_proto = proto_obj;
    } else if (closure_context_) {
        // No usable "prototype": the default is %Object.prototype% of the
        // constructor's own realm (GetPrototypeFromConstructor), which is the
        // running realm's only when the two coincide.
        Realm* own = closure_context_->realm();
        if (own && own != g_current_realm) pending_proto = own->object_proto;
    }
    
    // The hint is what the last object this constructor built ended up
    // needing, so the cell can be asked for room to hold it and the object
    // never reaches for a butterfly block of its own. Zero on the first
    // construction, which is where the hint is learned.
    uint32_t construct_slot_hint = get_construct_slot_hint();
    std::unique_ptr<Object> new_object;
    if (construct_slot_hint <= Object::kInlineCtorSlots) {
        // Rounded to the cell size class the hint actually needs, not
        // straight to 4 -- see Op::CreateObject's own version of this for
        // the size-class math (this hint is adaptive, learned from the
        // previous construction, so it undershoots even less often than a
        // literal's static count does).
        new_object = ObjectFactory::create_object_with_slots(construct_room(construct_slot_hint));
    } else {
        new_object = ObjectFactory::create_object();
        new_object->reserve_property_slots(construct_slot_hint);
    }
    if (pending_proto) new_object->initialize_prototype_of_new(pending_proto);
    Value this_value(new_object.get());

    Function* super_constructor_fn = super_constructor();
    bool default_ctor = is_default_ctor();

    // InitializeInstanceElements runs before the body (spec 10.2.2 step 8), so a
    // base class's private-method brand is on `this` before a parameter default
    // can call one. A derived class gets it where its `this` first exists --
    // after super() returns -- which is the auto-super path below and
    // perform_super_call's own copy of this. Installing it here also keeps the
    // brand out of the constructor's body, which is what forced that body to be
    // rebuilt on every evaluation of the class.
    if (!is_derived_ctor()) {
        initialize_base_instance(ctx, new_object.get());
        if (ctx.has_exception()) return Value();
    }

    ConstructFlagsGuard construct_flags_guard(ctx);

    ctx.set_in_constructor_call(true);
    ctx.set_super_called(false);
    // Preserve new.target across the whole super-chain instead of stomping it with `this`.
    Value old_new_target = ctx.get_new_target();
    if (old_new_target.is_undefined()) {
        ctx.set_new_target(Value(static_cast<Object*>(this)));
    }

    // A synthesized default derived constructor is spec'd as `constructor(...args) { super(...args); }`, so auto-super must run before the constructor body (which here only contains field initializers) -- otherwise a super-chain override (e.g. a base constructor returning `new Proxy(this, ...)`) takes effect too late and fields get written to the object that's about to be discarded.
    // Whether the auto-super swap below (if any) needs the subclass
    // prototype stomped onto it -- see the re-parenting check further down
    // for why this is !explicit_return rather than !is_native(). Only
    // meaningful when default_ctor is true; a constructor with its own
    // body never reaches this block (see last_super_override_needs_reparent
    // instead, set by an explicit super() call inside such a body).
    bool auto_super_needs_reparent = false;
    if (default_ctor && super_constructor_fn) {
        Function* super_constructor = super_constructor_fn;
        Value super_result;
        // Default before the call: a native super_constructor never touches
        // last_construct_explicit_return, so leaving it here correctly
        // means "no JS return statement produced this".
        ctx.set_last_construct_explicit_return(false);
        if (super_constructor->is_native() || super_constructor->is_default_ctor()) {
            // Native built-ins need construct semantics; so does a default-ctor JS parent,
            // whose own implicit super(...args) only runs inside construct().
            // If super_constructor is JS, its own Function::construct just
            // overwrote last_construct_explicit_return with its own answer.
            super_result = super_constructor->construct(ctx, args);
        } else {
            // Known non-native here (is_native() was false above), and
            // call_register_args has no auto-super/this-value swapping
            // machinery of its own -- any differing result is this
            // constructor's own explicit return. It is only called, not
            // constructed, so a base class's own fields go on first.
            if (this_value.is_object()) {
                super_constructor->initialize_base_instance(ctx, this_value.as_object());
                if (ctx.has_exception()) {
                    ctx.set_in_constructor_call(false);
                    ctx.set_new_target(old_new_target);
                    return Value();
                }
            }
            ctx.set_pending_construct_call(true);
            super_result = super_constructor->call_register_args(ctx, args, this_value);
            ctx.set_last_construct_explicit_return(true);
        }
        ctx.set_super_called(true);
        if (ctx.has_exception()) {
            ctx.set_in_constructor_call(false);
            ctx.set_new_target(old_new_target);
            return Value();
        }
        if (super_result.is_object() || super_result.is_function()) {
            this_value = super_result;
            auto_super_needs_reparent = !ctx.last_construct_explicit_return();
        }
        // InitializeInstanceElements after auto-super: add per-instance private method brand slot.
        const std::string& pm_slot = pm_brand_slot();
        Object* pm_this = this_value.is_object() ? this_value.as_object() : nullptr;
        if (!pm_slot.empty() && pm_this) pm_this->add_private_field(pm_slot);
        if (field_initializers() && pm_this) {
            initialize_instance_fields(ctx, pm_this);
            if (ctx.has_exception()) {
                ctx.set_in_constructor_call(false);
                ctx.set_new_target(old_new_target);
                return Value();
            }
        }
        // Nested super construct() clears/overwrites these shared flags -- restore them.
        ctx.set_in_constructor_call(true);
        ctx.set_new_target(old_new_target);
    }

    ctx.set_last_super_override(nullptr);
    ctx.set_last_super_override_needs_reparent(false);
    Value result;
    bool super_was_called;
    if (default_ctor && has_empty_default_body()) {
        // `constructor() {}` as the compiler synthesises it: nothing to run. Calling it still built a context, an environment and a walk of an empty tree (more than
        // the base class's whole construction), and a call that runs nothing can neither throw nor call super().
        super_was_called = ctx.was_super_called();
    } else {
        ctx.set_pending_construct_call(true);
        result = call_register_args(ctx, args, this_value);
        super_was_called = ctx.was_super_called();
    }
    ctx.set_in_constructor_call(false);
    ctx.set_new_target(old_new_target);

    // Propagate any exception from the constructor body before checking super state
    if (ctx.has_exception()) return Value();

    // `extends null` is also derived: super() can never succeed there, so a
    // completed constructor still has an uninitialized this -> ReferenceError below.
    bool is_derived = is_derived_ctor();

    // TypeError for explicit non-object return must come before ReferenceError for missing super (spec 13c)
    if (is_derived && !result.is_undefined() && !result.is_object() && !result.is_function()) {
        ctx.throw_type_error("Derived constructors may only return object or undefined");
        return Value();
    }

    if (!result.is_object() && !result.is_function() && !super_was_called && is_derived) {
        ctx.throw_reference_error("Must call super constructor before accessing 'this' in derived class constructor");
        return Value();
    }

    // An explicit return from the constructor body wins; otherwise fall back to this_value, which the auto-super override above may have replaced.
    bool explicit_return = result.is_object() || result.is_function();
    Value final_result = explicit_return ? result : this_value;

    Object* super_override_obj = ctx.last_super_override();
    bool super_override_needs_reparent = ctx.last_super_override_needs_reparent();
    ctx.set_last_super_override(nullptr);
    ctx.set_last_super_override_needs_reparent(false);

    // If construction resolved to an object or function other than the pre-allocated this, use that
    if ((final_result.is_object() || final_result.is_function()) && final_result.as_object() != new_object.get()) {
        Object* ret_obj = final_result.as_object();
        // A super-swapped `this` (auto-super this_value replacement, or the
        // identity recorded by call.cpp's super() handling) gets the subclass
        // prototype so `new Derived() instanceof Derived` works even when super
        // is a built-in that ignored new.target -- but ONLY when the swap did
        // NOT come from a JS constructor's own explicit `return obj;`. Per
        // spec, an explicit return is used exactly as-is; native construction
        // and JS auto-super/default-ctor chains (which may pass through
        // several non-native links before bottoming out at a native, or at
        // another explicit return further up) are the ones that still need
        // it, which is why this checks "was the swap an explicit return" and
        // not "was the immediate super native" -- see last_construct_
        // explicit_return's own doc comment for the multi-level case that
        // made the native-only check wrong.
        bool from_super_swap = !explicit_return || ret_obj == super_override_obj;
        bool swap_needs_reparent = (super_override_obj && ret_obj == super_override_obj)
            ? super_override_needs_reparent : auto_super_needs_reparent;
        if (from_super_swap && swap_needs_reparent && is_derived && constructor_prototype.is_object() &&
            ret_obj->get_type() != Object::ObjectType::Proxy) {
            // new.target's prototype, which is this class's own when it is what was constructed and a subclass's when this
            // is a link of the chain a subclass built (`this` after its super() has to be its own).
            ret_obj->set_prototype(pending_proto ? pending_proto : constructor_prototype.as_object());
        }
        if (!ret_obj->get_prototype_raw() && pending_proto) {
            // pending_proto, not constructor_prototype: a native that builds
            // its own object and ignores `this`/new.target entirely (most
            // TypedArray constructors) still needs new.target's own realm's
            // prototype here, same reasoning as this function's own
            // initial_proto resolution above -- constructor_prototype is
            // always *this* function's realm, which is wrong whenever
            // new.target is a different, cross-realm constructor.
            ret_obj->set_prototype(pending_proto);
        }
        // Report this invocation's own nature to whichever caller (call.cpp's
        // super() handling, or the auto-super block above, in a nested
        // construct) is about to read it right after we return. A native
        // function's own construction always produces an object (there is
        // no JS source with a return statement to distinguish), so
        // explicit_return here is only meaningful for a JS constructor.
        ctx.set_last_construct_explicit_return(explicit_return && !is_native());
        // A base-class constructor may have captured a raw pointer to new_object before returning this override (e.g. `new Proxy(this, ...)`), so release rather than let the unique_ptr delete it out from under them.
        new_object.release();
        return final_result;
    } else {
        learn_construct_slot_hint(new_object.get());
        return Value(new_object.release());
    }
}

// What this constructor's object ended up holding, so the next one it builds
// can be given a cell that already has room. Only ever raised: a constructor
// with a conditional property would otherwise flip the hint back and forth.
void Function::learn_construct_slot_hint(const Object* built) {
    if (!built) return;
    Shape* shape = built->get_shape();
    if (!shape) return;
    uint32_t slots = shape->slot_count();
    // (Properties its objects are given later, by the code that made them, past the room they had: room for those too, up to what a cell carries.)
    if (const uint32_t to = shape->grown_to(); to > slots && slots < Object::kInlineCtorSlots) slots = std::min({to, slots + 8, static_cast<uint32_t>(Object::kInlineCtorSlots)});
    if (executable_) executable_->construct_seen = true;
    if (executable_ && slots > executable_->construct_slot_hint) set_construct_slot_hint(slots);
    if (slots > own_slot_hint_ && slots <= 0xFF) own_slot_hint_ = static_cast<uint8_t>(slots);
}

uint32_t Function::construct_room(uint32_t hint) const {
    // (The first one of all, of which nothing is known: room in its cell for a few, so that it is laid out as the ones after it will be.)
    if (hint == 0 && executable_ && !executable_->construct_seen) return 8;
    return (hint + 1) & ~1u;
}

// Whether `name` can stand in the text of a NativeFunction: nothing, a bracketed computed name, or an IdentifierName,
// each after an optional get/set. The legacy RegExp accessors are called "get $&" and the like, which is none of them.
static bool native_name_is_printable(const std::string& name) {
    size_t at = 0;
    if (name.compare(0, 4, "get ") == 0 || name.compare(0, 4, "set ") == 0) at = 4;
    if (at == name.size()) return true;
    if (name[at] == '[') return name.back() == ']';
    for (size_t i = at; i < name.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80;
        if (!letter && !(i > at && c >= '0' && c <= '9')) return false;
    }
    return true;
}

std::string Function::to_string() const {
    // A well-known-symbol-named function's `name` is internally stored as "@@x" (e.g.
    // "@@asyncIterator"); NativeFunction syntax requires the spec's bracketed form instead.
    std::string display_name = get_name();
    if (display_name.size() > 2 && display_name[0] == '@' && display_name[1] == '@') {
        display_name = "[Symbol." + display_name.substr(2) + "]";
    }
    if (is_native_) {
        // A bound function's NativeFunction text carries no name. The spec
        // leaves the string implementation-defined, but real code compares it
        // against what every other engine prints, and ours was leaking the
        // "bound <target>" name that bind() puts on the function.
        if (has_internal_slot(kBoundTargetKey)) {
            return "function () { [native code] }";
        }
        if (!native_name_is_printable(display_name)) return "function () { [native code] }";
        return "function " + display_name + "() { [native code] }";
    }
    const std::string& src = get_source_text();
    if (!src.empty()) {
        // Trim trailing whitespace -- source_text_ may include a trailing newline.
        std::string s = src;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
            s.pop_back();
        return s;
    }
    // Non-native function without preserved source text: use NativeFunction format
    // (test262's assertToStringOrNativeFunction accepts "function name() { [native code] }").
    return "function " + display_name + "() { [native code] }";
}


namespace ObjectFactory {

std::unique_ptr<Function> create_js_function(const std::string& name,
                                             const std::vector<std::string>& params,
                                             std::unique_ptr<ASTNode> body,
                                             Context* closure_context,
                                             bool create_prototype) {
    auto func = std::make_unique<Function>(name, params, std::move(body), closure_context, create_prototype);
    // This factory's callers (class methods, top-level function
    // declarations, the native Function constructor) aren't analyzed for
    // closure_needs_outer_environment -- preserve the old unconditional
    // pin. FunctionExpression::evaluate's own hot path calls the Function
    // constructors directly instead of through here, so it can decide.
    func->mark_closure_environment_escaped();
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    } else {
        // If function_prototype not set yet, delay prototype assignment
        // It will be set when the function is accessed
    }
    return func;
}

std::unique_ptr<Function> create_js_function(const std::string& name,
                                             std::vector<std::unique_ptr<Parameter>> params,
                                             std::unique_ptr<ASTNode> body,
                                             Context* closure_context,
                                             bool create_prototype) {
    auto func = std::make_unique<Function>(name, std::move(params), std::move(body), closure_context, create_prototype);
    // Same as the other overload above: this factory's callers aren't
    // analyzed, preserve the old unconditional pin.
    func->mark_closure_environment_escaped();
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    }
    return func;
}

std::unique_ptr<Function> create_native_function(const std::string& name,
                                                 std::function<Value(Context&, std::span<const Value>, Value)> fn) {
    auto func = std::make_unique<Function>(name, fn, false);
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    }
    return func;
}

std::unique_ptr<Function> create_native_function(const std::string& name,
                                                 std::function<Value(Context&, std::span<const Value>, Value)> fn,
                                                 uint32_t arity) {
    auto func = std::make_unique<Function>(name, fn, arity, false);
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    }
    return func;
}

std::unique_ptr<Function> create_native_constructor(const std::string& name,
                                                    std::function<Value(Context&, std::span<const Value>, Value)> fn,
                                                    uint32_t arity) {
    auto func = std::make_unique<Function>(name, fn, arity, true);
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    }
    return func;
}

std::unique_ptr<Function> create_native_function_with_new_target(
    const std::string& name,
    std::function<Value(Context&, std::span<const Value>, Value, bool, Value)> fn,
    uint32_t arity) {
    auto func = std::make_unique<Function>(name, fn, arity, false);
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    }
    return func;
}

std::unique_ptr<Function> create_native_constructor_with_new_target(
    const std::string& name,
    std::function<Value(Context&, std::span<const Value>, Value, bool, Value)> fn,
    uint32_t arity) {
    auto func = std::make_unique<Function>(name, fn, arity, true);
    Object* func_proto = get_function_prototype();
    if (func_proto) {
        // Freshly made here and not handed to JS yet.
        func->initialize_prototype_of_new(func_proto);
    }
    return func;
}

}

std::vector<std::string> Function::parameter_bound_names() const {
    std::vector<std::string> names;
    const FunctionExecutable* exe = executable_.get();
    for (size_t i = 0; exe && i < exe->param_count(); i++) {
        if (!exe->param_name(i).empty()) names.push_back(exe->param_name(i));
        const Parameter* p = exe->parameter_node(i);
        if (p && p->has_destructuring()) {
            const ASTNode* pat = p->get_destructuring_pattern();
            if (pat && pat->get_type() == ASTNode::Type::DESTRUCTURING_ASSIGNMENT) {
                static_cast<const DestructuringAssignment*>(pat)->collect_bound_names(names);
            }
        }
    }
    return names;
}

void Function::scan_for_var_declarations(ASTNode* node, Context& ctx, Environment* param_env) {
    if (!node) return;

    if (node->get_type() == ASTNode::Type::VARIABLE_DECLARATION) {
        VariableDeclaration* var_decl = static_cast<VariableDeclaration*>(node);

        for (const auto& declarator : var_decl->get_declarations()) {
            if (declarator->get_kind() == VariableDeclarator::Kind::VAR) {
                const std::string& name = declarator->get_id()->get_name();

                auto* var_env = ctx.get_variable_environment();
                if (!var_env || !var_env->has_own_binding(name)) {
                    // Non-simple parameters put the body's vars in an
                    // environment of their own, so a var repeating a parameter
                    // name no longer finds it and used to start at undefined,
                    // dropping the argument. Spec seeds it from the parameter
                    // instead. Only the parameter scope is consulted: asking
                    // the whole chain would pick up an outer variable that has
                    // nothing to do with this function.
                    Value initial;
                    if (param_env && param_env->has_own_binding(name)) {
                        initial = param_env->get_binding_direct(name, &ctx);
                    }
                    ctx.create_var_binding(name, initial, true);
                }
            }
        }
    }

    if (node->get_type() == ASTNode::Type::BLOCK_STATEMENT) {
        BlockStatement* block = static_cast<BlockStatement*>(node);
        for (const auto& stmt : block->get_statements()) {
            scan_for_var_declarations(stmt.get(), ctx, param_env);
        }
    }
    else if (node->get_type() == ASTNode::Type::IF_STATEMENT) {
        IfStatement* if_stmt = static_cast<IfStatement*>(node);
        scan_for_var_declarations(if_stmt->get_consequent(), ctx, param_env);
        if (if_stmt->get_alternate()) {
            scan_for_var_declarations(if_stmt->get_alternate(), ctx, param_env);
        }
    }
    else if (node->get_type() == ASTNode::Type::FOR_STATEMENT) {
        ForStatement* for_stmt = static_cast<ForStatement*>(node);
        if (for_stmt->get_init()) {
            scan_for_var_declarations(for_stmt->get_init(), ctx, param_env);
        }
        scan_for_var_declarations(for_stmt->get_body(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::WHILE_STATEMENT) {
        WhileStatement* while_stmt = static_cast<WhileStatement*>(node);
        scan_for_var_declarations(while_stmt->get_body(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::DO_WHILE_STATEMENT) {
        DoWhileStatement* do_stmt = static_cast<DoWhileStatement*>(node);
        scan_for_var_declarations(do_stmt->get_body(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::WITH_STATEMENT) {
        WithStatement* with_stmt = static_cast<WithStatement*>(node);
        scan_for_var_declarations(with_stmt->get_body(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::TRY_STATEMENT) {
        TryStatement* try_stmt = static_cast<TryStatement*>(node);
        scan_for_var_declarations(try_stmt->get_try_block(), ctx, param_env);
        if (try_stmt->get_catch_clause()) scan_for_var_declarations(try_stmt->get_catch_clause(), ctx, param_env);
        if (try_stmt->get_finally_block()) scan_for_var_declarations(try_stmt->get_finally_block(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::SWITCH_STATEMENT) {
        SwitchStatement* sw = static_cast<SwitchStatement*>(node);
        for (const auto& c : sw->get_cases()) {
            for (const auto& s : static_cast<CaseClause*>(c.get())->get_consequent()) {
                scan_for_var_declarations(s.get(), ctx, param_env);
            }
        }
    }
    else if (node->get_type() == ASTNode::Type::LABELED_STATEMENT) {
        LabeledStatement* lbl = static_cast<LabeledStatement*>(node);
        scan_for_var_declarations(lbl->get_statement(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::FOR_IN_STATEMENT) {
        ForInStatement* forin = static_cast<ForInStatement*>(node);
        if (forin->get_left()) scan_for_var_declarations(forin->get_left(), ctx, param_env);
        scan_for_var_declarations(forin->get_body(), ctx, param_env);
    }
    else if (node->get_type() == ASTNode::Type::FOR_OF_STATEMENT) {
        ForOfStatement* forof = static_cast<ForOfStatement*>(node);
        if (forof->get_left()) scan_for_var_declarations(forof->get_left(), ctx, param_env);
        scan_for_var_declarations(forof->get_body(), ctx, param_env);
    }
}

Position Function::body_start_position() const {
    return executable_ ? executable_->body_start() : Position(1, 1, 0);
}

}

namespace Quanta {

namespace {
// Where a host's stand-in can be: an ordinary object or one of the host's own. Not a proxy, whose traps are the script's, nor a module
// namespace (a deferred one is evaluated by having its keys or properties looked at, which preventExtensions and the others here must not do),
// nor any other exotic object of the engine's.
bool may_hold_lazy_stub(const Object* obj) {
    if (!obj || !Function::any_lazy_stub()) return false;
    const Object::ObjectType type = obj->get_type();
    if (type == Object::ObjectType::Proxy) return false;
    if (type == Object::ObjectType::Custom)
        return static_cast<const CustomObjectBase*>(obj)->get_custom_kind() == CustomObjectBase::CustomKind::Host;
    return true;
}
}

bool Function::materialize_lazy_stub(Context& ctx, Object* obj, const std::string& key) {
    if (!may_hold_lazy_stub(obj)) return true;
    PropertyDescriptor d = obj->get_property_descriptor(key);
    if (!d.is_accessor_descriptor()) return true;
    Object* getter = d.get_getter();
    if (!getter || !getter->is_function() || !static_cast<Function*>(getter)->is_lazy_stub()) return true;
    // (Given itself as its one argument, which a [[Get]] never passes: the stand-in makes the real property and reads nothing, whose getter might
    // not accept `obj` as its receiver.)
    Function* stub = static_cast<Function*>(getter);
    stub->call(ctx, {Value(stub)}, Value(obj));
    return !ctx.has_exception();
}

bool Function::materialize_lazy_stubs(Context& ctx, Object* obj) {
    if (!may_hold_lazy_stub(obj)) return true;
    for (const std::string& key : obj->get_own_property_keys()) {
        if (!materialize_lazy_stub(ctx, obj, key)) return false;
    }
    return true;
}

}  // namespace Quanta
