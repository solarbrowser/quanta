/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/runtime/Generator.h"
#include <span>
#include "quanta/core/gc/Heap.h"
#include "quanta/core/runtime/FiberStackPool.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/gc/FiberRegistry.h"
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/CallStack.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/Iterator.h"
#include "quanta/parser/AST.h"
#include "quanta/parser/Parser.h"
#include "quanta/core/vm/Interpreter.h"
#include "quanta/core/vm/BytecodeCompiler.h"
#include <iostream>

namespace Quanta {

// 120, which the heap rounds to its 128 class -- the same cell it occupied
// when it also carried a body pointer, so dropping that one costs nothing
// here and buys the parse tree back everywhere else.
#if defined(__GLIBCXX__)
static_assert(sizeof(Generator) == 128);
#else
static_assert(sizeof(Generator) <= 192);
#endif

void Generator::trace(Visitor& v) {
    Object::trace_default(v);
    v.visit_object(generator_function_);
    v.visit_context(generator_context_);
    v.visit_context(outer_context_);
    v.visit(yielded_value_);
    v.visit(yielded_result_);
    v.visit(sent_value_);
    v.visit(throw_value_);
    v.visit(return_argument_);
    Collector::trace_suspended_fiber(v, fiber_);
}



constinit thread_local Generator* Generator::current_generator_ = nullptr;
constinit thread_local size_t Generator::current_yield_counter_ = 0;

void Generator::fiber_entry(mco_coro* co) {
    Generator* gen = static_cast<Generator*>(mco_get_user_data(co));
    gen->run_body();
}

void Generator::run_body() {
    try {
        // Asked of the function rather than held as a pointer: the compiled
        // form below never reads the tree, so keeping one here meant every
        // live generator pinned its function's parse tree for nothing.
        if (generator_function_ && generator_function_->has_runnable_body()) {
            // Bindings already live in generator_context_; a delegated yield
            // suspends the fiber from inside the VM dispatch loop, so the
            // compiled form needs no resumable state of its own.
            auto* gen_fn = static_cast<GeneratorFunction*>(generator_function_);
            const BytecodeChunk* chunk = gen_fn ? gen_fn->get_suspendable_chunk(*generator_context_) : nullptr;
            if (chunk) {
                Value vm_result = VM::run_suspendable_chunk(*chunk, *generator_context_, gen_fn);
                if (!vm_result.is_undefined() && !generator_context_->has_return_value() &&
                    !generator_context_->has_exception()) {
                    generator_context_->set_return_value(vm_result);
                }
            } else {
                generator_context_->throw_type_error(
                    "Internal: function body could not be compiled");
            }
        }
    } catch (const GeneratorReturnException& e) {
        // return() called -- generator terminated cleanly. Record the argument so
        // a next() that resumed a `yield` inside a finally block still reports it;
        // a `return` in that finally has already set its own value and wins.
        if (!generator_context_->has_return_value()) {
            generator_context_->set_return_value(e.return_value);
        }
    } catch (const std::exception&) {
        // Other exceptions -- propagated via generator_context_
    } catch (...) {}
    state_ = State::Completed;
    quanta_fiber_yield(&fiber_);
}

// The realm a function belongs to: its closure context's, or the running one.
static Realm& realm_of(Context* closure_context) {
    Realm* realm = closure_context ? closure_context->realm() : nullptr;
    return realm ? *realm : current_realm();
}

Generator::Generator(Function* gen_func, Context* ctx, Context* outer_ctx)
    : CustomObjectBase(ObjectType::Custom), generator_function_(gen_func), generator_context_(ctx),
      state_(State::SuspendedStart), outer_context_(outer_ctx) {
    set_custom_kind(CustomKind::Generator);
    if (gen_func) {
        Value fn_proto = gen_func->get_property("prototype");
        if (fn_proto.is_object()) {
            initialize_prototype(fn_proto.as_object());
        } else if (Object* default_proto = realm_of(gen_func->get_closure_context()).generator_proto) {
            // GetPrototypeFromConstructor's fallback: the function's own realm.
            initialize_prototype(default_proto);
        }
    }

}

void Generator::ensure_fiber() {
    if (fiber_.co) return;
    // Built on the first resume rather than with the generator. A generator
    // that is made and never run -- one whose consumer breaks out of the loop
    // on the first value, or that is put in a list and dropped -- pays for a
    // stack, a control block and a registry entry it never touches, and the
    // stack is the expensive part.
    mco_desc desc = mco_desc_init(fiber_entry, STACK_SIZE);
    desc.user_data = this;
    desc.alloc_cb = fiber_alloc_cb;
    desc.dealloc_cb = fiber_dealloc_cb;
    mco_create(&fiber_.co, &desc);
    static const bool strong = std::getenv("QUANTA_STRONG_GENERATORS") != nullptr;
    fiber_.owner_traced = !strong;
    fiber_.weak_capable = !strong;
    FiberRegistry::register_fiber(this, static_cast<char*>(fiber_.co->stack_base),
                                   fiber_.co->stack_size, &fiber_, this);
}

Generator::~Generator() {
    release_fiber();
}

void Generator::release_fiber() {
    if (!fiber_.co) return;
    FiberRegistry::unregister_fiber(this);
    fiber_roots_forget(fiber_);
    EnvironmentRoot::purge(fiber_.co->stack_base, static_cast<char*>(fiber_.co->stack_base) + fiber_.co->stack_size);
    mco_destroy(fiber_.co);
    fiber_.co = nullptr;
}

Generator::GeneratorResult Generator::next(const Value& value) {
    if (state_ == State::Completed) {
        return GeneratorResult(Value(), true);
    }
    if (fiber_.abandoned()) return GeneratorResult(Value(), true);  // its realm was left
    sent_value_ = value;
    throwing_ = false;
    returning_ = false;
    // Direct-assigned traced field: re-gray for an open incremental cycle.
    Collector::write_barrier(this);

    state_ = State::Executing;
    Generator* prev = current_generator_;
    current_generator_ = this;
    {
        ensure_fiber();
        // The body runs in the generator function's realm, whoever called next().
        RealmScope realm_scope(&realm_of(generator_context_));
        GeneratorFrameGuard frame(&generator_context_->get_current_filename(), generator_function_);
        FiberEnterScope enter_scope;
        quanta_fiber_resume(&fiber_);
        Collector::write_barrier(this);
    }
    current_generator_ = prev;
    if (state_ == State::Completed) release_fiber();

    if (state_ == State::Completed) {
        if (generator_context_->has_exception()) {
            Value exc = generator_context_->get_exception();
            generator_context_->clear_exception();
            return GeneratorResult::make_exception(exc);
        }
        Value ret_val;
        if (generator_context_->has_return_value()) {
            ret_val = generator_context_->get_return_value();
            generator_context_->clear_return_value();
        }
        return GeneratorResult(ret_val, true);
    }
    if (generator_context_->has_exception()) {
        Value exc = generator_context_->get_exception();
        generator_context_->clear_exception();
        return GeneratorResult::make_exception(exc);
    }
    if (yield_raw_result_) {
        yield_raw_result_ = false;
        return GeneratorResult::make_raw(yielded_result_);
    }
    return GeneratorResult(yielded_value_, false);
}

Generator::GeneratorResult Generator::return_value(const Value& value) {
    if (fiber_.abandoned()) return GeneratorResult(value, true);  // its realm was left
    if (state_ == State::Completed || state_ == State::SuspendedStart) {
        state_ = State::Completed;
        release_fiber();
        return GeneratorResult(value, true);
    }
    returning_ = true;
    return_argument_ = value;
    sent_value_ = Value();
    Collector::write_barrier(this);

    state_ = State::Executing;
    Generator* prev = current_generator_;
    current_generator_ = this;
    {
        ensure_fiber();
        // The body runs in the generator function's realm, whoever called next().
        RealmScope realm_scope(&realm_of(generator_context_));
        GeneratorFrameGuard frame(&generator_context_->get_current_filename(), generator_function_);
        FiberEnterScope enter_scope;
        quanta_fiber_resume(&fiber_);
        Collector::write_barrier(this);
    }
    current_generator_ = prev;
    if (state_ == State::Completed) release_fiber();

    // Check if the fiber propagated an exception (e.g. IteratorClose threw TypeError).
    if (generator_context_->has_exception()) {
        Value exc = generator_context_->get_exception();
        generator_context_->clear_exception();
        return GeneratorResult::make_exception(exc);
    }
    // A `finally` block's own return overrides the return() completion -- same precedence
    // as next()'s check below.
    if (generator_context_->has_return_value()) {
        Value ret_val = generator_context_->get_return_value();
        generator_context_->clear_return_value();
        return GeneratorResult(ret_val, true);
    }
    // A `yield` inside a finally block observes the return completion mid-unwind
    // and suspends again, so return() is not necessarily the last word: report the
    // yielded value and let the next resume carry the completion to the end.
    if (state_ != State::Completed) {
        if (yield_raw_result_) {
            yield_raw_result_ = false;
            return GeneratorResult::make_raw(yielded_result_);
        }
        return GeneratorResult(yielded_value_, false);
    }
    // The fiber may have updated return_argument_ (e.g. yield* delegating to inner
    // iterator whose return() returns a different value). Use it as the return value.
    return GeneratorResult(return_argument_, true);
}

Generator::GeneratorResult Generator::throw_exception(const Value& exception) {
    if (fiber_.abandoned()) return GeneratorResult(Value(), true);  // its realm was left
    if (state_ == State::Completed || state_ == State::SuspendedStart) {
        // Per spec 27.5.3.4: throw() on a never-started/completed generator completes it directly.
        state_ = State::Completed;
        release_fiber();
        generator_context_->throw_exception(exception, true);
        return GeneratorResult(Value(), true);
    }
    throwing_ = true;
    throw_value_ = exception;
    sent_value_ = Value();
    Collector::write_barrier(this);

    state_ = State::Executing;
    Generator* prev = current_generator_;
    current_generator_ = this;
    {
        ensure_fiber();
        // The body runs in the generator function's realm, whoever called next().
        RealmScope realm_scope(&realm_of(generator_context_));
        GeneratorFrameGuard frame(&generator_context_->get_current_filename(), generator_function_);
        FiberEnterScope enter_scope;
        quanta_fiber_resume(&fiber_);
        Collector::write_barrier(this);
    }
    current_generator_ = prev;
    if (state_ == State::Completed) release_fiber();

    if (state_ == State::Completed) {
        if (generator_context_->has_exception()) {
            Value exc = generator_context_->get_exception();
            generator_context_->clear_exception();
            return GeneratorResult::make_exception(exc);
        }
        Value ret_val;
        if (generator_context_->has_return_value()) {
            ret_val = generator_context_->get_return_value();
            generator_context_->clear_return_value();
        }
        return GeneratorResult(ret_val, true);
    }
    if (generator_context_->has_exception()) {
        Value exc = generator_context_->get_exception();
        generator_context_->clear_exception();
        return GeneratorResult::make_exception(exc);
    }
    // An inner iterator that caught a forwarded throw and yielded again
    // answers with a result object, which travels out untouched.
    if (yield_raw_result_) {
        yield_raw_result_ = false;
        return GeneratorResult::make_raw(yielded_result_);
    }
    return GeneratorResult(yielded_value_, false);
}

void Generator::complete_generator(const Value& value) {
    (void)value;
    state_ = State::Completed;
    release_fiber();
}

Value Generator::generator_next(Context& ctx, std::span<const Value> args, Value receiver) {
    Object* this_obj = receiver.as_object_or_null();
    if (!this_obj) {
        ctx.throw_type_error("Generator.prototype.next requires a generator this");
        return Value();
    }

    if (this_obj->get_type() != Object::ObjectType::Custom) {
        ctx.throw_type_error("Generator.prototype.next called on non-generator");
        return Value();
    }

    Generator* generator = static_cast<Generator*>(this_obj);
    if (generator->get_state() == Generator::State::Executing) {
        ctx.throw_type_error("Generator is already executing");
        return Value();
    }
    Value sent_value = args.empty() ? Value() : args[0];

    auto result = generator->next(sent_value);

    if (result.has_exception) {
        ctx.throw_exception(result.exception, true);
        return Value();
    }

    // yield* propagates the inner iterator's result object directly
    if (result.raw_result) return result.value;

    return Iterator::create_iterator_result(result.value, result.done, generator->get_context());
}

Value Generator::generator_return(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    if (!this_value.is_object()) {
        ctx.throw_type_error("Generator.prototype.return called on non-object");
        return Value();
    }

    Object* obj = this_value.as_object();
    if (obj->get_type() != Object::ObjectType::Custom) {
        ctx.throw_type_error("Generator.prototype.return called on non-generator");
        return Value();
    }

    Generator* generator = static_cast<Generator*>(obj);
    if (generator->get_state() == Generator::State::Executing) {
        ctx.throw_type_error("Generator is already executing");
        return Value();
    }
    Value return_val = args.empty() ? Value() : args[0];

    auto result = generator->return_value(return_val);

    if (result.has_exception) {
        ctx.throw_exception(result.exception, true);
        return Value();
    }

    // A yield* that forwarded this return answers with the inner iterator's
    // own result object, not one rebuilt from value/done.
    if (result.raw_result) return result.value;

    return Iterator::create_iterator_result(result.value, result.done, generator->get_context());
}

Value Generator::generator_throw(Context& ctx, std::span<const Value> args, Value receiver) {
    Value this_value = receiver;
    if (!this_value.is_object()) {
        ctx.throw_type_error("Generator.prototype.throw called on non-object");
        return Value();
    }

    Object* obj = this_value.as_object();
    if (obj->get_type() != Object::ObjectType::Custom) {
        ctx.throw_type_error("Generator.prototype.throw called on non-generator");
        return Value();
    }

    Generator* generator = static_cast<Generator*>(obj);
    if (generator->get_state() == Generator::State::Executing) {
        ctx.throw_type_error("Generator is already executing");
        return Value();
    }
    Value exception = args.empty() ? Value() : args[0];

    auto result = generator->throw_exception(exception);

    if (result.has_exception) {
        ctx.throw_exception(result.exception, true);
        return Value();
    }

    // If the generator context has an uncaught exception, propagate to outer context
    if (generator->generator_context_->has_exception()) {
        Value ex = generator->generator_context_->get_exception();
        generator->generator_context_->clear_exception();
        ctx.throw_exception(ex);
        return Value();
    }

    // A yield* that forwarded this throw answers with the inner iterator's
    // own result object, not one rebuilt from value/done.
    if (result.raw_result) return result.value;

    return Iterator::create_iterator_result(result.value, result.done, generator->get_context());
}

void Generator::setup_generator_prototype(Context& ctx) {
    // %GeneratorPrototype% inherits from %IteratorPrototype%, has own next/return/throw
    auto gen_prototype = ObjectFactory::create_object();
    if (Iterator::s_iterator_prototype_()) {
        gen_prototype->initialize_prototype(Iterator::s_iterator_prototype_());
    }

    auto next_fn = ObjectFactory::create_native_function("next", generator_next, 1);
    s_generator_next_fn_() = next_fn.get();
    gen_prototype->set_property("next", Value(next_fn.release()), PropertyAttributes::BuiltinFunction);

    auto return_fn = ObjectFactory::create_native_function("return", generator_return, 1);
    gen_prototype->set_property("return", Value(return_fn.release()), PropertyAttributes::BuiltinFunction);

    auto throw_fn = ObjectFactory::create_native_function("throw", generator_throw, 1);
    gen_prototype->set_property("throw", Value(throw_fn.release()), PropertyAttributes::BuiltinFunction);

    // Generators are both iterators and iterables: [Symbol.iterator]() returns this
    Symbol* iter_sym = Symbol::get_well_known(Symbol::ITERATOR);
    if (iter_sym) {
        auto iter_fn = ObjectFactory::create_native_function("@@iterator",
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                (void)args;
                return receiver;
            });
        gen_prototype->set_property(iter_sym->to_property_key(), Value(iter_fn.release()));
    }

    Symbol* tag_sym = Symbol::get_well_known(Symbol::TO_STRING_TAG);
    if (tag_sym) {
        PropertyDescriptor gen_tag(Value(std::string("Generator")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
        gen_prototype->set_property_descriptor(tag_sym->to_property_key(), gen_tag);
    }

    s_generator_prototype_() = gen_prototype.get();
    ctx.create_binding("@@GeneratorPrototype", Value(gen_prototype.release()));

    // %GeneratorFunction.prototype% -- [[Prototype]] of all generator functions
    // Per spec: %GeneratorFunction.prototype%.[[Prototype]] = %Function.prototype%
    auto gen_fn_proto = ObjectFactory::create_object();
    Object* func_proto = ObjectFactory::get_function_prototype();
    gen_fn_proto->initialize_prototype(func_proto ? func_proto : s_generator_prototype_());
    if (tag_sym) {
        PropertyDescriptor gf_tag(Value(std::string("GeneratorFunction")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
        gen_fn_proto->set_property_descriptor(tag_sym->to_property_key(), gf_tag);
    }
    // %GeneratorFunction.prototype%.prototype = %GeneratorPrototype% (27.3.3.2: non-writable, non-enumerable, configurable)
    PropertyDescriptor gfp_proto_desc(Value(s_generator_prototype_()), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    gen_fn_proto->set_property_descriptor("prototype", gfp_proto_desc);

    s_generator_function_prototype_() = gen_fn_proto.get();
    ctx.create_binding("@@GeneratorFunctionPrototype", Value(gen_fn_proto.release()));

    // GeneratorFunction constructor
    // CreateDynamicFunction's created function F has [[Environment]] =
    // realmF.[[GlobalEnv]] (realmF = the realm of the "GeneratorFunction"
    // constructor actually invoked) -- captured once here, at registration
    // time, rather than re-derived from the call-time ctx (the caller's
    // realm under e.g. Reflect.construct(other.GeneratorFunction, ...)).
    // Mirrors the same fix applied to "eval"/"Function"/"AsyncFunction".
    Context* gen_home_ctx = &ctx;
    auto generator_function_constructor = ObjectFactory::create_native_constructor_with_new_target("GeneratorFunction",
        [gen_home_ctx](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            std::vector<Value> converted;
            if (gen_home_ctx->get_engine() && gen_home_ctx->get_engine()->code_generation_host()) {
                if (!prepare_function_source(ctx, gen_home_ctx->get_engine(), CompileKind::GeneratorFunction, args, converted)) return Value();
                args = std::span<const Value>(converted);
            }
            // GetPrototypeFromConstructor(newTarget, "%GeneratorFunction.prototype%"):
            // newTarget's own "prototype" if it's an object; otherwise the default
            // comes from newTarget's OWN realm (GetFunctionRealm), falling back to
            // this constructor's home realm when newTarget is undefined/unowned.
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
                if (!realm_ctx) realm_ctx = gen_home_ctx;
                if (realm_ctx->has_binding("@@GeneratorFunctionPrototype")) {
                    Value v = realm_ctx->get_binding("@@GeneratorFunctionPrototype");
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
            std::string toString_src = "function* anonymous(" + params_str + "\n) {\n" + body_str + "\n}";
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
                        if (fe->is_generator()) {
                            auto body_clone = fe->get_body() ? fe->get_body()->clone() : nullptr;
                            auto gen_fn = std::make_unique<GeneratorFunction>("anonymous", clone_params(fe->get_params()), std::move(body_clone), gen_home_ctx);
                            gen_fn->set_source_text(toString_src);
                            if (resolved_proto) gen_fn->initialize_prototype(resolved_proto);
                            return Value(gen_fn.release());
                        }
                    } else if (expr->get_type() == ASTNode::Type::FUNCTION_DECLARATION) {
                        FunctionDeclaration* fd = static_cast<FunctionDeclaration*>(expr.get());
                        if (fd->is_generator()) {
                            auto body_clone = fd->get_body() ? fd->get_body()->clone() : nullptr;
                            auto gen_fn = std::make_unique<GeneratorFunction>("anonymous", clone_params(fd->get_params()), std::move(body_clone), gen_home_ctx);
                            gen_fn->set_source_text(toString_src);
                            if (resolved_proto) gen_fn->initialize_prototype(resolved_proto);
                            return Value(gen_fn.release());
                        }
                    }
                }
            } catch (...) {}

            auto gen_fn = std::make_unique<GeneratorFunction>("anonymous", param_names, nullptr, gen_home_ctx);
            gen_fn->set_source_text(toString_src);
            if (resolved_proto) gen_fn->initialize_prototype(resolved_proto);
            return Value(gen_fn.release());
        });

    generator_function_constructor->set_property("name", Value(std::string("GeneratorFunction")));

    if (s_generator_function_prototype_()) {
        s_generator_function_prototype_()->set_property("constructor", Value(generator_function_constructor.get()), PropertyAttributes::Configurable);
        generator_function_constructor->set_property("prototype", Value(s_generator_function_prototype_()), PropertyAttributes::None);
    }
    // Per spec 27.5.1.1: %GeneratorPrototype%.constructor is %GeneratorFunction.prototype%, not %GeneratorFunction%.
    PropertyDescriptor gp_ctor_desc(Value(s_generator_function_prototype_()),
        static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
    s_generator_prototype_()->set_property_descriptor("constructor", gp_ctor_desc);

    ctx.create_binding("GeneratorFunction", Value(generator_function_constructor.release()));
}

void Generator::set_current_generator(Generator* gen) {
    current_generator_ = gen;
}

Generator* Generator::get_current_generator() {
    return current_generator_;
}

size_t Generator::increment_yield_counter() {
    return ++current_yield_counter_;
}

void Generator::reset_yield_counter() {
    current_yield_counter_ = 0;
}


// %GeneratorPrototype%/%GeneratorFunction.prototype% of closure_context's own realm.
static Object* realm_generator_prototype(Context* closure_context) {
    return realm_of(closure_context).generator_proto;
}
static Object* realm_generator_function_prototype(Context* closure_context) {
    return realm_of(closure_context).generator_function_proto;
}

GeneratorFunction::GeneratorFunction(const std::string& name,
                                   std::vector<std::unique_ptr<Parameter>> params,
                                   std::unique_ptr<ASTNode> body,
                                   Context* closure_context)
    : Function(name, std::move(params), std::move(body), closure_context) {
    set_function_kind(FunctionKind::Generator);
    set_is_constructor(false);
    if (Generator::s_generator_prototype_()) {
        Object* gen_proto = realm_generator_prototype(closure_context);
        auto fn_proto = ObjectFactory::create_object();
        fn_proto->initialize_prototype(gen_proto);
        // Spec 25.2.4.2: no own properties; 25.2.4.3: writable, non-enumerable, non-configurable
        PropertyDescriptor proto_desc(Value(fn_proto.release()), PropertyAttributes::Writable);
        this->set_property_descriptor("prototype", proto_desc);
        if (Generator::s_generator_function_prototype_()) {
            this->initialize_prototype(realm_generator_function_prototype(closure_context));
        }
    }
}

GeneratorFunction::GeneratorFunction(const std::string& name,
                                   const std::vector<std::string>& params,
                                   std::unique_ptr<ASTNode> body,
                                   Context* closure_context)
    : Function(name, params, std::move(body), closure_context) {
    set_function_kind(FunctionKind::Generator);
    set_is_constructor(false);
    // Each generator function gets a unique 'prototype' object inheriting from %GeneratorPrototype%
    if (Generator::s_generator_prototype_()) {
        Object* gen_proto = realm_generator_prototype(closure_context);
        auto fn_proto = ObjectFactory::create_object();
        fn_proto->initialize_prototype(gen_proto);
        // Spec 25.2.4.2: no own properties; 25.2.4.3: writable, non-enumerable, non-configurable
        PropertyDescriptor proto_desc(Value(fn_proto.release()), PropertyAttributes::Writable);
        this->set_property_descriptor("prototype", proto_desc);

        if (Generator::s_generator_function_prototype_()) {
            this->initialize_prototype(realm_generator_function_prototype(closure_context));
        }
    }
}

GeneratorFunction::GeneratorFunction(const std::string& name,
                                   ExecutableRef<const FunctionExecutable> executable,
                                   Context* closure_context)
    // create_prototype defaults to true, same as the two AST-owning
    // constructors above -- the throwaway plain-Object .prototype it builds
    // gets immediately overwritten below by the real %GeneratorPrototype%-
    // inheriting one, exactly like those two do.
    : Function(name, std::move(executable), closure_context) {
    set_function_kind(FunctionKind::Generator);
    set_is_constructor(false);
    if (Generator::s_generator_prototype_()) {
        Object* gen_proto = realm_generator_prototype(closure_context);
        auto fn_proto = ObjectFactory::create_object();
        fn_proto->initialize_prototype(gen_proto);
        PropertyDescriptor proto_desc(Value(fn_proto.release()), PropertyAttributes::Writable);
        this->set_property_descriptor("prototype", proto_desc);
        if (Generator::s_generator_function_prototype_()) {
            this->initialize_prototype(realm_generator_function_prototype(closure_context));
        }
    }
}

Value GeneratorFunction::call(Context& ctx, std::span<const Value> args, Value receiver) {
    auto generator = create_generator(ctx, args, receiver);
    return Value(generator.release());
}

std::unique_ptr<Generator> GeneratorFunction::create_generator(Context& ctx, std::span<const Value> args, Value receiver) {
    // Use proper function context with lexical environment (same as Function::call)
    auto gen_context_ptr = ContextFactory::create_function_context(ctx.get_engine(), &ctx, this);
    ExecContextScope gc_frame(gen_context_ptr.get());
    // See ContextSurvivorGuard's doc comment: an abrupt exit (e.g. a default
    // parameter's closure throwing) must not free a context a live closure
    // still references. No-op on the success path (context is .release()'d
    // into the Generator below, before this guard's destructor runs).
    ContextSurvivorGuard survivor_guard(gen_context_ptr, ctx.get_engine());
    Context& gen_context = *gen_context_ptr;

    if (is_strict()) gen_context.set_strict_mode(true);

    // Bind 'this' with sloppy-mode global coercion
    Value bound_this_g = receiver;
    if (is_arrow() && has_arrow_this()) {
        bound_this_g = arrow_this();
    } else if (!gen_context.is_strict_mode()) {
        if (bound_this_g.is_undefined() || bound_this_g.is_null()) {
            Object* global = ctx.get_global_object();
            if (global) bound_this_g = Value(global);
        } else {
            bound_this_g = ObjectFactory::box_primitive_this_sloppy(ctx, bound_this_g);
        }
    }
    try {
        gen_context.create_binding("this", bound_this_g, true);
    } catch (...) {
        gen_context.set_binding("this", bound_this_g);
    }

    // Super bindings, same as Function::call and Async's exec context. Without the
    // home object a generator method that overrides a parent method of the same
    // name resolves super back onto itself.
    const ClassSlots& gen_slots = class_slots();
    if (gen_slots.super_ctor) {
        gen_context.create_binding("__super__", Value(gen_slots.super_ctor), false);
        if (gen_slots.is_static_method) {
            gen_context.create_binding("__super_is_static__", Value(true), false);
        }
    }
    if (gen_slots.home_object) {
        gen_context.create_binding("__home_object__", Value(gen_slots.home_object), false);
    }

    // A named class's own name is bound as an immutable self-reference inside its
    // methods (__closure_const_<name>) -- see ClassDeclaration::evaluate. Everything
    // else resolves through closure_environment_, no materialization needed.
    // Counted (not just applied) so get_suspendable_chunk's lazy compile below
    // can tell the compiler's env_bound slot predictor how many of these
    // bindings actually landed ahead of the parameters it already knows about
    // -- see EnvSlotHazards.
    int closure_slot_count = 0;
    auto prop_keys = this->get_internal_property_keys();
    for (const auto& key : prop_keys) {
        if (key.length() > 10 && key.substr(0, 10) == "__closure_" && key.substr(0, 16) != "__closure_const_") {
            std::string var_name = key.substr(10);
            if (this->has_property("__closure_const_" + var_name)) {
                Value closure_value = this->get_property(key);
                gen_context.create_lexical_binding(var_name, closure_value, false);
                closure_slot_count++;
            }
        }
    }

    // Spec 15.8.4 NamedEvaluation / FunctionDeclarationInstantiation: a named
    // GeneratorExpression binds its own name as an immutable self-reference
    // inside its body (assignment is silently ignored in sloppy mode, throws in strict).
    bool self_name_slot = false;
    {
        const std::string& fn_name = this->get_name();
        if (get_executable() && get_executable()->needs_self_binding && !fn_name.empty() && fn_name != "<anonymous>" && !gen_context.has_binding(fn_name)) {
            gen_context.create_binding(fn_name, Value(this), false);
            self_name_slot = true;
        }
    }

    // Compile now so the arguments-object check below can see needs_arguments.
    // Everything above that lands in gen_context ahead of the parameter
    // bindings further down is already known at this point -- see
    // EnvSlotHazards's doc comment for why counting it here (rather than
    // leaving the compiler's env_bound predictor at its 0 default) matters.
    EnvSlotHazards susp_hazards;
    susp_hazards.closure_slot_count = closure_slot_count;
    susp_hazards.home_object = gen_slots.home_object != nullptr;
    susp_hazards.super_ctor = gen_slots.super_ctor != nullptr;
    susp_hazards.is_static_method = gen_slots.is_static_method;
    susp_hazards.self_name_slot = self_name_slot;
    const BytecodeChunk* susp_chunk = get_suspendable_chunk(gen_context, &susp_hazards);

    // The chunk always compiles with an empty parameter list (params bind
    // into the Context directly, not chunk registers -- see
    // VM::compile_suspendable), so needs_arguments only reflects the body;
    // a default/destructuring pattern reading `arguments` needs its own check.
    bool params_need_arguments = false;
    for (const auto& p : get_parameter_objects()) {
        // Only a parameter that carries something to run keeps a node.
        if (!p) continue;
        if (!p) continue;
        if ((p->has_default() && BytecodeCompiler::references_arguments(p->get_default_value())) ||
            (p->has_destructuring() && BytecodeCompiler::references_arguments(p->get_destructuring_pattern()))) {
            params_need_arguments = true;
            break;
        }
    }

    // Create arguments object BEFORE default param evaluation (defaults can
    // reference it). Skipped when nothing needs it, mirroring Function::call.
    if (!susp_chunk || susp_chunk->needs_arguments || params_need_arguments) {
        create_arguments_object(gen_context, args);
    }

    // Bind parameters
    const auto& param_objs = get_parameter_objects();
    if (get_arity() != 0) {
        size_t regular_count = 0;
        for (size_t i = 0; i < get_arity(); i++) {
            if (!param_is_rest(i)) regular_count++;
        }
        gen_context.set_eval_arguments_conflict(true);
        {
            std::unordered_set<std::string> pnames;
            for (const auto& n : get_parameters()) {
                if (!n.empty()) pnames.insert(n);
            }
            gen_context.set_eval_param_names(std::move(pnames));
        }
        gen_context.set_in_param_eval(true);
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
                    VM::run_pattern_binder(param, gen_context, rest_val);
                    if (gen_context.has_exception()) {
                        gen_context.set_in_param_eval(false);
                        ctx.throw_exception(gen_context.get_exception(), true);
                        return nullptr;
                    }
                } else {
                    gen_context.create_binding(pname_i, rest_val, false);
                }
            } else {
                const std::string& pname = pname_i;
                // Create TDZ binding first so self-referential defaults (x = x) throw ReferenceError
                if (!pname.empty() && !(param && param->has_destructuring())) {
                    if (gen_context.get_lexical_environment())
                        gen_context.get_lexical_environment()->create_uninitialized_binding(pname);
                }
                Value arg_val;
                if (i < args.size() && !args[i].is_undefined()) {
                    arg_val = args[i];
                } else if (param && param->has_default()) {
                    arg_val = VM::run_default_value(param, gen_context);
                    if (gen_context.has_exception()) {
                        gen_context.set_in_param_eval(false);
                        ctx.throw_exception(gen_context.get_exception(), true);
                        return nullptr;
                    }
                }
                if (param && param->has_destructuring()) {
                    VM::run_pattern_binder(param, gen_context, arg_val);
                    {
                        if (gen_context.has_exception()) {
                            gen_context.set_in_param_eval(false);
                            ctx.throw_exception(gen_context.get_exception(), true);
                            return nullptr;
                        }
                    }
                } else if (!pname.empty()) {
                    // Initialize the binding (was in TDZ during default evaluation)
                    if (gen_context.get_lexical_environment())
                        gen_context.get_lexical_environment()->initialize_binding(pname, arg_val);
                    else
                        gen_context.create_binding(pname, arg_val, true);
                }
            }
        }
        gen_context.set_in_param_eval(false);
    } else {
        const auto& params = get_parameters();
        for (size_t i = 0; i < params.size(); ++i) {
            Value arg = i < args.size() ? args[i] : Value();
            gen_context.create_binding(params[i], arg);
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
            param_env = gen_context.get_lexical_environment();
            if (param_env) param_env->mark_per_call_scope();
            gen_context.push_block_scope();
            gen_context.set_variable_environment(gen_context.get_lexical_environment());
        }
    }

    // FunctionDeclarationInstantiation: hoist `var` declarations to the top of
    // the function body before it executes (see AsyncFunction::call for rationale).
    // Only the tree-walked path needs this: a compiled body creates its own
    // var bindings from the chunk's environment when VM::run enters it.
    if (!susp_chunk) {
        if (ASTNode* body = ast_body(); body && body->get_type() == ASTNode::Type::BLOCK_STATEMENT) {
            scan_for_var_declarations(body, gen_context, param_env);
        }
    }

    // &ctx (the caller's own context, not a fresh one) is captured into the
    // new Generator's outer_context_ and stays reachable for as long as the
    // Generator object is -- ContextSurvivorGuard consults this instead of
    // registering unconditionally.
    ctx.mark_exposed_to_escape();
    return std::make_unique<Generator>(this, gen_context_ptr.release(), &ctx);
}

const BytecodeChunk* GeneratorFunction::get_suspendable_chunk(Context& ctx, const EnvSlotHazards* hazards) {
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

void GeneratorFunction::trace(Visitor& v) {
    // suspendable_chunk is already covered by Function::trace_default's own
    // call into FunctionExecutable::trace_chunks_if_needed.
    Function::trace_default(v);
}


}
