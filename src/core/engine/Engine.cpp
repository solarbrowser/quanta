/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/vm/Interpreter.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/engine/HostHooks.h"
#include <span>
#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Heap.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/Value.h"
#include "quanta/core/runtime/JSON.h"
#include "quanta/core/runtime/Math.h"
#include "quanta/core/runtime/Date.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/Promise.h"
#include "quanta/core/runtime/Error.h"
#include "quanta/core/runtime/Generator.h"
#include "quanta/core/runtime/MapSet.h"
#include "quanta/core/runtime/Iterator.h"
#include "quanta/core/runtime/Async.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/parser/AST.h"
#include "quanta/parser/Parser.h"
#include "quanta/parser/ScriptUnit.h"
#include "quanta/parser/ScriptCache.h"
#include "quanta/lexer/Lexer.h"
#include "quanta/core/engine/CallStack.h"
#include <fstream>
#include <sstream>
#include <chrono>
#include <iostream>
#include <limits>
#include <cmath>

namespace Quanta {

namespace {
std::vector<Engine*>& engine_registry() {
    static thread_local std::vector<Engine*> engines;
    return engines;
}
}

constinit thread_local size_t Engine::live_engines_ = 0;
constinit thread_local size_t Engine::live_heaps_ = 0;

const std::vector<Engine*>& Engine::all_engines() {
    return engine_registry();
}

Context* Engine::find_realm_owning_function(Object* fn) {
    if (!fn) return nullptr;
    // A function records its realm (its closure context, or for a native or a
    // closure that captures nothing, the realm's global Context).
    if (fn->get_type() == Object::ObjectType::Function) {
        // A bound function has no realm of its own: it is its target's.
        if (fn->has_internal_slot("__bound_target__")) {
            Value target = fn->get_internal_slot("__bound_target__");
            Object* target_obj = target.is_function() ? static_cast<Object*>(target.as_function())
                               : target.is_object() ? target.as_object() : nullptr;
            if (target_obj && target_obj != fn) return find_realm_owning_function(target_obj);
        }
        if (Context* home = static_cast<Function*>(fn)->get_closure_context()) {
            if (Realm* realm = home->realm()) {
                if (realm->global_ctx) return realm->global_ctx;
            }
        }
    }
    Object* target_proto = fn->get_prototype();
    if (!target_proto) return nullptr;
    for (Engine* e : engine_registry()) {
        Context* gctx = e->get_global_context();
        if (!gctx || !gctx->get_global_object()) continue;
        Value func_ctor = gctx->get_global_object()->get_property("Function");
        Function* func_fn = func_ctor.is_function() ? func_ctor.as_function() : nullptr;
        if (!func_fn) continue;
        Value func_proto_val = func_fn->get_property("prototype");
        // %Function.prototype% is itself callable (typeof === "function"),
        // so it carries Value's TAG_FUNCTION, not TAG_OBJECT.
        Object* func_proto_obj = func_proto_val.is_function()
            ? static_cast<Object*>(func_proto_val.as_function())
            : func_proto_val.is_object() ? func_proto_val.as_object() : nullptr;
        if (func_proto_obj == target_proto) {
            return gctx;
        }
    }
    return nullptr;
}

Object* Engine::get_realm_intrinsic_prototype(Context* realm, const std::string& ctor_name) {
    if (!realm || !realm->get_global_object()) return nullptr;
    // The three a page with several realms asks for on every array, plain object or Map a Reflect, Proxy or apply call makes (a Solar page: 19 million a minute of "Array") are kept
    // per realm: found by the realm's own constructor, as the intrinsic is, and not by a lookup of a global a script may have written.
    int kind = -1;
    if (ctor_name.size() == 5 && ctor_name == "Array") kind = 0;
    else if (ctor_name.size() == 6 && ctor_name == "Object") kind = 1;
    else if (ctor_name.size() == 3 && ctor_name == "Map") kind = 2;
    if (kind >= 0) {
        if (Object* cached = realm->cached_intrinsic_prototype(kind)) return cached;
    }
    Value ctor;
    if (kind >= 0) {
        if (Object* built_in = realm->get_built_in_object(ctor_name)) ctor = built_in->is_function() ? Value(static_cast<Function*>(built_in)) : Value(built_in);
    }
    if (!ctor.is_function()) ctor = realm->get_global_object()->get_property(ctor_name);
    if (!ctor.is_function()) return nullptr;
    Value proto = ctor.as_function()->get_property("prototype");
    // %Function.prototype% is itself callable (typeof === "function"); every
    // other builtin's own .prototype is a plain, non-callable object.
    Object* result = proto.is_function() ? static_cast<Object*>(proto.as_function()) : (proto.is_object() ? proto.as_object() : nullptr);
    if (kind >= 0 && result && ctor.as_function() == realm->get_built_in_object(ctor_name)) realm->cache_intrinsic_prototype(kind, result);
    return result;
}

Object* Engine::realm_intrinsic_prototype_for(Object* new_target_like, const std::string& ctor_name) {
    return get_realm_intrinsic_prototype(find_realm_owning_function(new_target_like), ctor_name);
}



Engine::Engine() : initialized_(false), execution_count_(0),
      total_allocations_(0), total_gc_runs_(0) {

    isolate_ = new Isolate();
    heap_ = isolate_->heap();
    realm_ = std::make_unique<Realm>(this);
    engine_registry().push_back(this);
    live_engines_++;
    isolate_->add_engine(this);

    config_.strict_mode = false;
    config_.enable_optimizations = true;
    config_.max_heap_size = 512 * 1024 * 1024;
    config_.initial_heap_size = 32 * 1024 * 1024;
    config_.max_stack_size = 8 * 1024 * 1024;
    config_.enable_debugger = false;
    config_.enable_profiler = false;
    start_time_ = std::chrono::high_resolution_clock::now();
}

Engine::Engine(const Config& config)
    : config_(config), initialized_(false), execution_count_(0),
      total_allocations_(0), total_gc_runs_(0) {

    isolate_ = new Isolate();
    heap_ = isolate_->heap();
    realm_ = std::make_unique<Realm>(this);
    engine_registry().push_back(this);
    live_engines_++;
    isolate_->add_engine(this);

    start_time_ = std::chrono::high_resolution_clock::now();
}

Engine::Engine(Isolate& isolate, const Config& config)
    : config_(config), isolate_(&isolate), heap_(isolate.heap()),
      initialized_(false), execution_count_(0),
      total_allocations_(0), total_gc_runs_(0) {

    Heap::set_active(heap_);
    realm_ = std::make_unique<Realm>(this);
    engine_registry().push_back(this);
    live_engines_++;
    isolate_->add_engine(this);

    start_time_ = std::chrono::high_resolution_clock::now();
}

Engine::~Engine() {
    // A build of the optimizing tier still running on its thread reads this engine's chunks and functions: it ends first.
    if (Collector::quiesce_hook_) Collector::quiesce_hook_();
    auto& reg = engine_registry();
    for (size_t i = 0; i < reg.size(); i++) {
        if (reg[i] == this) { reg[i] = reg.back(); reg.pop_back(); live_engines_--; break; }
    }
    Engine* heir = nullptr;
    if (isolate_) {
        isolate_->remove_engine(this);
        if (!isolate_->closing() && !isolate_->engines().empty()) heir = isolate_->engines().front();
    }
    Realm* dying = realm_.get();
    if (heir) retire_into(*heir);
    else shutdown();
    // The thread's current realm must never name one that is gone: hand it to a
    // realm that is still alive, if any.
    if (g_current_realm == dying) {
        g_current_realm = heir ? heir->realm() : (reg.empty() ? nullptr : reg.front()->realm());
    }
    Object::rebuild_protector_filter();
    if (reg.empty()) release_thread_realm_state();
    if (!heir && Heap::active_or_null() == heap_) {
        Heap::set_active(nullptr);
    }
}

// The realm goes while the heap and the other realms in it carry on. Closures it
// made may be held by them, and each reaches the realm's global Context and the
// Contexts between, so those stay until the collector finds nothing alive that
// reaches them; the heir's pools are where it already does that.
void Engine::retire_into(Engine& heir) {
    if (!initialized_) return;
    HeapScope heap_scope(heap_);
    // A major cycle that is part way through has this realm's contexts queued to be
    // traced; let it end while they are still there.
    if (Collector::major_in_progress()) Collector::collect();

    EventLoop::instance().drop_realm(realm_.get());
    FunctionExecutable::drop_feedback_of(realm_.get());

    // Contexts that outlive the Engine must not name it.
    for (Context* ctx : survivor_contexts_) ctx->rebind_engine(&heir);
    global_context_->rebind_engine(&heir);

    heir.survivor_contexts_.insert(heir.survivor_contexts_.end(),
                                   survivor_contexts_.begin(), survivor_contexts_.end());
    survivor_contexts_.clear();
    survivor_traced_ = 0;
    heir.survivor_traced_ = 0;  // (what it was given has not been traced by it)

    // A module a live realm can still reach (through a closure, or a namespace object) is not freed with the
    // loader that made it: the loader and its modules are left, as the heap's cells are, to the process.
    if (module_loader_) {
        module_loader_->outlive_realm(&heir);
        isolate_->retired_module_loaders_.push_back(std::move(module_loader_));
    }

    realm_->retire();
    Context* global = global_context_.release();
    global->adopt_realm(std::move(realm_));
    heir.add_survivor_context(global);
    initialized_ = false;
}

void Engine::release_thread_realm_state() {
    Object::current_context_ = nullptr;
    EventLoop::instance().clear();
}

bool Engine::initialize() {
    if (initialized_) {
        return true;
    }
    HeapScope heap_scope(heap_);
    // The builtins register their intrinsics into the current realm, so it has to be
    // this one for the duration. A thread's first realm stays current afterwards
    // (a host calls into it directly); realms made later, from inside running
    // script, hand the thread back to whoever was running.
    const bool first_realm = g_current_realm == nullptr;
    RealmScope realm_scope(realm_.get());
    if (first_realm) realm_scope.commit();

    try {
        // Temporarily null out current_context_ so that non-configurable property
        // checks in set_property_descriptor don't fire during built-in setup.
        Context* saved_context = Object::current_context_;
        Object::current_context_ = nullptr;

        {
            Object::ProtectorInitScope protectors;
            global_context_ = ContextFactory::create_global_context(this);

            module_loader_ = std::make_unique<ModuleLoader>(this);

            ObjectFactory::initialize_memory_pools();

            setup_built_in_functions();
            setup_built_in_objects();
            setup_error_types();
        }

        Object::current_context_ = saved_context;
        

        initialized_ = true;

        // Load test262 bootstrap (assert, $262, etc.)
        if (global_context_) {
            global_context_->load_bootstrap();
        }

        return true;
    } catch (const std::exception& e) {
        std::cerr << " Engine initialization failed: " << e.what() << std::endl;
        return false;
    }
}

void Engine::shutdown() {
    if (!initialized_) {
        return;
    }
    
    // Cells hold their realm's global Context as their closure context, and the heap
    // is collected after this Engine is gone, so the Isolate keeps it (and the Realm
    // it adopts) until then.
    if (isolate_ && global_context_) {
        // Its modules go the same way, for the same reason (see retire_into).
        if (module_loader_ && !isolate_->closing()) {
            module_loader_->outlive_realm(nullptr);
            isolate_->retired_module_loaders_.push_back(std::move(module_loader_));
        }
        realm_->retire();
        global_context_->adopt_realm(std::move(realm_));
        // Contexts that outlive the Engine must not name it: a function of the realm that is called later (a
        // FinalizationRegistry's cleanup the collector found work for, a callback held by something alive) makes a
        // Context of its own, which registers itself with the Engine of the one it is made from.
        global_context_->rebind_engine(nullptr);
        for (Context* ctx : survivor_contexts_) {
            ctx->rebind_engine(nullptr);
            // (What the Isolate is closing with is left to the process, as it was.)
            if (!isolate_->closing()) isolate_->retired_contexts_.emplace_back(ctx);
        }
        survivor_contexts_.clear();
        isolate_->retired_contexts_.push_back(std::move(global_context_));
    } else {
        global_context_.reset();
    }

    initialized_ = false;
}

Engine::Result Engine::execute(const std::string& source) {
    return execute(source, "<anonymous>");
}

Engine::Result Engine::execute(const std::string& source, const std::string& filename) {
    return execute(std::make_shared<const std::string>(source), filename);
}

Engine::Result Engine::execute(std::shared_ptr<const std::string> source,
                               const std::string& filename) {
    if (!initialized_) {
        return Result("Engine not initialized");
    }

    return execute_internal(std::move(source), filename);
}

Engine::Result Engine::execute_file(const std::string& filename) {
    std::ifstream file(filename);
    if (!file.is_open()) {
        return Result("Cannot open file: " + filename);
    }
    
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return execute(buffer.str(), filename);
}

Engine::Result Engine::evaluate(const std::string& expression, bool strict_mode) {
    if (!initialized_) {
        return Result("Engine not initialized");
    }
    // Realm-safe: $262.createRealm engines share the thread; every entry
    // point re-installs its own heap for the duration of the call.
    HeapScope heap_scope(heap_);
    RealmScope realm_scope(realm_.get());

    try {
        Lexer::LexerOptions lex_opts;
        lex_opts.strict_mode = strict_mode;
        Lexer lexer(expression, lex_opts);

        Parser::ParseOptions parse_opts;
        parse_opts.strict_mode = strict_mode;
        auto tokens = lexer.tokenize();
        Parser parser(std::move(tokens), parse_opts);
        parser.set_source(expression);

        auto program_ast = parser.parse_program();
        if (parser.has_errors()) {
            auto& errors = parser.get_errors();
            std::string msg = errors.empty() ? "Syntax error" : errors[0].message;
            return Result(msg);
        }
        if (program_ast && program_ast->get_statements().size() == 0) {
            return Result(Value()); // empty program (e.g. just comments) -> undefined
        }
        if (program_ast && program_ast->get_statements().size() > 0) {
            Value result = program_ast->evaluate(*global_context_);

            run_event_loop_to_completion(*global_context_);

            if (global_context_->has_exception()) {
                Value exception = global_context_->get_exception();
                global_context_->clear_exception();

                std::string error_message;
                if (exception.is_object() || exception.is_function()) {
                    Object* obj = exception.is_object() ? exception.as_object() : exception.as_function();
                    if (obj) {
                        Value toString_method = obj->get_property("toString");
                        if (toString_method.is_function()) {
                            try {
                                Function* toString_fn = toString_method.as_function();
                                Value toString_result = toString_fn->call(*global_context_, {}, exception);
                                if (!global_context_->has_exception() && toString_result.is_string()) {
                                    error_message = toString_result.to_string();
                                } else {
                                    error_message = exception.to_string();
                                    global_context_->clear_exception();
                                }
                            } catch (...) {
                                error_message = exception.to_string();
                            }
                        } else {
                            error_message = exception.to_string();
                        }
                    } else {
                        error_message = exception.to_string();
                    }
                } else {
                    error_message = exception.to_string();
                }

                return Result(error_message);
            }

            return Result(result);
        } else {
            Parser expr_parser(std::move(tokens), parse_opts);
            auto expr_ast = expr_parser.parse_expression();
            if (!expr_ast) {
                return Result("Parse error: Failed to parse expression");
            }

            if (global_context_) {
                bool compiled = false;
                Value result = VM::run_expression(expr_ast.get(), *global_context_, compiled);
                if (!compiled && !global_context_->has_exception()) {
                    global_context_->throw_type_error(
                        "Internal: expression could not be compiled");
                }

                if (global_context_->has_exception()) {
                    Value exception = global_context_->get_exception();
                    global_context_->clear_exception();

                    // If exception is an object with a toString method, call it
                    std::string error_message;
                    if (exception.is_object() || exception.is_function()) {
                        Object* obj = exception.is_object() ? exception.as_object() : exception.as_function();
                        if (obj) {
                            Value toString_method = obj->get_property("toString");
                            if (toString_method.is_function()) {
                                try {
                                    Function* toString_fn = toString_method.as_function();
                                    Value toString_result = toString_fn->call(*global_context_, {}, exception);
                                    if (!global_context_->has_exception() && toString_result.is_string()) {
                                        error_message = toString_result.to_string();
                                    } else {
                                        error_message = exception.to_string();
                                        global_context_->clear_exception();
                                    }
                                } catch (...) {
                                    error_message = exception.to_string();
                                }
                            } else {
                                error_message = exception.to_string();
                            }
                        } else {
                            error_message = exception.to_string();
                        }
                    } else {
                        error_message = exception.to_string();
                    }

                    return Result(error_message);
                }

                return Result(result);
            } else {
                return Result("Engine context not initialized");
            }
        }
        
    } catch (const std::exception& e) {
        return Result("Error evaluating expression: " + std::string(e.what()));
    }
}

void Engine::set_global_property(const std::string& name, const Value& value) {
    if (global_context_) {
        global_context_->create_binding(name, value);
        
        Object* global_obj = global_context_->get_global_object();
        if (global_obj) {
            global_obj->set_property(name, value);
        }
    }
}

Value Engine::get_global_property(const std::string& name) {
    if (global_context_) {
        return global_context_->get_binding(name);
    }
    return Value();
}

bool Engine::has_global_property(const std::string& name) {
    if (global_context_) {
        return global_context_->has_binding(name);
    }
    return false;
}

void Engine::register_function(const std::string& name, std::function<Value(const std::vector<Value>&)> func) {
    if (!global_context_) return;
    
    auto native_func = ObjectFactory::create_native_function(name, 
        [func](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)ctx;
            // The embedder API takes a vector; this is the one place that
            // still has to build one, and it is not on any hot path.
            return func(std::vector<Value>(args.begin(), args.end()));
        });
    
    set_global_property(name, Value(native_func.release()));
}

void Engine::register_object(const std::string& name, Object* object) {
    if (!initialized_) return;
    
    set_global_property(name, Value(object));
}

Context* Engine::get_current_context() const {
    return global_context_.get();
}

void Engine::add_survivor_context(Context* ctx) {
    if (!ctx) return;
    // The context keeps its lexical chain alive past the scope that made it,
    // so every environment it points at stops being provably unreachable.
    // All three, not just the lexical one: variable_environment_ can sit on a
    // different chain (a function's var env vs. a block's lexical env), and
    // owned_env_ is the one release_owned_env would hand back.
    if (ctx->get_lexical_environment()) ctx->get_lexical_environment()->mark_referenced();
    if (ctx->get_variable_environment()) ctx->get_variable_environment()->mark_referenced();
    if (ctx->get_owned_env()) ctx->get_owned_env()->mark_referenced();
    survivor_contexts_.push_back(ctx);
    // Real memory the cell-based heap doesn't see -- charge it toward the
    // same GC budget as ordinary cells (see Heap::note_extra_bytes).
    Heap::note_extra_bytes(sizeof(Context));
}


void Engine::run_event_loop_to_completion(Context& ctx) {
    Collector::safepoint();
    // Under a host, a script run while another is on the stack (one that a script inserted) leaves the jobs
    // to the checkpoint that comes when the stack is empty.
    if (config_.host_drives_event_loop && !HostHooks::js_stack_empty()) return;
    if (ctx.has_pending_microtasks()) {
        ctx.drain_microtasks();
    }
    if (config_.host_drives_event_loop) {
        Promise::report_unhandled_rejections();
        return;
    }

    // Without this a long enough chain simply stopped partway, every timer still
    // queued was dropped, and the script exited reporting success.
    
    while (EventLoop::instance().has_pending_timers() || ctx.has_pending_microtasks()) {
        if (ctx.has_pending_microtasks()) {
            ctx.drain_microtasks();
        }
        if (EventLoop::instance().has_pending_timers()) {
            EventLoop::instance().run_pending_timers(ctx);
        }
    }

    // Reported once everything has had its chance to run, rather than at each
    // microtask checkpoint: a rejection a later turn goes on to handle stays
    // quiet, which is the forgiving direction to differ in.
    Promise::report_unhandled_rejections();
}

size_t Engine::get_heap_usage() const {
    if (!heap_) return 0;
    Heap::Stats s = heap_->stats();
    return s.live_bytes + s.large_bytes;
}

size_t Engine::get_heap_size() const {
    if (!heap_) return 0;
    Heap::Stats s = heap_->stats();
    return s.chunk_count * BlockAllocator::kChunkSize + s.large_bytes;
}

bool Engine::has_pending_exception() const {
    return initialized_ && global_context_ && global_context_->has_exception();
}

Value Engine::get_pending_exception() const {
    if (has_pending_exception()) {
        return global_context_->get_exception();
    }
    return Value();
}

void Engine::clear_pending_exception() {
    if (initialized_ && global_context_) {
        global_context_->clear_exception();
    }
}

std::string Engine::get_performance_stats() const {
    auto now = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_);
    
    std::ostringstream oss;
    oss << "Performance Statistics:\n";
    oss << "  Uptime: " << duration.count() << "ms\n";
    oss << "  Executions: " << execution_count_ << "\n";
    oss << "  Heap Usage: " << get_heap_usage() << " bytes\n";
    oss << "  GC Runs: " << total_gc_runs_ << "\n";
    return oss.str();
}

std::string Engine::get_memory_stats() const {
    std::ostringstream oss;
    oss << "Memory Statistics:\n";
    oss << "  Heap Size: " << get_heap_size() << " bytes\n";
    oss << "  Heap Usage: " << get_heap_usage() << " bytes\n";
    oss << "  Total Allocations: " << total_allocations_ << "\n";
    return oss.str();
}




namespace EngineFactory {

std::unique_ptr<Engine> create_engine() {
    return std::make_unique<Engine>();
}

std::unique_ptr<Engine> create_engine(const Engine::Config& config) {
    return std::make_unique<Engine>(config);
}

Engine* create_engine_raw() {
    auto engine = new Engine();
    if (engine->initialize()) {
        return engine;
    }
    delete engine;
    return nullptr;
}

Engine* create_engine_raw(const Engine::Config& config) {
    auto engine = new Engine(config);
    if (engine->initialize()) {
        return engine;
    }
    return nullptr;
}

}


void Engine::setup_global_object() {
}

void Engine::setup_built_in_objects() {
}

void Engine::setup_built_in_functions() {
    // parseInt, parseFloat, isNaN, isFinite, eval are all registered in Context.cpp
}

void Engine::setup_error_types() {
}

// The parse half of running a script: the tree, owned by a unit, or the SyntaxError. Needs the heap of the Isolate
// that will run it to be active, and nothing of any realm.
Engine::Result Engine::parse_script_unit(std::shared_ptr<const std::string> shared_source, const std::string& filename,
                                     ExecutableRef<ScriptUnit>& unit_out, const ScriptCache* cache) {
    const std::string& source = *shared_source;
    (void)filename;
    // Streamed, not tokenized in full: a script's tokens are the largest
    // thing a parse holds and the parser only ever looks a little way
    // around where it is, so they are pulled in as it asks for them and
    // the ones it has passed are handed back.
    // One buffer, shared: the lexer addresses tokens into it by offset
    // and the parser hands it to the unit for re-reading a body later, and
    // for a multi-megabyte script each copy of it is that much again.
    Lexer::LexerOptions lex_opts;
    auto tokens = Lexer::stream(shared_source, lex_opts);
    const std::vector<std::string>* lex_errors = tokens.lex_errors();
    
    // Moved, not copied: Parser takes the sequence by value, and for a
    // multi-megabyte script it runs to tens of megabytes -- copying it
    // meant two of them alive at once, which is most of what the parse
    // peaked at. Nothing reads `tokens` after this.
    Parser parser(std::move(tokens));
    parser.set_source(shared_source);
    // An earlier run's record of this same text, when one is kept on disk (ScriptCache::load_file): the bodies it knows are stepped over.
    ScriptCache from_file;
    const bool asked_with_cache = cache != nullptr;
    if (!cache && ScriptCache::load_file(source, from_file)) cache = &from_file;
    // The tree is owned by a unit, so the function literals inside it lend
    // their bodies to their executables instead of each taking a copy. The
    // unit outlives this call whenever a closure escaped it.
    auto program_unit = parser.parse_program_unit(cache);
    auto* program = static_cast<Program*>(program_unit->root());

    // Asked after the parse, not before it: streaming means the lexer has
    // only reached as far as the parser asked it to.
    if (lex_errors && !lex_errors->empty()) {
        std::string error_msg = (*lex_errors)[0];
        if (error_msg.find("SyntaxError") == std::string::npos)
            error_msg = "SyntaxError: " + error_msg;
        return Result(error_msg, 0, 0);
    }

    if (parser.has_errors()) {
        const auto& errors = parser.get_errors();
        if (!errors.empty()) {
            const auto& err = errors[0];
            std::string msg = err.message;
            if (msg.find("SyntaxError") == std::string::npos)
                msg = "SyntaxError: " + msg;

            size_t err_line = err.position.line;
            size_t err_col  = err.position.column;

            std::vector<std::string> src_lines;
            {
                std::istringstream ss(source);
                std::string l;
                while (std::getline(ss, l)) src_lines.push_back(l);
            }

            std::string decorated = msg + "\n";
            // Show 1 line before, the error line, 1 line after
            size_t first = (err_line >= 2) ? err_line - 2 : 0;
            size_t last  = std::min((size_t)src_lines.size(), err_line + 1);
            std::string line_num_width = std::to_string(last + 1);
            size_t w = line_num_width.size();
            for (size_t li = first; li < last; li++) {
                size_t ln = li + 1;
                std::string num = std::to_string(ln);
                std::string prefix = std::string(w - num.size(), ' ') + num +
                                    (ln == err_line ? " > | " : "   | ");
                decorated += prefix + src_lines[li] + "\n";
                if (ln == err_line && err_col > 0) {
                    std::string indent(prefix.size() + err_col - 1, ' ');
                    decorated += indent + "^\n";
                }
            }

            return Result(decorated, static_cast<uint32_t>(err_line), static_cast<uint32_t>(err_col));
        }
        return Result("SyntaxError: Parse error");
    }
    
    unit_out = std::move(program_unit);
    if (!program) return Result("Parse error in " + filename);
    if (!cache && !asked_with_cache) ScriptCache::save_file(*unit_out, source);
    return Result(Value());
}

// The run half: the unit's program evaluated in this realm's global context.
Engine::Result Engine::run_script_unit(const ExecutableRef<ScriptUnit>& program_unit, const std::string& filename) {
    HeapScope heap_scope(heap_);
    RealmScope realm_scope(realm_.get());
    try {
        auto* program = static_cast<Program*>(program_unit->root());
        program_unit->set_filename(filename);
        if (program) program->prepare_rerun();
        if (!program) {
            return Result("Parse error in " + filename);
        }
        
        if (global_context_) {
            global_context_->set_current_filename(filename);

            // A script that is strict is strict for itself: the realm's global context is what the next script
            // runs in, and it must not start out strict because an earlier one was.
            struct StrictRestore {
                Context* ctx;
                bool was;
                ~StrictRestore() { ctx->set_strict_mode(was); }
            } strict_restore{global_context_.get(), global_context_->is_strict_mode()};

            Value result = program->evaluate(*global_context_);

            run_event_loop_to_completion(*global_context_);

            if (global_context_->has_exception()) {
                Value exception = global_context_->get_exception();
                global_context_->clear_exception();

                std::string error_str;
                if (exception.is_object() || exception.is_function()) {
                    Object* obj = exception.is_object() ? exception.as_object()
                                                        : static_cast<Object*>(exception.as_function());
                    Error* err_obj = as_error(obj);
                    if (err_obj && !err_obj->get_stack_trace().empty()) {
                        error_str = err_obj->get_stack_trace();
                    } else {
                        // Value::to_string()'s object path is describe(), which
                        // imitates a plausible answer instead of running the
                        // object's own toString (see its own doc comment) --
                        // for something like `Foo1Error.prototype = Error.
                        // prototype; throw new Foo1Error(...)`, its Error-shaped
                        // heuristic reads the NAME OFF THE CONSTRUCTOR
                        // (obj.constructor, which resolves via the prototype
                        // chain to the built-in Error here, since Foo1Error's
                        // own prototype object was replaced wholesale rather
                        // than given its own .constructor) instead of the
                        // instance's own "name" property, printing "Error: ..."
                        // for something a real toString() call would print as
                        // "Foo1Error: ...". Call the real toString here instead,
                        // same as evaluate()'s own exception path already does.
                        Value toString_method = obj->get_property("toString");
                        if (toString_method.is_function()) {
                            Function* toString_fn = toString_method.as_function();
                            Value toString_result = toString_fn->call(*global_context_, {}, exception);
                            if (!global_context_->has_exception() && toString_result.is_string()) {
                                error_str = toString_result.to_string();
                            } else {
                                global_context_->clear_exception();
                                error_str = exception.to_string();
                            }
                        } else {
                            error_str = exception.to_string();
                        }
                    }
                } else {
                    error_str = exception.to_string();
                }

                return Result(error_str, exception);
            }

            return Result(result);
        } else {
            return Result("Context not initialized");
        }
        
    } catch (const std::exception& e) {
        return Result(std::string(e.what()));
    } catch (...) {
        return Result("Unknown engine error");
    }
}

Engine::Result Engine::execute_internal(std::shared_ptr<const std::string> shared_source,
                                        const std::string& filename) {
    HeapScope heap_scope(heap_);
    RealmScope realm_scope(realm_.get());
    try {
        execution_count_++;
        ExecutableRef<ScriptUnit> unit;
        Result parsed = parse_script_unit(shared_source, filename, unit, nullptr);
        if (!parsed.success) return parsed;
        return run_script_unit(unit, filename);
    } catch (const std::exception& e) {
        return Result(std::string(e.what()));
    } catch (...) {
        return Result("Unknown engine error");
    }
}


void Engine::setup_minimal_globals() {
    
    global_context_->create_binding("console", Value(), false);
    
    
}

void Engine::register_default_export(const std::string& filename, const Value& value) {
    default_exports_registry_[filename] = value;
}

Value Engine::get_default_export(const std::string& filename) {
    auto it = default_exports_registry_.find(filename);
    if (it != default_exports_registry_.end()) {
        return it->second;
    }
    return Value();
}

bool Engine::has_default_export(const std::string& filename) {
    return default_exports_registry_.find(filename) != default_exports_registry_.end();
}

void Engine::force_gc() {
    Collector::collect();
    total_gc_runs_++;
}

}
