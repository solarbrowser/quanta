/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/engine/HostHooks.h"
#include "quanta/core/runtime/Async.h"
#include <algorithm>
#include <span>
#include "quanta/core/runtime/FiberStackPool.h"
#include <cstdio>
#include <cstdlib>
#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/FiberRegistry.h"
#include "quanta/core/vm/Interpreter.h"
#include "quanta/core/vm/BytecodeCompiler.h"
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/engine/CallStack.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/Generator.h"
#include "quanta/parser/AST.h"
#include "quanta/lexer/Lexer.h"
#include "quanta/parser/Parser.h"
#include <iostream>
#include <chrono>
#include <thread>
#include <cmath>

namespace Quanta {

#if defined(__GLIBCXX__)
// 152, which the heap rounds to its 160 class -- the same cell it filled when
// it also carried a body pointer.
static_assert(sizeof(AsyncGenerator) == 152);
#else
static_assert(sizeof(AsyncGenerator) <= 256);
#endif

void AsyncGenerator::trace(Visitor& v) {
    Object::trace_default(v);
    v.visit_context(get_generator_context());
    v.visit_context(outer_context_);
    v.visit(yield_value_);
    v.visit(return_value_);
    v.visit(exception_value_);
    v.visit(sent_value_);
    v.visit(return_arg_);
    v.visit(await_result_);
    v.visit_object(pending_promise_);
    v.visit_object(owner_fn_);
    for (const auto& req : request_queue_) {
        v.visit(req.value);
        v.visit_object(req.promise);
    }
    if (fiber_) Collector::trace_suspended_fiber(v, *fiber_);
}


constinit thread_local AsyncExecutor* AsyncExecutor::current_ = nullptr;

AsyncExecutor::AsyncExecutor(AsyncFunction* owner_fn,
                              std::unique_ptr<Context> exec_ctx,
                              Promise* outer_promise,
                              Engine* engine)
    : outer_promise_(outer_promise),
      exec_context_owned_(std::move(exec_ctx)),
      exec_context_(exec_context_owned_.get()),
      engine_(engine),
      owner_fn_(owner_fn) {
    start_fiber();
}

AsyncExecutor::AsyncExecutor(std::unique_ptr<BytecodeChunk> module_chunk,
                              Context* module_ctx,
                              Promise* outer_promise,
                              Engine* engine)
    : outer_promise_(outer_promise),
      exec_context_(module_ctx),
      engine_(engine),
      owner_fn_(nullptr),
      module_chunk_(std::move(module_chunk)) {
    if (module_chunk_) {
        module_feedback_root_ = std::make_unique<ChunkFeedbackRoot>(module_chunk_.get());
        module_const_root_ = std::make_unique<ValueArrayRoot>(&module_chunk_->constants);
    }
    start_fiber();
}

void AsyncExecutor::start_fiber() {
    mco_desc desc = mco_desc_init(fiber_entry, STACK_SIZE);
    desc.user_data = this;
    desc.alloc_cb = fiber_alloc_cb;
    desc.dealloc_cb = fiber_dealloc_cb;
    mco_create(&fiber_->co, &desc);
    FiberRegistry::register_fiber(this, static_cast<char*>(fiber_->co->stack_base),
        fiber_->co->stack_size, fiber_.get(), nullptr,
        [this](Visitor& v) {
            v.visit_object(outer_promise_);
            v.visit_context(exec_context_);
            v.visit(await_result_);
            v.visit_object(owner_fn_);
        },
        // Abandoned (its realm was left while it waited): the hold the engine keeps on its context for as long as the body may run is given back.
        [this] { if (!module_chunk_ && exec_context_ && !fiber_->weak_capable) EventLoop::instance().release_context(exec_context_); });
    static const bool strong = std::getenv("QUANTA_STRONG_ASYNC") != nullptr;
    fiber_->weak_capable = !module_chunk_ && !strong;

}

Object* AsyncExecutor::hold_until_resumed(const Promise* awaited) {
    // Only for a promise whose settlers are known to hold it: the engine's own promises are held by pointers the collector
    // does not see in places, which the fiber being a root has covered.
    if (!fiber_->weak_capable || !awaited->settlers_traced()) return nullptr;
    hold_ = new AsyncHold(shared_from_this());
    fiber_->owner_traced = true;
    return hold_;
}

void AsyncExecutor::resumed() {
    fiber_->owner_traced = false;
    hold_ = nullptr;
}

void AsyncExecutor::trace_state(Visitor& v) {
    if (!fiber_->owner_traced) return;   // (running, or waiting for a job: it is a root then)
    v.visit_object(outer_promise_);
    v.visit_context(exec_context_);
    v.visit(await_result_);
    v.visit_object(owner_fn_);
    Collector::trace_suspended_fiber(v, *fiber_);
}

AsyncHold::AsyncHold(std::shared_ptr<AsyncExecutor> executor)
    : CustomObjectBase(ObjectType::Custom), executor_(std::move(executor)) {
    set_custom_kind(CustomKind::AsyncHold);
}

void AsyncHold::trace(Visitor& v) {
    Object::trace_default(v);
    if (executor_) executor_->trace_state(v);
}

void AsyncExecutor::release_fiber() {
    if (!fiber_->co) return;
    FiberRegistry::unregister_fiber(this);
    fiber_roots_forget(*fiber_);
    EnvironmentRoot::purge(fiber_->co->stack_base, static_cast<char*>(fiber_->co->stack_base) + fiber_->co->stack_size);
    mco_destroy(fiber_->co);
    fiber_->co = nullptr;
}

AsyncExecutor::~AsyncExecutor() {
    release_fiber();
}

// Shared by fiber_entry's tail (a real fiber, below) and AsyncFunction::
// call's own fast path for a body proven never to await (no fiber at all --
// see has_await): once the body has run to whatever completion it reached,
// this settles the outer promise from ctx's own exception/return-value
// state the same way either path arrived there.
static void settle_promise_from_context(Context& ctx, Promise* promise) {
    if (ctx.has_exception()) {
        Value exc = ctx.get_exception();
        ctx.clear_exception();
        promise->reject(exc);
    } else if (ctx.has_return_value()) {
        Value ret = ctx.get_return_value();
        ctx.clear_return_value();
        if (AsyncUtils::is_promise(ret)) {
            Promise* p = static_cast<Promise*>(ret.as_object());
            if (p->get_state() == PromiseState::FULFILLED) {
                promise->fulfill(p->take_settled_value());
            } else if (p->get_state() == PromiseState::REJECTED) {
                promise->reject(p->take_settled_value());
            } else {
                promise->fulfill(ret);
            }
        } else {
            promise->fulfill(ret);
        }
    } else {
        // Falling off the end without a `return` resolves to undefined, not the last statement's value.
        promise->fulfill(Value());
    }
}

void AsyncExecutor::fiber_entry(mco_coro* co) {
    auto* self = static_cast<AsyncExecutor*>(mco_get_user_data(co));

    Context* ctx = self->exec_context_;
    try {
        // Asked of the function rather than held: the compiled form below
        // never reads the tree.
        if (self->module_chunk_) {
            // A module body: its bindings are already in the module's own
            // context, and nothing owns the chunk, so it runs ownerless.
            VM::run_suspendable_chunk(*self->module_chunk_, *ctx, nullptr);
        } else if (self->owner_fn_ && self->owner_fn_->has_runnable_body()) {
            // Bindings already live in exec_context_; a delegated await suspends
            // the fiber from inside the VM dispatch loop (see Generator::run_body).
            const BytecodeChunk* chunk = self->owner_fn_ ? self->owner_fn_->get_suspendable_chunk(*ctx) : nullptr;
            if (chunk) {
                Value vm_result = VM::run_suspendable_chunk(*chunk, *ctx, self->owner_fn_);
                if (!vm_result.is_undefined() && !ctx->has_return_value() && !ctx->has_exception()) {
                    ctx->set_return_value(vm_result);
                }
            } else {
                ctx->throw_type_error("Internal: function body could not be compiled");
            }
        }
    } catch (const std::exception& e) {
        if (!ctx->has_exception()) {
            ctx->throw_exception(Value(std::string(e.what())));
        }
    } catch (...) {
        if (!ctx->has_exception()) {
            ctx->throw_exception(Value(std::string("Unknown error in async function")));
        }
    }

    settle_promise_from_context(*ctx, self->outer_promise_);

    // Function is fully done and won't be resumed again -- release the retain taken in AsyncFunction::call.
    // A module's context is borrowed and the module keeps it: there is no
    // retain of ours to give back.
    if (!self->module_chunk_ && !self->fiber_->weak_capable) EventLoop::instance().release_context(ctx);

    // Return control to whoever called run()/resume()
    self->finished_ = true;
    quanta_fiber_yield(self->fiber_.get());
}

void AsyncExecutor::run() {
    // Abandoned: the page whose function this is was left, and its body is never entered again (see FiberState::abandoned).
    if (fiber_->abandoned() || !fiber_->co) return;
    auto* prev = current_;
    current_ = this;
    // The body about to run belongs to exec_context_, and a resume arrives from
    // a microtask that left the engine looking at somewhere else entirely.
    Context* prev_context = Object::current_context_;
    if (exec_context_) Object::current_context_ = exec_context_;
    {
        FiberEnterScope enter_scope;
        quanta_fiber_resume(fiber_.get());  // enter or re-enter fiber
        // It suspended weakly: what is on its stack now is an edge of the cell that holds it.
        if (fiber_->owner_traced && hold_) Collector::write_barrier(hold_);
    }
    Object::current_context_ = prev_context;
    current_ = prev;
    // A body that has ended lets its stack go now. Left to the executor's own end it stayed a root, and what was left on it
    // could hold the very reactions that held the executor: a function that had awaited a pending result was never freed.
    if (finished_) release_fiber();
}

void AsyncExecutor::resume(Value result, bool is_throw) {
    await_result_   = result;
    await_is_throw_ = is_throw;
    run();
}

// AsyncFunction

AsyncFunction::AsyncFunction(const std::string& name,
                           const std::vector<std::string>& params,
                           std::unique_ptr<ASTNode> body,
                           Context* closure_context)
    // async functions must not have .prototype
    : Function(name, params, std::move(body), closure_context, /*create_prototype=*/false) {
    set_function_kind(FunctionKind::Async);
}

AsyncFunction::AsyncFunction(const std::string& name,
                           std::vector<std::unique_ptr<Parameter>> params,
                           std::unique_ptr<ASTNode> body,
                           Context* closure_context)
    : Function(name, std::move(params), std::move(body), closure_context, /*create_prototype=*/false) {
    set_function_kind(FunctionKind::Async);
}

AsyncFunction::AsyncFunction(const std::string& name,
                           ExecutableRef<const FunctionExecutable> executable,
                           Context* closure_context)
    : Function(name, std::move(executable), closure_context, /*create_prototype=*/false) {
    set_function_kind(FunctionKind::Async);
}

Value AsyncFunction::call(Context& ctx, std::span<const Value> args, Value receiver) {
    // The body runs synchronously up to the first await inside this call
    // (executor->run() below), so this frame makes CallStack::top() the real
    // declaring function while the prefix executes -- without it, private-field
    // access inside a closure created there would resolve brands against the
    // CALLER's frame instead of this AsyncFunction's own. Post-await resumes
    // run without this frame and fall back to CallStack's own no-frame path
    // (see resolve_private_storage_key).
    CallStack& stack = CallStack::instance();
    Position call_position = body_start_position();
    CallStackFrameGuard frame_guard(stack, &ctx.get_current_filename(), this);

    // &ctx (the caller's own context, not a fresh one) is captured into the
    // Promise's context_ field and can be read again arbitrarily later by
    // execute_handlers() for .then()/.catch() reactions -- ContextSurvivorGuard
    // consults this instead of registering unconditionally.
    ctx.mark_exposed_to_escape();
    auto promise_obj = ObjectFactory::create_promise(&ctx);
    Promise* promise_raw = static_cast<Promise*>(promise_obj.get());
    promise_raw->mark_settlers_traced();
    Value promise_value(promise_obj.release());

    // Create a persistent function-level context for this execution
    auto exec_ctx = ContextFactory::create_function_context(ctx.get_engine(), &ctx, this);
    ExecContextScope gc_frame(exec_ctx.get());
    // See ContextSurvivorGuard's doc comment: no-op once exec_ctx is moved
    // into the AsyncExecutor below; catches an abrupt exit before that point.
    ContextSurvivorGuard survivor_guard(exec_ctx, ctx.get_engine());

    // Propagate strict mode from the function definition
    if (is_strict()) exec_ctx->set_strict_mode(true);

    // Bind 'this' (arrow uses captured __arrow_this__; sloppy-mode undefined/null -> global)
    // Use presence (has_property), not is_undefined(), since a captured this can legitimately BE undefined.
    Value bound_this = receiver;
    bool has_arrow_this = is_arrow() && this->has_arrow_this();
    Value arrow_this_val = has_arrow_this ? this->arrow_this() : Value();
    if (has_arrow_this) {
        bound_this = arrow_this_val;
    } else if (!exec_ctx->is_strict_mode()) {
        if (bound_this.is_undefined() || bound_this.is_null()) {
            Object* global = ctx.get_global_object();
            if (global) bound_this = Value(global);
        } else {
            bound_this = ObjectFactory::box_primitive_this_sloppy(ctx, bound_this);
        }
    }
    exec_ctx->create_binding("this", bound_this, true);

    // Set up __super__ for class methods
    const ClassSlots& async_slots = class_slots();
    if (async_slots.super_ctor) {
        exec_ctx->create_binding("__super__", Value(async_slots.super_ctor), false);
    }
    // [[HomeObject]] rides on the function, not the receiver, so an async method
    // keeps resolving super after being detached from the object it came from.
    if (async_slots.home_object) {
        exec_ctx->create_binding("__home_object__", Value(async_slots.home_object), false);
    }

    // A named class's own name is bound as an immutable self-reference inside its
    // methods (__closure_const_<name>) -- see ClassDeclaration::evaluate. Everything
    // else resolves through closure_environment_, no materialization needed.
    // Counted (not just applied) so get_suspendable_chunk's lazy compile below
    // can tell the compiler's env_bound slot predictor how many of these
    // bindings actually landed ahead of the parameters -- see EnvSlotHazards.
    int closure_slot_count = 0;
    for (const auto& key : get_internal_property_keys()) {
        if (key.size() <= 10 || key.substr(0, 10) != "__closure_" || key.substr(0, 16) == "__closure_const_") continue;
        std::string var_name = key.substr(10);
        if (has_property("__closure_const_" + var_name)) {
            exec_ctx->create_binding(var_name, get_property(key), false);
            closure_slot_count++;
        }
    }

    // Spec 15.8.4 NamedEvaluation / FunctionDeclarationInstantiation: a named
    // AsyncFunctionExpression binds its own name as an immutable self-reference
    // inside its body (assignment is silently ignored in sloppy mode, throws in strict).
    const std::string& fn_name = get_name();
    bool self_name_slot = false;
    if (get_executable() && get_executable()->needs_self_binding && !fn_name.empty() && fn_name != "<anonymous>" && !exec_ctx->has_binding(fn_name)) {
        exec_ctx->create_binding(fn_name, Value(this), false);
        self_name_slot = true;
    }

    // Bind parameters with full AST support (defaults, destructuring, rest).
    // Errors during param evaluation must reject the promise, not propagate synchronously.
    const auto& param_objs = get_parameter_objects();
    bool param_named_arguments = false;
    for (const auto& p : get_parameters()) {
        if (p == "arguments") param_named_arguments = true;
    }

    // Compile now so the arguments-object check below can see needs_arguments.
    // Everything above that lands in exec_ctx ahead of the parameter bindings
    // further down is already known at this point -- see EnvSlotHazards.
    EnvSlotHazards susp_hazards;
    susp_hazards.closure_slot_count = closure_slot_count;
    susp_hazards.home_object = async_slots.home_object != nullptr;
    susp_hazards.super_ctor = async_slots.super_ctor != nullptr;
    susp_hazards.self_name_slot = self_name_slot;
    const BytecodeChunk* susp_chunk = get_suspendable_chunk(*exec_ctx, &susp_hazards);

    // The chunk always compiles with an empty parameter list (see
    // VM::compile_suspendable), so needs_arguments only reflects the body;
    // check defaults/destructuring for `arguments` separately.
    bool params_need_arguments = false;
    for (const auto& p : param_objs) {
        if (!p) continue;
        if ((p->has_default() && BytecodeCompiler::references_arguments(p->get_default_value())) ||
            (p->has_destructuring() && BytecodeCompiler::references_arguments(p->get_destructuring_pattern()))) {
            params_need_arguments = true;
            break;
        }
    }

    // Created BEFORE parameter binding: default expressions may reference it.
    // Arrow functions inherit arguments from the enclosing scope; a parameter
    // literally named "arguments" takes precedence. Skipped when nothing
    // needs it, mirroring Function::call.
    if (!is_arrow() && !param_named_arguments &&
        (!susp_chunk || susp_chunk->needs_arguments || params_need_arguments)) {
        create_arguments_object(*exec_ctx, args);
    }

    if (get_arity() != 0) {
        size_t regular_count = 0;
        for (size_t i = 0; i < get_arity(); i++) {
            if (!param_is_rest(i)) regular_count++;
        }
        {
            std::unordered_set<std::string> pnames;
            for (const auto& n : get_parameters()) {
                if (!n.empty()) pnames.insert(n);
            }
            exec_ctx->set_eval_param_names(std::move(pnames));
        }
        exec_ctx->set_in_param_eval(true);
        for (size_t i = 0; i < get_arity(); ++i) {
            const Parameter* param = parameter_node(i);
            // Only a parameter carrying something to run keeps a node; the
            // rest are a name and a bit.
            const std::string& pname_i = get_parameters()[i];
            if (param_is_rest(i)) {
                auto rest_arr = ObjectFactory::create_array(0);
                for (size_t j = regular_count; j < args.size(); ++j) rest_arr->push(args[j]);
                Value rest_val(rest_arr.release());
                if (param && param->has_destructuring()) {
                    VM::run_pattern_binder(param, *exec_ctx, rest_val);
                    if (exec_ctx->has_exception()) {
                        exec_ctx->set_in_param_eval(false);
                        promise_raw->reject(exec_ctx->get_exception());
                        return promise_value;
                    }
                } else {
                    exec_ctx->create_binding(pname_i, rest_val, false);
                }
            } else {
                const std::string& pname = pname_i;
                // Create TDZ binding first so self-referential defaults (x = x) throw ReferenceError
                if (!pname.empty() && pname != "arguments" &&
                    !(param && param->has_destructuring())) {
                    if (exec_ctx->get_lexical_environment())
                        exec_ctx->get_lexical_environment()->create_uninitialized_binding(pname);
                }
                Value arg_val;
                if (i < args.size() && !args[i].is_undefined()) {
                    arg_val = args[i];
                } else if (param && param->has_default()) {
                    arg_val = VM::run_default_value(param, *exec_ctx);
                    if (exec_ctx->has_exception()) {
                        exec_ctx->set_in_param_eval(false);
                        promise_raw->reject(exec_ctx->get_exception());
                        return promise_value;
                    }
                }
                if (param && param->has_destructuring()) {
                    VM::run_pattern_binder(param, *exec_ctx, arg_val);
                    if (exec_ctx->has_exception()) {
                        exec_ctx->set_in_param_eval(false);
                        promise_raw->reject(exec_ctx->get_exception());
                        return promise_value;
                    }
                } else if (!pname.empty()) {
                    // Initialize the binding (was in TDZ during default evaluation)
                    if (exec_ctx->get_lexical_environment())
                        exec_ctx->get_lexical_environment()->initialize_binding(pname, arg_val);
                    else
                        exec_ctx->create_binding(pname, arg_val, true);
                }
            }
        }
        exec_ctx->set_in_param_eval(false);
    } else {
        const auto& params = get_parameters();
        for (size_t i = 0; i < params.size(); ++i) {
            Value arg = i < args.size() ? args[i] : Value();
            exec_ctx->create_binding(params[i], arg);
        }
    }

    // FDI step 27: param-default closures must not see the body's `var`s, so the body gets its own variable environment.
    Environment* param_env = nullptr;
    {
        bool has_complex_params = false;
        for (const auto& p : param_objs) {
            if (p && (p->has_default() || p->has_destructuring())) { has_complex_params = true; break; }
        }
        if (has_complex_params) {
            // Captured before the push: the parameters stay in this scope, and
            // a body var of the same name is seeded from one (spec FDI step 28).
            param_env = exec_ctx->get_lexical_environment();
            if (param_env) param_env->mark_per_call_scope();
            exec_ctx->push_block_scope();
            exec_ctx->set_variable_environment(exec_ctx->get_lexical_environment());
        }
    }

    // FunctionDeclarationInstantiation: hoist `var` declarations to the top of
    // the function body, creating bindings initialized to `undefined` before
    // the body executes (so e.g. `with` blocks resolve the local shadowing
    // binding rather than falling through to an outer scope).
    // Only the tree-walked path needs this: a compiled body creates its own
    // var bindings from the chunk's environment when VM::run enters it.
    if (!susp_chunk) {
        if (ASTNode* body = ast_body(); body && body->get_type() == ASTNode::Type::BLOCK_STATEMENT) {
            scan_for_var_declarations(body, *exec_ctx, param_env);
        }
    }

    // A body with no possible suspend point anywhere in its own compiled
    // chunk (has_await's own doc comment lists every opcode that counts --
    // Op::Await itself, for-await-of's own opcodes, and DisposeScope for
    // `await using`) can never actually yield the fiber it would otherwise
    // get -- and already runs to completion synchronously inside
    // AsyncExecutor::run() when it doesn't, per the comment below. Skipping
    // the fiber altogether for it runs the body directly on the stack
    // already here instead of a second one mapped just for this call --
    // what a call like step(v){ return v+1 } costs when many are in flight
    // at once (Promise.all over many chains, for instance) is one touched
    // stack per call in flight, not the depth of this one call, however
    // deep that already is.
    if (susp_chunk && !susp_chunk->has_await) {
        Context* prev_context = Object::current_context_;
        Object::current_context_ = exec_ctx.get();
        try {
            Value vm_result = VM::run_suspendable_chunk(*susp_chunk, *exec_ctx, this);
            if (!vm_result.is_undefined() && !exec_ctx->has_return_value() && !exec_ctx->has_exception()) {
                exec_ctx->set_return_value(vm_result);
            }
        } catch (const std::exception& e) {
            if (!exec_ctx->has_exception()) exec_ctx->throw_exception(Value(std::string(e.what())));
        } catch (...) {
            if (!exec_ctx->has_exception()) exec_ctx->throw_exception(Value(std::string("Unknown error in async function")));
        }
        Object::current_context_ = prev_context;
        settle_promise_from_context(*exec_ctx, promise_raw);
        // exec_ctx is left to survivor_guard (constructed above, still in
        // scope) exactly as every early return above this point already
        // does -- its destructor hands it to the engine's survivor pool
        // when (and only when) something inside the body actually escaped
        // it, the same call ContextSurvivorGuard makes for an ordinary
        // synchronous call.
        return promise_value;
    }

    // Shared with every call, like an ordinary function's body -- no clone.
    auto executor = std::make_shared<AsyncExecutor>(
        this, std::move(exec_ctx), promise_raw, ctx.get_engine());

    // Taken before run(), not after: a body with no await runs to completion
    // inside run(), and fiber_entry's matching release fires there. Retaining
    // afterwards would leave a +1 nobody is ever coming back to drop, which
    // pins the Context in the survivor pool for the rest of the process.
    Context* exec_ctx_raw = executor->exec_context_owned_.get();
    // (A function that can be held weakly is not retained: its context is marked by what marks the fiber.)
    if (exec_ctx_raw && !executor->fiber_->weak_capable) EventLoop::instance().retain_context(exec_ctx_raw);

    executor->run();

    // Hand the exec context to the engine's survivor pool so closures created
    // inside the body can still look up bindings later, the same way
    // ContextSurvivorGuard does for a synchronous call. The retain above is
    // what keeps the collector's reachability-based prune off it while the
    // fiber is suspended mid-body and nothing else reaches the Context.
    if (ctx.get_engine() && executor->exec_context_owned_) {
        ctx.get_engine()->add_survivor_context(executor->exec_context_owned_.release());
    }

    return promise_value;
}

const BytecodeChunk* AsyncFunction::get_suspendable_chunk(Context& ctx, const EnvSlotHazards* hazards) {
    const FunctionExecutable* exe = get_executable().get();
    if (!exe) return nullptr;
    if (exe->suspendable_incompatible) return nullptr;
    if (exe->suspendable_chunk) return exe->suspendable_chunk.get();
    // A `with` in the captured chain holds every free name this body writes,
    // and the reference has to be bound before the right side runs. The chain
    // is fixed at closure creation, so one check decides for good.
    bool outer_with = false;
    for (Environment* e = ctx.get_lexical_environment(); e; e = e->get_outer()) {
        if (e->is_with_environment()) { outer_with = true; break; }
    }
    exe->suspendable_chunk = VM::compile_suspendable(ast_body(), parameter_bound_names(), outer_with, hazards);
    if (!exe->suspendable_chunk) { exe->suspendable_incompatible = true; return nullptr; }
    Collector::write_barrier(this);
    // See Function::call_default_impl: the root list's skip has to be told a chunk appeared.
    exe->mark_feedback_dirty();
    return exe->suspendable_chunk.get();
}

void AsyncFunction::trace(Visitor& v) {
    // suspendable_chunk is already covered by Function::trace_default's own
    // call into FunctionExecutable::trace_chunks_if_needed.
    Function::trace_default(v);
}



constinit thread_local AsyncGenerator* AsyncGenerator::current_ = nullptr;

static Realm& realm_of(Context* closure_context);

AsyncGenerator::AsyncGenerator(std::unique_ptr<Context> ctx,
                               AsyncGeneratorFunction* owner_fn, Context* outer_ctx)
    : CustomObjectBase(ObjectType::Custom), context_owned_(std::move(ctx)),
      outer_context_(outer_ctx),
      owner_fn_(owner_fn), state_(State::SuspendedStart) {
    set_custom_kind(CustomKind::AsyncGenerator);
    mco_desc desc = mco_desc_init(fiber_entry, STACK_SIZE);
    desc.user_data = this;
    desc.alloc_cb = fiber_alloc_cb;
    desc.dealloc_cb = fiber_dealloc_cb;
    mco_create(&fiber_->co, &desc);
    static const bool strong = std::getenv("QUANTA_STRONG_ASYNC") != nullptr;
    fiber_->weak_capable = fiber_->owner_traced = fiber_->unstarted = !strong;
    FiberRegistry::register_fiber(this, static_cast<char*>(fiber_->co->stack_base),
                                   fiber_->co->stack_size, fiber_.get(), this);
    // GetPrototypeFromConstructor's fallback: the function's own realm.
    if (Object* default_proto = realm_of(owner_fn ? owner_fn->get_closure_context() : nullptr).async_generator_proto) {
        initialize_prototype(default_proto);
    }
}

void AsyncGenerator::release_fiber() {
    if (!fiber_->co) return;
    FiberRegistry::unregister_fiber(this);
    fiber_roots_forget(*fiber_);
    EnvironmentRoot::purge(fiber_->co->stack_base, static_cast<char*>(fiber_->co->stack_base) + fiber_->co->stack_size);
    mco_destroy(fiber_->co);
    fiber_->co = nullptr;
}

AsyncGenerator::~AsyncGenerator() {
    release_fiber();
    // Closures born inside the generator body share this context via their
    // closure_context_; a swept generator must not tear it down under them.
    // Contexts stay engine-lifetime until they become traced cells themselves.
    context_owned_.release();
}

void AsyncGenerator::fiber_entry(mco_coro* co) {
    auto* self = static_cast<AsyncGenerator*>(mco_get_user_data(co));

    Context* ctx = self->get_generator_context();
    try {
        if (self->owner_fn_ && self->owner_fn_->has_runnable_body()) {
            // Same VM-or-treewalk split as Generator::run_body.
            const BytecodeChunk* chunk = self->owner_fn_ ? self->owner_fn_->get_suspendable_chunk(*ctx) : nullptr;
            if (chunk) {
                Value vm_result = VM::run_suspendable_chunk(*chunk, *ctx, self->owner_fn_);
                if (!vm_result.is_undefined() && !ctx->has_return_value() && !ctx->has_exception()) {
                    ctx->set_return_value(vm_result);
                }
            } else {
                ctx->throw_type_error("Internal: function body could not be compiled");
            }
        }
    } catch (const GeneratorReturnException& ret_ex) {
        if (!ctx->has_return_value()) {
            ctx->set_return_value(ret_ex.return_value);
        }
    } catch (const std::exception& e) {
        if (!ctx->has_exception()) {
            ctx->throw_exception(Value(std::string(e.what())));
        }
    } catch (...) {
        if (!ctx->has_exception()) {
            ctx->throw_exception(Value(std::string("Unknown error in async generator")));
        }
    }

    // Body ran to completion (or threw via ctx exception)
    self->state_ = State::Completed;
    self->suspend_reason_ = SuspendReason::Done;

    if (ctx->has_exception()) {
        self->has_exception_ = true;
        self->exception_value_ = ctx->get_exception();
        ctx->clear_exception();
    } else if (ctx->has_return_value()) {
        self->return_value_ = ctx->get_return_value();
        ctx->clear_return_value();
    } else {
        // Falling off the end without a `return` completes with undefined, not the last statement's value.
        self->return_value_ = Value();
    }

    // Direct-assigned traced fields: re-gray for an open incremental cycle.
    Collector::write_barrier(self);
    quanta_fiber_yield(self->fiber_.get());
}

void AsyncGenerator::enter_fiber() {
    // (No coroutine once the generator completed and released it: the continuation of an await that was still on its way, when `return()` ended it, has nothing to resume.)
    if (!fiber_ || !fiber_->co) return;
    if (fiber_->abandoned()) return;  // (its realm was left)
    auto* prev = current_;
    current_ = this;
    {
        GeneratorFrameGuard frame(&get_generator_context()->get_current_filename(), owner_fn_);
        FiberEnterScope enter_scope;
        fiber_->owner_traced = false;
        fiber_->held_by_waker = false;
        quanta_fiber_resume(fiber_.get());
    }
    current_ = prev;
    // At a `yield` only next/return/throw resume it, which their caller has the generator for; at an await, only where what
    // will resume it names it. Elsewhere it stays a root.
    if (fiber_->weak_capable && (suspend_reason_ == SuspendReason::Yield || fiber_->held_by_waker)) {
        fiber_->owner_traced = true;
        Collector::write_barrier(this);
    }
    handle_suspension();
    // After handle_suspension, which settles the Done case's promise while the
    // fiber is still registered.
    if (state_ == State::Completed) release_fiber();
}

void AsyncGenerator::handle_suspension() {
    if (!pending_promise_) return;

    switch (suspend_reason_) {
        case SuspendReason::Yield: {
            state_ = State::SuspendedYield;
            auto result_obj = ObjectFactory::create_object();
            Engine::fixup_new_object_realm(result_obj.get(), get_generator_context());
            result_obj->set_property("value", yield_value_);
            result_obj->set_property("done", Value(false));
            Promise* fulfilled = pending_promise_;
            fulfilled->fulfill(Value(result_obj.release()));
            // .then reactions run as queued microtasks now, so a later one could
            // re-enter and replace pending_promise_ before we resume -- advance only ours.
            if (pending_promise_ == fulfilled) {
                advance_queue();
            }
            break;
        }
        case SuspendReason::Await:
            // Internal suspension -- pending_promise_ stays; fiber will resume via resume_from_await()
            break;
        case SuspendReason::Done: {
            Promise* settled = pending_promise_;
            if (has_exception_) {
                has_exception_ = false;
                settled->reject(exception_value_);
            } else {
                auto result_obj = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(result_obj.get(), get_generator_context());
                result_obj->set_property("value", return_value_);
                result_obj->set_property("done", Value(true));
                settled->fulfill(Value(result_obj.release()));
            }
            if (pending_promise_ == settled) {
                advance_queue();
            }
            break;
        }
    }
}

void AsyncGenerator::advance_queue() {
    if (!request_queue_.empty()) {
        request_queue_.erase(request_queue_.begin());
    }
    pending_promise_ = nullptr;
    process_next_request();
}

void AsyncGenerator::process_next_request() {
    if (request_queue_.empty()) return;
    Request& front = request_queue_.front();

    // Generator already finished (or never runs, see suspendedStart case below):
    // settle each queued request directly, in order, without entering the fiber.
    bool finishes_without_running =
        state_ == State::Completed ||
        (state_ == State::SuspendedStart && front.type != Request::Type::Next);

    if (finishes_without_running) {
        state_ = State::Completed;
        release_fiber();
        Promise* p = front.promise;
        switch (front.type) {
            case Request::Type::Throw:
                p->reject(front.value);
                break;
            case Request::Type::Return: {
                // AsyncGeneratorAwaitReturn: PromiseResolve(%Promise%, value) unwraps a
                // promise-valued completion; its "constructor" lookup can throw.
                if (AsyncUtils::is_promise(front.value)) {
                    Context* cctx = outer_context_ ? outer_context_ : get_generator_context();
                    Context* prev_cc = Object::current_context_;
                    Object::current_context_ = cctx;
                    front.value.as_object()->get_property("constructor");
                    Object::current_context_ = prev_cc;
                    if (cctx && cctx->has_exception()) {
                        Value err = cctx->get_exception();
                        cctx->clear_exception();
                        p->reject(err);
                        break;
                    }
                    pending_promise_ = p;
                    Collector::write_barrier(this);
                    Value gen_val(static_cast<Object*>(this));
                    auto on_ok = ObjectFactory::create_native_function("",
                        [gen_val](Context&, std::span<const Value> a, Value receiver) -> Value {
                            auto* gen = static_cast<AsyncGenerator*>(gen_val.as_object());
                            Promise* settled = gen->pending_promise_;
                            if (settled) {
                                auto result_obj = ObjectFactory::create_object();
                                Engine::fixup_new_object_realm(result_obj.get(), gen->get_generator_context());
                                result_obj->set_property("value", a.empty() ? Value() : a[0]);
                                result_obj->set_property("done", Value(true));
                                settled->fulfill(Value(result_obj.release()));
                            }
                            gen->advance_queue();
                            return Value();
                        }, 1);
                    auto on_err = ObjectFactory::create_native_function("",
                        [gen_val](Context&, std::span<const Value> a, Value receiver) -> Value {
                            auto* gen = static_cast<AsyncGenerator*>(gen_val.as_object());
                            Promise* settled = gen->pending_promise_;
                            if (settled) settled->reject(a.empty() ? Value() : a[0]);
                            gen->advance_queue();
                            return Value();
                        }, 1);
                    // Handlers are pinned on the generator so GC keeps them alive
                    // until the awaited promise settles, and name it back: they
                    // hold it only in lambda storage.
                    on_ok->set_internal_slot("__gen_", gen_val);
                    on_err->set_internal_slot("__gen_", gen_val);
                    set_property("[[AwaitReturnOk]]", Value(on_ok.get()));
                    set_property("[[AwaitReturnErr]]", Value(on_err.get()));
                    static_cast<Promise*>(front.value.as_object())->then(on_ok.release(), on_err.release());
                    return;
                }
                auto result_obj = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(result_obj.get(), get_generator_context());
                result_obj->set_property("value", front.value);
                result_obj->set_property("done", Value(true));
                p->fulfill(Value(result_obj.release()));
                break;
            }
            case Request::Type::Next: {
                auto result_obj = ObjectFactory::create_object();
                Engine::fixup_new_object_realm(result_obj.get(), get_generator_context());
                result_obj->set_property("value", Value());
                result_obj->set_property("done", Value(true));
                p->fulfill(Value(result_obj.release()));
                break;
            }
        }
        request_queue_.erase(request_queue_.begin());
        process_next_request();
        return;
    }

    pending_promise_ = front.promise;
    sent_value_  = front.value;
    return_arg_  = front.value;
    throwing_    = (front.type == Request::Type::Throw);
    returning_   = (front.type == Request::Type::Return);

    // AsyncGeneratorResume (27.6.3.12) always resumes synchronously, suspendedStart or
    // suspendedYield alike -- a `.return()` call's effects only *look* deferred because the
    // resumed code immediately hits Await(resumptionValue.Value), which itself always
    // defers by a tick.
    state_ = State::Executing;
    Collector::write_barrier(this);
    enter_fiber();
}

AsyncGenerator::AsyncGeneratorResult AsyncGenerator::enqueue_request(Request::Type type, const Value& value, std::unique_ptr<Promise> promise) {
    Promise* raw = promise.get();
    request_queue_.push_back({type, value, raw});
    // Direct-mutated traced field: re-gray for an open incremental cycle.
    Collector::write_barrier(this);
    if (!pending_promise_) {
        process_next_request();
    }
    return AsyncGeneratorResult(std::move(promise));
}

void AsyncGenerator::resume_from_await(Value result, bool is_throw) {
    await_result_   = result;
    await_is_throw_ = is_throw;
    Collector::write_barrier(this);
    enter_fiber();
}

AsyncGenerator::AsyncGeneratorResult AsyncGenerator::next(const Value& value) {
    Context* promise_ctx = outer_context_ ? outer_context_ : get_generator_context();
    auto promise_obj = ObjectFactory::create_promise(promise_ctx);
    auto promise = std::unique_ptr<Promise>(static_cast<Promise*>(promise_obj.release()));
    promise->mark_settlers_traced();
    return enqueue_request(Request::Type::Next, value, std::move(promise));
}

AsyncGenerator::AsyncGeneratorResult AsyncGenerator::return_value(const Value& value) {
    Context* promise_ctx = outer_context_ ? outer_context_ : get_generator_context();
    auto promise_obj = ObjectFactory::create_promise(promise_ctx);
    auto promise = std::unique_ptr<Promise>(static_cast<Promise*>(promise_obj.release()));
    promise->mark_settlers_traced();
    return enqueue_request(Request::Type::Return, value, std::move(promise));
}

AsyncGenerator::AsyncGeneratorResult AsyncGenerator::throw_exception(const Value& exception) {
    Context* promise_ctx = outer_context_ ? outer_context_ : get_generator_context();
    auto promise_obj = ObjectFactory::create_promise(promise_ctx);
    auto promise = std::unique_ptr<Promise>(static_cast<Promise*>(promise_obj.release()));
    promise->mark_settlers_traced();
    return enqueue_request(Request::Type::Throw, exception, std::move(promise));
}

void AsyncGenerator::setup_async_generator_prototype(Context& ctx) {
    auto async_gen_prototype = ObjectFactory::create_object();

    // %AsyncGeneratorPrototype%.[[Prototype]] = %AsyncIteratorPrototype% (spec 27.6.1).
    // Requires AsyncIterator::setup_async_iterator_prototype to have already run.
    Value async_iter_proto_val = ctx.get_binding("AsyncIteratorPrototype");
    if (async_iter_proto_val.is_object()) {
        async_gen_prototype->initialize_prototype(async_iter_proto_val.as_object());
    }

    auto next_fn = ObjectFactory::create_native_function("next", async_generator_next, 1);
    async_gen_prototype->set_property("next", Value(next_fn.release()), PropertyAttributes::BuiltinFunction);

    auto return_fn = ObjectFactory::create_native_function("return", async_generator_return, 1);
    async_gen_prototype->set_property("return", Value(return_fn.release()), PropertyAttributes::BuiltinFunction);

    auto throw_fn = ObjectFactory::create_native_function("throw", async_generator_throw, 1);
    async_gen_prototype->set_property("throw", Value(throw_fn.release()), PropertyAttributes::BuiltinFunction);
    // @@asyncIterator is inherited from %AsyncIteratorPrototype%, no own property here.

    Symbol* tag_sym = Symbol::get_well_known(Symbol::TO_STRING_TAG);
    if (tag_sym) {
        PropertyDescriptor ag_tag(Value(std::string("AsyncGenerator")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
        async_gen_prototype->set_property_descriptor(tag_sym->to_property_key(), ag_tag);
    }

    s_async_generator_prototype_() = async_gen_prototype.get();
    ctx.create_binding("AsyncGeneratorPrototype", Value(async_gen_prototype.release()));

    // %AsyncGeneratorFunction.prototype% -- [[Prototype]] of all async generator functions
    // Per spec: %AsyncGeneratorFunction.prototype%.[[Prototype]] = %Function.prototype%
    auto async_gen_fn_proto = ObjectFactory::create_object();
    Object* func_proto = ObjectFactory::get_function_prototype();
    async_gen_fn_proto->initialize_prototype(func_proto ? func_proto : s_async_generator_prototype_());
    if (tag_sym) {
        PropertyDescriptor agf_tag(Value(std::string("AsyncGeneratorFunction")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
        async_gen_fn_proto->set_property_descriptor(tag_sym->to_property_key(), agf_tag);
    }
    // %AsyncGeneratorFunction.prototype%.prototype = %AsyncGeneratorPrototype% (27.4.3.3: non-writable, non-enumerable, configurable)
    PropertyDescriptor agfp_proto_desc(Value(s_async_generator_prototype_()), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    async_gen_fn_proto->set_property_descriptor("prototype", agfp_proto_desc);

    s_async_generator_function_prototype_() = async_gen_fn_proto.get();
    ctx.create_binding("@@AsyncGeneratorFunctionPrototype", Value(async_gen_fn_proto.release()));

    // AsyncGeneratorFunction constructor
    // See the "AsyncFunction" constructor's own comment on home_ctx (below in
    // this file) -- same fix, same reasoning.
    Context* async_gen_home_ctx = &ctx;
    auto async_generator_function_constructor = ObjectFactory::create_native_constructor_with_new_target("AsyncGeneratorFunction",
        [async_gen_home_ctx](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            std::vector<Value> converted;
            if (async_gen_home_ctx->get_engine() && async_gen_home_ctx->get_engine()->code_generation_host()) {
                if (!prepare_function_source(ctx, async_gen_home_ctx->get_engine(), CompileKind::AsyncGeneratorFunction, args, converted)) return Value();
                args = std::span<const Value>(converted);
            }
            // GetPrototypeFromConstructor(newTarget, "%AsyncGeneratorFunction.prototype%"):
            // see the "AsyncFunction" constructor's identical resolution below in this file.
            Object* nt_obj = new_target.is_function() ? static_cast<Object*>(new_target.as_function())
                            : new_target.is_object() ? new_target.as_object() : nullptr;
            Value nt_proto = nt_obj ? nt_obj->get_property("prototype") : Value();
            Object* resolved_proto = nullptr;
            if (nt_proto.is_function()) {
                resolved_proto = static_cast<Object*>(nt_proto.as_function());
            } else if (nt_proto.is_object()) {
                resolved_proto = nt_proto.as_object();
            } else {
                Context* realm_ctx = nt_obj ? Engine::find_realm_owning_function(nt_obj) : nullptr;
                if (!realm_ctx) realm_ctx = async_gen_home_ctx;
                if (realm_ctx->has_binding("@@AsyncGeneratorFunctionPrototype")) {
                    Value v = realm_ctx->get_binding("@@AsyncGeneratorFunctionPrototype");
                    if (v.is_object()) resolved_proto = v.as_object();
                }
            }

            std::vector<std::string> param_names;
            std::string body_str = "";

            if (args.size() > 1) {
                body_str = args.back().to_string();
                for (size_t i = 0; i < args.size() - 1; ++i) {
                    param_names.push_back(args[i].to_string());
                }
            } else if (args.size() == 1) {
                body_str = args[0].to_string();
            }

            std::string params_str;
            for (size_t i = 0; i < param_names.size(); ++i) {
                if (i > 0) params_str += ",";
                params_str += param_names[i];
            }
            std::string toString_src = "async function* anonymous(" + params_str + "\n) {\n" + body_str + "\n}";
            std::string func_src = "(" + toString_src + ")";

            try {
                Lexer lexer(func_src);
                Parser parser(lexer.tokenize());
                parser.set_source(func_src);
                auto expr = parser.parse_expression();
                if (parser.has_errors()) {
                    auto& errors = parser.get_errors();
                    std::string msg = errors.empty() ? "SyntaxError" : errors[0].message;
                    if (msg.substr(0, 13) == "SyntaxError: ") msg = msg.substr(13);
                    ctx.throw_syntax_error(msg);
                    return Value();
                }
                // A single argument like "x, y" declares two parameters, so the
                // function's params (and its .length) come from the parse.
                auto clone_params = [](const std::vector<std::unique_ptr<Parameter>>& src) {
                    std::vector<std::unique_ptr<Parameter>> out;
                    for (const auto& p : src)
                        out.push_back(std::unique_ptr<Parameter>(static_cast<Parameter*>(p->clone().release())));
                    return out;
                };
                if (expr) {
                    if (expr->get_type() == ASTNode::Type::FUNCTION_EXPRESSION) {
                        FunctionExpression* fe = static_cast<FunctionExpression*>(expr.get());
                        if (fe->is_async() && fe->is_generator()) {
                            auto body_clone = fe->get_body() ? fe->get_body()->clone() : nullptr;
                            auto gen_fn = std::make_unique<AsyncGeneratorFunction>("anonymous", clone_params(fe->get_params()), std::move(body_clone), async_gen_home_ctx);
                            gen_fn->set_source_text(toString_src);
                            if (resolved_proto) gen_fn->initialize_prototype(resolved_proto);
                            return Value(gen_fn.release());
                        }
                    } else if (expr->get_type() == ASTNode::Type::FUNCTION_DECLARATION) {
                        FunctionDeclaration* fd = static_cast<FunctionDeclaration*>(expr.get());
                        if (fd->is_async() && fd->is_generator()) {
                            auto body_clone = fd->get_body() ? fd->get_body()->clone() : nullptr;
                            auto gen_fn = std::make_unique<AsyncGeneratorFunction>("anonymous", clone_params(fd->get_params()), std::move(body_clone), async_gen_home_ctx);
                            gen_fn->set_source_text(toString_src);
                            if (resolved_proto) gen_fn->initialize_prototype(resolved_proto);
                            return Value(gen_fn.release());
                        }
                    }
                }
            } catch (...) {}

            auto gen_fn = std::make_unique<AsyncGeneratorFunction>("anonymous", param_names, nullptr, async_gen_home_ctx);
            gen_fn->set_source_text(toString_src);
            if (resolved_proto) gen_fn->initialize_prototype(resolved_proto);
            return Value(gen_fn.release());
        });

    async_generator_function_constructor->set_property("name", Value(std::string("AsyncGeneratorFunction")));

    // Both constructor links are { writable: false, enumerable: false, configurable: true };
    // %AsyncGeneratorPrototype%.constructor is %AsyncGeneratorFunction.prototype%, not the ctor.
    if (s_async_generator_function_prototype_()) {
        s_async_generator_function_prototype_()->set_property("constructor", Value(async_generator_function_constructor.get()), PropertyAttributes::Configurable);
        async_generator_function_constructor->set_property("prototype", Value(s_async_generator_function_prototype_()), PropertyAttributes::None);
        s_async_generator_prototype_()->set_property("constructor", Value(s_async_generator_function_prototype_()), PropertyAttributes::Configurable);
    }

    ctx.create_binding("AsyncGeneratorFunction", Value(async_generator_function_constructor.release()));
}

// AsyncGeneratorEnqueue: a bad `this` rejects the returned promise, never throws.
static Value reject_bad_generator(Context& ctx, const std::string& msg) {
    auto promise_obj = ObjectFactory::create_promise(&ctx);
    Promise* p = static_cast<Promise*>(promise_obj.release());
    ctx.throw_type_error(msg);
    Value err = ctx.get_exception();
    ctx.clear_exception();
    p->reject(err);
    return Value(p);
}

Value AsyncGenerator::async_generator_next(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    AsyncGenerator* async_gen = this_value.is_object() ? as_async_generator(this_value.as_object()) : nullptr;
    if (!async_gen) {
        return reject_bad_generator(ctx, "AsyncGenerator.prototype.next called on incompatible receiver");
    }

    Value value = args.empty() ? Value() : args[0];
    auto result = async_gen->next(value);

    return Value(result.promise.release());
}

Value AsyncGenerator::async_generator_return(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    AsyncGenerator* async_gen = this_value.is_object() ? as_async_generator(this_value.as_object()) : nullptr;
    if (!async_gen) {
        return reject_bad_generator(ctx, "AsyncGenerator.prototype.return called on incompatible receiver");
    }

    Value value = args.empty() ? Value() : args[0];
    auto result = async_gen->return_value(value);

    return Value(result.promise.release());
}

Value AsyncGenerator::async_generator_throw(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    AsyncGenerator* async_gen = this_value.is_object() ? as_async_generator(this_value.as_object()) : nullptr;
    if (!async_gen) {
        return reject_bad_generator(ctx, "AsyncGenerator.prototype.throw called on incompatible receiver");
    }

    Value exception = args.empty() ? Value() : args[0];
    auto result = async_gen->throw_exception(exception);

    return Value(result.promise.release());
}


AsyncIterator::AsyncIterator(AsyncNextFunction next_fn)
    : CustomObjectBase(ObjectType::Custom), next_fn_(next_fn), done_(false) {
    set_custom_kind(CustomKind::AsyncIterator);
}

std::unique_ptr<Promise> AsyncIterator::next(Context* ctx) {
    if (done_) {
        auto promise = std::make_unique<Promise>(nullptr);

        auto result_obj = ObjectFactory::create_object();
        Engine::fixup_new_object_realm(result_obj.get(), ctx);
        result_obj->set_property("value", Value());
        result_obj->set_property("done", Value(true));

        promise->fulfill(Value(result_obj.release()));
        return promise;
    }

    return next_fn_();
}

std::unique_ptr<Promise> AsyncIterator::return_value(const Value& value, Context* ctx) {
    done_ = true;

    auto promise = std::make_unique<Promise>(nullptr);

    auto result_obj = ObjectFactory::create_object();
    Engine::fixup_new_object_realm(result_obj.get(), ctx);
    result_obj->set_property("value", value);
    result_obj->set_property("done", Value(true));
    
    promise->fulfill(Value(result_obj.release()));
    return promise;
}

std::unique_ptr<Promise> AsyncIterator::throw_exception(const Value& exception) {
    done_ = true;
    
    auto promise = std::make_unique<Promise>(nullptr);
    promise->reject(exception);
    return promise;
}

void AsyncIterator::setup_async_iterator_prototype(Context& ctx) {
    auto async_iterator_prototype = ObjectFactory::create_object();
    
    auto next_fn = ObjectFactory::create_native_function("next", async_iterator_next, 1);
    async_iterator_prototype->set_property("next", Value(next_fn.release()), PropertyAttributes::BuiltinFunction);

    auto return_fn = ObjectFactory::create_native_function("return", async_iterator_return, 1);
    async_iterator_prototype->set_property("return", Value(return_fn.release()), PropertyAttributes::BuiltinFunction);

    auto throw_fn = ObjectFactory::create_native_function("throw", async_iterator_throw, 1);
    async_iterator_prototype->set_property("throw", Value(throw_fn.release()), PropertyAttributes::BuiltinFunction);
    
    Symbol* async_iterator_symbol = Symbol::get_well_known(Symbol::ASYNC_ITERATOR);
    if (async_iterator_symbol) {
        auto self_async_iterator_fn = ObjectFactory::create_native_function("[Symbol.asyncIterator]",
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                (void)args;
                return receiver;
            }, 0);
        async_iterator_prototype->set_property(async_iterator_symbol->to_property_key(),
            Value(self_async_iterator_fn.release()), PropertyAttributes::BuiltinFunction);
    }

    // %AsyncIteratorPrototype%[@@asyncDispose]: GetMethod(this, "return"), call it,
    // unwrap the result to undefined; every abrupt step rejects the returned promise.
    Symbol* async_dispose_symbol = Symbol::get_well_known(Symbol::ASYNC_DISPOSE);
    if (async_dispose_symbol) {
        auto async_dispose_fn = ObjectFactory::create_native_function("[Symbol.asyncDispose]",
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                (void)args;
                auto cap_obj = ObjectFactory::create_promise(&ctx);
                Promise* cap = static_cast<Promise*>(cap_obj.release());
                auto reject_pending = [&]() {
                    Value e = ctx.get_exception();
                    ctx.clear_exception();
                    cap->reject(e);
                    return Value(cap);
                };
                Object* obj = receiver.as_object_or_null();
                if (!obj) {
                    ctx.throw_type_error("Symbol.asyncDispose requires an object this");
                    return reject_pending();
                }
                Value ret = obj->get_property("return");
                if (ctx.has_exception()) return reject_pending();
                if (ret.is_undefined() || ret.is_null()) {
                    cap->fulfill(Value());
                    return Value(cap);
                }
                if (!ret.is_function()) {
                    ctx.throw_type_error("return method is not callable");
                    return reject_pending();
                }
                Value result = ret.as_function()->call(ctx, {Value()}, Value(obj));
                if (ctx.has_exception()) return reject_pending();
                Promise* rp = (result.is_object() && result.as_object()->get_type() == Object::ObjectType::Promise)
                    ? static_cast<Promise*>(result.as_object())
                    : Promise::resolve(result);
                Value cap_val(static_cast<Object*>(cap));
                auto on_ok = ObjectFactory::create_native_function("",
                    [cap_val](Context&, std::span<const Value>, Value receiver) -> Value {
                        static_cast<Promise*>(cap_val.as_object())->fulfill(Value());
                        return Value();
                    }, 1);
                auto on_err = ObjectFactory::create_native_function("",
                    [cap_val](Context&, std::span<const Value> a, Value receiver) -> Value {
                        static_cast<Promise*>(cap_val.as_object())->reject(a.empty() ? Value() : a[0]);
                        return Value();
                    }, 1);
                on_ok->set_property("[[Capability]]", cap_val);
                on_err->set_property("[[Capability]]", cap_val);
                Function* on_ok_fn = on_ok.release();
                Function* on_err_fn = on_err.release();
                // Hardening, not a confirmed bug: rp is always a genuine Promise, whose
                // then_records_ already traces on_ok_fn/on_err_fn. Also pin them onto cap
                // (the value this function returns, so definitely reachable) so they don't
                // depend solely on rp's own reachability.
                cap->set_internal_slot("__ad_ok__", Value(on_ok_fn));
                cap->set_internal_slot("__ad_err__", Value(on_err_fn));
                rp->then(on_ok_fn, on_err_fn);
                return Value(cap);
            }, 0);
        async_iterator_prototype->set_property(async_dispose_symbol->to_property_key(),
            Value(async_dispose_fn.release()), PropertyAttributes::BuiltinFunction);
    }

    ctx.create_binding("AsyncIteratorPrototype", Value(async_iterator_prototype.release()));
}

Value AsyncIterator::async_iterator_next(Context& ctx, std::span<const Value> /* args */, Value receiver) {
    Value this_value = receiver;
    if (!this_value.is_object()) {
        ctx.throw_type_error("AsyncIterator.next called on non-object");
        return Value();
    }
    
    AsyncIterator* async_iter = as_async_iterator(this_value.as_object());
    if (!async_iter) {
        ctx.throw_type_error("AsyncIterator.next called on wrong type");
        return Value();
    }
    
    auto promise = async_iter->next(&ctx);

    return Value(promise.release());
}

Value AsyncIterator::async_iterator_return(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    if (!this_value.is_object()) {
        ctx.throw_type_error("AsyncIterator.return called on non-object");
        return Value();
    }
    
    AsyncIterator* async_iter = as_async_iterator(this_value.as_object());
    if (!async_iter) {
        ctx.throw_type_error("AsyncIterator.return called on wrong type");
        return Value();
    }
    
    Value value = args.empty() ? Value() : args[0];
    auto promise = async_iter->return_value(value, &ctx);
    
    return Value(promise.release());
}

Value AsyncIterator::async_iterator_throw(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    if (!this_value.is_object()) {
        ctx.throw_type_error("AsyncIterator.throw called on non-object");
        return Value();
    }
    
    AsyncIterator* async_iter = as_async_iterator(this_value.as_object());
    if (!async_iter) {
        ctx.throw_type_error("AsyncIterator.throw called on wrong type");
        return Value();
    }
    
    Value exception = args.empty() ? Value() : args[0];
    auto promise = async_iter->throw_exception(exception);
    
    return Value(promise.release());
}


namespace AsyncUtils {

bool is_promise(const Value& value) {
    if (!value.is_object()) {
        return false;
    }
    
    Object* obj = value.as_object();
    return obj->get_type() == Object::ObjectType::Promise;
}

bool is_thenable(const Value& value) {
    if (!value.is_object()) {
        return false;
    }

    Object* obj = value.as_object();
    // Only a *callable* "then" makes a value thenable (Promise Resolve Functions step 8).
    return obj->get_property("then").is_function();
}

void call_thenable_job(Context* job_ctx, Function* then_fn, const Value& thenable,
                        const Value& resolve_arg, const Value& reject_arg, Promise* wrapper) {
    if (!job_ctx) return;
    // queue_microtask() forwards to EventLoop::instance() (one queue shared by
    // every realm on this thread), so this job's relative order against
    // unrelated Promise chains matches real chronological enqueue order
    // regardless of which Context it's called through.
    job_ctx->queue_microtask([job_ctx, then_fn, thenable, resolve_arg, reject_arg, wrapper]() {
        then_fn->call(*job_ctx, {resolve_arg, reject_arg}, thenable);
        if (job_ctx->has_exception()) {
            Value exc = job_ctx->get_exception();
            job_ctx->clear_exception();
            if (wrapper) wrapper->reject(exc);
        }
    }, {Value(then_fn), thenable, resolve_arg, reject_arg, Value(wrapper)});
}

std::unique_ptr<Promise> to_promise(const Value& value, Context& ctx) {
    if (is_promise(value)) {
        Object* promise_obj = value.as_object();
        Promise* existing_promise = static_cast<Promise*>(promise_obj);
        
        auto new_promise = std::make_unique<Promise>(&ctx);
        
        if (existing_promise->get_state() == PromiseState::FULFILLED) {
            new_promise->fulfill(existing_promise->take_settled_value());
        } else if (existing_promise->get_state() == PromiseState::REJECTED) {
            new_promise->reject(existing_promise->take_settled_value());
        }
        
        return new_promise;
    }
    
    if (is_thenable(value)) {
        auto promise = std::make_unique<Promise>(&ctx);
        
        Object* thenable = value.as_object();
        Value then_method = thenable->get_property("then");
        
        if (then_method.is_function()) {
            Function* then_fn = then_method.as_function();
            
            auto resolve_fn = ObjectFactory::create_native_function("resolve", 
                [promise_ptr = promise.get()](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                    (void)ctx;
                    Value resolve_value = args.empty() ? Value() : args[0];
                    promise_ptr->fulfill(resolve_value);
                    return Value();
                });
                
            auto reject_fn = ObjectFactory::create_native_function("reject",
                [promise_ptr = promise.get()](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                    (void)ctx;
                    Value reject_reason = args.empty() ? Value() : args[0];
                    promise_ptr->reject(reject_reason);
                    return Value();
                });

            // Mirrors Promise::fulfill's __trp_res__/__trp_rej__ pin (Promise.cpp:176-177):
            // the thenable may call resolve/reject asynchronously, well after this
            // function returns, so pin both onto promise itself to keep them alive.
            promise->set_internal_slot("__trp_res__", Value(resolve_fn.get()));
            promise->set_internal_slot("__trp_rej__", Value(reject_fn.get()));

            std::vector<Value> then_args = {
                Value(resolve_fn.release()),
                Value(reject_fn.release())
            };

            then_fn->call(ctx, then_args, value);
        }
        
        return promise;
    }
    
    auto promise = std::make_unique<Promise>(&ctx);
    promise->fulfill(value);
    return promise;
}

std::unique_ptr<Promise> promise_resolve(const Value& value, Context& ctx) {
    return to_promise(value, ctx);
}

std::unique_ptr<Promise> promise_reject(const Value& reason, Context& ctx) {
    auto promise = std::make_unique<Promise>(&ctx);
    promise->reject(reason);
    return promise;
}

void setup_async_functions(Context& ctx) {
    Value promise_constructor = ctx.get_binding("Promise");
    if (promise_constructor.is_function()) {
        Function* promise_fn = promise_constructor.as_function();
        
        auto resolve_fn = ObjectFactory::create_native_function("resolve", 
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                Value value = args.empty() ? Value() : args[0];
                auto promise = promise_resolve(value, ctx);
                return Value(promise.release());
            });
        
        auto reject_fn = ObjectFactory::create_native_function("reject", 
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                Value reason = args.empty() ? Value() : args[0];
                auto promise = promise_reject(reason, ctx);
                return Value(promise.release());
            });
        
        promise_fn->set_property("resolve", Value(resolve_fn.release()));
        promise_fn->set_property("reject", Value(reject_fn.release()));
    }

    // CreateDynamicFunction's created function F has [[Environment]] =
    // realmF.[[GlobalEnv]] (realmF = the realm of the "AsyncFunction"
    // constructor actually invoked) -- captured once here, at registration
    // time, rather than re-derived from the call-time ctx (the caller's
    // realm under e.g. Reflect.construct(other.AsyncFunction, ...)). Mirrors
    // the same fix already applied to "eval" and the "Function" constructor.
    Context* home_ctx = &ctx;
    auto async_function_constructor = ObjectFactory::create_native_constructor_with_new_target("AsyncFunction",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            std::vector<Value> converted;
            if (home_ctx->get_engine() && home_ctx->get_engine()->code_generation_host()) {
                if (!prepare_function_source(ctx, home_ctx->get_engine(), CompileKind::AsyncFunction, args, converted)) return Value();
                args = std::span<const Value>(converted);
            }
            std::string params_str = "";
            std::string body_str = "";

            if (args.size() > 1) {
                body_str = args.back().to_string();
                for (size_t i = 0; i < args.size() - 1; ++i) {
                    if (i > 0) params_str += ",";
                    params_str += args[i].to_string();
                }
            } else if (args.size() == 1) {
                body_str = args[0].to_string();
            }

            std::string toString_src = "async function anonymous(" + params_str + "\n) {\n" + body_str + "\n}";
            std::string func_code = "(" + toString_src + ")";
            try {
                Lexer lexer(func_code);
                TokenSequence tokens = lexer.tokenize();
                Parser::ParseOptions opts;
                Parser parser(std::move(tokens), opts);
                parser.set_source(func_code);
                auto expr = parser.parse_expression();
                if (parser.has_errors() || !expr) {
                    ctx.throw_syntax_error("Invalid async function body");
                    return Value();
                }
                // Build the AsyncFunction directly (like GeneratorFunction does) instead of
                // expr->evaluate(), which doesn't preserve toString_src.
                std::vector<std::unique_ptr<Parameter>> param_clones;
                ASTNode* body_node = nullptr;
                bool matched = false;
                if (expr->get_type() == ASTNode::Type::ASYNC_FUNCTION_EXPRESSION) {
                    AsyncFunctionExpression* fe = static_cast<AsyncFunctionExpression*>(expr.get());
                    for (const auto& p : fe->get_params()) param_clones.push_back(std::unique_ptr<Parameter>(static_cast<Parameter*>(p->clone().release())));
                    body_node = fe->get_body();
                    matched = true;
                } else if (expr->get_type() == ASTNode::Type::FUNCTION_EXPRESSION) {
                    FunctionExpression* fe = static_cast<FunctionExpression*>(expr.get());
                    if (fe->is_async() && !fe->is_generator()) {
                        for (const auto& p : fe->get_params()) param_clones.push_back(std::unique_ptr<Parameter>(static_cast<Parameter*>(p->clone().release())));
                        body_node = fe->get_body();
                        matched = true;
                    }
                }
                if (matched) {
                    auto body_clone = body_node ? body_node->clone() : nullptr;
                    auto async_fn = std::make_unique<AsyncFunction>("anonymous", std::move(param_clones), std::move(body_clone), home_ctx);
                    async_fn->set_source_text(toString_src);

                    // GetPrototypeFromConstructor(newTarget, "%AsyncFunction.prototype%"):
                    // newTarget's own "prototype" if it's an object; otherwise the
                    // default comes from newTarget's OWN realm (GetFunctionRealm),
                    // falling back to this constructor's home realm when newTarget
                    // is undefined (plain `AsyncFunction(...)` call) or unowned.
                    Object* nt_obj = new_target.is_function() ? static_cast<Object*>(new_target.as_function())
                                    : new_target.is_object() ? new_target.as_object() : nullptr;
                    Value nt_proto = nt_obj ? nt_obj->get_property("prototype") : Value();
                    if (nt_proto.is_function()) {
                        async_fn->initialize_prototype(static_cast<Object*>(nt_proto.as_function()));
                    } else if (nt_proto.is_object()) {
                        async_fn->initialize_prototype(nt_proto.as_object());
                    } else {
                        Context* realm_ctx = nt_obj ? Engine::find_realm_owning_function(nt_obj) : nullptr;
                        if (!realm_ctx) realm_ctx = home_ctx;
                        if (realm_ctx->has_binding("@@AsyncFunction")) {
                            Value async_ctor = realm_ctx->get_binding("@@AsyncFunction");
                            if (async_ctor.is_function()) {
                                Value proto = async_ctor.as_function()->get_property("prototype");
                                if (proto.is_object()) async_fn->initialize_prototype(proto.as_object());
                            }
                        }
                    }
                    return Value(async_fn.release());
                }
                bool compiled = false;
                Value result = VM::run_expression(expr.get(), ctx, compiled);
                if (!compiled) {
                    ctx.throw_type_error("Internal: expression could not be compiled");
                    return Value();
                }
                if (result.is_function()) result.as_function()->set_source_text(toString_src);
                return result;
            } catch (...) {
                ctx.throw_syntax_error("Invalid async function body in AsyncFunction constructor");
                return Value();
            }
        });

    async_function_constructor->set_property("name", Value(std::string("AsyncFunction")));

    // Build AsyncFunction.prototype with correct prototype chain:
    // AsyncFunction.prototype[[Prototype]] = Function.prototype
    auto async_fn_proto = ObjectFactory::create_object();
    Object* fn_proto = ObjectFactory::get_function_prototype();
    if (fn_proto) {
        async_fn_proto->initialize_prototype(fn_proto);
    }
    // Symbol.toStringTag = "AsyncFunction"
    Symbol* to_string_tag = Symbol::get_well_known(Symbol::TO_STRING_TAG);
    if (to_string_tag) {
        async_fn_proto->set_property(to_string_tag->to_property_key(),
            Value(std::string("AsyncFunction")), PropertyAttributes::Configurable);
    }

    // AsyncFunction.prototype.constructor = AsyncFunction (must be set before releasing proto)
    async_fn_proto->set_property("constructor", Value(async_function_constructor.get()),
        static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));

    Object* async_fn_proto_ptr = async_fn_proto.get();
    async_function_constructor->set_property("prototype", Value(async_fn_proto.release()), PropertyAttributes::None);

    // Store raw pointer on constructor so AsyncFunctionExpression can find it
    async_function_constructor->set_property("__asyncProtoPtr__",
        Value(async_fn_proto_ptr), PropertyAttributes::None);

    // Per spec, AsyncFunction's [[Prototype]] is the Function constructor itself, not Function.prototype.
    Object* fn_ctor = ctx.get_built_in_object("Function");
    if (fn_ctor) async_function_constructor->initialize_prototype(fn_ctor);

    ctx.create_binding("@@AsyncFunction", Value(async_function_constructor.release()));

}

}


EventLoop::EventLoop() : next_timer_id_(1) {
}

void EventLoop::retain_context(Context* ctx) {
    if (ctx) context_use_count_[ctx]++;
}

void EventLoop::release_context(Context* ctx) {
    if (!ctx) return;
    auto it = context_use_count_.find(ctx);
    if (it == context_use_count_.end()) return;
    if (--it->second <= 0) context_use_count_.erase(it);
}

int64_t EventLoop::schedule_timer(Context& ctx, Function* callback,
                                   std::vector<Value> args,
                                   double delay_ms, bool repeating) {
    int64_t id = next_timer_id_++;

    // GC-root the callback/args on the global object until the timer fires or is cleared.
    Object* global = ctx.get_global_object();
    if (global) {
        global->set_internal_slot("__timer_" + std::to_string(id) + "_cb", Value(callback));
        for (size_t i = 0; i < args.size(); i++) {
            global->set_internal_slot("__timer_" + std::to_string(id) + "_arg" + std::to_string(i), args[i]);
        }
    }

    TimerEntry entry;
    entry.id = id;
    entry.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(delay_ms));
    entry.interval_ms = repeating ? static_cast<int64_t>(delay_ms) : -1;
    entry.callback = callback;
    entry.bound_args = std::move(args);
    entry.call_ctx = &ctx;
    retain_context(&ctx);
    timers_.push(std::move(entry));
    return id;
}

void EventLoop::clear_timer(int64_t id) {
    cancelled_ids_.insert(id);
}

bool EventLoop::run_pending_timers(Context& ctx) {
    (void)ctx;
    auto start = std::chrono::steady_clock::now();
    const auto wall_cap = std::chrono::seconds(8);
    const int64_t iteration_cap = 100000;
    int64_t iterations = 0;

    while (!timers_.empty()) {
        if (std::chrono::steady_clock::now() - start > wall_cap) return false;
        if (++iterations > iteration_cap) return false;

        TimerEntry entry = timers_.top();
        timers_.pop();

        if (cancelled_ids_.count(entry.id)) {
            cancelled_ids_.erase(entry.id);
            release_context(entry.call_ctx);
            continue;
        }

        auto now = std::chrono::steady_clock::now();
        if (entry.deadline > now) {
            std::this_thread::sleep_until(entry.deadline);
        }

        fire_timer(std::move(entry));
    }
    return true;
}

bool EventLoop::run_due_timers() {
    bool ran = false;
    // A repeating timer re-arms for a time in the future, so each entry is
    // visited at most once per call and a 0ms interval cannot hold the host here.
    const auto now = std::chrono::steady_clock::now();
    while (!timers_.empty() && timers_.top().deadline <= now) {
        TimerEntry entry = timers_.top();
        timers_.pop();

        if (cancelled_ids_.count(entry.id)) {
            cancelled_ids_.erase(entry.id);
            release_context(entry.call_ctx);
            continue;
        }

        fire_timer(std::move(entry));
        ran = true;
    }
    return ran;
}

std::optional<std::chrono::milliseconds> EventLoop::next_timer_delay() const {
    if (timers_.empty()) return std::nullopt;
    auto left = timers_.top().deadline - std::chrono::steady_clock::now();
    if (left < std::chrono::steady_clock::duration::zero()) left = std::chrono::steady_clock::duration::zero();
    return std::chrono::duration_cast<std::chrono::milliseconds>(left);
}

void EventLoop::fire_timer(TimerEntry entry) {
    RealmScope realm_scope(&realm_of(entry.call_ctx));
    Value result = entry.callback->call(*entry.call_ctx, entry.bound_args);
    (void)result;
    if (entry.call_ctx->has_exception()) {
        Value exc = entry.call_ctx->get_exception();
        entry.call_ctx->clear_exception();
        HostHooks::report_uncaught(*entry.call_ctx, exc, "timer");
    }

    bool still_active = entry.interval_ms >= 0 && !cancelled_ids_.count(entry.id);
    Object* global = entry.call_ctx->get_global_object();
    if (still_active) {
        TimerEntry next = entry;
        next.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(entry.interval_ms);
        timers_.push(std::move(next));
    } else {
        cancelled_ids_.erase(entry.id);
        release_context(entry.call_ctx);
        if (global) {
            global->delete_internal_slot("__timer_" + std::to_string(entry.id) + "_cb");
            for (size_t i = 0; i < entry.bound_args.size(); i++) {
                global->delete_internal_slot("__timer_" + std::to_string(entry.id) + "_arg" + std::to_string(i));
            }
        }
    }

    // Drain the shared job queue here so jobs queued during this callback run before the next timer fires.
    drain_microtasks();
}

void EventLoop::clear() {
    timers_ = {};
    cancelled_ids_.clear();
    microtask_queue_.clear();
    draining_queue_.clear();
    context_use_count_.clear();
}

void EventLoop::drop_realm(Realm* realm) {
    auto belongs = [realm](const MicrotaskEntry& e) { return e.realm == realm; };
    microtask_queue_.erase(std::remove_if(microtask_queue_.begin(), microtask_queue_.end(), belongs),
                           microtask_queue_.end());
    // A batch in flight is walked by index-stable iteration in drain_microtasks, so
    // its entries are emptied rather than removed.
    for (MicrotaskEntry& e : draining_queue_) {
        if (belongs(e)) { e.task = nullptr; e.keep_alive.clear(); }
    }
    std::vector<TimerEntry> kept;
    while (!timers_.empty()) {
        TimerEntry entry = timers_.top();
        timers_.pop();
        if (&realm_of(entry.call_ctx) == realm) {
            cancelled_ids_.erase(entry.id);
            release_context(entry.call_ctx);
        } else {
            kept.push_back(std::move(entry));
        }
    }
    for (TimerEntry& entry : kept) timers_.push(std::move(entry));
}

void EventLoop::queue_microtask(std::function<void()> task, std::vector<Value> keep_alive, Realm* realm) {
    if (realm && realm->dropped()) return;   // a page that was left: a promise it was waiting on settles now, and its job would run against an emptied global
    microtask_queue_.push_back({std::move(task), std::move(keep_alive), realm});
}

void EventLoop::drain_microtasks() {
    if (draining_) return;
    struct Draining {
        bool& flag;
        explicit Draining(bool& f) : flag(f) { flag = true; }
        ~Draining() { flag = false; }
    } draining(draining_);
    // Loops until empty (a job can enqueue more). The 10s cap guards against a runaway microtask chain -- unrelated to setTimeout/setInterval, which run through this same EventLoop's timer heap instead.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!microtask_queue_.empty()) {
        draining_queue_ = std::move(microtask_queue_);
        microtask_queue_.clear();
        for (auto& entry : draining_queue_) {
            if (!entry.task) continue;
            if (entry.realm && entry.realm->dropped()) continue;
            RealmScope realm_scope(entry.realm ? entry.realm : g_current_realm);
            entry.task();
        }
        draining_queue_.clear();
        if (std::chrono::steady_clock::now() > deadline) break;
    }
}

void EventLoop::gc_trace(Visitor& v) const {
    for (const auto& entry : microtask_queue_) {
        for (const auto& kept : entry.keep_alive) v.visit(kept);
    }
    for (const auto& entry : draining_queue_) {
        for (const auto& kept : entry.keep_alive) v.visit(kept);
    }
}

EventLoop& EventLoop::instance() {
    static thread_local EventLoop instance;
    return instance;
}


// The realm a function belongs to: its closure context's, or the running one.
static Realm& realm_of(Context* closure_context) {
    Realm* realm = closure_context ? closure_context->realm() : nullptr;
    return realm ? *realm : current_realm();
}

// %AsyncGeneratorPrototype%/%AsyncGeneratorFunction.prototype% of closure_context's own realm.
static Object* realm_async_generator_prototype(Context* closure_context) {
    return realm_of(closure_context).async_generator_proto;
}
static Object* realm_async_generator_function_prototype(Context* closure_context) {
    return realm_of(closure_context).async_generator_function_proto;
}

AsyncGeneratorFunction::AsyncGeneratorFunction(const std::string& name,
                                               const std::vector<std::string>& params,
                                               std::unique_ptr<ASTNode> body,
                                               Context* closure_context)
    : Function(name, params, std::move(body), closure_context) {
    set_function_kind(FunctionKind::AsyncGenerator);
    set_is_constructor(false);
    // Each async generator function gets a unique 'prototype' object inheriting from %AsyncGeneratorPrototype%
    if (AsyncGenerator::s_async_generator_prototype_()) {
        auto fn_proto = ObjectFactory::create_object();
        fn_proto->initialize_prototype(realm_async_generator_prototype(closure_context));
        PropertyDescriptor proto_desc(Value(fn_proto.release()), PropertyAttributes::Writable);
        this->set_property_descriptor("prototype", proto_desc);
        if (AsyncGenerator::s_async_generator_function_prototype_()) {
            this->initialize_prototype(realm_async_generator_function_prototype(closure_context));
        }
    }
}

AsyncGeneratorFunction::AsyncGeneratorFunction(const std::string& name,
                                               std::vector<std::unique_ptr<Parameter>> params,
                                               std::unique_ptr<ASTNode> body,
                                               Context* closure_context)
    : Function(name, std::move(params), std::move(body), closure_context) {
    set_function_kind(FunctionKind::AsyncGenerator);
    set_is_constructor(false);
    if (AsyncGenerator::s_async_generator_prototype_()) {
        auto fn_proto = ObjectFactory::create_object();
        fn_proto->initialize_prototype(realm_async_generator_prototype(closure_context));
        PropertyDescriptor proto_desc(Value(fn_proto.release()), PropertyAttributes::Writable);
        this->set_property_descriptor("prototype", proto_desc);
        if (AsyncGenerator::s_async_generator_function_prototype_()) {
            this->initialize_prototype(realm_async_generator_function_prototype(closure_context));
        }
    }
}

AsyncGeneratorFunction::AsyncGeneratorFunction(const std::string& name,
                                               ExecutableRef<const FunctionExecutable> executable,
                                               Context* closure_context)
    // create_prototype defaults to true, same as the two AST-owning
    // constructors above -- the throwaway plain-Object .prototype it builds
    // gets immediately overwritten below by the real %AsyncGeneratorPrototype%-
    // inheriting one, exactly like those two do.
    : Function(name, std::move(executable), closure_context) {
    set_function_kind(FunctionKind::AsyncGenerator);
    set_is_constructor(false);
    if (AsyncGenerator::s_async_generator_prototype_()) {
        auto fn_proto = ObjectFactory::create_object();
        fn_proto->initialize_prototype(realm_async_generator_prototype(closure_context));
        PropertyDescriptor proto_desc(Value(fn_proto.release()), PropertyAttributes::Writable);
        this->set_property_descriptor("prototype", proto_desc);
        if (AsyncGenerator::s_async_generator_function_prototype_()) {
            this->initialize_prototype(realm_async_generator_function_prototype(closure_context));
        }
    }
}

Value AsyncGeneratorFunction::call(Context& ctx, std::span<const Value> args, Value receiver) {
    auto gen_ctx = ContextFactory::create_function_context(ctx.get_engine(), &ctx, this);
    ExecContextScope gc_frame(gen_ctx.get());
    // See ContextSurvivorGuard's doc comment: no-op once gen_ctx is moved
    // into the AsyncGenerator below; catches an abrupt exit before that point
    // (e.g. a default-parameter closure that captured gen_ctx and throws).
    ContextSurvivorGuard survivor_guard(gen_ctx, ctx.get_engine());

    if (is_strict()) gen_ctx->set_strict_mode(true);

    Value bound_this = receiver;
    if (is_arrow() && has_arrow_this()) {
        bound_this = arrow_this();
    } else if (!gen_ctx->is_strict_mode()) {
        if (bound_this.is_undefined() || bound_this.is_null()) {
            Object* global = ctx.get_global_object();
            if (global) bound_this = Value(global);
        } else {
            bound_this = ObjectFactory::box_primitive_this_sloppy(ctx, bound_this);
        }
    }
    try {
        gen_ctx->create_binding("this", bound_this, true);
    } catch (...) {
        gen_ctx->set_binding("this", bound_this);
    }

    // Super bindings, same as Function::call. Without the home object an async
    // generator method that overrides a parent method of the same name resolves
    // super back onto itself.
    const ClassSlots& agen_slots = class_slots();
    if (agen_slots.super_ctor) {
        gen_ctx->create_binding("__super__", Value(agen_slots.super_ctor), false);
        if (agen_slots.is_static_method) {
            gen_ctx->create_binding("__super_is_static__", Value(true), false);
        }
    }
    if (agen_slots.home_object) {
        gen_ctx->create_binding("__home_object__", Value(agen_slots.home_object), false);
    }

    // A named class's own name is bound as an immutable self-reference inside its
    // methods (__closure_const_<name>) -- see ClassDeclaration::evaluate. Everything
    // else resolves through closure_environment_, no materialization needed.
    // Counted (not just applied) so get_suspendable_chunk's lazy compile below
    // can tell the compiler's env_bound slot predictor how many of these
    // bindings actually landed ahead of the parameters -- see EnvSlotHazards.
    int closure_slot_count = 0;
    auto prop_keys = get_internal_property_keys();
    for (const auto& key : prop_keys) {
        if (key.length() > 10 && key.substr(0, 10) == "__closure_" && key.substr(0, 16) != "__closure_const_") {
            std::string var_name = key.substr(10);
            if (has_property("__closure_const_" + var_name)) {
                Value closure_value = get_property(key);
                gen_ctx->create_lexical_binding(var_name, closure_value, false);
                closure_slot_count++;
            }
        }
    }

    // Spec 15.8.4 NamedEvaluation / FunctionDeclarationInstantiation: a named
    // AsyncGeneratorExpression binds its own name as an immutable self-reference
    // inside its body (assignment is silently ignored in sloppy mode, throws in strict).
    bool self_name_slot = false;
    {
        const std::string& fn_name = get_name();
        if (get_executable() && get_executable()->needs_self_binding && !fn_name.empty() && fn_name != "<anonymous>" && !gen_ctx->has_binding(fn_name)) {
            gen_ctx->create_binding(fn_name, Value(this), false);
            self_name_slot = true;
        }
    }

    // Bind parameters
    const auto& param_objs = get_parameter_objects();
    if (get_arity() != 0) {
        size_t regular_count = 0;
        for (size_t i = 0; i < get_arity(); i++) {
            if (!param_is_rest(i)) regular_count++;
        }
        gen_ctx->set_eval_arguments_conflict(true);
        {
            std::unordered_set<std::string> pnames;
            for (const auto& n : get_parameters()) {
                if (!n.empty()) pnames.insert(n);
            }
            gen_ctx->set_eval_param_names(std::move(pnames));
        }
        gen_ctx->set_in_param_eval(true);
        for (size_t i = 0; i < get_arity(); ++i) {
            const Parameter* param = parameter_node(i);
            // Only a parameter carrying something to run keeps a node; the
            // rest are a name and a bit.
            const std::string& pname_i = get_parameters()[i];
            if (param_is_rest(i)) {
                auto rest_arr = ObjectFactory::create_array(0);
                for (size_t j = regular_count; j < args.size(); ++j) rest_arr->push(args[j]);
                Value rest_val(rest_arr.release());
                if (param && param->has_destructuring()) {
                    VM::run_pattern_binder(param, *gen_ctx, rest_val);
                    if (gen_ctx->has_exception()) {
                        gen_ctx->set_in_param_eval(false);
                        ctx.throw_exception(gen_ctx->get_exception(), true);
                        return Value();
                    }
                } else {
                    gen_ctx->create_binding(param->get_name()->get_name(), rest_val, false);
                }
            } else {
                const std::string& pname = pname_i;
                // Create TDZ binding first so self-referential defaults (x = x) throw ReferenceError
                if (!pname.empty() && !(param && param->has_destructuring())) {
                    if (gen_ctx->get_lexical_environment())
                        gen_ctx->get_lexical_environment()->create_uninitialized_binding(pname);
                }
                Value arg_val;
                if (i < args.size() && !args[i].is_undefined()) {
                    arg_val = args[i];
                } else if (param && param->has_default()) {
                    arg_val = VM::run_default_value(param, *gen_ctx);
                    if (gen_ctx->has_exception()) {
                        gen_ctx->set_in_param_eval(false);
                        ctx.throw_exception(gen_ctx->get_exception(), true);
                        return Value();
                    }
                }
                if (param && param->has_destructuring()) {
                    VM::run_pattern_binder(param, *gen_ctx, arg_val);
                    {
                        if (gen_ctx->has_exception()) {
                            gen_ctx->set_in_param_eval(false);
                            ctx.throw_exception(gen_ctx->get_exception(), true);
                            return Value();
                        }
                    }
                } else if (!pname.empty()) {
                    // Initialize the binding (was in TDZ during default evaluation)
                    if (gen_ctx->get_lexical_environment())
                        gen_ctx->get_lexical_environment()->initialize_binding(pname, arg_val);
                    else
                        gen_ctx->create_binding(pname, arg_val, true);
                }
            }
        }
        gen_ctx->set_in_param_eval(false);
    } else {
        const auto& params = get_parameters();
        for (size_t i = 0; i < params.size(); ++i) {
            Value arg = i < args.size() ? args[i] : Value();
            gen_ctx->create_binding(params[i], arg);
        }
    }

    // Compile now so the arguments-object check below can see needs_arguments.
    // Everything above that lands in gen_ctx ahead of the parameter bindings
    // further down is already known at this point -- see EnvSlotHazards.
    EnvSlotHazards susp_hazards;
    susp_hazards.closure_slot_count = closure_slot_count;
    susp_hazards.home_object = agen_slots.home_object != nullptr;
    susp_hazards.super_ctor = agen_slots.super_ctor != nullptr;
    susp_hazards.is_static_method = agen_slots.is_static_method;
    susp_hazards.self_name_slot = self_name_slot;
    const BytecodeChunk* susp_chunk = get_suspendable_chunk(*gen_ctx, &susp_hazards);

    // The chunk always compiles with an empty parameter list (see
    // VM::compile_suspendable), so needs_arguments only reflects the body;
    // check defaults/destructuring for `arguments` separately.
    bool params_need_arguments = false;
    for (const auto& p : param_objs) {
        if (!p) continue;
        if ((p->has_default() && BytecodeCompiler::references_arguments(p->get_default_value())) ||
            (p->has_destructuring() && BytecodeCompiler::references_arguments(p->get_destructuring_pattern()))) {
            params_need_arguments = true;
            break;
        }
    }

    // arguments object -- skipped when nothing needs it, mirroring Function::call.
    if (!susp_chunk || susp_chunk->needs_arguments || params_need_arguments) {
        create_arguments_object(*gen_ctx, args);
    }

    // FDI step 27: param-default closures must not see the body's `var`s, so the body gets its own variable environment.
    Environment* param_env = nullptr;
    {
        bool has_complex_params = false;
        for (const auto& p : param_objs) {
            if (p && (p->has_default() || p->has_destructuring())) { has_complex_params = true; break; }
        }
        if (has_complex_params) {
            // Captured before the push: the parameters stay in this scope, and
            // a body var of the same name is seeded from one (spec FDI step 28).
            param_env = gen_ctx->get_lexical_environment();
            if (param_env) param_env->mark_per_call_scope();
            gen_ctx->push_block_scope();
            gen_ctx->set_variable_environment(gen_ctx->get_lexical_environment());
        }
    }

    // FunctionDeclarationInstantiation: hoist `var` declarations to the top of
    // the function body before it executes (see AsyncFunction::call for rationale).
    // Only the tree-walked path needs this: a compiled body creates its own
    // var bindings from the chunk's environment when VM::run enters it.
    if (!susp_chunk) {
        if (ASTNode* body = ast_body(); body && body->get_type() == ASTNode::Type::BLOCK_STATEMENT) {
            scan_for_var_declarations(body, *gen_ctx, param_env);
        }
    }

    Context* outer_ctx = ctx.get_engine() ? ctx.get_engine()->get_global_context() : &ctx;
    auto async_gen = std::make_unique<AsyncGenerator>(std::move(gen_ctx), this, outer_ctx);
    // OrdinaryCreateFromConstructor: the instance inherits from this function's
    // own "prototype" object, not %AsyncGeneratorPrototype% directly.
    Value own_proto = get_property("prototype");
    if (own_proto.is_object()) async_gen->initialize_prototype(own_proto.as_object());
    return Value(async_gen.release());
}

const BytecodeChunk* AsyncGeneratorFunction::get_suspendable_chunk(Context& ctx, const EnvSlotHazards* hazards) {
    const FunctionExecutable* exe = get_executable().get();
    if (!exe) return nullptr;
    if (exe->suspendable_incompatible) return nullptr;
    if (exe->suspendable_chunk) return exe->suspendable_chunk.get();
    // A `with` in the captured chain holds every free name this body writes,
    // and the reference has to be bound before the right side runs. The chain
    // is fixed at closure creation, so one check decides for good.
    bool outer_with = false;
    for (Environment* e = ctx.get_lexical_environment(); e; e = e->get_outer()) {
        if (e->is_with_environment()) { outer_with = true; break; }
    }
    exe->suspendable_chunk = VM::compile_suspendable(ast_body(), parameter_bound_names(), outer_with, hazards);
    if (!exe->suspendable_chunk) { exe->suspendable_incompatible = true; return nullptr; }
    Collector::write_barrier(this);
    // See Function::call_default_impl: the root list's skip has to be told a chunk appeared.
    exe->mark_feedback_dirty();
    return exe->suspendable_chunk.get();
}

void AsyncGeneratorFunction::trace(Visitor& v) {
    // suspendable_chunk is already covered by Function::trace_default's own
    // call into FunctionExecutable::trace_chunks_if_needed.
    Function::trace_default(v);
}

}
