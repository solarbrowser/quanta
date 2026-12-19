/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_VM_BYTECODE_COMPILER_H
#define QUANTA_VM_BYTECODE_COMPILER_H

#include "quanta/parser/NamePool.h"
#include "quanta/parser/FunctionExecutable.h"
#include "quanta/core/vm/Bytecode.h"
#include "quanta/parser/ScriptUnit.h"
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <vector>

namespace Quanta {

class ASTNode;
class Parameter;
class ClassDeclaration;

// How many bindings `Function::call_tree_walker` will insert into this
// call's own Environment before params/locals seed into it (see
// EnvSlotInfo's doc comment below) -- gathered by the caller from data that
// is already stable by the time compile() runs (lazily, on first call,
// strictly after any class construction that produces it), so the slot
// predictor can start counting from the right place instead of always 0.
// Every field here only ever shifts a *prediction*, never a real binding:
// Environment::inline_slot_interned re-validates by name regardless, so a
// wrong count here costs only the fast path, never correctness.
class FunctionDeclaration;

struct EnvSlotHazards {
    // Number of `__closure_<name>` bindings Function.cpp:1040-1060's sweep
    // will actually create for this call (usually 0 or 1 -- the class's own
    // name, when this method's body references it).
    int closure_slot_count = 0;
    bool home_object = false;      // Function.cpp: slots.home_object
    bool super_ctor = false;       // Function.cpp: slots.super_ctor (__super__)
    bool is_static_method = false; // only adds a slot when super_ctor also holds (__super_is_static__)
    bool super_is_null = false;    // Function.cpp: slots.super_is_null
    bool private_brands = false;   // Function.cpp: slots.private_brands
    // Best-effort: self_name_state's own runtime check evaluated early, at
    // the same call that lazily compiles this chunk, instead of only inside
    // call_tree_walker's later prologue. Not a guaranteed-exact prediction
    // (references_identifier is conservative), which is fine given the
    // by-name re-validation above.
    bool self_name_slot = false;
    // The name a named function expression binds for itself, in the wrapper scope between its own environment and the
    // one it closed over. Empty for everything else.
    std::string self_name;
};

// A flat, parent-first, span-annotated stand-in for an expression subtree --
// one entry per production, each composite entry recording how many tape
// slots its own subtree occupies so a consumer can jump straight to a
// sibling by index instead of needing pointers. Nothing builds one of these
// yet. The eventual goal is for the parser's own recursive-descent
// expression grammar to build this directly instead of a tree of heap
// ASTNodes (a large script's AST is dominated by exactly these node kinds);
// this type and compile_tape_expr below exist first, on their own, to prove
// the DOWNSTREAM half (tape -> bytecode, reusing every existing
// register/env-residency decision unchanged) is sound before the parser
// itself is touched.
enum class TapeTag : uint8_t {
    Number,
    Identifier,
    Binary,
    // Non-private, non-super member access -- both `obj.prop` (call_argc
    // below doubles as an is-computed flag: 0) and `obj[expr]` (1, with the
    // key as its own subtree right after the object's, same "extra
    // subtree(s) follow" shape Call already uses for its arguments).
    // Private/super forms are deliberately out of scope for now, same
    // "narrow but correct" approach as Binary's missing peephole --
    // compile_tape_expr returns 0 (unsupported) for them, exactly like
    // compile_expression returning false falls the whole containing body
    // back to the general path.
    Member,
    // Plain `f(a, b, c)` and `obj.method(a, b)` / `obj[key](a, b)` (a Member
    // callee takes the receiver-passing form) -- the callee is never the
    // identifiers "super"/"eval" (each need their own ceremony
    // compile_expression's CALL_EXPRESSION case special-cases first). No
    // spread, no optional chaining, no tagged template.
    Call,
    // `x = <rhs>` and the compound / logical forms (`x += <rhs>`,
    // `x ||= <rhs>`), the operator (AssignmentExpression::Operator) in
    // binary_op and the rhs as the one subtree. A plain `=` to a register-
    // resident local is emitted directly; every other form is compiled
    // through the tree case (see compile_tape_expr), which has all of its
    // outer/global/`with`/direct-eval variants. The named-evaluation step
    // (stamp_inferred_class_name/is_named_evaluation_rhs) never applies to
    // any RHS shape the tape can currently hold.
    Assign,
    // A string literal -- next-highest-volume literal kind after Number.
    // Holds no text of its own: only the literal's offset and length in the
    // tape's source (an escaped literal is never tape-encoded, so the source
    // slice is the value). Not interned through NamePool -- literal text
    // isn't drawn from the small repeated-name vocabulary it exists for.
    String,
    // A prefix unary operator -- +, -, !, ~, typeof, void, delete. Reuses
    // binary_op for the operator code (UnaryExpression::Operator) -- never
    // coexists with Binary in the same entry, same reuse pattern name_id
    // already has across Identifier/Member/Assign. `delete` is compiled
    // through the tree case (see compile_tape_expr).
    Unary,
    // `??` -- structurally almost identical to Binary's own LOGICAL_AND/OR
    // short-circuit branch (compile left, conditional jump, maybe compile
    // right), but a separate tag rather than another Binary op: `??` is
    // NullishCoalescingExpression in the real tree, not a BinaryExpression,
    // so it has no BinaryExpression::Operator value to store in binary_op
    // in the first place.
    Nullish,
    // `test ? consequent : alternate` -- three subtrees follow in that
    // order (test, then consequent, then alternate). Only one of
    // consequent/alternate ever runs, same jump-based shape as Nullish/
    // Binary's short-circuit branch, just two jumps (past the consequent,
    // to skip the alternate; and out of the consequent, to skip it when
    // the test is false) instead of one.
    Conditional,
    // `true` / `false` / `null`, the kind in binary_op (0/1/2). `undefined`
    // is deliberately not here: it parses as a reassignable identifier.
    Constant,
    // `obj.prop = rhs` / `obj[key] = rhs` and the compound / logical forms,
    // built by rewriting the Member entry the left-hand side parsed to (same
    // name_id/call_argc meaning, span grown to cover the rhs, the operator in
    // binary_op): the object subtree, then the key subtree when computed,
    // then the rhs subtree follow. A plain `=` is emitted directly, the rest
    // go through the tree case.
    MemberAssign,
    // `new C(a, b)` / `new a.b.C` -- call_argc arguments, the constructor
    // subtree first (an Identifier root, `this` included, with plain `.name`
    // Members only) and then the arguments, exactly like Call. No spread, no
    // nested `new`, no `new.target`.
    New,
    // `++x` / `x++` / `--x` / `x--`, the operator (UnaryExpression::Operator)
    // in binary_op and the operand (an Identifier or a Member) as the one
    // subtree. Compiled through the tree case, see compile_tape_expr.
    Update,
    // A whole parsed subtree the tape cannot hold inline -- a function,
    // arrow or class expression -- owned by the TapedExpression; name_id is
    // its index there. Compiled by handing the node to compile_expression.
    Node,
    // `{ k: v, ... }` -- name_id holds the property count, then one Prop
    // entry per property. Only plain static-key value properties (and
    // shorthand) are represented: no spread, computed or numeric keys,
    // methods, accessors, or a non-shorthand `__proto__`.
    Object,
    // One Object property: the key lives in this entry (binary_op 0: name_id
    // is the key's NamePool id; 1: name_id/str_len slice a string-literal key
    // out of the tape's source), and its value is the subtree that follows.
    // Never an Identifier entry, so the key is not seen as a reference.
    Prop,
    // `[a, b, ...]` -- name_id holds the element count, then the elements'
    // subtrees. No holes, no spread.
    Array,
};

// Set on the root entry of a subtree written in parentheses. The grammar's
// `&&` / `??` / `||` mixing restriction only applies to unparenthesized
// operands, and the tape has no other trace of a paren.
constexpr uint8_t kTapeParenthesized = 1;
// Set on an Object property entry written in shorthand (`{a}`), so a tape can
// be turned back into the tree the real parser would have built for it.
constexpr uint8_t kTapeShorthand = 2;

// `span`: how many entries (including this one) this entry's whole subtree
// occupies -- e.g. a Binary entry's span is 1 + left's span + right's span.
// This is what lets a consumer jump straight to a sibling by index instead
// of needing pointer navigation, the same lookahead
// compile_expression's own peephole optimizations (e.g. BINARY_EXPRESSION
// inspecting its right operand's shape while compiling its left,
// BytecodeCompiler.cpp:10319-10330) already rely on today.
struct TapeEntry {
    TapeTag tag;
    uint8_t binary_op = 0;      // Binary: BinaryExpression::Operator; Unary: UnaryExpression::Operator; Constant: 0 true, 1 false, 2 null
    uint8_t call_argc = 0;      // Call: argument count (the callee, then argc argument subtrees, follow this entry); Member: 1 if computed (obj[expr], key subtree follows the object's), 0 if not (obj.prop, name_id holds the property)
    uint8_t flags = 0;          // kTapeParenthesized: this entry roots a subtree that was written in parentheses
    uint32_t span = 1;
    // An entry uses at most one of these payloads. The struct is 16 bytes on
    // purpose: an entry that costs as much as the AST node it replaces saves
    // nothing.
    union {
        double number_value;    // Number
        struct {
            uint32_t name_id;   // Identifier: NamePool id; Member (non-computed): property NamePool id; Assign/MemberAssign: target name / property name
            uint32_t str_len;   // String: byte length of the literal's text
        };                      // String: name_id holds the text's byte offset into the tape's source, past the opening quote
    };

    TapeEntry(TapeTag t, uint32_t s) : tag(t), span(s), number_value(0.0) {}
    static TapeEntry plain(TapeTag t, uint32_t s) { return TapeEntry(t, s); }
    static TapeEntry with_op(TapeTag t, uint32_t s, uint8_t op) { TapeEntry e(t, s); e.binary_op = op; return e; }
    static TapeEntry with_argc(TapeTag t, uint32_t s, uint8_t argc) { TapeEntry e(t, s); e.call_argc = argc; return e; }
    static TapeEntry named(TapeTag t, uint32_t s, uint32_t id) { TapeEntry e(t, s); e.name_id = id; return e; }
    static TapeEntry number(double v) { TapeEntry e(TapeTag::Number, 1); e.number_value = v; return e; }
    static TapeEntry string(uint32_t src_offset, uint32_t len) {
        TapeEntry e(TapeTag::String, 1); e.name_id = src_offset; e.str_len = len; return e;
    }
};
static_assert(sizeof(TapeEntry) == 16, "TapeEntry is meant to stay compact");
using ExprTape = std::vector<TapeEntry>;
// What a finished tape is read through: the entries a TapedExpression keeps
// inline after itself. The parser builds an ExprTape; everything that reads
// one takes this.
using TapeView = std::span<const TapeEntry>;

// Single-pass AST -> bytecode compiler. Returns nullptr for any function it
// cannot fully compile -- that function then permanently runs on the
// tree-walker (no mixed execution).
class BytecodeCompiler {
public:
    // `suspendable`: generator/async body -- forces env_mode (yield/await are
    // delegated to the tree-walker, which suspends the surrounding fiber). A
    // try/finally wrapping one gets its own generator-return landing pad
    // (Op::ReraiseGeneratorReturn) so a mid-suspend .return() still runs
    // finally instead of skipping it.
    // env_bound: names the caller has already bound in the environment this
    // chunk will run in. A suspendable body is compiled with no parameter list
    // (its parameters live in the Context, not in registers), so a `var` that
    // repeats a parameter's name would otherwise be given a register nothing
    // ever fills.
    // `ancestor_chain`: what the enclosing function's own compile exposed of
    // its outer-reachable names, for THIS body to resolve a capture through
    // (see ClosureScopeChain's own comment). Only ever non-null from
    // Function::call_default_impl's lazy compile, which is the sole call site
    // that actually has one (an executable's own outer_scope_chain, set once
    // in instantiate_closure) -- every other caller compiles something that
    // was never handed to instantiate_closure as a ClosureTemplate (a script,
    // a suspendable body, a one-off eval'd expression), so it has nothing to
    // pass and takes the default.
    static std::unique_ptr<BytecodeChunk> compile(
        const ASTNode* body, const ParamList& params,
        bool suspendable = false,
                                                 bool is_arrow = false,
                                                 bool is_strict = false,
                                                 const std::vector<std::string>* env_bound = nullptr,
                                                 bool outer_with = false,
                                                 bool allow_arguments = false,
                                                 const BodyScopeInfo* scope_info = nullptr,
                                                 std::shared_ptr<const ClosureScopeChain> ancestor_chain = nullptr,
                                                 // Mirrors FunctionExecutable::needs_self_binding: this
                                                 // body's own closure_environment_ (what ancestor_chain's
                                                 // first layer is reached through) is a NamedEvaluation
                                                 // wrapper holding only this function's own name, not the
                                                 // scope it actually closed over -- one more hop to any
                                                 // real ancestor than the chain's own hop count assumes.
                                                 // Only ever true from Function::call_default_impl, same
                                                 // as ancestor_chain itself.
                                                 bool needs_self_binding = false,
                                                 // What call_tree_walker will insert into this call's own
                                                 // Environment before params/locals seed into it -- see
                                                 // EnvSlotHazards's own doc comment. Null (the default) means
                                                 // "nothing known," same as every field left at its default.
                                                 const EnvSlotHazards* env_slot_hazards = nullptr);

    // Annex B.3.3: the function declarations nested in blocks, switch cases and if clauses of sloppy code whose name
    // also becomes a var of the enclosing function, script or eval, because declaring it as a var would not collide
    // with anything. `nodes` are those declarations; `names` the distinct names, in order of first appearance.
    // `statements` are the body's top-level statements; `parameter_names` the function's parameters, which keep the
    // extension off a name they already own.
    struct AnnexBBlockFunctions {
        std::unordered_set<const FunctionDeclaration*> nodes;
        std::vector<std::string> names;
    };
    static AnnexBBlockFunctions annexb_block_functions(const std::vector<const ASTNode*>& statements,
                                                       const std::unordered_set<std::string>& parameter_names);

    // What compile() runs, once with `arguments` reads compiled against the
    // frame's argument list when the body allows it, and again without that if
    // the attempt turned out to name the binding anywhere but a plain read.
    // `attempted_elision` says whether the first kind of attempt was made.
    static std::unique_ptr<BytecodeChunk> compile_attempt(
        const ASTNode* body, const ParamList& params,
        bool suspendable, bool is_arrow, bool is_strict,
        const std::vector<std::string>* env_bound, bool outer_with, bool allow_arguments,
        const BodyScopeInfo* scope_info, std::shared_ptr<const ClosureScopeChain> ancestor_chain,
        bool needs_self_binding, const EnvSlotHazards* env_slot_hazards,
        bool elide_arguments, bool* attempted_elision);

    // Script tier: compiles a Program's top-level statements. All hoisting
    // (vars on the global, the script lexical env with its TDZ bindings,
    // function declarations) has already run -- every top-level name is a
    // pre-existing outer binding reached via LdaLookup/StaLookup, whose
    // lookup cache works at full strength because the script env is
    // persistent. Nested lexicals get the same register treatment as in
    // function bodies. Null = tree-walk the statements instead.
    // `track_completion`: the chunk answers with the script's completion value
    // rather than undefined, which is what `eval` is specified to return.
    static std::unique_ptr<BytecodeChunk> compile_script(
        const std::vector<std::unique_ptr<ASTNode>>& statements, bool outer_with = false,
        bool track_completion = false, bool suspendable = false);
    static std::unique_ptr<BytecodeChunk> compile_script_attempt(
        const std::vector<std::unique_ptr<ASTNode>>& statements, bool outer_with,
        bool track_completion, bool suspendable);

    // A module body compiled for the suspendable convention, so a top-level
    // await suspends the fiber the module runs on instead of draining the
    // microtask queue where it stands. Null when the body has no suspension
    // point at all, or when it does not compile.
    // Whether the body has a suspension point of its own, which is what makes
    // a module async: everything waiting on it has to wait for a turn of the
    // microtask queue even if it never actually blocks.
    static bool module_body_suspends(const std::vector<std::unique_ptr<ASTNode>>& statements);

    static std::unique_ptr<BytecodeChunk> compile_module_body(
        const std::vector<std::unique_ptr<ASTNode>>& statements, bool outer_with = false);

    // A parameter's destructuring pattern, compiled on its own. A suspendable
    // function binds its parameters outside the chunk that owns its body, so
    // the pattern is a chunk of its own; it expects the value to bind in the
    // accumulator and creates the bindings in the environment it runs in.
    static std::unique_ptr<BytecodeChunk> compile_pattern_binder(const ASTNode* pattern);

    // A parameter's default expression, on its own. Same reason as the binder
    // above, and the same access to `arguments`, which exists by then.
    static std::unique_ptr<BytecodeChunk> compile_default_value(const ASTNode* expr,
                                                                bool suspendable);

    // The same `arguments` scan compile() runs over a body, exposed for
    // callers checking a parameter default/destructuring pattern directly
    // (a suspendable body always compiles with an empty param list -- see
    // VM::compile_suspendable -- so compile()'s own scan never sees those).
    static bool references_arguments(const ASTNode* node);

    // Whether an expression contains a yield/await that must suspend whatever
    // fiber it is evaluated on (a computed class key is the one place this is
    // asked from outside).
    static bool expression_suspends(const ASTNode* node);

    // Conservative "could this subtree ever read identifier `name`" check
    // (true on eval/nested-class/unknown, same opacity rules as above).
    static bool references_identifier(const ASTNode* node, const std::string& name);

private:
    // env_resident: selective env_mode -- only these names live in the
    // Environment, everything else gets a register. Null = full env_mode
    // (every local in the env) when env_mode is true.
    BytecodeCompiler(const std::vector<std::string>& param_names, bool env_mode,
                     const IdNameSet* env_resident = nullptr);

    bool full_env_ = true;  // env_mode_ && !full_env_ = selective storage
    IdNameSet env_resident_;

    bool compile_statement(const ASTNode* node);
    // `discard`: the caller will not read the accumulator afterwards. Only the
    // forms that do extra work purely to produce a value act on it (postfix
    // ++/-- keeps the old one around); everything else ignores it, and no
    // recursive call inherits it -- a subexpression's value is always needed.
    bool compile_expression(const ASTNode* node, bool discard = false);  // result in accumulator
    static bool operand_cannot_write_registers(const ASTNode* node);
    static bool tape_cannot_write_registers(TapeView tape, size_t index);
    bool emit_tape_identifier_read(const std::string& name, bool typeof_operand);
    bool tape_compilable(TapeView tape);
    // Where the tape being compiled starts: the position every temporary
    // node built for a delegated form is given.
    Position tape_pos_;
    // A tree node standing for one tape operand: the literal or identifier it
    // is for a leaf (so the tree case's own shape checks and peepholes see
    // what they would in a parsed tree), otherwise a TapeSlice.
    std::unique_ptr<ASTNode> tape_operand_node(TapeView tape, size_t index) const;
    // The same for an assignment / update / delete target: additionally a
    // Member becomes a MemberExpression over operand nodes.
    std::unique_ptr<ASTNode> tape_target_node(TapeView tape, size_t index) const;
    // The source a tape being compiled slices its string literals out of.
    const std::string* tape_source_ = nullptr;
    // The embedded nodes of the tape being compiled, for Node entries.
    const std::vector<std::unique_ptr<ASTNode>>* tape_embedded_ = nullptr;
    // Proof-of-concept tape consumer -- see ExprTape's own comment. Mirrors
    // compile_expression's own logic (same private helpers, same
    // register/env decisions) for exactly the tags ExprTape currently
    // supports; returns the index just past this entry's own span, or 0 on
    // failure (0 is never a valid "past my span" value for a non-empty
    // tape, since every entry, including the first, has span >= 1).
    size_t compile_tape_expr(TapeView tape, size_t index, bool discard = false);

    bool compile_for_each_loop(const ASTNode* left, const ASTNode* right,
                               const ASTNode* body, bool is_for_in,
                               int left_decl_kind = -1,
                               bool is_await = false);
    bool compile_logical_assignment(const class AssignmentExpression* expr);

    bool is_local(const std::string& name) const;
    bool needs_with_target_resolve(const ASTNode* target, bool is_lexical) const;
    bool compile_if_branch(const ASTNode* branch);
    bool lexical_out_of_scope(const std::string& name) const;
    void emit_completion_reset();
    void emit_completion_store();
    int lookup_local(const std::string& name) const;
    // The register a name lives in when reading it is a bare Ldar: not
    // env-resident, actually register-allocated here, and past its TDZ. -1
    // when any of those fails, because then the read is an opcode of its own
    // and its register number cannot stand in for it.
    int plain_local_register(const std::string& name) const;
    // The register an object operand can be read from in place, so that `obj.m(...)` and
    // `this.x = v` need not copy it into a temporary first: a plain register local that none of
    // `later` (what runs between reading the operand and using it) assigns, or `this` once the
    // frame's cache register holds it. -1, with nothing emitted, when the value has to be copied.
    bool tape_assigns_name(TapeView tape, size_t begin, size_t end, const std::string& name) const;
    int borrow_this_register();
    int borrow_object_register(const ASTNode* obj, const std::vector<const ASTNode*>& later);
    // The same for an operand held in a tape: entries [later_begin, later_end) are what runs
    // before the operand is used.
    int borrow_tape_object_register(TapeView tape, size_t obj_idx, size_t later_begin, size_t later_end);
    // Whether evaluating this expression is guaranteed to leave every local
    // register alone and to not throw. Deliberately a whitelist: it decides
    // whether a compound assignment may evaluate its right side first.
    bool leaves_locals_untouched(const ASTNode* expr) const;
    bool declare_local(const std::string& name);
    int alloc_temp();
    void free_temp(int reg);

    void emit_read_local(const std::string& name);
    void emit_write_local(const std::string& name, bool is_declaration);
    // Emits a class whose whole description the compiler can carry: the
    // prototype, the constructor and the methods become instructions, so the
    // node itself is not kept. Answers false for anything outside what it
    // handles, which then goes through Op::DefineClass as before.
    bool try_compile_plain_class(const ClassDeclaration* cls, bool bind_name);

    // Op::LdaEnvSlot/StaEnvSlot/StaEnvSlotInit eligibility: recorded only for
    // a name declared EXACTLY ONCE in the whole function (global_decl_count_
    // == 1 -- see compile()), at the point its owning scope's binding list
    // (env_locals/env_params, or one loop_envs[i]) is finalized. `slot` is a
    // best-effort predicted position (<4) within that scope's first-4
    // bindings -- Function::call() can insert extra bindings (self-name
    // recursion, class __closure_* self-reference, __super__, arguments)
    // into the SAME environment before env_locals/env_params seeding runs,
    // which this compiler cannot see, so the predicted position can be
    // wrong. That's why Interpreter.cpp's handlers re-validate by name
    // before trusting it (Environment::inline_slot) -- a wrong prediction
    // only costs the fast path, never correctness. `depth` is the
    // env_depth_ value that will be active while this declaration's scope
    // is the current one; emit_read_local/emit_write_local only take the
    // slot path when the access site's CURRENT env_depth_ matches, which is
    // exactly when ctx.get_lexical_environment() is guaranteed (by the
    // LIFO-balanced EnterLoopEnv/ExitLoopEnv nesting) to be that scope's
    // Environment -- no chain walk needed to find it.
    struct EnvSlotInfo { uint8_t slot; int depth; };
    std::unordered_map<std::string, int> global_decl_count_;
    std::unordered_map<std::string, EnvSlotInfo> env_slot_info_;
    // Names declared more than once (global_decl_count_ > 1) whose every
    // declaring region is still provably safe to slot-index, because all of
    // them are pairwise disjoint (siblings -- neither nested in the other),
    // e.g. two separate top-level `for (let i...)` loops reusing "i". See
    // compute_sibling_safe_names's doc comment for why disjointness alone
    // (without also re-proving escape-safety) is sufficient here.
    std::unordered_set<std::string> sibling_safe_names_;
    // Shared by every loop_envs.push_back call site (setup_loop_env, plain
    // blocks, catch clauses, switch): records slot info for each var at its
    // position in THIS scope's list, capped at the first 4, only for names
    // globally_decl_count_ == 1 (or sibling_safe_names_). Call with `depth` =
    // the env_depth_ value that will be active once this scope's
    // EnterLoopEnv has run (i.e. after the caller's env_depth_++).
    void record_env_slot_info(const std::vector<BytecodeChunk::LoopEnvVar>& vars, int depth);

    // What THIS function was given, from its own enclosing function's
    // compile, to resolve ITS OWN outer captures -- see ClosureScopeChain's
    // own comment. Null for a top-level/script/never-a-closure compile, or
    // whenever outer_with_ makes the whole chain unsound (see compile()).
    std::shared_ptr<const ClosureScopeChain> ancestor_chain_;
    // Whether THIS function's own closure_environment_ -- what
    // ancestor_chain_'s first layer is reached through -- is a
    // NamedEvaluation self-reference wrapper rather than the scope it
    // actually closed over. See compile()'s own parameter and
    // find_ancestor_slot's use of it.
    bool has_self_name_wrapper_ = false;
    // The name that wrapper holds. A read of it belongs to the wrapper, so no slot an ancestor declared under the same
    // name may answer it.
    std::string self_name_;
    // Names this function declares as classes.
    std::unordered_set<std::string> class_decl_names_;
    // (closure index in chunk_->ensure_closures(), creation_depth) pairs
    // recorded by with_ancestor_chain, resolved once by
    // finalize_ancestor_chains() after this function's whole body has
    // compiled. env_slot_info_/env_names_/locals_ only ever grow during a
    // compile (nothing erases from them -- see BytecodeCompiler.cpp), so
    // building the chain layer's (slots, ambiguous) maps from their final
    // state and sharing that ONE build across every site in this function is
    // both cheaper than a fresh O(env size) snapshot per closure literal and
    // strictly at least as complete as one taken earlier mid-compile would
    // have been. `mutable` so with_ancestor_chain, which every
    // closure_template_for call site calls inline while building a
    // ClosureTemplate to push, can stay const.
    mutable std::vector<std::pair<size_t, int>> pending_ancestor_chain_sites_;
    // Builds the (slots, ambiguous) pair once from this function's now-final
    // env_slot_info_/env_names_/locals_ (see pending_ancestor_chain_sites_'s
    // comment) and assigns each pending site's own ClosureScopeChain layer
    // (varying only by its recorded creation_depth) into
    // chunk_->ensure_closures(). A no-op when nothing is pending, the common
    // case for a function with no capturing nested closures. Called once, at
    // the tail of compile(), after body compilation has finished.
    void finalize_ancestor_chains();
    void share_lookups_if_static();
    // Records (or deliberately withholds) a pending chain site for one
    // freshly built ClosureTemplate -- the one call every
    // closure_template_for call site makes right before pushing its result
    // into chunk_->closures, so the gating (capture_free, with_depth_) lives
    // in exactly one place. creation_depth is env_depth_ taken right here, at
    // the closure's own literal position; the actual chain layer is built
    // later, by finalize_ancestor_chains.
    ClosureTemplate with_ancestor_chain(ClosureTemplate tmpl) const;
    // Walks ancestor_chain_ looking for `name`, accumulating entry_hop as it
    // goes out one function at a time. A hit sets `hops`/`slot` for an
    // Op::LdaEnvSlotAt/StaEnvSlotAt pair and returns true; used by emit_read_
    // local/emit_write_local's own outer-name fallback, in place of
    // Op::LdaLookup/StaLookup, whenever this returns true.
    bool find_ancestor_slot(const std::string& name, int& hops, uint8_t& slot) const;
    // Emits the read/write for a find_ancestor_slot hit: Op::LdaEnvSlot/
    // StaEnvSlot (no hop count, cheaper) when hops == 0 -- a register-mode
    // closure's own hop 0 already IS the ancestor's environment -- else
    // Op::LdaEnvSlotAt/StaEnvSlotAt. Every ancestor-chain call site emits
    // through these instead of hardcoding LdaEnvSlotAt, so the zero-hop case
    // is never missed.
    void emit_ancestor_read(int hops, uint8_t slot, const std::string& name);
    void emit_ancestor_write(int hops, uint8_t slot, const std::string& name);

    // Rewrites every "produce into the accumulator, then park it in a
    // register" pair into the single instruction that does both. Run once on
    // the finished body rather than at emit time, so the fifty-odd places
    // that emit a Star stay unaware of it and one place has to know that an
    // instruction somebody jumps to cannot be swallowed by the one before it.
    void fuse_store_pairs();
    void emit(Op op);
    void emit_u8(uint8_t v);
    void emit_u16(uint16_t v);
    uint32_t add_constant(const Value& v);
    static Value literal_string(const std::string& text);
    void emit_load_const(const Value& v);
    void emit_u32(uint32_t v);
    // Interns into names_/name_index_ with no ceiling of its own (besides
    // the same 4-billion-ish one add_constant uses) -- add_name below is
    // the narrow-only wrapper every other caller still gets. See
    // add_name's own doc comment for why only LdaLookup/StaLookup get the
    // wide escape hatch this enables.
    uint32_t intern_name(const std::string& name);
    uint16_t add_name(const std::string& name);
    void emit_lookup_ref(Op narrow_op, Op wide_op, const std::string& name);
    uint32_t alloc_feedback_slot();
    // CreateObject for a literal of `count` properties, or CreateObjectT when they are all plain static data
    // properties (the caller says so) and worth asking the object to be made with its final shape. Returns the
    // template's index, or -1 for the plain form; each property's DefineOwn is then told to the template.
    int emit_create_object(size_t count, bool plain_properties);
    void note_literal_site(int template_index, uint32_t feedback_slot);
    uint32_t alloc_private_feedback();
    uint32_t alloc_keyed_feedback();
    // Picks the narrow or wide opcode/operand form the same way emit_load_const
    // does for constants, so a chunk needing more than 65535 IC sites of one
    // of these shapes still compiles instead of failing outright -- see
    // alloc_feedback_slot's own doc comment.
    void emit_named_ic(Op narrow_op, Op wide_op, uint8_t obj_reg, uint16_t name_idx, uint32_t fb_idx);
    void emit_keyed_ic(Op narrow_op, Op wide_op, uint8_t obj_reg, uint32_t fb_idx);
    void emit_keyed_ic2(Op narrow_op, Op wide_op, uint8_t obj_reg, uint8_t key_reg, uint32_t fb_idx);
    // Same idea for CreateClosure/DeclareFunction: the caller has just
    // push_back'd onto chunk_->ensure_closures(), this picks narrow (k16) or
    // wide (k32) based on the resulting last index.
    void emit_closure_ref(Op narrow_op, Op wide_op);

    // Emits a destructuring pattern. Consumes the source value from the
    // accumulator. pattern_is_emittable decides first, so a shape the emitter
    // cannot express costs no half-written bytecode.
    // `is_assignment` switches the same emitter from a declaration to the
    // assignment form (`[a, b] = [b, a]`), where a target need not be a name
    // this chunk owns and the write is not an initialisation.
    bool emit_pattern_bind(const ASTNode* pattern, bool is_lexical, bool is_const,
                           bool is_assignment = false);
    bool pattern_is_emittable(const ASTNode* pattern, bool is_lexical,
                              bool is_assignment = false) const;

    // A switch whose every non-default case test is a compile-time literal
    // (number or string, not mixed, no repeated value) can dispatch by
    // ordered comparison instead of testing each one in turn -- see
    // classify_switch_literals/emit_switch_binary_search in the .cpp for the
    // full reasoning. `None` means the linear TestStrictEq chain runs as it
    // always has; nothing about that path changes.
    enum class SwitchFastKind : uint8_t { None, Number, String };
    struct SwitchLiteralCase {
        double num_value = 0.0;
        const std::string* str_value = nullptr;
        size_t original_index = 0;   // index into the switch's full cases vector
        const ASTNode* test_node = nullptr;  // reused verbatim for codegen
    };
    SwitchFastKind classify_switch_literals(
        const std::vector<std::unique_ptr<ASTNode>>& cases,
        std::vector<SwitchLiteralCase>& out_sorted) const;
    // Emits the binary-search tree over out_sorted[lo..hi] (inclusive),
    // recording each leaf's case-body jump site into test_jumps at that
    // case's ORIGINAL index -- the same array the existing linear path
    // fills, so the body-emission pass after this needs no changes at all.
    bool emit_switch_binary_search(const std::vector<SwitchLiteralCase>& sorted,
                                   size_t lo, size_t hi, int disc_reg,
                                   std::vector<size_t>& test_jumps);
    bool emit_array_pattern_bind(const ASTNode* pattern, bool is_lexical, bool is_const,
                                 bool is_assignment = false);
    int emit_with_target_resolve(const ASTNode* target, bool is_lexical);
    // A member target's reference is evaluated before the source is read
    // (spec: lRef ahead of GetV / of the iterator step), so its object and
    // computed key are parked in registers at that point and the store below
    // reuses them. Returns the object register, or -1 when the target is not
    // a member this path writes through.
    int emit_member_target_resolve(const ASTNode* target, bool is_assignment, int& key_reg);
    bool emit_pattern_target_store(const ASTNode* target, bool is_lexical, bool is_const,
                                   bool is_assignment,
                                   int with_target_reg = -1, int member_obj_reg = -1, int member_key_reg = -1);
    bool emit_pattern_assign(const ASTNode* pattern, const ASTNode* source);
    bool pattern_target_is_writable(const std::string& name) const;
    bool emit_tagged_template_args(const class CallExpression* call, int& args_start, uint8_t& argc);

    bool member_is_supported(const class MemberExpression* mem) const;
    static bool member_is_super(const class MemberExpression* mem);
    bool super_member_emittable(const class MemberExpression* mem) const;
    bool emit_super_load(const class MemberExpression* mem);
    bool deleg_at(int line, const ASTNode* node);

    // Builds a fresh Array from `elements`, expanding any SpreadElement
    // through the iterator protocol, and leaves it in the returned temp
    // register (caller frees it). Used by array literals and by the
    // spread forms of call/new, which all need the same "flatten an element
    // list whose length is only known at runtime" primitive. Returns -1 if
    // the list cannot be compiled; holes are rejected alongside spread
    // (a trailing hole's contribution to `length` cannot be expressed once
    // the index is dynamic).
    int emit_spread_array(const std::vector<std::unique_ptr<ASTNode>>& elements);

    int setup_loop_env(std::vector<BytecodeChunk::LoopEnvVar> extra_vars, const ASTNode* body,
                       bool force_own_env = false,
                       const std::vector<const ASTNode*>& extra_capture_roots = {});
    // Parallel to chunk_->loop_envs (same index): whether AdvanceLoopEnv's
    // per-iteration fresh-Environment dance is actually needed for that
    // scope, per loop_vars_may_be_captured's closure-capture proof -- see
    // its doc comment. false means every AdvanceLoopEnv emission site for
    // this scope should be skipped (mutate the one binding in place).
    std::vector<bool> loop_env_needs_fresh_;
    bool loop_env_needs_fresh(int idx) const { return loop_env_needs_fresh_[static_cast<size_t>(idx)]; }

    size_t emit_jump(Op op);
    // `array.forEach(x => ...)` and its relatives: the loop in place of the call, behind a check that it is the built-in's (see InlineArrayMethod).
    void emit_array_method_loop(InlineArrayMethod kind, int func_reg, int obj_reg, int args_start, uint8_t argc, uint16_t name_idx);
    bool patch_jump(size_t operand_pos);
    bool emit_jump_back(Op op, size_t target_pc);

    struct LoopScope {
        size_t continue_target;
        std::vector<size_t> break_patches;
        std::vector<size_t> continue_patches;
        bool continue_is_forward;
        int base_env_depth;  // env_depth_ at loop entry, see BREAK/CONTINUE_STATEMENT
        int base_try_depth;  // try_env_depth_ at loop entry
        bool is_switch = false;  // break-only: continue skips past this to the enclosing loop
        std::vector<std::string> labels;  // labels a labeled break/continue can target this by
        int iterator_reg = -1;  // for-of/for-in only: IteratorClose target for an escaping return
        bool iterator_is_async = false;  // for-await-of: closing it Awaits, so a different opcode
    };

    // A `return` inside a try/finally cannot just return: the finally has to
    // run first. The escape parks its value and jumps to a pad emitted after
    // the try statement, which is where it must live -- inside the try's own
    // handler range, a throw from the finally copy would reach that try's
    // catch instead of leaving.
    struct FinallyScope {
        const ASTNode* finally_node = nullptr;
        // What the pads run before letting the completion travel on: a
        // statement for `try/finally`, one instruction for a `using` block, and
        // nothing at all for `with`, whose whole cleanup is the RestoreEnv the
        // pads already emit.
        enum class Cleanup { Finally, Dispose, RestoreOnly };
        Cleanup cleanup = Cleanup::Finally;
        bool save_env = false;
        int value_reg = -1;
        // loop_stack_ depth when the try was entered: a break or continue whose
        // target sits at or above this never leaves the try, so it needs no pad.
        size_t loop_depth = 0;
        std::vector<size_t> return_jumps;
        // One pad per distinct target, since each performs a different jump.
        struct Escape { bool is_continue; std::string label; std::vector<size_t> sites; };
        std::vector<Escape> escapes;
    };
    std::vector<FinallyScope> finally_stack_;
    // Nonzero while emitting a block that opened a dispose scope. A `using`
    // outside one has nothing to register into, which is the function body's
    // own top level -- that scope belongs to the call, not to a block.
    int dispose_scope_depth_ = 0;
    // Nonzero inside a `with` body. An assignment there has to bind its target
    // before the right side runs, which the ordinary write-time resolution
    // cannot express.
    int with_depth_ = 0;
    bool saw_with_ = false;      // the body has a `with` statement (its lookups depend on the object's contents)
    // A `with` sits in the chain this closure captured, outside the body being
    // compiled. It cannot shadow a local, but it can hold any free name.
    bool outer_with_ = false;
    // Annex B if/label function declarations that did get a var binding.
    std::unordered_set<std::string> annexb_fn_vars_;
    // The block-nested declarations that copy out to a var (annexb_block_functions().nodes).
    std::unordered_set<const FunctionDeclaration*> annexb_nodes_;
    bool annexb_analyzed_ = false;   // annexb_nodes_ is the whole truth for this code (sloppy functions, scripts)
    ClosureTemplate::AnnexB annexb_template_mode(const ASTNode* declaration) const;
    bool emit_return_completion(bool has_argument, bool already_awaited);
    bool emit_loop_escape(bool is_continue, const std::string& label);
    void emit_iterator_closes_above(size_t from);
    bool emit_dispose_scope_body(const ASTNode* suspend_scope,
                                 const std::function<bool()>& emit_body,
                                 FinallyScope& escaped);
    bool emit_finally_body(const FinallyScope& scope);
    bool emit_finally_pads(FinallyScope& scope);

    std::vector<std::string> take_pending_labels();

    std::unique_ptr<BytecodeChunk> chunk_;
    // Builder-side storage for chunk_'s 4 always-populated fields: these grow
    // via push_back/random-access-mutate throughout compilation (jump
    // backpatching writes code_[pos] after the fact, etc.), which
    // BytecodeChunk's own FixedArray<T> fields can't support (fixed length
    // once frozen). Moved into chunk_->code/constants/names/feedback via
    // FixedArray<T>::from() exactly once, at the very end of compile()/
    // compile_script() -- see those functions' final lines.
    std::vector<uint8_t> code_;
    // Source positions as the code is emitted, in pc order: a statement or a call starts one. Their pcs
    // are renumbered with the code when instructions fuse, and the table is encoded at the end.
    struct PositionMark { uint32_t pc, line, column; };
    std::vector<PositionMark> positions_;
    void mark_position(const ASTNode* node);
    // Where a call or construction is, as other engines say it (V8: the `new` of a construction, the name of a plain callee, the last property of a member callee, the `(` of any
    // other): the stack trace of a frame in the middle of the call says that, not the start of its statement. Marked at the call's own instruction, while tracking positions.
    void mark_position_at(const Position& at);
    std::vector<Position> call_sites_;
    static Position call_site_of(const ASTNode* node);
    friend struct CallSiteScope;
    FixedArray<uint8_t> encode_positions();
    std::vector<Value> constants_;
    std::vector<std::string> names_;
    // Where each name already sits, so add_name does not compare against every
    // name already in the table. The table itself stays a vector because the
    // chunk indexes into it; this only exists while the chunk is being built.
    // uint32_t, not uint16_t: intern_name can return past 65535 (only
    // LdaLookupWide/StaLookupWide can address that far -- see add_name's
    // own doc comment). A name interned once at a wide index and looked
    // up again through plain add_name correctly reports "past add_name's
    // own range" rather than silently truncating.
    std::unordered_map<std::string, uint32_t> name_index_;
    std::vector<FeedbackSlot> feedback_;
    std::unordered_map<std::string, int> locals_;
    // Names declared `const` in this chunk. declare_local() only takes a name,
    // so constness was dropped and a keywordless for-of/for-in target compiled
    // to a bare Star that overwrote the binding without a word. Recorded here
    // so compile_for_each_loop can decline those and let the tree-walker,
    // which raises properly, take them.
    std::unordered_set<std::string> const_locals_;
    std::unordered_set<int> lexical_registers_;
    // Lexical registers whose declaration has provably run by every point that
    // reads them, so the dead-zone check is dead code. A register joins when
    // its declaration is emitted, which leaves uses compiled before that point
    // -- the ones that can still be in the dead zone -- checked. Suppressed
    // inside a switch, whose control flow enters the middle of a scope.
    std::unordered_set<int> initialized_lexicals_;
    int switch_body_depth_ = 0;
    std::unordered_set<std::string> env_names_;
    bool env_mode_ = false;
    int next_register_ = 0;
    int temp_watermark_ = 0;
    // Register-mode `this` caching: a register reserved once, outside the
    // temp allocator's LIFO stack (so no expression's alloc_temp/free_temp
    // pair can ever reclaim it), for chunks a cheap pre-scan judged likely
    // to read `this` more than once. -1 means this chunk didn't reserve one
    // (env_mode chunks never do -- `this` is a named environment binding
    // there, this caching is register-mode-only). this_cache_valid_ tracks
    // whether the register CURRENTLY holds `this` on every path reaching
    // the compiler's current position -- see ThisCacheBarrier, which is
    // what keeps that claim honest across a branch, loop or short-circuit.
    int this_cache_reg_ = -1;
    bool this_cache_valid_ = false;
    std::vector<LoopScope> loop_stack_;
    std::vector<std::string> pending_labels_;  // set by LABELED_STATEMENT, taken by the next loop/switch
    std::unordered_set<const ASTNode*> hoisted_fn_decls_;  // top-level fn decls bound by compile()'s prologue
    std::unordered_set<std::string> hoisted_fn_names_;     // their names: bound by DeclareFunction, so no slot describes them
    void mark_hoisted_fn(const ASTNode* decl);
    bool allow_arguments_ = false;
    // This body's `arguments` reads compile to LdaArgLength/LdaArgAt and no
    // arguments object exists. Any other mention of the name -- one that has to
    // resolve it as a binding, whatever it does with it -- sets the refusal
    // below, and compile() then builds the body again the ordinary way.
    bool elide_arguments_ = false;
    bool arguments_elision_refused_ = false;
    // `var a = arguments;` at the top of a body whose `arguments` is elided: `a` is never a binding, and
    // `a.length` / `a[i]` read the frame's argument list like `arguments.length` / `arguments[i]` (see
    // find_arguments_alias). Any other mention of `a` is a name lookup, which refuses the elision.
    std::string arguments_alias_;
    // A direct eval here can add a binding between an assignment's reference
    // and its store, so those resolve ahead into a parked environment.
    bool eval_in_body_ = false;
    uint8_t resolved_env_slots_ = 0;  // `arguments` reads compile to LdaLookup (chunk needs_arguments set)
    bool suspendable_ = false;  // generator/async body, see compile()'s parameter
    bool script_mode_ = false;  // top-level Program chunk, see compile_script()
    // Where the script's completion value lives while the statements run, or
    // -1 when the caller does not ask for one. A statement that completes with
    // a value writes it; the constructs the spec makes UpdateEmpty(_, undefined)
    // clear it first (see emit_completion_reset).
    int completion_reg_ = -1;
    // The block-scoped names currently open, innermost last. Locals are
    // allocated for the whole chunk, so this is the only record of where a
    // `let` stops being visible -- which is what makes `typeof x` after its
    // block answer "undefined" rather than reading a register that is out of
    // scope.
    std::vector<std::vector<std::string>> lexical_scopes_;
    // Every name that has ever been pushed onto lexical_scopes_. A name absent
    // from it was never block-scoped here, so nothing can be said about it.
    std::unordered_set<std::string> block_scoped_names_;
    int try_env_depth_ = 0;
    int env_depth_ = 0;
    std::vector<size_t>* chain_shortcircuit_jumps_ = nullptr;
    bool failed_ = false;
    bool wide_jumps_ = false;   // jumps in their long form: see emit_jump
};

// Whether a closure literal (params + body) needs its captured environment
// kept alive at all -- see BytecodeCompiler.cpp's collect_free_names doc
// comment for the full contract. Used at closure-creation sites (see
// FunctionExpression::evaluate) to decide whether pinning the enclosing
// scope's Environment (Function::capture_closure_environment's mark_escaped)
// is actually necessary, instead of doing it unconditionally for every
// closure regardless of whether anything inside it can ever observe it.
bool closure_needs_outer_environment(const ParamList& params,
                                      const ASTNode* body, bool is_arrow);

// What closure_needs_outer_environment works out, before it is reduced to a
// yes or no: the names the body reads or writes that it does not bind, and
// whether the scan met something it cannot see through. An enclosing function
// asks the same question of a nested body it can no longer walk, so the answer
// is filed with the body when it is let go.
struct FreeNameSummary {
    std::vector<uint32_t> names;   // pool ids
    bool unknown = false;
    bool saw_eval = false;
    bool saw_class = false;
    bool needs_outer() const { return saw_eval || saw_class || unknown || !names.empty(); }
};
FreeNameSummary summarize_free_names(const ParamList& params, const ASTNode* body, bool is_arrow);

// Whether a method's own body -- not any function nested inside it -- can
// ever reach `super`. Used to skip a method's [[HomeObject]] write (needed
// only for super's resolution) when it is proven no method body could ever
// ask for it. `body` may be null (a body stepped over on a reparse cannot be
// asked and the caller keeps the write), in which case this answers true.
bool method_body_references_super(const ASTNode* body);

}

#endif
