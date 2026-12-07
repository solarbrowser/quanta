/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "quanta/core/gc/Collector.h"
#include "quanta/core/runtime/Value.h"
#include <span>
#include "quanta/core/runtime/Object.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/core/runtime/Promise.h"
#include <memory>
#include <functional>
#include <vector>
#include <queue>
#include <unordered_set>
#include <unordered_map>
#include <chrono>
#include <optional>
#include <cstdint>
#include "quanta/core/runtime/FiberState.h"

namespace Quanta {

class Context;
class ASTNode;
class Function;
class Engine;
class Environment;
class BytecodeChunk;
class Visitor;
class AsyncFunction;
class AsyncGeneratorFunction;
struct EnvSlotHazards;

// Fiber-based async executor (minicoro). The body runs exactly once on a
// dedicated stack. `await expr` suspends via mco_yield; promise callbacks
// call resume() to mco_resume back in.
class AsyncExecutor : public std::enable_shared_from_this<AsyncExecutor> {
public:
    // The tree is not held: it is asked of owner_fn when the uncompiled path
    // actually wants it, so a suspended async call does not pin its function's
    // parse tree for as long as it is suspended.
    AsyncExecutor(AsyncFunction* owner_fn,
                  std::unique_ptr<Context> exec_ctx,
                  Promise* outer_promise,
                  Engine* engine);
    // A module body with top-level await. The chunk is compiled by the caller
    // and runs in the module's own context, which the executor borrows rather
    // than owns: the module outlives the fiber.
    AsyncExecutor(std::unique_ptr<BytecodeChunk> module_chunk,
                  Context* module_ctx,
                  Promise* outer_promise,
                  Engine* engine);
    ~AsyncExecutor();

    void run();                                       // start or resume fiber (from microtask)
    void resume(Value result, bool is_throw = false); // called by promise callbacks

    static AsyncExecutor* get_current() { return current_; }

    // Await-suspension state (written before suspend, read after resume)
    Value await_result_;
    bool  await_is_throw_ = false;

    Promise* outer_promise_;
    std::unique_ptr<Context> exec_context_owned_;
    Context* exec_context_;
    Engine*  engine_;

    // Fiber infrastructure
    static constexpr size_t STACK_SIZE = 2 * 1024 * 1024;
    std::unique_ptr<FiberState> fiber_ = std::make_unique<FiberState>();

    // Suspending on a promise that is still pending: the fiber stops being a root, and is marked by the cell returned,
    // which the reactions that would resume it must name. Null where it stays a root (a module body, or a promise whose
    // settlers are not known to hold it).
    class Object* hold_until_resumed(const class Promise* awaited);
    void resumed();
    void trace_state(class Visitor& v);

private:
    class Object* hold_ = nullptr;
    bool finished_ = false;
    void release_fiber();
    AsyncFunction* owner_fn_;
    // Owned here, not by the module's parse tree: the tree is gone by the time
    // a suspended module body resumes. The roots go with it -- nothing else
    // reaches an ownerless chunk's constants or the cells its caches hold.
    std::unique_ptr<BytecodeChunk> module_chunk_;
    std::unique_ptr<ChunkFeedbackRoot> module_feedback_root_;
    std::unique_ptr<ValueArrayRoot> module_const_root_;
    static constinit thread_local AsyncExecutor* current_;
    static void fiber_entry(mco_coro* co);
    void start_fiber();
};


// A suspended async function, as the collector sees it: reached from the reactions of the promise it waits for, and from
// nowhere else, so that it goes when they can no longer be called.
class AsyncHold : public CustomObjectBase {
public:
    explicit AsyncHold(std::shared_ptr<AsyncExecutor> executor);
    void trace(class Visitor& v);

private:
    std::shared_ptr<AsyncExecutor> executor_;
};

class Parameter;

class AsyncFunction : public Function {
public:
    AsyncFunction(const std::string& name,
                  const std::vector<std::string>& params,
                  std::unique_ptr<ASTNode> body,
                  Context* closure_context);
    AsyncFunction(const std::string& name,
                  std::vector<std::unique_ptr<Parameter>> params,
                  std::unique_ptr<ASTNode> body,
                  Context* closure_context);

    // Shares an already-built FunctionExecutable, same as Function's own
    // shared-executable constructor -- every AsyncFunction instance from the
    // same declaration site reuses the identical body/params/compiled
    // suspendable chunk instead of re-cloning the AST and recompiling.
    AsyncFunction(const std::string& name,
                  ExecutableRef<const class FunctionExecutable> executable,
                  Context* closure_context);

    Value call(Context& ctx, std::span<const Value> args, Value this_value = Value());

    const BytecodeChunk* get_suspendable_chunk(Context& ctx, const EnvSlotHazards* hazards = nullptr);
    void trace(Visitor& v);
};


class AsyncGenerator : public CustomObjectBase {
public:
    enum class State : uint8_t {
        SuspendedStart,
        Executing,
        SuspendedYield,
        Completed
    };

    // promise is unowned by the GC while held here (unique_ptr, not a traced
    // slot), so every caller must .release() it into a GC-reachable location
    // (e.g. returned to JS as a Value, or handed to Promise::then) before this
    // struct goes out of scope -- never let it drop while still pending.
    struct AsyncGeneratorResult {
        std::unique_ptr<Promise> promise;
        AsyncGeneratorResult(std::unique_ptr<Promise> p) : promise(std::move(p)) {}
    };

    // Two reasons the fiber can suspend:
    // Yield  → body yielded a value; fulfill the pending promise
    // Await  → body hit an `await`; wait for the awaited promise to settle
    enum class SuspendReason : uint8_t { Yield, Await, Done };

private:
    std::unique_ptr<Context> context_owned_;
    Context* outer_context_;

public:
    Context* get_generator_context() const { return context_owned_.get(); }
    Context* get_outer_context() const { return outer_context_; }
    AsyncGeneratorFunction* owner_fn_ = nullptr;

    State state_;
    SuspendReason suspend_reason_ = SuspendReason::Done;
    bool  has_exception_ = false;
    bool  throwing_    = false;  // throw the sent_value_ into generator
    bool  returning_   = false;  // return(sent_value_)
    bool  await_is_throw_ = false;

    // Fiber infrastructure
    static constexpr size_t STACK_SIZE = 2 * 1024 * 1024;
    std::unique_ptr<FiberState> fiber_ = std::make_unique<FiberState>();

    // Yield protocol (written by fiber, read by caller after suspend)
    Value yield_value_;        // value from `yield expr`
    Value return_value_;       // final return value
    Value exception_value_;

    // next()/throw()/return() input (written by caller, read by fiber after resume)
    Value sent_value_;
    Value return_arg_;

    // Await protocol (internal -- fiber suspends/resumes transparently)
    Value await_result_;

    // The promise belonging to the currently-in-flight next()/return()/throw() call
    Promise* pending_promise_ = nullptr;

    // ES2018 27.6.3.x: AsyncGenerator request queue. next()/return()/throw()
    // calls made while a request is already in flight must queue and run
    // strictly in order, one at a time, as the generator suspends.
    struct Request {
        enum class Type { Next, Return, Throw } type;
        Value value;
        Promise* promise;
    };
    std::vector<Request> request_queue_;

public:
    AsyncGenerator(std::unique_ptr<Context> ctx, AsyncGeneratorFunction* owner_fn,
                   Context* outer_ctx = nullptr);
    void trace(Visitor& v);
    // Non-virtual: the GC sweep (Collector.cpp) reads get_custom_kind() and
    // destructs through the correct concrete type itself.
    ~AsyncGenerator();

    AsyncGeneratorResult next(const Value& value = Value());
    AsyncGeneratorResult return_value(const Value& value);
    AsyncGeneratorResult throw_exception(const Value& exception);

    // Resume fiber after an `await` inside the generator settled
    void resume_from_await(Value result, bool is_throw = false);

    State get_state() const { return state_; }
    bool is_done() const { return state_ == State::Completed; }

    static Value async_generator_next(Context& ctx, std::span<const Value> args, Value receiver);
    static Value async_generator_return(Context& ctx, std::span<const Value> args, Value receiver);
    static Value async_generator_throw(Context& ctx, std::span<const Value> args, Value receiver);

    static void setup_async_generator_prototype(Context& ctx);
    // Thread-local: each agent owns its own intrinsics.
    static Object*& s_async_generator_prototype_() { return current_realm().async_generator_proto; }
    // %AsyncGeneratorFunction.prototype% -- [[Prototype]] of all async generator functions
    static Object*& s_async_generator_function_prototype_() { return current_realm().async_generator_function_proto; }

    static AsyncGenerator* get_current() { return current_; }
    static void set_current(AsyncGenerator* g) { current_ = g; }

private:
    // Enter/re-enter the fiber; after mco_resume returns, handle the suspend reason.
    void enter_fiber();
    // Called after fiber suspends; fulfills/rejects pending_promise_ when appropriate.
    void handle_suspension();
    // See Generator::release_fiber: a registered fiber makes FiberRegistry root
    // its cell owner, so a finished generator that keeps its fiber can never be
    // collected, and never unregisters.
    void release_fiber();

    // Enqueue a next()/return()/throw() request and start processing it if idle.
    AsyncGeneratorResult enqueue_request(Request::Type type, const Value& value, std::unique_ptr<Promise> promise);
    // Pop the settled front request and kick off the next queued one, if any.
    void advance_queue();
    // Start processing request_queue_.front() -- assumes pending_promise_ == nullptr.
    void process_next_request();

    static constinit thread_local AsyncGenerator* current_;
    static void fiber_entry(mco_coro* co);
};

// get_type()-based replacement for dynamic_cast<AsyncGenerator*>(Object*):
// ObjectType::Custom is shared by every CustomObjectBase-rooted class
// (Generator/AsyncGenerator/AsyncIterator/Iterator+subclasses/...), so
// telling them apart still needs a real dynamic_cast -- just routed through
// CustomObjectBase's own (still-live) vtable instead of Object's, since
// Object itself is no longer polymorphic.
inline AsyncGenerator* as_async_generator(Object* obj) {
    if (!obj || obj->get_type() != Object::ObjectType::Custom) return nullptr;
    auto* base = static_cast<CustomObjectBase*>(obj);
    return base->get_custom_kind() == CustomObjectBase::CustomKind::AsyncGenerator
        ? static_cast<AsyncGenerator*>(base) : nullptr;
}

class AsyncGeneratorFunction : public Function {
public:
    AsyncGeneratorFunction(const std::string& name,
                           const std::vector<std::string>& params,
                           std::unique_ptr<ASTNode> body,
                           Context* closure_context);
    AsyncGeneratorFunction(const std::string& name,
                           std::vector<std::unique_ptr<class Parameter>> params,
                           std::unique_ptr<ASTNode> body,
                           Context* closure_context);

    // Shares an already-built FunctionExecutable, same as Function's own
    // shared-executable constructor -- every AsyncGeneratorFunction instance
    // from the same declaration site reuses the identical body/params/
    // compiled suspendable chunk instead of re-cloning the AST and
    // recompiling.
    AsyncGeneratorFunction(const std::string& name,
                           ExecutableRef<const class FunctionExecutable> executable,
                           Context* closure_context);

    Value call(Context& ctx, std::span<const Value> args, Value this_value = Value());

    const BytecodeChunk* get_suspendable_chunk(Context& ctx, const EnvSlotHazards* hazards = nullptr);
    void trace(Visitor& v);
};


class AsyncIterator : public CustomObjectBase {
public:
    using AsyncNextFunction = std::function<std::unique_ptr<Promise>()>;
    
private:
    AsyncNextFunction next_fn_;
    bool done_;
    
public:
    AsyncIterator(AsyncNextFunction next_fn);
    // Non-virtual: no further subclass, and the GC sweep destructs directly.
    ~AsyncIterator() = default;
    
    // `ctx`: best-effort realm for the {value,done} result object when this
    // iterator is already exhausted (done_ already true) -- this class keeps
    // no source object/context of its own, so the calling native's own ctx
    // is the only signal available (null is fine: single/no-realm no-ops).
    std::unique_ptr<Promise> next(Context* ctx = nullptr);
    std::unique_ptr<Promise> return_value(const Value& value, Context* ctx = nullptr);
    std::unique_ptr<Promise> throw_exception(const Value& exception);
    
    static Value async_iterator_next(Context& ctx, std::span<const Value> args, Value receiver);
    static Value async_iterator_return(Context& ctx, std::span<const Value> args, Value receiver);
    static Value async_iterator_throw(Context& ctx, std::span<const Value> args, Value receiver);
    
    static void setup_async_iterator_prototype(Context& ctx);
};

// get_type()-based replacement for dynamic_cast<AsyncIterator*>(Object*) --
// see as_async_generator() above.
inline AsyncIterator* as_async_iterator(Object* obj) {
    if (!obj || obj->get_type() != Object::ObjectType::Custom) return nullptr;
    auto* base = static_cast<CustomObjectBase*>(obj);
    return base->get_custom_kind() == CustomObjectBase::CustomKind::AsyncIterator
        ? static_cast<AsyncIterator*>(base) : nullptr;
}


namespace AsyncUtils {
    bool is_promise(const Value& value);
    bool is_thenable(const Value& value);

    // NewPromiseResolveThenableJob (27.2.1.3.2 step 12): calling a thenable's `then` happens in
    // its own queued microtask, not synchronously -- one extra tick versus calling it inline.
    // If the job throws, rejects `wrapper` with the thrown value.
    void call_thenable_job(Context* job_ctx, Function* then_fn, const Value& thenable,
                            const Value& resolve_arg, const Value& reject_arg, Promise* wrapper);

    std::unique_ptr<Promise> to_promise(const Value& value, Context& ctx);
    std::unique_ptr<Promise> promise_all(const std::vector<Value>& promises, Context& ctx);
    std::unique_ptr<Promise> promise_race(const std::vector<Value>& promises, Context& ctx);
    std::unique_ptr<Promise> promise_all_settled(const std::vector<Value>& promises, Context& ctx);
    std::unique_ptr<Promise> promise_resolve(const Value& value, Context& ctx);
    std::unique_ptr<Promise> promise_reject(const Value& reason, Context& ctx);
    
    std::unique_ptr<Promise> promise_with_resolvers(Context& ctx);
    std::unique_ptr<Promise> promise_try(std::function<Value()> fn, Context& ctx);
    
    void for_await_of_loop(const Value& async_iterable, 
                          std::function<std::unique_ptr<Promise>(const Value&)> callback, 
                          Context& ctx);
    
    void setup_async_functions(Context& ctx);
}


class EventLoop {
public:
    struct TimerEntry {
        int64_t id;
        std::chrono::steady_clock::time_point deadline;
        int64_t interval_ms;   // -1 = one-shot (setTimeout); >=0 = repeating (setInterval)
        Function* callback;
        std::vector<Value> bound_args;
        Context* call_ctx;
    };

private:
    struct TimerCompare {
        bool operator()(const TimerEntry& a, const TimerEntry& b) const {
            return a.deadline > b.deadline; // min-heap: earliest deadline first
        }
    };

    std::priority_queue<TimerEntry, std::vector<TimerEntry>, TimerCompare> timers_;
    std::unordered_set<int64_t> cancelled_ids_;
    int64_t next_timer_id_;

    // The job queue is per-AGENT (thread), not per-realm (ECMA-262
    // HostEnqueuePromiseJob) -- lives here, the one thing already shared
    // across every realm on this thread, rather than on Context (which
    // used to hold one queue per realm: a promise created in realm A had
    // its reaction job queued on A's own Context, but only the actually-
    // running script's own Context ever got drained, so a promise from a
    // realm created via $262.createRealm() and chained from the driving
    // realm's script silently never settled). keep_alive lists every cell
    // a task's lambda captures: closure storage is invisible to the
    // collector, the queue entry is its GC anchor (see gc_trace).
    struct MicrotaskEntry {
        std::function<void()> task;
        std::vector<Value> keep_alive;
        // The realm the job belongs to: it runs with that realm current.
        Realm* realm = nullptr;
    };
    std::vector<MicrotaskEntry> microtask_queue_;
    std::vector<MicrotaskEntry> draining_queue_;  // batch in flight (traced too)
    // A checkpoint asked for from inside a job, or from the native a job called, is the one
    // already under way (HTML: "performing a microtask checkpoint").
    bool draining_ = false;

    // Refcounts Context* held by pending timers/Promises so the collector's
    // reachability-based survivor prune (Collector.cpp) force-keeps one
    // still in use even if nothing else reaches it.
    std::unordered_map<Context*, int> context_use_count_;

    // One timer's callback and what follows it (re-arm or release, then the
    // microtask drain); shared by the run-to-exhaustion and run-what-is-due loops.
    void fire_timer(TimerEntry entry);

public:
    EventLoop();
    ~EventLoop() = default;

    int64_t schedule_timer(Context& ctx, Function* callback,
                            std::vector<Value> args,
                            double delay_ms, bool repeating);
    void clear_timer(int64_t id);
    bool has_pending_timers() const { return !timers_.empty(); }
    bool is_context_in_use(Context* ctx) const {
        auto it = context_use_count_.find(ctx);
        return it != context_use_count_.end() && it->second > 0;
    }
    void retain_context(Context* ctx);
    void release_context(Context* ctx);

    // Drives timers to exhaustion in real time. Returns false if the safety cap (wall-clock or iteration count) tripped first.
    bool run_pending_timers(Context& ctx);
    // For a host that owns the loop: fires the timers whose time has come and
    // returns without waiting for any that have not. True if any fired.
    bool run_due_timers();
    // How long until the next timer is due (zero if it already is); nothing
    // when there are none. What a host sleeps on between turns.
    std::optional<std::chrono::milliseconds> next_timer_delay() const;

    // The single, shared job queue -- see microtask_queue_'s own doc comment.
    void queue_microtask(std::function<void()> task, std::vector<Value> keep_alive, Realm* realm = nullptr);
    void drain_microtasks();
    bool has_pending_microtasks() const { return !microtask_queue_.empty(); }
    // Drops every timer and queued job. For when the last realm on the thread is
    // gone: what is left names contexts and functions that no longer exist.
    void clear();
    // Drops the timers and queued jobs that belong to `realm`.
    void drop_realm(Realm* realm);
    void gc_trace(class Visitor& v) const;

    static EventLoop& instance();
};

}
