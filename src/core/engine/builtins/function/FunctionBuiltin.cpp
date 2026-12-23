/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "quanta/core/vm/ProfPhase.h"
#include "quanta/core/engine/builtins/FunctionBuiltin.h"
#include <span>
#include "quanta/core/engine/builtins/ArrayBuiltin.h"
#include "quanta/core/engine/builtins/StringBuiltin.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/CallStack.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/lexer/Lexer.h"
#include "quanta/parser/Parser.h"
#include "quanta/parser/ScriptCache.h"
#include "quanta/parser/AST.h"
#include "quanta/parser/ScriptUnit.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/String.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/Generator.h"

namespace Quanta {

void register_function_builtins(Context& ctx) {
    // CreateDynamicFunction's created function F has [[Environment]] =
    // realmF.[[GlobalEnv]], where realmF is the realm of the "Function"
    // constructor actually invoked -- captured once here, at registration
    // time, rather than re-derived from the call-time ctx (the caller's
    // realm under e.g. Reflect.construct(other.Function, ...)). Mirrors the
    // same fix already applied to the global "eval" binding.
    Context* home_ctx = &ctx;
    auto function_constructor = ObjectFactory::create_native_constructor_with_new_target("Function",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            std::vector<Value> converted;
            if (home_ctx->get_engine() && home_ctx->get_engine()->code_generation_host()) {
                if (!prepare_function_source(ctx, home_ctx->get_engine(), CompileKind::Function, args, converted)) return Value();
                args = std::span<const Value>(converted);
            }
            std::string params = "";
            // The body is read where it already is when it is a string: a body
            // handed to this constructor can be megabytes, and converting it
            // to a std::string first was a whole extra copy alive next to the
            // buffer built from it below.
            std::string body_storage;
            std::string_view body;

            auto js_tostring = [&](const Value& v) -> std::string {
                if (!v.is_object() && !v.is_function()) return v.to_string();
                Object* obj = v.is_function() ? static_cast<Object*>(v.as_function()) : v.as_object();
                Value toString_fn = obj->get_property("toString");
                if (toString_fn.is_function()) {
                    Value r = toString_fn.as_function()->call(ctx, {}, v);
                    if (!ctx.has_exception() && !r.is_object() && !r.is_function()) return r.to_string();
                    if (!ctx.has_exception()) {
                        Value valueOf_fn = obj->get_property("valueOf");
                        if (valueOf_fn.is_function()) {
                            r = valueOf_fn.as_function()->call(ctx, {}, v);
                            if (!ctx.has_exception() && !r.is_object() && !r.is_function()) return r.to_string();
                        }
                    }
                }
                if (!ctx.has_exception()) ctx.throw_type_error("Cannot convert object to string");
                return "";
            };

            auto text_of = [&](const Value& v) -> std::string_view {
                if (v.is_string()) return v.as_string()->str();
                body_storage = js_tostring(v);
                return body_storage;
            };

            if (args.size() == 0) {
                body = "";
            } else if (args.size() == 1) {
                body = text_of(args[0]);
                if (ctx.has_exception()) return Value();
            } else {
                for (size_t i = 0; i < args.size() - 1; i++) {
                    if (i > 0) params += ",";
                    params += js_tostring(args[i]);
                    if (ctx.has_exception()) return Value();
                }
                body = text_of(args[args.size() - 1]);
                if (ctx.has_exception()) return Value();
            }

            // Read in place. Looking at a dozen characters used to copy the
            // whole body twice, once entire and once from the first non-space
            // on, and a body handed to this constructor can be megabytes.
            bool is_strict = false;
            {
                size_t start = body.find_first_not_of(" \t\n\r");
                if (start != std::string::npos) {
                    is_strict = body.compare(start, 12, "\"use strict\"") == 0 ||
                                body.compare(start, 12, "'use strict'") == 0;
                }
            }

            if (is_strict && args.size() > 2) {
                std::vector<std::string> param_list;
                for (size_t i = 0; i < args.size() - 1; i++) {
                    std::string p = args[i].to_string();
                    for (size_t j = 0; j < param_list.size(); j++) {
                        if (param_list[j] == p) {
                            ctx.throw_syntax_error("Duplicate parameter name not allowed in strict mode");
                            return Value();
                        }
                    }
                    param_list.push_back(p);
                }
            }

            // One buffer for the whole call. The lexer addresses its tokens
            // into it, the parser hands it to the unit, and the text the
            // function reports for toString() is this buffer itself, so each
            // of those holding its own copy meant the source stored once per
            // participant.
            // Written without a pair of parentheses around it. They only ever
            // said "read this as an expression", and the cost of saying it
            // that way is that deciding whether an open parenthesis begins an
            // arrow function's parameters walks to the matching close -- which
            // here is the last token of the whole source.
            auto func_code = std::make_shared<std::string>("function anonymous(");
            func_code->reserve(params.size() + body.size() + 32);
            *func_code += params;
            *func_code += "\n) {\n";
            *func_code += body;
            *func_code += "\n}";
            std::string().swap(body_storage);

            try {
                // Streamed rather than tokenized in full. This path assumed a
                // `new Function` source was small enough for that not to
                // matter; a real script builds one out of megabytes of text,
                // and laying every token of it out at once was the single
                // largest thing in the process while it did.
                Lexer::LexerOptions lex_opts;
                TokenSequence tokens = Lexer::stream(func_code, lex_opts);
                // Moved, not copied: the parser takes the sequence by value.
                Parser parser(std::move(tokens));
                parser.set_source(func_code);
                // The tree outlives this call inside the function being built,
                // so it is owned by a unit rather than by this frame. Parsing
                // inside the scope also stamps the literals nested in the body,
                // which is what keeps them from copying themselves later.
                auto unit = ScriptUnit::create(nullptr);
                std::unique_ptr<ASTNode> expr;
                // An earlier run's record of this same text (ScriptCache::load_file): the functions inside the body are stepped over, the body
                // itself is read (the function made below takes it from this tree).
                ScriptCache recorded;
                const bool from_cache = ScriptCache::load_file(*func_code, recorded);
                {
                    ScriptUnit::BuildScope scope(unit.get());
                    prof_phase::Scope phase_scope(prof_phase::kParse);
                    if (from_cache) {
                        for (const ScriptCache::Entry& e : recorded.entries) unit->set_scope_info_at(e.open, e.info);
                        parser.step_over_recorded_bodies(1);
                    }
                    expr = parser.parse_expression();
                    // What the parse just worked out for the body it read saw only the names of the functions it stepped over that a
                    // stepped-over function records for itself, not what they need from this body: the record of the full parse stands.
                    if (from_cache)
                        for (const ScriptCache::Entry& e : recorded.entries) unit->set_scope_info_at(e.open, e.info);
                }
                if (!from_cache && !parser.has_errors() && expr && expr->get_type() == ASTNode::Type::FUNCTION_EXPRESSION)
                    ScriptCache::save_file(*unit, *func_code);
                AstArena::trim_pool();

                // Check for parser errors (e.g. invalid syntax in body)
                if (parser.has_errors()) {
                    ctx.throw_syntax_error("Invalid function body");
                    return Value();
                }

                // The expression should be a function expression
                if (expr && expr->get_type() == ASTNode::Type::FUNCTION_EXPRESSION) {
                    FunctionExpression* func_expr = static_cast<FunctionExpression*>(expr.get());

                    // Clone parameters to preserve rest/default info
                    std::vector<std::unique_ptr<Parameter>> cloned_params;
                    for (const auto& param : func_expr->get_params()) {
                        cloned_params.push_back(std::unique_ptr<Parameter>(static_cast<Parameter*>(param->clone().release())));
                    }

                    std::unique_ptr<Function> func = ObjectFactory::create_js_function(
                        "anonymous", // ES6: new Function creates "anonymous" named function
                        std::move(cloned_params),
                        nullptr,
                        home_ctx
                    );
                    if (!func) {
                        ctx.throw_syntax_error("Failed to create function object");
                        return Value();
                    }
                    func->borrow_body_from(unit, func_expr->get_body());
                    unit->set_source(func_code);
                    unit->set_root(std::move(expr));
                    // The reported text is the buffer itself, so it needs no
                    // string of its own. borrow_body_from above is what gave
                    // the executable the unit to cut it from.
                    func->set_source_range(0, static_cast<uint32_t>(unit->source().size()));

                    if (is_strict) func->set_is_strict(true);

                    Function* raw_func = func.release();
                    if (!new_target.is_undefined()) {
                        Object* nt_obj = new_target.is_function()
                            ? static_cast<Object*>(new_target.as_function())
                            : new_target.is_object() ? new_target.as_object() : nullptr;
                        if (nt_obj) {
                            Value nt_proto = nt_obj->get_property("prototype");
                            // %Function.prototype% is itself callable (is_function(),
                            // not is_object()) -- the common no-subclass case
                            // (new_target IS the realm's own Function constructor)
                            // was silently falling through to the wrong-realm cache.
                            if (nt_proto.is_function()) {
                                raw_func->initialize_prototype(static_cast<Object*>(nt_proto.as_function()));
                            } else if (nt_proto.is_object()) {
                                raw_func->initialize_prototype(nt_proto.as_object());
                            } else if (Object* realm_default = Engine::realm_intrinsic_prototype_for(nt_obj, "Function")) {
                                raw_func->initialize_prototype(realm_default);
                            }
                        }
                    }
                    return Value{raw_func};
                }
            } catch (...) {
                ctx.throw_syntax_error("Invalid function body in Function constructor");
                return Value();
            }

            ctx.throw_syntax_error("Failed to create function");
            return Value();
        });
    
    // Function.prototype must be callable (spec: it's an intrinsic function object)
    // Create it as a native function that returns undefined when called.
    // NOTE: create_native_function checks get_function_prototype() which is null at this point,
    // so the proto of function_prototype won't be set here; it will be set later (Object.prototype).
    auto function_prototype_fn = ObjectFactory::create_native_function("",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx; (void)args; return Value();
        });
    auto function_prototype = std::unique_ptr<Object>(static_cast<Object*>(function_prototype_fn.release()));
    
    // Array builtin - moved to builtins/array/ArrayBuiltin.cpp
    register_array_builtins(ctx, function_prototype.get());
    

    // Set function prototype early so create_native_function can use it
    Object* function_proto_ptr = function_prototype.get();
    ObjectFactory::set_function_prototype(function_proto_ptr);

    // register_object_builtins() ran before this point, so every native function it created
    // (Object.prototype.* and Object.* statics) saw get_function_prototype() == nullptr and
    // skipped setting [[Prototype]]. Patch those up now that Function.prototype exists.
    auto patch_null_function_protos = [function_proto_ptr](Object* container) {
        if (!container) return;
        for (const auto& key : container->get_own_property_keys()) {
            PropertyDescriptor d = container->get_property_descriptor(key);
            if (d.is_data_descriptor()) {
                Value v = d.get_value();
                if (v.is_function() && v.as_function()->get_prototype() == nullptr) {
                    v.as_function()->initialize_prototype(function_proto_ptr);
                }
            } else if (d.is_accessor_descriptor()) {
                if (d.has_getter() && d.get_getter() && d.get_getter()->get_prototype() == nullptr) {
                    d.get_getter()->initialize_prototype(function_proto_ptr);
                }
                if (d.has_setter() && d.get_setter() && d.get_setter()->get_prototype() == nullptr) {
                    d.get_setter()->initialize_prototype(function_proto_ptr);
                }
            }
        }
    };
    patch_null_function_protos(ObjectFactory::get_object_prototype());
    if (ctx.has_binding("Object")) {
        Value object_ctor = ctx.get_binding("Object");
        if (object_ctor.is_function()) {
            patch_null_function_protos(static_cast<Object*>(object_ctor.as_function()));
            if (object_ctor.as_function()->get_prototype() == nullptr) {
                object_ctor.as_function()->initialize_prototype(function_proto_ptr);
            }
        }
    }
    // register_array_builtins() ran above, before function_proto_ptr existed -- same patch-up.
    patch_null_function_protos(ObjectFactory::get_array_prototype());
    if (ctx.has_binding("Array")) {
        Value array_ctor = ctx.get_binding("Array");
        if (array_ctor.is_function()) {
            patch_null_function_protos(static_cast<Object*>(array_ctor.as_function()));
            if (array_ctor.as_function()->get_prototype() == nullptr) {
                array_ctor.as_function()->initialize_prototype(function_proto_ptr);
            }
        }
    }

    auto call_fn = ObjectFactory::create_native_function("call",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* function_obj = receiver.as_object_or_null();
            Value this_arg = args.size() > 0 ? args[0] : Value();
            // A function is handed the rest of the arguments where they lie (no copy into a vector of their own).
            if (function_obj && function_obj->get_type() == Object::ObjectType::Function) {
                return static_cast<Function*>(function_obj)->call_register_args(ctx, args.size() > 1 ? args.subspan(1) : std::span<const Value>(), this_arg);
            }
            std::vector<Value> call_args;
            if (args.size() > 1) {
                call_args.reserve(args.size() - 1);
                for (size_t i = 1; i < args.size(); i++) {
                    call_args.push_back(args[i]);
                }
            }

            if (function_obj && function_obj->get_type() == Object::ObjectType::Proxy) {
                return static_cast<Proxy*>(function_obj)->apply_trap(call_args, this_arg);
            }
            if (!function_obj || !function_obj->is_function()) {
                ctx.throw_type_error("Function.prototype.call called on non-function");
                return Value();
            }

            Function* func = static_cast<Function*>(function_obj);
            return func->call(ctx, call_args, this_arg);
        });

    PropertyDescriptor call_length_desc(Value(1.0), PropertyAttributes::Configurable);
    call_length_desc.set_enumerable(false);
    call_length_desc.set_writable(false);
    call_fn->set_property_descriptor("length", call_length_desc);

    call_fn->set_property("name", Value(std::string("call")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    // Remembered so a call site that has proven (via the ordinary ProtoEntry
    // cache) that some receiver's inherited "call" still resolves to this
    // exact object can skip invoking it -- see h_gen_CallViaFunctionCall.
    ObjectFactory::set_pristine_function_call(call_fn.get());
    function_prototype->set_property("call", Value(call_fn.release()), PropertyAttributes::BuiltinFunction);

    auto apply_fn = ObjectFactory::create_native_function("apply",
        [home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* function_obj = receiver.as_object_or_null();
            bool is_proxy = function_obj && function_obj->get_type() == Object::ObjectType::Proxy;
            Function* func = (function_obj && function_obj->is_function()) ? static_cast<Function*>(function_obj) : nullptr;
            if (!func && !is_proxy) {
                ctx.throw_type_error_as(*home_ctx, "Function.prototype.apply called on non-function");
                return Value();
            }
            Value this_arg = args.size() > 0 ? args[0] : Value();

            std::vector<Value> call_args;
            if (args.size() > 1 && !args[1].is_undefined() && !args[1].is_null()) {
                if (!args[1].is_object() && !args[1].is_function()) {
                    ctx.throw_type_error_as(*home_ctx, "CreateListFromArrayLike: argArray must be an object");
                    return Value();
                }
                if (args[1].is_object()) {
                    Object* args_array = args[1].as_object();
                    // ES5: Accept any array-like object (object with length property)
                    Value length_val = args_array->get_property("length");
                    if (length_val.is_number()) {
                        uint32_t length = static_cast<uint32_t>(length_val.to_number());
                        call_args.reserve(length);
                        // get_element already dispatches per-type (Proxy trap,
                        // TypedArray backing store, Arguments live bindings,
                        // dense-array direct index, generic descriptor/prototype
                        // fallback) without building a fresh std::string key for
                        // every index the way get_property(std::to_string(i))
                        // does -- see its own doc comment, which names .apply()
                        // as one of the callers this matters for.
                        for (uint32_t i = 0; i < length; i++) {
                            call_args.push_back(args_array->get_element(i));
                        }
                    }
                }
            }

            if (is_proxy) return static_cast<Proxy*>(function_obj)->apply_trap(call_args, this_arg);
            return func->call(ctx, call_args, this_arg);
        });

    PropertyDescriptor apply_length_desc(Value(2.0), PropertyAttributes::Configurable);
    apply_length_desc.set_enumerable(false);
    apply_length_desc.set_writable(false);
    apply_fn->set_property_descriptor("length", apply_length_desc);

    apply_fn->set_property("name", Value(std::string("apply")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    ObjectFactory::set_pristine_function_apply(apply_fn.get());
    function_prototype->set_property("apply", Value(apply_fn.release()), PropertyAttributes::BuiltinFunction);

    auto bind_fn = ObjectFactory::create_native_function("bind",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // Check the raw this value (get_this_binding returns stale Object* for primitive this).
            Value raw_this = receiver;
            if (!raw_this.is_object() && !raw_this.is_function()) {
                ctx.throw_type_error("Bind must be called on a function");
                return Value();
            }
            Object* function_obj = receiver.as_object_or_null();
            Function* target_func = nullptr;
            if (function_obj && function_obj->is_function()) {
                target_func = static_cast<Function*>(function_obj);
            } else if (function_obj && function_obj->get_type() == Object::ObjectType::Proxy) {
                Proxy* proxy_obj = static_cast<Proxy*>(function_obj);
                Object* proxy_target = proxy_obj->get_proxy_target();
                if (proxy_target && proxy_target->is_function()) {
                    target_func = static_cast<Function*>(proxy_target);
                }
            }
            if (!target_func) {
                ctx.throw_type_error("Bind must be called on a function");
                return Value();
            }

            Value bound_this = args.size() > 0 ? args[0] : Value();

            std::vector<Value> bound_args;
            for (size_t i = 1; i < args.size(); i++) {
                bound_args.push_back(args[i]);
            }

            double target_length = 0.0;
            {
                if (function_obj->get_type() == Object::ObjectType::Proxy) {
                    Proxy* proxy_obj = static_cast<Proxy*>(function_obj);
                    proxy_obj->get_own_property_descriptor_trap(Value(std::string("length")));
                }
                Value target_length_val = function_obj->get_property("length");
                target_length = target_length_val.is_number() ? target_length_val.as_number() : 0.0;
            }
            if (std::isnan(target_length) || target_length == 0.0 || target_length == -0.0) {
                target_length = 0.0;
            } else if (!std::isinf(target_length)) {
                target_length = (target_length < 0)
                    ? -std::floor(-target_length) : std::floor(target_length);
                if (target_length == -0.0) target_length = 0.0;
            }
            double bound_length = std::isinf(target_length)
                ? (target_length > 0 ? target_length : 0.0)
                : std::max(0.0, target_length - static_cast<double>(bound_args.size()));
            uint32_t bound_arity = 0;

            Value name_val = function_obj->get_property("name");
            std::string bound_name = "bound " + (name_val.is_string() ? name_val.to_string() : target_func->get_name());
            // new.target is stored as VALUE_OBJECT, so compare via raw Object* pointer
            auto self_ptr = std::make_shared<Function*>(nullptr);
            auto bound_function = ObjectFactory::create_native_function_with_new_target(bound_name,
                [target_func, bound_this, bound_args, self_ptr](Context& ctx, std::span<const Value> call_args, Value this_value,
                                                                 bool is_construct, Value new_tgt) -> Value {
                    // The bound arguments ahead of the call's. Nothing to copy when there are none, and no block of its own for a few (the stack is scanned, so what
                    // lies there is held); this runs at every call of a bound function.
                    constexpr size_t kOnStack = 8;
                    Value stacked[kOnStack];
                    std::vector<Value> spilled;
                    std::span<const Value> final_args = call_args;
                    if (!bound_args.empty()) {
                        const size_t total = bound_args.size() + call_args.size();
                        if (total <= kOnStack) {
                            std::copy(bound_args.begin(), bound_args.end(), stacked);
                            std::copy(call_args.begin(), call_args.end(), stacked + bound_args.size());
                            final_args = std::span<const Value>(stacked, total);
                        } else {
                            spilled = bound_args;
                            spilled.insert(spilled.end(), call_args.begin(), call_args.end());
                            final_args = spilled;
                        }
                    }

                    if (is_construct) {
                        Object* new_tgt_raw = new_tgt.is_function()
                            ? static_cast<Object*>(new_tgt.as_function())
                            : new_tgt.is_object() ? new_tgt.as_object() : nullptr;
                        // target_func->construct() is a non-native call site,
                        // out of scope for this migration -- it still reads
                        // new.target ambiently off ctx, so this write stays.
                        if (new_tgt_raw && new_tgt_raw == static_cast<Object*>(*self_ptr)) {
                            ctx.set_new_target(Value(static_cast<Object*>(target_func)));
                        }
                        return target_func->construct(ctx, std::vector<Value>(final_args.begin(), final_args.end()));
                    } else {
                        if (target_func->fast_callable()) return target_func->call_fast_gate(ctx, final_args, bound_this);
                        return target_func->call(ctx, std::vector<Value>(final_args.begin(), final_args.end()), bound_this);
                    }
                }, bound_arity);
            *self_ptr = bound_function.get();
            bound_function->set_bound(std::make_unique<BoundInfo>(BoundInfo{target_func, bound_this, bound_args}));

            bound_function->initialize_prototype(target_func->get_prototype());
            bound_function->set_internal_slot("__bound_target__", Value(static_cast<Object*>(target_func)));
            // The closure also captures bound_this/bound_args invisibly;
            // mirror them as traced hidden properties.
            bound_function->set_property("[[BoundThis]]", bound_this);
            {
                auto keep = ObjectFactory::create_array(static_cast<uint32_t>(bound_args.size()));
                for (size_t i = 0; i < bound_args.size(); i++)
                    keep->set_element(static_cast<uint32_t>(i), bound_args[i]);
                bound_function->set_property("[[BoundArgs]]", Value(keep.release()));
            }

            if (target_func->is_constructor()) {
                bound_function->set_is_constructor(true);
            }

            PropertyDescriptor len_desc(Value(bound_length), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
            len_desc.set_enumerable(false);
            len_desc.set_writable(false);
            {
                // (The bound function is new: no cache can hold anything of it yet, and every bind moved the epoch that retires all of them.)
                Object::DescriptorEpochHold hold;
                bound_function->set_property_descriptor("length", len_desc);
            }

            return Value(bound_function.release());
        });

    PropertyDescriptor bind_length_desc(Value(1.0), PropertyAttributes::Configurable);
    bind_length_desc.set_enumerable(false);
    bind_length_desc.set_writable(false);
    bind_fn->set_property_descriptor("length", bind_length_desc);

    bind_fn->set_property("name", Value(std::string("bind")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    function_prototype->set_property("bind", Value(bind_fn.release()), PropertyAttributes::BuiltinFunction);

    auto function_toString_fn = ObjectFactory::create_native_function("toString",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            Object* function_obj = receiver.as_object_or_null();
            if (function_obj && function_obj->get_type() == Object::ObjectType::Proxy) {
                Proxy* proxy = static_cast<Proxy*>(function_obj);
                Object* target = proxy->get_proxy_target();
                if (target && target->is_function()) {
                    // A Proxy's toString is always implementation-defined NativeFunction
                    // syntax -- the target's real source must never be shown.
                    return Value(std::string("function () { [native code] }"));
                }
                ctx.throw_type_error("Function.prototype.toString called on non-function");
                return Value();
            }
            if (!function_obj || !function_obj->is_function()) {
                ctx.throw_type_error("Function.prototype.toString called on non-function");
                return Value();
            }

            Function* func = static_cast<Function*>(function_obj);
            // What an embedder wrote its own APIs in (script it hides from stack traces) is shown as a native
            // function is: the source of a getter or of fetch is not for a page to read.
            if (!func->is_native()) {
                // (The file its function was written in: the same one a stack trace says.)
                const std::string* file = CallStackFrame(nullptr, func).file();
                if (file && !file->empty() && CallStack::is_hidden_script(*file)) {
                    return Value("function " + func->get_name() + "() { [native code] }");
                }
            }
            return Value(func->to_string());
        });

    PropertyDescriptor function_toString_length_desc(Value(0.0), PropertyAttributes::Configurable);
    function_toString_length_desc.set_enumerable(false);
    function_toString_length_desc.set_writable(false);
    function_toString_fn->set_property_descriptor("length", function_toString_length_desc);

    function_toString_fn->set_property("name", Value(std::string("toString")), static_cast<PropertyAttributes>(PropertyAttributes::Configurable));

    function_prototype->set_property("toString", Value(function_toString_fn.release()), PropertyAttributes::BuiltinFunction);

    function_prototype->set_property("name", Value(std::string("")), PropertyAttributes::Configurable);

    // ES6: Function.prototype[Symbol.hasInstance](V) — OrdinaryHasInstance.
    {
        Symbol* has_inst_sym = Symbol::get_well_known(Symbol::HAS_INSTANCE);
        if (has_inst_sym) {
            auto has_inst_fn = ObjectFactory::create_native_function("[Symbol.hasInstance]",
                [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                    if (args.empty()) return Value(false);
                    return Value(ordinary_has_instance(ctx, receiver, args[0]));
                }, 1);
            has_inst_fn->set_property("name", Value(std::string("[Symbol.hasInstance]")), PropertyAttributes::Configurable);
            PropertyDescriptor has_inst_desc;
            has_inst_desc.set_value(Value(has_inst_fn.release()));
            has_inst_desc.set_writable(false);
            has_inst_desc.set_enumerable(false);
            has_inst_desc.set_configurable(false);
            function_prototype->set_property_descriptor(has_inst_sym->to_property_key(), has_inst_desc);
        }
    }

    // %ThrowTypeError%: single shared getter+setter -- throws only for strict/bound/generator/class/arrow.
    {
        auto get_this_fn = [](Context& ctx, const Value& receiver) -> Function* {
            Value this_val = receiver;
            if (this_val.is_function()) return this_val.as_function();
            if (this_val.is_object()) {
                Object* obj = this_val.as_object();
                if (obj && obj->is_function()) return static_cast<Function*>(obj);
            }
            return nullptr;
        };
        auto thrower_fn = ObjectFactory::create_native_function("ThrowTypeError",
            [get_this_fn, function_proto_ptr, home_ctx](Context& ctx, std::span<const Value>, Value receiver) -> Value {
                Function* fn = get_this_fn(ctx, receiver);
                // Function.prototype always throws (no legacy non-strict caller/arguments shadowing for it).
                if (fn && fn != function_proto_ptr) {
                    bool is_bound = !fn->get_internal_slot("__bound_target__").is_undefined();
                    bool is_generator_fn = fn->get_prototype() == Generator::s_generator_function_prototype_();
                    if (is_bound || is_generator_fn || fn->is_strict() || fn->is_class_constructor() || fn->is_arrow()) {
                        ctx.throw_type_error_as(*home_ctx, "'caller' and 'arguments' are restricted function properties");
                        return Value();
                    }
                } else {
                    ctx.throw_type_error_as(*home_ctx, "'caller' and 'arguments' are restricted function properties");
                }
                return Value();
            }, 0);

        Function* thrower = thrower_fn.release();
        // %ThrowTypeError% must be non-extensible with non-configurable, non-writable length/name.
        {
            PropertyDescriptor len_desc(Value(0.0), PropertyAttributes::None);
            len_desc.set_configurable(false); len_desc.set_writable(false); len_desc.set_enumerable(false);
            thrower->set_property_descriptor("length", len_desc);
            PropertyDescriptor name_desc(Value(std::string("")), PropertyAttributes::None);
            name_desc.set_configurable(false); name_desc.set_writable(false); name_desc.set_enumerable(false);
            thrower->set_property_descriptor("name", name_desc);
            thrower->prevent_extensions();
        }
        // %ThrowTypeError% is defined ONCE PER REALM: this realm's own instance is
        // what arguments.callee's poison pill (Function::build_arguments_object) uses.
        if (Realm* realm = ctx.realm()) realm->throw_type_error = thrower;

        PropertyDescriptor caller_desc;
        caller_desc.set_getter(thrower);
        caller_desc.set_setter(thrower);
        caller_desc.set_configurable(true);
        caller_desc.set_enumerable(false);
        function_proto_ptr->set_property_descriptor("caller", caller_desc);

        PropertyDescriptor arguments_desc;
        arguments_desc.set_getter(thrower);
        arguments_desc.set_setter(thrower);
        arguments_desc.set_configurable(true);
        arguments_desc.set_enumerable(false);
        function_proto_ptr->set_property_descriptor("arguments", arguments_desc);
    }

    Object* object_proto = ObjectFactory::get_object_prototype();
    if (object_proto) {
        function_prototype->initialize_prototype(object_proto);
    }

    PropertyDescriptor function_proto_ctor_desc(Value(function_constructor.get()),
        static_cast<PropertyAttributes>(PropertyAttributes::Writable | PropertyAttributes::Configurable));
    function_proto_ptr->set_property_descriptor("constructor", function_proto_ctor_desc);

    {
        Object* fp = function_prototype.release();
        Value fp_val = fp->is_function() ? Value(static_cast<Function*>(fp)) : Value(fp);
        PropertyDescriptor fp_desc(fp_val, PropertyAttributes::None);
        function_constructor->set_property_descriptor("prototype", fp_desc);
    }

    static_cast<Object*>(function_constructor.get())->initialize_prototype(function_proto_ptr);

    ctx.register_built_in_object("Function", function_constructor.release());

    // String builtin - moved to builtins/string/StringBuiltin.cpp
    register_string_builtins(ctx);
}

} // namespace Quanta
