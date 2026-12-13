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

Function::~Function() {
    if (!instance_data_) return;
    if (is_native_) delete static_cast<NativeFunctionData*>(instance_data_);
    else delete static_cast<NonNativeInstanceData*>(instance_data_);
}

void Function::setup_mapped_arguments(Context& fn_ctx, std::span<const Value> args, Object* arguments_obj) {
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
    Environment* env_ptr = capture_closure_environment(&fn_ctx);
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
    auto arguments_obj = ObjectFactory::create_array(args.size());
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
    for (size_t i = 0; i < args.size(); i++) {
        if (!plain_elements && i < map_count_pre && param_gets_mapped_accessor(param_names, i)) continue; // will be set via accessor
        arguments_obj->set_element(i, args[i]);
    }
    {
        // Stop being an Array first: an array's length is virtual and reads as
        // non-configurable, so installing the configurable one Arguments needs
        // would be rejected as an attempt to relax it.
        arguments_obj->set_type(Object::ObjectType::Arguments);
        arguments_obj->remove_own_property("length");
        PropertyDescriptor len_desc(Value(static_cast<double>(args.size())),
            static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));
        arguments_obj->set_property_descriptor("length", len_desc);
    }
    // ES5: Arguments object [[Class]] is "Arguments"
    arguments_obj->set_type(Object::ObjectType::Arguments);
    // Arguments should inherit from Object.prototype, not Array.prototype
    Object* obj_proto = ObjectFactory::get_object_prototype();
    if (obj_proto) {
        arguments_obj->initialize_prototype(obj_proto);
    }

    {
        PropertyDescriptor iter_desc(arr_iter_fn,
            static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));
        iter_desc.set_enumerable(false);
        arguments_obj->set_property_descriptor(Symbol::ITERATOR, iter_desc);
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
        arguments_obj->set_property_descriptor("callee", callee_desc);
        // 'caller' is NOT added as own property in strict mode (ES2017 spec)
    } else {
        // ES5 10.6 step 13.a: callee is {writable:true, enumerable:false, configurable:true}
        PropertyDescriptor callee_desc(Value(this), PropertyAttributes::BuiltinFunction);
        arguments_obj->set_property_descriptor("callee", callee_desc);
    }
    return arguments_obj;
}

bool Function::has_closure_props() const {
    return has_closure_props_hint_;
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

// The register-mode body call_default_impl takes once its gate is open, on its
// own so the call handlers can reach it without going through the general
// entry's checks and frame. The caller has established the gate and holds the
// call-stack frame.
//
// This is the call that writes nothing to the caller's Context: a plain
// function whose strictness is the caller's, that does not read `this` and is
// not an arrow. Those identity fields live in packed bit-fields, where saving
// and restoring five of them around every call cost about thirty instructions
// -- more than the checks that prove none of them changes -- so the general
// form below is reached only by the calls that do change one.
Value Function::call_gated(Context& ctx, std::span<const Value> args, Value this_value) {
    if (Realm* foreign = foreign_realm(); UNLIKELY_NATIVE(foreign)) {
        return call_gated_in_realm(foreign, ctx, args, this_value);
    }
    if (UNLIKELY_NATIVE(&ctx == g_borrowed_ctx)) {
        return call_default_impl(ctx, args, this_value, nullptr, /*own_context=*/true);
    }
    const FunctionExecutable& exe = *executable_;
    // `this` can go through untouched when the body reads it from the frame
    // (Op::LdaThis) and nothing needs it re-bound: a strict callee takes it as
    // it is, a sloppy one only when it is already an object -- boxing a
    // primitive or substituting the global object is the general form's job.
    // A body that reaches `this` through the Context instead (super) needs it
    // written there, which is also the general form's.
    const bool callee_strict = is_strict_ || exe.fast_strict;
    // An arrow has no `this` of its own -- the one it was created with stands in for the receiver -- and no
    // new.target unless it captured one; with neither of those in play it is called like any other function.
    // (A method that reads super only through its home object and the frame's `this` -- super.x, super[k] -- runs here too: see super_frame_ok.)
    if (UNLIKELY_NATIVE((exe.fast_uses_super && !(class_slots().home_object && !is_arrow_ && !is_class_constructor_ && exe.fast_no_closures &&
                                                   !exe.bytecode_chunk->super_via_ctx && !exe.bytecode_chunk->has_nested_closures &&
                                                   !exe.bytecode_chunk->needs_own_context)) ||
                        ctx.this_needs_super() ||
                        (is_arrow_ ? has_internal_slot(kArrowNewTargetKey)
                                   : (exe.fast_uses_this && !callee_strict &&
                                      !this_value.is_object() && !this_value.is_function())))) {
        return call_gated_general(ctx, args, this_value);
    }
    if (is_arrow_ && exe.fast_uses_this && has_arrow_this_) this_value = arrow_this_;
    Environment* outer_env = get_closure_environment();
    if (!outer_env && closure_context_) outer_env = closure_context_->get_lexical_environment();
    if (!outer_env) outer_env = ctx.get_lexical_environment();
    // See call_gated_general for why only a chunk that can create a closure marks.
    if (outer_env && !exe.fast_no_closures) outer_env->mark_escaped();
    VM::CallInfo call_info;
    call_info.lexical_environment_ = outer_env;
    call_info.variable_environment_ = outer_env;
    Context* prev_context = Object::current_context_;
    Object::current_context_ = &ctx;
    // A callee of the other strictness (a class method called from sloppy code) runs with the context's flag switched, and the caller's is put back after it.
    struct StrictSwap {
        Context& c; bool saved; bool on;
        ~StrictSwap() { if (on) c.set_strict_mode(saved); }
    } swap{ctx, ctx.is_strict_mode(), ctx.is_strict_mode() != callee_strict};
    if (UNLIKELY_NATIVE(swap.on)) ctx.set_strict_mode(callee_strict);
    Value vm_result = VM::run_register_call(*exe.bytecode_chunk, ctx, args, &this_value, this, &call_info);
    Object::current_context_ = prev_context;
    if (ctx.has_exception()) return Value();
    return vm_result;
}

// The general form of call_gated: saves and restores every per-call identity
// field of the caller's Context, and handles `this`, arrows and strictness.
Value Function::call_gated_general(Context& ctx, std::span<const Value> args, Value this_value) {
    // 10.2.1.1 PrepareForOrdinaryCall: the callee runs in its own realm. Almost
    // every call finds it already current, which is the one compare this costs.
    if (Realm* foreign = foreign_realm(); UNLIKELY_NATIVE(foreign)) {
        return call_gated_in_realm(foreign, ctx, args, this_value);
    }
    if (UNLIKELY_NATIVE(&ctx == g_borrowed_ctx)) {
        return call_default_impl(ctx, args, this_value, nullptr, /*own_context=*/true);
    }
    // Runs directly on the caller's own ctx instead of a freshly
    // pool-acquired one. Native
    // code (promise reactions, job queues) that captures ctx is still
    // safe -- exposed_to_escape()/ContextSurvivorGuard key off the
    // Context object itself, not off how many pool-acquire-skipping
    // fast_gate frames sit between the capture site and whichever
    // ancestor frame actually owns/releases it (verified against
    // Collector.cpp's root walk and CallContextPool::release before
    // this stage shipped).
    Environment* outer_env = get_closure_environment();
    if (!outer_env && closure_context_) outer_env = closure_context_->get_lexical_environment();
    if (!outer_env) outer_env = ctx.get_lexical_environment();
    // The chain can outlive this call for the same reason the context
    // can -- but only if something in THIS call's own execution could
    // hand out a reference to it that survives the call, which is
    // exactly what creating a closure does (capture_closure_environment).
    // A chunk that never emits Op::CreateClosure on any branch cannot do
    // that no matter which branch runs, so the mark (and the outer-chain
    // walk it can trigger the first time) is skipped entirely. Most
    // closures already had this same chain marked once, at their OWN
    // creation, via this same mechanism -- so even the common case where
    // this executable's chunk isn't closure-free only ever repeats an
    // already-amortized O(1) check here, never redoes real work.
    if (outer_env && !executable_->fast_no_closures) outer_env->mark_escaped();
    // CallInfo is the ONLY carrier of this call's own environment now --
    // ctx's own lexical_environment_/variable_environment_ fields are
    // never written here, so they still hold whatever the CALLER had,
    // exactly as they should (this is the caller's own live object).
    VM::CallInfo call_info;
    call_info.lexical_environment_ = outer_env;
    call_info.variable_environment_ = outer_env;

    // ctx is the caller's own shared object now, not a throwaway --
    // every per-call identity field this call is about to write has to
    // be saved here and restored after VM::run returns, or it leaks
    // into the caller. (super_called_ is the one deliberate exception,
    // see its own restore-less write below.)
    // This call's own state: what it starts from is the caller's, what it changes is gone when it returns, however it returns.
    CallStateScope call_scope(ctx);
    // ctor_ok above already proves THIS call's own body is never a
    // this-needing-super derived constructor -- but ctx may still be a
    // derived constructor's own Context, mid-super-call (this is exactly
    // that base-class constructor's fast_gate call, reached through
    // perform_super_call sharing the derived constructor's ctx). Op::LdaThis
    // reads ctx.this_needs_super() unconditionally on every `this` access,
    // with no per-callee distinction -- left true here, this call's own
    // harmless `this.x = ...` would wrongly fail the derived class's own
    // pending-super check. Force false for this call's own duration, restore
    // the caller's real value after (same pattern as every other per-call
    // identity field above).
    ctx.set_this_needs_super(false);

    // reset_for_call used to clear this as part of its bulk field
    // reset -- there is no reset now, so a plain function call (the
    // overwhelming majority of fast-gate traffic) must not pay a
    // write it doesn't need; only an actual arrow does.
    if (is_arrow_) ctx.set_arrow_function_context(true);
    // The callee's own strictness, either way: a sloppy function called from strict code ran with the caller's flag and so got an undefined `this`
    // where OrdinaryCallBindThis gives it the global object. (The caller's is put back when the call returns.)
    if (const bool callee_strict = is_strict_ || executable_->fast_strict; callee_strict != ctx.is_strict_mode()) ctx.set_strict_mode(callee_strict);
    // is_in_constructor_call_/new_target_ need no copy here any more:
    // ctx IS the object Function::construct() already set them on
    // before this call was ever reached (or left alone for a plain
    // call), so they are already correct without a self-to-self copy.
    // An arrow has no new.target of its own -- instantiate_closure stamped
    // the enclosing one onto it at closure-creation time (see
    // __arrow_new_target__'s write site), and reading it back here is the
    // other half call_tree_walker does for its own per-call context. This
    // temporarily overrides whatever new.target is currently active on
    // ctx on purpose: an arrow's own captured value, not the caller's
    // ambient one, is what a nested `new.target` inside it must see --
    // restored below once the call returns.
    // has_internal_slot/get_internal_slot rather than has_own_property/
    // get_property: the latter pair walks the shape and (on a miss, the
    // overwhelming common case -- most arrows never capture a
    // constructor's new.target at all) the descriptor map too, on every
    // single call. An internal slot is a 1-2 entry inline scan behind a
    // lazily-allocated pointer that a plain arrow never even allocates.
    if (is_arrow_ && has_internal_slot(kArrowNewTargetKey)) {
        ctx.set_new_target(get_internal_slot(kArrowNewTargetKey));
    }

    Value fast_this = this_value;
    // Skipped entirely when the body cannot observe `this` through
    // Op::LdaThis, which is the only reader most calls here have. A
    // super.x/super[expr] read is the exception: super_get_on calls its
    // accessor with ctx.get_binding("this"), which answers from this
    // context's own this_value_ regardless of how `this` got here --
    // unrelated to (and not covered by) Op::LdaThis's own register-frame
    // caching. That read was never reachable from this path before a
    // method's own super.x stopped forcing env_mode, so this context's
    // this_value_ was never set for the primitive case: only the
    // boxed-or-object branch below used to write it, via
    // set_this_binding.
    if (executable_->fast_uses_this) {
        if (is_arrow_) {
            // Own, not inherited: ArrowFunctionExpression::evaluate stamps
            // these markers on the arrow itself, so asking has_property here
            // only bought a walk up to Function.prototype and Object.prototype
            // on every call.
            if (has_arrow_this_) fast_this = arrow_this_;
        } else if (!ctx.is_strict_mode()) {
            if (this_value.is_undefined() || this_value.is_null()) {
                // OrdinaryCallBindThis's global-this substitution needs THIS
                // function's own realm -- ctx is the caller's shared object
                // here (this register-mode gate's whole point is skipping a
                // fresh Context), so a cross-realm call must ask
                // closure_context_ directly. Same fix as call_default_impl's
                // fast_no_closures path.
                Object* global = nullptr;
                if (Engine::multi_engine() && closure_context_ && closure_context_ != &ctx) {
                    global = closure_context_->get_global_this();
                }
                if (!global) global = ctx.get_global_this();
                if (global) fast_this = Value(global);
            } else if (!this_value.is_object() && !this_value.is_function()) {
                // box_primitive_this_sloppy's own first check is exactly this --
                // skip the cross-TU call for the common already-object `this`
                // (every ordinary method call), not just primitives. ToObject
                // must produce a wrapper from THIS function's own realm (see
                // the global-this substitution above for why ctx isn't it).
                Context& box_ctx = (Engine::multi_engine() && closure_context_ && closure_context_ != &ctx)
                    ? *closure_context_ : ctx;
                fast_this = ObjectFactory::box_primitive_this_sloppy(box_ctx, this_value);
            }
        }
        // Strict-mode primitive `this` (a class method's super.x read,
        // called with a primitive receiver) reaches here unboxed by
        // design -- set_this_value takes it as-is, the same as
        // set_this_binding always did for the object case (it is
        // this_value_ = Value(obj) under its own name).
        ctx.set_this_value(fast_this);
    }

    // No ExecContextScope here: ctx is the caller's own object, and the
    // caller -- being mid-execution, making this very call -- already
    // has an ancestor ExecContextScope open on the stack for as long as
    // this nested call runs (Collector.cpp's root walk traces every
    // scope on that chain, not just the innermost).
    Context* prev_context = Object::current_context_;
    Object::current_context_ = &ctx;
    Value vm_result = VM::run_register_call(*executable_->bytecode_chunk, ctx, args, &fast_this, this, &call_info);
    Object::current_context_ = prev_context;
    // Only reachable at all when this call ran Op::SuperCall, which the
    // parser accepts nowhere but a derived constructor's own body or an
    // arrow nested inside one -- and ctor_ok above already excludes a
    // derived constructor from this path, so is_arrow_ is the only way
    // in. An arrow that escapes its constructor (stashed in a variable,
    // called later, the shape this guards) needs the same propagation
    // the general path gives it: closure_context_ is the constructor's
    // OWN Context, the one every later standalone call of this arrow
    // re-reads this_needs_super() from, and nothing else ever clears it.
    // ctx.was_super_called() itself is deliberately NOT restored below --
    // it always propagated outward to whatever the caller's own context
    // was (the two were already the same kind of write before this
    // stage, just onto a separate fast_ctx object read back through
    // ctx.set_super_called(true) right here); ctx now IS that object,
    // so leaving the write in place reproduces the exact same behavior.
    if (ctx.was_super_called() && is_arrow_ && closure_context_ && closure_context_->this_needs_super()) {
        closure_context_->set_super_called(true);
        closure_context_->set_this_needs_super(false);
    }


    if (ctx.has_exception()) {
        return Value();
    }
    return vm_result;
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
    // The one way in that the interpreter's own calls use; what it does not take goes on through the gates.
    if (!constructing) {
        Value result;
        if (VM::gate_call_stackless(ctx, this, this_value, args.data(), static_cast<uint32_t>(args.size()), result)) return result;
    }
    CallStackFrameGuard frame_guard(stack, &ctx.get_current_filename(), this);
    return call_gated(ctx, args, this_value);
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
    std::optional<ValueVectorRoot> args_root;
    if (args_vec) args_root.emplace(args_vec);
    // Consumed immediately so a nested call triggered from inside this invocation
    // (e.g. a native function calling another function) doesn't inherit it.
    bool is_construct_invocation = ctx.consume_pending_construct_call();
    std::optional<CallStateScope> no_new_target;      // (as in call_fast_gate)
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

    // Register-mode fast call: a compiled chunk with no env-resident names
    // needs no per-call Environment (every binding insert is already skipped)
    // and no heap Context / survivor-pool bookkeeping -- a stack Context
    // pointing straight at the captured chain suffices.
    // A class constructor is allowed in as long as it is a base class: a
    // derived one needs the this-TDZ and super bookkeeping the full path sets
    // up. The [[HomeObject]]/private-brand bindings the full path also creates
    // cannot be missed here, because `super`, a private name and a direct eval
    // each force env_mode, which this same condition already excludes.
    bool ctor_ok = !is_class_constructor_ || !is_derived_ctor();
    if (executable_ && executable_->fast_gate && ctor_ok && !own_context &&
        !(is_arrow_ && closure_context_ && closure_context_->this_needs_super())) {
        return call_gated(ctx, args, this_value);
    }

    // Environment-mode functions take the general path today only because the
    // register-mode gate excludes them, not because they need any of what that
    // path does: the context still has to be built and own an Environment, but
    // the prologue around it -- parameter objects, the strict directive scan,
    // new.target and arrow bookkeeping, the closure-property sweep, the class
    // slots, the self-name and arguments questions -- is either decl-site
    // constant or does not apply. Everything that is not constant is a term of
    // this gate, so entering here means the general path would have done
    // exactly what follows.
    if (executable_ && executable_->fast_env_gate && !is_arrow_ &&
        !is_class_constructor_ &&
        !(ctx.is_in_constructor_call() && !ctx.get_new_target().is_undefined())) {
        const ClassSlots& slots = class_slots();
        // A method that reaches `super` was kept out of here for as long as
        // nothing in this path created the bindings its opcodes resolve
        // through -- not because the path could not serve it. It builds a
        // per-call Environment already, which is the only thing those
        // bindings need, so they are written into it below exactly as the
        // general path writes them into its own. Private brands stay out:
        // the general path only binds those for a body a direct eval can
        // reach, which is a question this gate does not ask.
        // fast_shared_ctx means nothing this chunk makes holds the Context it
        // ran on (BytecodeChunk::shares_caller_context): a closure it creates
        // keeps the call's environment and its realm's global Context
        // (instantiate_closure, ctx_is_borrowed), which is what lets a call
        // that creates closures skip the Context a call of its own would
        // need. capture_closure_environment marks the environment referenced
        // or escaped at the point a closure actually takes it, not on a
        // decision made here. That is exactly why ctx is never mutated
        // below: frame_lexical_env/frame_variable_env (via call_info) are
        // what every env-reading opcode -- including CreateClosure/
        // DeclareFunction's own swap -- resolves the live environment
        // through now, so this call never needs to be the one Context
        // currently "is". No CallContextPool::acquire, no ExecContextScope:
        // ctx is the caller's own shared object, same as call_gated.
        // A closure made here is the one thing that reads more of ctx than the
        // call's own environment: an arrow takes the enclosing new.target and
        // class-field-init state off it at creation. A fresh Context says
        // neither, the borrowed one would repeat whatever an ancestor left.
        if (!slots.private_brands && executable_->fast_shared_ctx && !own_context &&
            (executable_->fast_no_closures ||
             (ctx.get_new_target().is_undefined() && !ctx.is_in_class_field_init()))) {
            Environment* outer_env = get_closure_environment();
            if (!outer_env && closure_context_) outer_env = closure_context_->get_lexical_environment();
            if (!outer_env) outer_env = ctx.get_lexical_environment();
            if (is_param_default()) {
                Environment* walk = outer_env;
                while (walk && walk->get_type() == Environment::Type::Declarative) {
                    if (!walk->get_outer()) break;
                    walk = walk->get_outer();
                }
                if (walk && walk->get_type() != Environment::Type::Declarative) outer_env = walk;
            }
            // Same condition as the env_ctx-acquiring path below: only a chunk
            // that can hand out a closure can make this chain outlive the call.
            if (outer_env && !executable_->fast_no_closures) outer_env->mark_escaped();
            Environment* call_env = Environment::create(Environment::Type::Function, outer_env, 0, 1);

            VM::CallInfo call_info;
            call_info.lexical_environment_ = call_env;
            call_info.variable_environment_ = call_env;

            // ctx is the caller's own shared object now, not a throwaway --
            // save/restore exactly call_gated's own list, minus the two
            // terms this gate's own preconditions already rule out
            // (is_arrow_function_context_: this gate requires !is_arrow_;
            // new_target_: this gate requires ctx not be mid-constructor-call
            // with a defined new_target) -- same reasoning call_gated gives
            // for skipping those same two. this_needs_super is NOT saved/
            // forced-false/restored here, unlike call_gated's own list: ctx
            // is shared with whatever ancestor call put a real derived
            // constructor's pending-super state there, and forcing it false
            // for this call's own duration is visible to anything invoked
            // from within this call's body that reads the SAME Context object
            // (a callback parameter that turns out to be an arrow whose own
            // closure_context_ IS that constructor's Context -- see
            // h_gen_LdaThis's own comment on the call_info&&env_mode skip,
            // which is what makes leaving this field alone here safe: this
            // frame's own `this` reads never consult it at all now).
            bool saved_strict = ctx.is_strict_mode();
            Value saved_this_value = ctx.get_this_value();
            // Set unconditionally (call_gated's own list only sets true, see
            // its identical-looking line) -- ctx is shared here, so a NON-
            // strict callee that only ever forced true would silently
            // inherit whatever an ancestor call still executing left set,
            // e.g. a strict class method's own force-true still in effect
            // while it's mid-call to a plain callback parameter. That
            // wrongly strict reading feeds this call's own sloppy-mode
            // `this` substitution just below, among other strict-mode
            // checks this call's body makes.
            ctx.set_strict_mode(is_strict_ || executable_->fast_strict);

            // __home_object__ written straight into call_env -- Context::
            // create_binding for a non-"this" name is itself only a call to
            // variable_environment_->create_binding, so this is that same
            // call with the middleman removed, not a different path.
            if (slots.home_object) {
                static const std::string* const k_home_object = Shape::intern("__home_object__");
                call_env->create_binding_interned(k_home_object, Value(slots.home_object), false, true);   // deletable, as create_binding made it
            }

            Value actual_this = this_value;
            if (!ctx.is_strict_mode()) {
                if (this_value.is_undefined() || this_value.is_null()) {
                    // OrdinaryCallBindThis's global-this substitution needs THIS
                    // function's own realm, not the caller's -- ctx is reused
                    // here (this gate's whole point is skipping a fresh Context),
                    // so a cross-realm call must ask closure_context_ directly
                    // rather than the shared ctx it would otherwise read.
                    Object* global = nullptr;
                    if (Engine::multi_engine() && closure_context_ && closure_context_ != &ctx) {
                        global = closure_context_->get_global_this();
                    }
                    if (!global) global = ctx.get_global_this();
                    if (global) actual_this = Value(global);
                } else if (!this_value.is_object() && !this_value.is_function()) {
                    // ToObject must produce a wrapper from THIS function's own
                    // realm -- same reasoning as the global-this substitution above.
                    Context& box_ctx = (Engine::multi_engine() && closure_context_ && closure_context_ != &ctx)
                        ? *closure_context_ : ctx;
                    actual_this = ObjectFactory::box_primitive_this_sloppy(box_ctx, this_value);
                }
            }
            // Context::create_binding("this", ...) is itself only
            // this_value_ = value (see its own definition) -- this is that,
            // not a different path either.
            ctx.set_this_value(actual_this);
            Context* prev_context = Object::current_context_;
            Object::current_context_ = &ctx;
            Environment* final_env = nullptr;
            Value vm_result = VM::run(*executable_->bytecode_chunk, ctx, args, nullptr, this,
                                       nullptr, &call_info, &final_env);
            Object::current_context_ = prev_context;

            bool had_exception = ctx.has_exception();

            ctx.set_strict_mode(saved_strict);
            ctx.set_this_value(saved_this_value);

            // Context::release_owned_env's own logic (Context.cpp), walking
            // final_env (what VM::run handed back -- deeper than call_env
            // only if the call returned/threw out of a still-open block
            // scope) down to call_env instead of ctx's own fields, since ctx
            // never pointed at either. was_super_called()/__super__ have no
            // equivalent check here: unreachable for the same reason the
            // env_ctx-acquiring path below gives (is_class_constructor_ and
            // is_arrow_ are both excluded by this gate's own condition).
            for (Environment* e = final_env; e && e != call_env; ) {
                Environment* outer = e->get_outer();
                if (!e->is_escaped()) Collector::release_env(e);
                else if (Engine* eng = ctx.get_engine()) eng->add_survivor_environment(e);
                e = outer;
            }
            if (!call_env->is_escaped()) {
                Collector::release_env(call_env);
            } else if (Engine* eng = ctx.get_engine()) {
                eng->add_survivor_environment(call_env);
            }

            if (had_exception) {
                return Value();
            }
            return vm_result;
        }
        if (!slots.private_brands) {
            Engine* env_engine = ctx.get_engine();
            // global_object_/builtins_root_ (see reset_for_call) must come from
            // THIS function's own realm, not the caller's -- same reasoning as
            // create_function_context's identical fix.
            Context& env_ctx = *CallContextPool::acquire(env_engine, closure_context_ ? closure_context_ : &ctx);
            struct PoolRelease {
                Context* c; Engine* e;
                ~PoolRelease() { CallContextPool::release(c, e); }
            } env_release{&env_ctx, env_engine};
            // What create_function_context builds around the context: the
            // scope the closure was created in, and a fresh Environment of
            // this call's own hanging off it.
            Environment* outer_env = get_closure_environment();
            if (!outer_env && closure_context_) outer_env = closure_context_->get_lexical_environment();
            if (!outer_env) outer_env = ctx.get_lexical_environment();
            if (is_param_default()) {
                Environment* walk = outer_env;
                while (walk && walk->get_type() == Environment::Type::Declarative) {
                    if (!walk->get_outer()) break;
                    walk = walk->get_outer();
                }
                if (walk && walk->get_type() != Environment::Type::Declarative) outer_env = walk;
            }
            // The chain can outlive this call: a closure made inside it keeps
            // pointing here after the call returns -- but only a chunk that
            // actually emits Op::CreateClosure on some branch can ever make
            // that happen (see the identical reasoning on the fast_ctx path
            // above). call_env below is a fresh, per-call Environment either
            // way; its own escape is decided separately, at whichever
            // Op::CreateClosure execution (if any) captures it.
            if (outer_env && !executable_->fast_no_closures) outer_env->mark_escaped();
            Environment* call_env = Environment::create(Environment::Type::Function, outer_env, 0, 2);
            env_ctx.set_lexical_environment(call_env);
            env_ctx.set_variable_environment(call_env);
            env_ctx.set_owned_env(call_env);
            ExecContextScope gc_frame(&env_ctx);
            // No set_arrow_function_context call needed here: this gate
            // already requires !is_arrow_ (see its own condition above), and
            // reset_for_call already cleared the bit -- writing false over
            // false was pure redundant bitfield read-modify-write.
            if (is_strict_ || executable_->fast_strict) env_ctx.set_strict_mode(true);
            // __home_object__ is what Op::GetSuper's fallback needs: the gate
            // above already excludes a constructor, so `owner` (this very
            // Function, passed through the VM frame) resolves every super.x
            // in this body's own bytecode straight from class_slots(), no
            // lookup involved -- this binding exists only for an ARROW
            // nested inside, whose own frame has no home object of its own
            // and walks the chain to find this one instead.
            if (slots.home_object) {
                static const std::string* const k_home_object = Shape::intern("__home_object__");
                call_env->create_binding_interned(k_home_object, Value(slots.home_object), false, true);   // deletable, as create_binding made it
            }
            // __super__/__super_is_static__/__super_is_null__ back a super(...)
            // CALL, which only Op::SuperCall performs and which the parser
            // refuses anywhere but a derived class constructor's own body --
            // impossible here since the gate above already excludes
            // is_class_constructor_. A nested arrow cannot reach one either,
            // for the same syntactic reason, so nothing this call makes can
            // ever read them.

            Value actual_this = this_value;
            if (!env_ctx.is_strict_mode()) {
                if (this_value.is_undefined() || this_value.is_null()) {
                    if (Object* global = env_ctx.get_global_this()) actual_this = Value(global);
                } else if (!this_value.is_object() && !this_value.is_function()) {
                    actual_this = ObjectFactory::box_primitive_this_sloppy(env_ctx, this_value);
                }
            }
            if (actual_this.is_object() || actual_this.is_function()) {
                env_ctx.set_this_binding(actual_this.is_object() ? actual_this.as_object()
                                                                 : actual_this.as_function());
            }
            env_ctx.set_this_value(actual_this);   // what create_binding("this", ...) does

            Context* prev_context = Object::current_context_;
            Object::current_context_ = &env_ctx;
            Value vm_result = VM::run(*executable_->bytecode_chunk, env_ctx, args, nullptr, this);
            Object::current_context_ = prev_context;

            if (env_ctx.was_super_called()) {
                ctx.set_super_called(true);
                if (env_ctx.last_super_override()) {
                    ctx.set_last_super_override(env_ctx.last_super_override());
                    ctx.set_last_super_override_needs_reparent(env_ctx.last_super_override_needs_reparent());
                }
            }
            if (env_ctx.has_exception()) {
                ctx.throw_exception(env_ctx.get_exception(), true);
                return Value();
            }
            return vm_result;
        }
    }

    // A derived class constructor whose compiled body makes no closure, reads no `arguments` and has nothing the general path
    // would bind beyond the super bindings: the same call as call_tree_walker below makes, on a pooled Context and one
    // Environment instead of a heap Context with a survivor guard around it.
    {
        static const bool disabled = std::getenv("QUANTA_NO_FAST_CTOR") != nullptr;
        if (!disabled && is_class_constructor_ && !is_arrow_ && !own_context && executable_ && !executable_->vm_incompatible &&
            executable_->bytecode_chunk && executable_->fast_no_closures && executable_->closure_props_state == 0 &&
            executable_->self_name_state >= 0 && executable_->self_name_state != 1 && is_derived_ctor() && !is_default_ctor() &&
            !is_field_initializer() && !is_param_default() && !executable_->bytecode_chunk->needs_arguments &&
            executable_->strict_directive_state >= 0 && ctx.is_in_constructor_call() && this_value.is_object()) {
            const ClassSlots& slots = class_slots();
            if (!slots.private_brands) {
                Engine* env_engine = ctx.get_engine();
                Context& env_ctx = *CallContextPool::acquire(env_engine, closure_context_ ? closure_context_ : &ctx);
                struct PoolRelease {
                    Context* c; Engine* e;
                    ~PoolRelease() { CallContextPool::release(c, e); }
                } env_release{&env_ctx, env_engine};
                Environment* outer_env = get_closure_environment();
                if (!outer_env && closure_context_) outer_env = closure_context_->get_lexical_environment();
                if (!outer_env) outer_env = ctx.get_lexical_environment();
                if (outer_env && !executable_->fast_no_closures) outer_env->mark_escaped();
                Environment* call_env = Environment::create(Environment::Type::Function, outer_env, 0, 3);
                env_ctx.set_lexical_environment(call_env);
                env_ctx.set_variable_environment(call_env);
                env_ctx.set_owned_env(call_env);
                ExecContextScope gc_frame(&env_ctx);
                env_ctx.set_strict_mode(true);
                if (!ctx.get_new_target().is_undefined()) env_ctx.set_new_target(ctx.get_new_target());
                env_ctx.set_this_binding(this_value.as_object());
                env_ctx.set_this_needs_super(true);
                env_ctx.set_super_called(false);
                env_ctx.set_this_value(this_value);   // what create_binding("this", ...) does
                // The order the general path binds them in: the compiler laid the environment's slots out for it.
                static const std::string* const k_home_object = Shape::intern("__home_object__");
                static const std::string* const k_super = Shape::intern("__super__");
                static const std::string* const k_super_is_static = Shape::intern("__super_is_static__");
                static const std::string* const k_super_is_null = Shape::intern("__super_is_null__");
                if (slots.home_object) call_env->create_binding_interned(k_home_object, Value(slots.home_object), false);
                if (slots.super_ctor) {
                    call_env->create_binding_interned(k_super, Value(slots.super_ctor), false);
                    if (slots.is_static_method) call_env->create_binding_interned(k_super_is_static, Value(true), false);
                }
                if (slots.super_is_null) call_env->create_binding_interned(k_super_is_null, Value(true), false);
                if (executable_->self_name_state == 1) env_ctx.create_binding(get_name(), Value(this), false);

                Context* prev_context = Object::current_context_;
                Object::current_context_ = &env_ctx;
                Value vm_result = VM::run(*executable_->bytecode_chunk, env_ctx, args, nullptr, this);
                Object::current_context_ = prev_context;

                if (env_ctx.was_super_called()) {
                    ctx.set_super_called(true);
                    if (env_ctx.last_super_override()) {
                        ctx.set_last_super_override(env_ctx.last_super_override());
                        ctx.set_last_super_override_needs_reparent(env_ctx.last_super_override_needs_reparent());
                    }
                }
                if (env_ctx.has_exception()) {
                    ctx.throw_exception(env_ctx.get_exception(), true);
                    return Value();
                }
                if (vm_result.is_undefined()) {
                    Object* final_this = env_ctx.get_this_binding();
                    if (final_this && final_this != this_value.as_object()) return Value(final_this);
                }
                return vm_result;
            }
        }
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

Value Function::call_gated_in_realm(Realm* realm, Context& ctx, std::span<const Value> args,
                                    Value this_value) {
    RealmScope scope(realm);
    return call_default_impl(ctx, args, this_value, nullptr, /*own_context=*/true);
}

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
            executable_->bytecode_chunk =
                BytecodeCompiler::compile(ast, executable_->param_list(), /*suspendable=*/false, is_arrow_,
                                          is_strict_ || executable_->fast_strict,
                                          /*env_bound=*/nullptr, outer_with,
                                          /*allow_arguments=*/false,
                                          executable_->body_scope_info(),
                                          executable_->outer_scope_chain,
                                          executable_->needs_self_binding,
                                          &hazards);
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
            if (function_context.was_super_called()) {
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
    if (construct_slot_hint <= 12) {
        new_object = ObjectFactory::create_object_with_slots((construct_slot_hint + 1) & ~1u);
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
    if (construct_slot_hint <= 12) {
        new_object = ObjectFactory::create_object_with_slots((construct_slot_hint + 1) & ~1u);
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
    if (construct_slot_hint <= 12) {
        // Rounded to the cell size class the hint actually needs, not
        // straight to 4 -- see Op::CreateObject's own version of this for
        // the size-class math (this hint is adaptive, learned from the
        // previous construction, so it undershoots even less often than a
        // literal's static count does).
        new_object = ObjectFactory::create_object_with_slots((construct_slot_hint + 1) & ~1u);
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
    const uint32_t slots = shape->slot_count();
    if (slots > get_construct_slot_hint()) set_construct_slot_hint(slots);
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
