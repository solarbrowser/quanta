/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_VM_INTERPRETER_H
#define QUANTA_VM_INTERPRETER_H

#include "quanta/core/runtime/StackFloor.h"
#include <span>
#include "quanta/core/vm/Bytecode.h"

namespace Quanta {

class Parameter;

class Context;
class Function;
class Environment;
struct EnvSlotHazards;

namespace VM {

// Stack-resident only -- built fresh in Function::call_default_impl's
// fast_gate block, threaded through VM::run/Frame, never heap-allocated,
// never outlives the call that built it. Carries exactly the two fields
// whose ambient ctx-read was the actual blocker behind every earlier failed
// Context-sharing attempt -- new_target_/is_in_constructor_call_ stay pure
// ctx passthroughs (never the blocker), and this_value_/strict_mode_/
// is_arrow_function_context_ are deferred to a later, separate stage.
struct CallInfo {
    Environment* lexical_environment_ = nullptr;
    Environment* variable_environment_ = nullptr;
};

// The running bytecode frames of this thread, innermost first, for the one thing that wants to know
// where each of them is: an error's stack trace. A frame is linked only while tracking is on, so with it
// off a call pays one test of a flag and nothing else.
struct FrameLink {
    FrameLink* prev;
    const BytecodeChunk* chunk;
    const uint32_t* pc;     // the frame's instr_pc, read when a trace is made
    Function* owner;        // null for a script's top level
};
extern constinit thread_local FrameLink* g_frame_links;
extern constinit thread_local bool g_track_positions;

class FrameLinkScope {
public:
    [[gnu::always_inline]] FrameLinkScope(const BytecodeChunk* chunk, const uint32_t* pc, Function* owner) {
        // A frame on a fiber (a generator's or an async function's body) links like any other: the fiber's own chain is joined to its resumer's each time it runs (fiber_links_enter),
        // and taken off again when it suspends.
        if (__builtin_expect(g_track_positions, 0)) {
            link_ = {g_frame_links, chunk, pc, owner};
            g_frame_links = &link_;
            linked_ = true;
        }
    }
    [[gnu::always_inline]] ~FrameLinkScope() {
        if (__builtin_expect(linked_, 0)) g_frame_links = link_.prev;
    }
    FrameLinkScope(const FrameLinkScope&) = delete;
    FrameLinkScope& operator=(const FrameLinkScope&) = delete;

private:
    FrameLink link_;
    bool linked_ = false;
};

// Answers a call to a function that does nothing but return a constant, `this` or one
// of this's data properties, without building a frame -- a getter-style accessor, an
// `isFoo() { return false; }` stub, a method that returns its receiver: the commonest
// small functions there are, and a call to one cost about five hundred instructions to
// do a load. Returns true and sets `out` only when the answer is exactly what running
// the body would give; false (for anything else, including every case in which the
// body could throw, call something or see a coerced `this`) means: make the call.
bool try_leaf_call(const BytecodeChunk& chunk, const Value& this_value, Value& out);

// Prints the baseline JIT's counters (QUANTA_JIT_STATS=1 / QUANTA_JIT_LOG=1); a no-op otherwise.
void jit_print_stats();

// Whether new calls record where they are (see FrameLink). Frames already running when it is
// switched on are not in the chain, so a trace made then lacks their positions.
void set_position_tracking(bool on, bool exact_calls = false);

// One function called again and again by a builtin (map, reduce, sort): its frame is made once and each call only lays the arguments down and runs it.
// Whatever does not qualify for that is called the ordinary way.
class RepeatCall {
public:
    RepeatCall(Context& ctx, Function* fn, const Value& this_value);
    ~RepeatCall();
    RepeatCall(const RepeatCall&) = delete;
    RepeatCall& operator=(const RepeatCall&) = delete;
    // As Function::call_register_args: an exception is left pending on the context.
    Value operator()(std::span<const Value> args);

private:
    Context& ctx_;
    Function* fn_;
    Value this_value_;
    void* frame_ = nullptr;
    Environment* outer_ = nullptr;
    uint32_t registers_ = 0;
};

// The body of a derived class constructor, for a construction made outside the interpreter (Function::derived_frame_ok).
bool construct_derived_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out);

// Runs a callee the interpreter could enter stackless, for a caller outside it. False, with nothing done, when it is not one.
bool native_call_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out);
// The same for Function::call_fast_gate, whose callee is already known to be one of them.
bool gate_call_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, bool constructing, Value& out);

// Executes a chunk to completion. The register file lives on the C++ stack
// so the conservative GC scan covers it for free (and generator fibers
// freeze it along with the rest of their stack). Exceptions are reported
// through ctx (same contract as ASTNode::evaluate).
// this_val: pre-resolved `this` for register-mode frames (skips the per-call
// "this" binding insert); null falls back to scope-chain resolution.
// owner: the Function whose BytecodeChunk this is, needed to write_barrier
// when GetNamed's prototype-chain cache learns a new holder/prototype
// reference (see FeedbackSlot::ProtoEntry). Null for run_script's ownerless
// top-level chunk -- that cache is simply inert there (see run_script).
// call_info: this call's own lexical/variable environment when ctx is not a
// freshly acquired Context of its own (a fast_gate call sharing the caller's
// Context; an env-mode call doing the same once one exists) -- null
// everywhere else, unaffected.
// final_lexical_env: filled with whatever ended up open when the call
// returns -- call_info's own value if the chunk never pushed a block scope,
// deeper if it pushed one and returned/threw without popping back out (the
// same "abandoned block scope" case Context::release_owned_env's own comment
// describes). Only meaningful (and only ever written) when call_info is
// non-null; a caller whose ctx owns its environment the ordinary way already
// gets this from ctx itself and passes nullptr here.
Value run(const BytecodeChunk& chunk, Context& ctx, std::span<const Value> args,
          const Value* this_val = nullptr, Function* owner = nullptr,
          const Value* initial_acc = nullptr, const CallInfo* call_info = nullptr,
          Environment** final_lexical_env = nullptr);

// Compiles a generator/async BODY for the suspendable calling convention
// (bindings already live in ctx; yield/await suspend the fiber from inside
// the dispatch loop). Null means the body doesn't compile -- caller
// tree-walks instead. Callers cache the result on the owning Function
// (see GeneratorFunction::get_suspendable_chunk) instead of recompiling
// per call/fiber.
std::unique_ptr<BytecodeChunk> compile_suspendable(const ASTNode* body,
                                                   const std::vector<std::string>& env_bound,
                                                   bool outer_with = false,
                                                   const EnvSlotHazards* env_slot_hazards = nullptr);

// A parameter's default expression. Suspendable functions bind their
// parameters outside the compiled body, so this is the one place a default is
// evaluated on its own rather than as part of the chunk that owns it.
Value run_default_value(const Parameter* param, Context& ctx);

// A parameter's destructuring pattern, given the value to bind. Compiled once
// and kept on the Parameter, like the default beside it.
void run_pattern_binder(const Parameter* param, Context& ctx, const Value& source);

// One expression belonging to a class definition -- a computed key, the
// heritage, a static field's value, a static block -- evaluated by the
// compiler instead of the tree-walker. `ok` reports whether it compiled; a
// false leaves the result untouched so the caller can fall back.
Value run_expression(const ASTNode* expr, Context& ctx, bool& ok);

// Runs a chunk from compile_suspendable. Traced through its owning Function.
Value run_suspendable_chunk(const BytecodeChunk& chunk, Context& ctx, Function* owner);

// Script tier: compile+run a Program's top-level statements (hoisting must
// already be done by Program::evaluate). used_vm=false -> caller tree-walks.
Value run_script(std::vector<std::unique_ptr<ASTNode>>& statements,
                 Context& ctx, bool& used_vm, bool track_completion = false, bool keep_ast = false);


}

}

#endif
