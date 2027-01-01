/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_VM_BYTECODE_H
#define QUANTA_VM_BYTECODE_H

#include "quanta/core/runtime/Value.h"
#include "quanta/core/vm/FixedArray.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Quanta {

class Visitor;
class Shape;
class ASTNode;
class Environment;
class PropertyDescriptor;
class Object;
struct ClosureTemplate;
struct JitCode;
// Frees a chunk's baseline-JIT code (Jit.inc). Out of line so this header
// does not need the JIT's definitions.
void jit_free_code(JitCode* code) noexcept;
// Empties the inline caches the generated code keeps (see BytecodeChunk::drop_feedback).
void jit_forget_cells(JitCode* code) noexcept;
// A heap is being retired: the compiled calls that hold one of its functions are dropped, and the builds handed to the compile thread that are not installed yet.
void jit_forget_heap(const class Heap* heap) noexcept;

struct BytecodeChunk;
// A chunk is going away: the builds of it handed to the compile thread that are not installed yet go too (they are found by its address, which a later chunk may have).
void jit_forget_chunk(const BytecodeChunk* chunk) noexcept;
namespace VM {
// Whether the chunk is a bare `return <constant | this | this.name>` (see try_leaf_call
// in Interpreter.h). Looks at the bytes the first time and remembers the answer.
bool leaf_candidate(const BytecodeChunk& chunk);
}
struct JitCodeDeleter {
    void operator()(JitCode* p) const noexcept { jit_free_code(p); }
};

// Register-based, accumulator-centric instruction set (V8 Ignition model).
// Encoding: u8 opcode + fixed operands -- r: u8 register, k: u16 constant-
// pool index, o: i16 jump offset relative to the pc after the instruction.
// The array methods whose call with a function written in place is compiled into the loop itself. The built-in carries kArrayMethodIntrinsic plus this.
enum class InlineArrayMethod : uint8_t { None, ForEach, Map, Filter, Reduce, Some, Every, Find, FindIndex };
constexpr uint8_t kArrayMethodIntrinsic = 10;

enum class Op : uint8_t {
    LdaConst,     // k
    LdaZero,
    LdaSmi,       // i8
    LdaUndefined,
    LdaNull,
    LdaTrue,
    LdaFalse,

    LdaThis,      // acc = this (resolved once per frame, cached)
    Ldar,         // r
    Star,         // r
    Mov,          // r r (dst, src)

    LdaTdz,       // seeds a register's TDZ; LdarChecked/StarChecked throw if hit
    LdarChecked,  // r n
    StarChecked,  // r n

    Add, Sub, Mul, Div, Mod, Exp,
    BitAnd, BitOr, BitXor, Shl, Shr, Sar,

    TestEq, TestNe, TestStrictEq, TestStrictNe,
    TestLt, TestGt, TestLe, TestGe,
    TestInstanceOf, TestIn,

    Neg, LogicalNot, BitNot, TypeOf,
    ToNumber,     // throws on BigInt
    ToNumeric,    // BigInt passes through
    Inc,
    ToTemplateString, // template interpolation's own stringify
    // r_start count -- acc = the concatenation of count consecutive
    // registers starting at r_start, each already a string (literal pieces
    // via LdaConst, interpolated ones via ToTemplateString first). One
    // allocation for the whole result instead of the count-1 intermediate
    // Strings a left-to-right chain of Add would build and immediately
    // discard.
    BuildTemplateString,
    ToPropertyKey, // acc = ToPropertyKey(acc): once, before the RHS runs
                   // (computed member writes -- toString observably one call)
    CheckObjectCoercible, // throws TypeError if acc is null/undefined; acc
                          // unchanged otherwise (RequireObjectCoercible)
    Dec,

    LdaLookup,    // n -- chain walk (globals/closures, non-env_mode)
    LdaLookupTypeof, // n -- like LdaLookup, but an unresolved name yields undefined instead of throwing
    StaLookup,    // n -- chain-walk write: TDZ/const checks, sloppy-mode global fallback
    CheckLookupResolvable, // n -- acc = bool: does `name` resolve right now (checked pre-RHS)
    StaLookupChecked,     // r_resolved n -- StaLookup honoring a pre-RHS CheckLookupResolvable verdict
    LdaEnv,       // n -- env_mode chain walk
    StaEnv,       // n
    StaEnvInit,   // n -- current environment only, no chain walk

    // Guarded direct-slot variants of LdaEnv/StaEnv/StaEnvInit: read/write
    // slot s of the current Environment's inline SlotMap directly, falling
    // back to the name-walk path on a guard miss (see BytecodeCompiler.h's
    // EnvSlotInfo and Environment::inline_slot). n is kept on all three:
    // needed for the guard compare and as the fallback's own operand.
    LdaEnvSlot,     // s n
    StaEnvSlot,     // s n
    StaEnvSlotInit, // s n

    BindEnvLocals,  // u8: 1 opens a child scope for them (parameter
                    //     expressions have their own). Creates env_locals bindings
                    //     (deferred past parameter
                    // resolution when env_params_tdz -- see BytecodeChunk)

    EnterLoopEnv,   // k -- push a per-iteration Environment
    AdvanceLoopEnv, // k -- fresh sibling; copy_forward names carried over
    ExitLoopEnv,

    SaveEnv,      // push current environment (try entry)
    RestoreEnv,   // pop + restore (catch/finally entry)
    PopEnvSave,   // pop, discard (non-exceptional exit)

    GetIterator,        // r_next_fn
    IteratorNextOrJump, // r_iter r_next_fn o
    IteratorClose,      // r_iter mode (0=validate, 1=re-raise pending)
    CreateForInKeys,
    // r_dst r_iter r_next_fn o -- a `[..., ...rest]` pattern's rest element.
    // r_next_fn holding a number (GetIterator's array fast-path marker) means
    // r_iter IS the source array; the rest of it, from the number's index
    // onward, is copied into r_dst in one call instead of one
    // IteratorNextOrJump+DefineElement pair per element, and o is taken.
    // Anything else about the source (not that fast form, or the array
    // stopped being dense mid-loop) falls through to pc+size unchanged, for
    // the ordinary per-element loop right after this to run exactly as if
    // this opcode were never there.
    TryCollectRestArray,

    JumpIfNotNullish, // o
    JumpIfNullish,    // o
    JumpIfNotUndefined, // o -- default-parameter check (spec: explicit undefined too, not just omitted)
    JumpIfNotNumber, // o -- switch binary-search dispatch: type guard before any ordering compare
    JumpIfNotString, // o -- same, for an all-string-literal switch

    CreateClosure,   // k -- instantiates a function literal (index into
                     // BytecodeChunk::closures); still runs the literal's own
                     // tree-walker evaluate() for now
    DeclareFunction, // k -- instantiates a hoisted function declaration from
                     // closures[k] AND binds its name (the binding target
                     // depends on the environment shape, not on the literal)
    // r_src r_keys -- acc = a fresh object with every own enumerable property
    // of r_src whose key is not in the r_keys array (an object pattern's
    // `...rest`).
    CopyRestProperties, // r_src r_keys
    CreateRestArray, // r -- acc = Array of args[r..argc), for a `...rest` parameter

    Call,         // r_callee r_args_start argc n
    CallResolved, // r_func r_this r_args_start argc n -- func already resolved (spec: before args)
    CallViaFunctionCall, // r_obj r_args_start argc fb -- X.call(...), skips Function.prototype.call when fb proves it's still that
    CallViaFunctionApply, // r_obj r_args_start fb -- X.apply(thisArg, argsArray), same idea for "apply" (exactly 2 args)
    Construct,    // r_callee r_args_start argc n -- new.target = callee, calls Function::construct
    // Spread forms: argument count is only known at runtime, so the operand
    // is a spread SOURCE (the original iterable when the whole list is one
    // spread, otherwise an Array built by emit_spread_array).
    CallSpread,      // r_func r_this r_args_src n
    ConstructSpread, // r_callee r_args_src n
    // Appends everything acc spreads to onto the array in r_arr from index
    // r_idx, writing the next free index back. Expands in C++ rather than as
    // a bytecode loop so a plain Array skips the per-element iterator
    // protocol entirely.
    SpreadInto,      // r_arr r_idx
    // Merges everything acc's value contributes as an object spread into the
    // object in r_obj, in place and in source order. Shares
    // object_spread_into with the tree-walker's ObjectLiteral::evaluate, so
    // the primitive/boxed-string/Proxy rules cannot drift between the two.
    ObjectSpreadInto, // r_obj
    HasPrivate,      // n -- acc = (#name in acc), the ergonomic brand check
    // k -- acc = the engine helper for EngineHelper::Kind k, read from the
    // global object's internal slots. Not a name lookup: these back the
    // class-field and import.source machinery and must not be reachable,
    // shadowable or replaceable from script.
    LdaEngineHelper,
    // n_pattern n_flags -- a fresh RegExp per evaluation, as the spec requires.
    // Only the compiled pattern is shared, cached inside RegExp itself.
    CreateRegExp,

    // A plain read can resolve its base inline. Nothing else can: 13.3.7.1 runs
    // GetSuperBase before the key expression, and PutValue runs it before the RHS,
    // so those park the base in a register first and read it back from there.
    GetSuper,        // n   -- acc = super.name
    ResolveSuperBase,// r   -- r = GetSuperBase() (undefined when there is none)
    SetSuper,        // r_base n     -- super.name = acc
    GetSuperKeyed,   // r_base       -- acc = super[acc]
    SetSuperKeyed,   // r_base r_key -- super[r_key] = acc
    SuperCall,       // r_args_start argc -- acc = the bound `this`

    GetNamed,     // r_obj n fb
    SetNamed,     // r_obj n fb
    GetPrivate,   // r_obj n fb -- literal `.#name`: brand check + qualified-slot access
    SetPrivate,   // r_obj n fb
    GetKeyed,     // r_obj
    SetKeyed,     // r_obj r_key
    DeleteNamed,  // r_obj n -- acc = delete r_obj.name
    DeleteKeyed,  // r_obj -- key in acc; acc = delete r_obj[key]
    DefineOwn,    // r_obj n fb -- literal property: CreateDataProperty, never
                  // a proto setter / inherited read-only check; fb is a
                  // shape-transition cache (see FeedbackSlot::TransitionEntry),
                  // safe here only because n is compile-time-constant
    DefineElement, // r_obj r_key -- array literal element (set_element)

    // Object-literal computed-key support (distinct from the generic
    // ToPropertyKey/SetKeyed opcodes above, which use Value::to_property_key()
    // -- a subtly different, already-established conversion used by member
    // assignment. Object literals need literal_to_property_key()'s stricter
    // GetMethod semantics for @@toPrimitive, so this gets its own opcode
    // rather than reusing ToPropertyKey).
    ToPropertyKeyStrict, // acc = Value::to_property_key_strict(acc)
    DefineOwnKeyed,      // r_obj r_key -- computed-key literal property:
                         // CreateDataProperty with a register-held key
                         // (mirrors DefineOwn, key already ToPropertyKey'd)

    // Object-literal method/getter/setter install: folds NamedEvaluation +
    // the spec 14.3.9 non-constructor finalize (Method) / prototype-strip
    // (Getter/Setter) + fetch-existing-descriptor-and-merge (Getter/Setter
    // only) + install into one opcode, so the finalize step -- easy to
    // forget, and load-bearing (a Method installed without it stays wrongly
    // constructible via `new`) -- can't be split from installation by a
    // future edit. acc holds the just-CreateClosure'd function.
    FinalizeStaticProperty,   // r_obj key_name_idx display_name_idx kind fb
                              // kind: 0=Method 1=Getter 2=Setter -- fb is a
                              // shape-transition cache, used only for kind==0
                              // (Method); key_name_idx is compile-time-constant
    FinalizeComputedProperty, // r_obj r_key r_raw_key kind
                              // kind: 0=ValueNoName 1=ValueWithName 2=Method
    SetFunctionNameIfUnnamed, // name_idx -- static-key Value property whose
                              // value is an anonymous-function-shaped AST
                              // node (NamedEvaluation step 6); acc holds the
                              // function. Only renames if currently unnamed
                              // (a `function x(){}` value keeps its own name).

    CreateObject, // n
    CreateArray,  // n

    Jump,         // o
    JumpIfTrue,   // o
    JumpIfFalse,  // o
    Return,
    Throw,
    ReraiseGeneratorReturn, // acc holds the .return() value -- a finally-only
                            // landing pad's tail: re-throw as a C++
                            // GeneratorReturnException once finally is done.

    // Produce a value and park it in a register, as one instruction instead
    // of two. The accumulator ends up holding what it would have held either
    // way, so nothing downstream can tell which form it came from. Written by
    // fuse_store_pairs after the body is compiled, never emitted directly.
    LdarStar,      // rr: src, dst
    LdaSmiStar,    // i8, dst
    LdaConstStar,  // k16, dst
    LdaZeroStar,   // dst
    LdaThisStar,   // dst
    LdaEnvStar,    // n16, dst
    LdaLookupStar, // n16, dst
    LdaEnvSlotStar,// slot, n16, dst
    GetNamedStar,  // recv, n16, fb16, dst
    LdaTdzStar,    // dst

    // Suspends the generator or async generator this body is running in, with
    // the value in the accumulator, and resumes with what next() sent -- the
    // fiber switch a plain `yield` is, and nothing else. `yield*` still goes to
    // the tree-walker: the delegation protocol is a loop over another iterator,
    // not one suspension.
    Yield,
    // The same for `await`: suspend on the operand in the accumulator and
    // resume with what it settled to. The operand byte says whether there was
    // one at all -- a bare `await` suspends once and answers undefined rather
    // than awaiting undefined.
    Await,   // u8: 1 when the expression had an operand

    LdaNewTarget,
    LdaImportMeta,

    // Runs the completion half of a `return` in a suspendable body on the
    // accumulator. Emitted before Op::Return, never instead of it.
    SettleReturn,   // u8 bits: 1 Await the operand, 2 record the value

    // `yield*` on the accumulator: the whole delegation protocol, which
    // suspends as many times as the inner iterator has values.
    YieldStar,

    // `for await...of`: the async forms of the three above. The extra register
    // says whether the iterator came from @@asyncIterator or is a sync one
    // driven through AsyncFromSyncIteratorContinuation, which decides what
    // each step Awaits.
    GetAsyncIterator,          // r_next_fn r_from_sync
    AsyncIteratorNextOrJump,   // r_iter r_next_fn r_from_sync o
    AsyncIteratorClose,        // r_iter mode (0=validate, 1=re-raise pending)

    // A getter or setter whose key is only known at run time. Separate from
    // FinalizeComputedProperty because an accessor merges with the other half
    // of its pair rather than replacing what is there.
    FinalizeComputedAccessor,  // r_obj r_key r_raw_key kind

    // `__proto__: v` written literally in an object literal: sets [[Prototype]]
    // rather than creating a property. Which spellings count is the compiler's
    // decision, so this is only emitted where it applies.
    SetLiteralProto,           // r_obj

    // `delete name`. The operand byte says the name is a register-resident
    // local of this frame: a declared binding is not configurable, so the
    // answer is false, and a chain lookup would otherwise find and delete some
    // outer binding of the same name.
    DeleteLookup,              // n16, u8: 0 chain lookup, 1 frame local, 2 frame local under a with

    // `using`/`await using`. A block that declares one opens a dispose scope on
    // entry and runs it on every exit, which is the same shape a finally has,
    // so the compiler drives these with the same pads.
    PushDisposeScope,
    RegisterDisposable,        // u8: 1 for `await using`
    DisposeScope,              // u8 mode (0=plain, 1=acc holds a pending exception)

    // Enters a `with`: the accumulator holds the object, and what goes on the
    // chain is an object Environment. Leaving is Op::RestoreEnv, since the
    // scope push is the whole of what has to be undone.
    PushWithEnv,

    // Assignment inside a `with` resolves its target before the right side
    // runs, which is observable: the right side can delete the property the
    // reference was bound to, and the write must recreate it there rather than
    // land further out. ResolveWithTarget answers with the with object the name
    // was found on, or undefined when it resolved to an ordinary binding, and
    // the store honours that verdict.
    // Reading a name inside a `with`: one walk of the chain, no name cache. The
    // cache remembers which environment answered last time, and a with object
    // that has to be asked first -- observably, through a Proxy trap -- is
    // exactly what it would skip.
    LdaWith,                   // n16, u8: 1 when a miss yields undefined (typeof)
    ResolveWithTarget,         // n16
    LdaWithResolved,           // r_target n16
    StaWithResolved,           // r_target n16

    // A constant past the 65535th: the pool index no longer fits the narrow
    // form's operand. Only a literal large enough to fill the pool reaches it.
    LdaConstWide,              // k32

    // Wide counterparts of the ten feedback-slot-bearing opcodes below, for
    // the same reason LdaConstWide exists: a single function or script body
    // with more than 65535 IC sites of one of these needs a wider index than
    // the narrow form's operand carries. Every other operand is unchanged --
    // only the trailing feedback index widens from u16 to u32 -- so each of
    // these mirrors its narrow counterpart's layout with fb32 in place of fb.
    GetNamedWide,                     // r_obj n fb32
    SetNamedWide,                     // r_obj n fb32
    GetPrivateWide,                   // r_obj n fb32
    SetPrivateWide,                   // r_obj n fb32
    DefineOwnWide,                    // r_obj n fb32
    GetKeyedWide,                     // r_obj fb32
    SetKeyedWide,                     // r_obj r_key fb32
    FinalizeStaticPropertyWide,       // r_obj key_name_idx display_name_idx kind fb32
    CallViaFunctionCallWide,          // r_obj r_args_start argc fb32
    CallViaFunctionApplyWide,         // r_obj r_args_start fb32

    // Wide counterparts of CreateClosure/DeclareFunction, same reasoning:
    // a chunk with more than 65535 closure templates (functions, methods,
    // class constructors) needs a wider index than either opcode's narrow
    // operand carries.
    CreateClosureWide,                // k32
    DeclareFunctionWide,               // k32

    // Wide counterparts of LdaLookup/StaLookup only -- add_name's own
    // names_ pool has the identical 65535-entry ceiling every pool here
    // has had, but ~20 opcodes carry a name-index operand and covering
    // all of them is a much larger change than this pair; these two are
    // the plain dynamic-lookup read/write, the simplest and most direct
    // pair to give the escape hatch to. Every other name-bearing opcode
    // (GetNamed's own name half, LdaEnv, DeclarePrivateName, ...) still
    // hard-fails at 65535 distinct names in one chunk -- see add_name's
    // own doc comment.
    LdaLookupWide,                     // k32
    StaLookupWide,                     // k32

    // Same operands as Call. A direct eval runs in the caller's scope, and the
    // eval builtin learns that from a flag on the calling context.
    CallDirectEval,            // r_callee r_args_start argc n

    // An assignment's reference is made before its right side runs. Nothing can
    // move it in between except a direct eval, which can declare a nearer
    // binding, so only a body containing one resolves ahead and parks it.
    ResolveBindingEnv,         // n16 u8slot
    LdaResolvedEnv,            // u8slot n16
    StaResolvedEnv,            // u8slot n16

    // Around the parameter section when an initializer holds a direct eval:
    // EvalDeclarationInstantiation reads the parameter names and whether
    // `arguments` collides off the calling context, not off its own arguments.
    EnterParamEval,            // u8: bit0 enter/leave, bit1 arguments conflict
    // Arms the next call as a direct eval. CallDirectEval carries its own flag;
    // a spread call takes it this way because its opcode has no room left.
    SetDirectEval,             // u8
    // k -- builds the class at BytecodeChunk::ast_nodes[k]. The node is
    // read as the class's description, not walked as a tree: it is the one
    // construct still described by its own node rather than by something
    // built at compile time.
    DefineClass,               // k
    // r_ctor r_proto u8flags -- ties a constructor to its prototype and stamps
    // the two facts that make it a class rather than a function: the prototype
    // is fixed in place (non-writable, non-enumerable, non-configurable), the
    // prototype names it back, and calling it without `new` is an error. What
    // the class holds is emitted around this rather than read off a node.
    // flags bit 0: no constructor was written, so construction supplies one.
    BuildClass,
    // r_ctor r_proto -- acc holds what the class extends. Puts the two
    // prototype links in place, marks the constructor derived (or, for
    // `extends null`, derived with no reachable super), and hands every member
    // already installed the constructor its `super` resolves against.
    LinkClassHeritage,
    // r_ctor n -- adds one instance field to the class in that register: the
    // key is the name operand, and the accumulator holds the function that
    // computes its value, or undefined for a field written without one. The
    // fields are recorded on the constructor and run against each instance as
    // it is built, rather than folded into the constructor's own body.
    AddFieldInitializer,
    // r_ctor -- runs one of the class's static elements: the accumulator holds
    // the function standing for it, which is stamped as class code and called
    // with the constructor as its receiver. What it answers is left in the
    // accumulator, which a static field then defines and a static block drops.
    RunStaticElement,
    // r_ctor r_key u8flags -- AddFieldInitializer for a field whose key was
    // computed: the key was resolved once, where the class was built, and the
    // register holds what it came to.
    AddFieldInitializerKeyed,
    // r_ctor r_proto n u8flags -- records one of the class's private names on
    // the constructor, against the object that brands it: the prototype for an
    // instance name, the constructor itself for a static one. flags bit 0:
    // static; bit 1: a method or accessor rather than a field, which is what a
    // brand check has to tell apart. The map starts from the one the enclosing
    // class left on the running frame, so a nested class still sees the names
    // written around it.
    DeclarePrivateName,
    // r_holder n u8kind -- installs a private method or accessor on the object
    // that brands it, under the key its name resolves to there. kind: 0
    // method, 1 getter, 2 setter. The accumulator holds the function.
    DefinePrivateMember,
    // r_ctor r_proto -- hands every member the class's private-name map, so a
    // name written in one member's body resolves wherever that body runs.
    LinkPrivateBrands,
    // r_ctor n -- a static private field: the accumulator's value becomes a
    // slot of the constructor's own, under the key the name resolves to
    // there, rather than a property anything could read.
    DefinePrivateStatic,
    // n -- binds the class's own name in the running scope, to the class in
    // the accumulator. A class declaration's name is created where the
    // declaration stands rather than reserved with the scope's other lexicals,
    // so a reader of the name finds it through the scope chain.
    BindClassName,
    // r -- super(...spread): the arguments are already gathered into the array
    // in that register, so the ceremony reads them from there rather than from
    // a run of registers the way SuperCall does.
    SuperCallSpread,           // r
    // `delete super.x` always throws (13.5.1.2 step 4.b), but only after the
    // reference is evaluated -- which the opcodes before this one did.
    ThrowSuperDelete,
    // k -- applies the export record at BytecodeChunk::exports[k]. The
    // accumulator holds a default export's value where one was evaluated.
    LinkExports,

    // Depth-carrying counterparts of LdaEnvSlot/StaEnvSlot, for a name whose
    // declaring scope is a fixed, known number of Environments out from the
    // one active at this instruction -- one loop or block short of the exact
    // match those two require, not an unrelated case: the compiler already
    // computes this as env_depth_ minus the declaration's own recorded depth
    // (see BytecodeCompiler::emit_read_local/emit_write_local and
    // EnvSlotInfo's doc comment), the same difference that already makes
    // break/continue's environment unwind exact. LdaEnvSlot/StaEnvSlot are
    // left untouched rather than widened to carry a hop count that is zero
    // for almost every read: this only exists for the reads that need it.
    LdaEnvSlotAt,   // hops slot n
    StaEnvSlotAt,   // hops slot n

    // for-in's "does the object still have this key" check, which the loop
    // makes once per key per pass. TestIn answers it by finding the key's
    // shape slot, which hashes the name -- the same cost the body's own o[k]
    // pays, doubled for nothing when nothing was deleted. This takes the keys
    // array too, so it can recognize that the array being walked IS the one
    // remembered for the receiver's current shape, and answer from that.
    ForInKeyPresent,  // obj keys key

    // A function whose only uses of `arguments` are `arguments.length` and
    // `arguments[i]` reads never needs the object: these two answer from the
    // frame's own argument list. LdaArgAt takes the index in the accumulator and
    // answers a name, a symbol or an index past the end from a throwaway
    // arguments object, so the result is always what the object would have said.
    LdaArgLength,
    LdaArgAt,
    // Only ever emitted as the second argument of `X.apply(thisArg, arguments)`
    // in a body whose `arguments` was elided: loads a sentinel that
    // CallViaFunctionApply reads as "pass the frame's own argument list", so
    // the object is never built on the path that can skip it. It never reaches
    // any other consumer.
    LdaFrameArgsMarker,
    // acc = the frame's `arguments` object, for a body where nothing about it can alias a parameter (strict, or no parameters) and it lives in a register.
    CreateArguments,
    // acc = whether regs[operand 0] is the built-in array method of kind operand 2 and regs[operand 1] a receiver the loop compiled in place of the call
    // serves (InlineArrayMethod).
    TestArrayMethod,

    // CreateObject for an object literal whose properties are all plain static keys with plain
    // values: its operand names a LiteralTemplate, which once the literal has run learns the
    // shape the object ends with, so the object is made with that shape and each DefineOwn is
    // one slot store (Interpreter.cpp, h_CreateObjectT).
    CreateObjectT,  // t

    // An unconditional jump with a 32-bit offset (relative to the byte after it). The compiler emits it, and a short
    // conditional jump over it, only in a function whose code is too long for 16-bit offsets to reach across.
    JumpLong,

    // An array literal whose elements are all constants (numbers, strings, booleans, null; no holes, no spread): the elements sit one after another in the
    // constant pool from `start`, and this makes the array from `count` of them at once, where the general form is a CreateArray and four instructions for each
    // element. Operands: start (u16), count (u16).
    CreateArrayConst,

    // JumpIfNotNumber for a switch whose case literals are all int32 values: jumps also for a number that is not an exact int32 (none of the cases can be strictly
    // equal to it), so what falls through is a whole number the optimizing tier can compare as an integer. Operand: the jump offset (i16).
    JumpIfNotInt32,

    kCount
};

// Inline-cache slot for one GetNamed/SetNamed site: mono -> poly (up to
// kMaxEntries distinct shapes) -> mega. count==0 is Uninit, count==1 behaves
// exactly like the old monomorphic-only cache (a length-1 scan), count>1 is
// the polymorphic case -- all three share the same scan/learn code path.
// Once `mega` is set the site is permanently uncached (same as fb==nullptr).
// What one GetNamed/SetNamed site has actually learned. Held behind a pointer
// by FeedbackSlot rather than inline, because a site that has never run, or
// that always took the slow path, learns nothing and most never do: on a real
// script fewer than one site in eight ever caches a single entry, while this
// is large enough that carrying one per site cost more memory than everything
// else the compiler emitted put together.
struct FeedbackBody {
    // is_accessor: slot_index names an accessor-kind shape slot, so the slot
    // holds the getter rather than the property's value and a hit has to call
    // it. Lives in the padding slot_index's alignment already leaves. Every
    // reader that stores through slot_index, or hands its contents back as a
    // value, has to exclude these.
    struct Entry {
        // The receiver's shape pointer with its object-type bits (Object::raw_shape_word), so
        // that one compare of the receiver's own word settles both shape and type for the
        // own-property fast path. An entry that path must not serve -- an accessor, or a
        // shape learned from a type the fast path excludes -- carries kSlow, which no
        // receiver's word has; the general handlers recover the shape with shape().
        static constexpr uint64_t kSlow = uint64_t{1} << 62;
        static constexpr uint64_t kTypeBits = 31;
        static constexpr uint64_t kApart = 32;      // (Object::TaggedShapePtr::kApart: the slots are not behind the header; part of the word an entry compares)
        uint64_t word = kSlow;     // empty: no shape, and never a match
        uint32_t slot_index = 0;
        bool is_accessor = false;
        // Objects of the shape were met both with their slots in their cell (what `word` then says) and with them apart: a compiled guard asks the shape alone.
        bool both_places = false;
        // An object of this entry's shape, met by a handler that matches the shape alone: where its slots are is noted. The first objects of a constructor have
        // theirs apart, before it is known how many to make room for, and no other does: the word goes over to the ones in the cell when they come.
        void met(uint64_t raw) const {
            if ((word & kSlow) || !((word ^ raw) & kApart)) return;
            Entry* const self = const_cast<Entry*>(this);
            if (raw & kApart) self->both_places = true; else self->word = raw;
        }
        Shape* shape() const { return reinterpret_cast<Shape*>(word & ~(kSlow | kTypeBits | kApart)); }
        void set(Shape* s, uint64_t fast_word) {
            word = fast_word ? fast_word : (reinterpret_cast<uint64_t>(s) | kSlow);
        }
        void clear() { word = kSlow; }
    };
    static constexpr uint8_t kMaxEntries = 8;
    // The entries of a site. Nearly every site that learns anything sees one shape, a few see two, and the table that held all eight was over half of the body
    // (128 of 240 bytes); the first two are inline, the other six are made when a third shape arrives. Indexed as the array was, below `count`.
    class EntryTable {
    public:
        static constexpr uint8_t kInline = 2;
        Entry& operator[](size_t i) { return i < kInline ? inline_[i] : more_[i - kInline]; }
        const Entry& operator[](size_t i) const { return i < kInline ? inline_[i] : more_[i - kInline]; }
        // Room for entry `i`: the entries past the inline pair are made two at first, and six when a fifth shape arrives.
        void ensure(size_t i) {
            if (i < kInline) return;
            const size_t needed = i - kInline + 1;
            if (needed <= more_cap_) return;
            const uint8_t grown = needed <= 2 ? 2 : static_cast<uint8_t>(kMaxEntries - kInline);
            auto bigger = std::make_unique<Entry[]>(grown);
            for (uint8_t k = 0; k < more_cap_; k++) bigger[k] = more_[k];
            more_ = std::move(bigger);
            more_cap_ = grown;
        }
    private:
        Entry inline_[kInline];
        std::unique_ptr<Entry[]> more_;
        uint8_t more_cap_ = 0;
    };
    EntryTable entries;
    uint8_t count = 0;
    bool mega = false;
    // Set the first time this site turns out to be reading an Array's length.
    // A GetNamed site's name is a compile-time constant, so once it is "length"
    // it stays "length"; what still has to hold per execution is that the
    // receiver really is a dense Array. Without this the read cannot use the
    // shape cache at all -- an Array's length is computed from the element
    // count, never mirrored in a slot -- so every one of them fell through to
    // the uncached path and paid a string compare there.
    bool array_length = false;
    // The site has read `length` of a string: the read is the string's UTF-16 length, whatever else the site sees.
    bool str_length = false;
    // Likewise for the `length` of a typed array, while the original getter is what the chain resolves it to.
    bool ta_length = false;
    // The view the interpreter met there (its shape word and element type), for the optimizing tier's inline length; ta_mixed once it met another.
    bool ta_mixed = false;
    uint8_t ta_kind = 0;
    uint64_t ta_word = 0;
    void note_ta_view(uint64_t word, uint8_t kind) {
        if (!ta_word) { ta_word = word; ta_kind = kind; }
        else if (ta_word != word || ta_kind != kind) ta_mixed = true;
    }

    // SetNamed-only: caches adding a brand-new own property (a shape
    // transition), keyed by the shape BEFORE the add. `proto_epoch` is
    // Object::proto_epoch() when last validated blocker-free -- only
    // trusted while it still matches. `prototype` must match too, for the
    // reason spelled out for ProtoEntry below: a shape does not encode a
    // prototype, so `class A {}` and `class B {}` instances both arrive
    // here as Shape::root() while only one chain may carry a setter for
    // this key. GetNamed sites carry these fields but never touch them.
    struct TransitionEntry {
        Shape* from_shape = nullptr;
        Shape* to_shape = nullptr;
        Object* prototype = nullptr;
        uint32_t slot_index = 0;
        uint64_t proto_epoch = 0;
    };
    // Allocated by the first transition a site learns and grown from there,
    // like proto_entries below: only a store that adds a property ever uses
    // it, and carrying the full table on every body was a third of its size.
    std::unique_ptr<TransitionEntry[]> transitions;
    uint8_t transition_capacity = 0;
    uint8_t transition_count = 0;
    // A slot to write the next transition into, or null once the budget is spent.
    TransitionEntry* next_transition() {
        if (transition_count == transition_capacity) {
            if (transition_capacity == kMaxEntries) return nullptr;
            const uint8_t grown = transition_capacity == 0 ? 1 : static_cast<uint8_t>(transition_capacity * 2);
            auto bigger = std::make_unique<TransitionEntry[]>(grown);
            for (uint8_t i = 0; i < transition_count; i++) bigger[i] = transitions[i];
            transitions = std::move(bigger);
            transition_capacity = grown;
        }
        return &transitions[transition_count++];
    }
    bool transition_mega = false;
    // DefineOwn only: set when this site is one property of an object literal whose objects are
    // made with their final shape (Op::CreateObjectT). An object that already has that shape
    // takes the value in `lit_slot` with no transition.

    // GetNamed-only: caches reading an INHERITED (not own) data property.
    // `prototype` is the receiver's immediate get_prototype() at learn time
    // (Shape alone doesn't encode [[Prototype]] -- two receivers can share
    // a shape while having different prototype chains, e.g. two
    // Object.create(x) results that later add the same keys). `holder` is
    // the ancestor where the property actually lives (possibly further up
    // than `prototype`); `proto_epoch` covers everything structural changing
    // anywhere between receiver and holder. Unlike Shape*, `prototype`/
    // `holder` are real GC cells -- see BytecodeChunk::trace and the
    // write_barrier call in learn_proto.
    struct ProtoEntry {
        Shape* receiver_shape = nullptr;
        // receiver_shape together with the receiver's object type, in the form
        // Object::raw_shape_word() reads it: one compare of the receiver's own
        // word settles both, exactly as Entry::word does for an own property.
        // The type matters because Shape does not encode it -- an Array and an
        // Ordinary object can share a shape and a prototype, and the names an
        // entry may serve differ between them (get_named refuses `length` and
        // the indices for an Array, `size` for a Map or a Set). Zero on an
        // entry that has none, which no receiver's word equals.
        uint64_t receiver_word = 0;
        Object* prototype = nullptr;
        uint64_t proto_epoch = 0;
        Object* holder = nullptr;
        uint32_t slot_index = 0;
        // A holder whose property lives in its descriptor map rather than in a
        // shape slot -- which is every builtin prototype method, since those
        // have to be non-enumerable and a shape slot carries no attributes.
        // Such an entry caches the value itself, and `desc_epoch` is what
        // keeps it honest: any write that could change it moves the global
        // descriptor epoch. slot_index is meaningless when this is set.
        bool from_descriptor = false;
        // The walk reached the end of the chain without finding the key, so the
        // read yields undefined. `holder`, `slot_index` and `cached_value` mean
        // nothing on such an entry; proto_epoch alone keeps it honest, because
        // a key can only APPEAR on a chain through a property add, a
        // defineProperty or a [[Prototype]] change, and each of those bumps it
        // (see Object::proto_epoch). Absence on the receiver's own side is
        // re-established per hit instead: its shape is part of the key, and the
        // descriptor map it cannot show is what the override guard covers.
        bool absent = false;
        // cached_value is the getter, not the value: an inherited accessor whose
        // getter sits in the holder's descriptor map, which is where a class's
        // `get x()` lands. A hit still has to call it -- what it skips is the
        // rebuild of two descriptors and the walk between them. Guarded by
        // desc_epoch exactly like from_descriptor, since it caches out of the
        // same map. Never set together with from_descriptor or absent.
        bool is_getter = false;
        // SetNamed-only mirror of is_getter: cached_value is the SETTER of an
        // inherited accessor, learned from Object::ordinary_set's own
        // prototype-chain walk (its optional out-params report which
        // function it invoked, see set_named). A hit still has to call it --
        // what it skips is ordinary_set's walk itself (has_own_property +
        // get_property_descriptor at every link) on every single write.
        // Same desc_epoch guard, same never-together-with-from_descriptor/
        // absent rule. Never true together with is_getter either: a single
        // entry caches one function, and a property can be looked up for
        // reading or writing at a given site, never both from the same
        // ProtoEntry slot (GetNamed and SetNamed sites never share a
        // FeedbackSlot).
        bool is_setter = false;
        uint64_t desc_epoch = 0;
        Value cached_value;
    };
    // Only a read that finds its property on a prototype learns one, which is
    // a small share of sites (a few hundred of several thousand on a real
    // script), so the table is allocated on the first and grown from there.
    // Every reader walks it up to proto_count, which is zero while it is null.
    std::unique_ptr<ProtoEntry[]> proto_entries;
    uint8_t proto_capacity = 0;
    uint8_t proto_count = 0;
    ProtoEntry* next_proto() {
        if (proto_count == proto_capacity) {
            if (proto_capacity == kMaxEntries) return nullptr;
            const uint8_t grown = proto_capacity == 0 ? 1 : static_cast<uint8_t>(proto_capacity * 2);
            auto bigger = std::make_unique<ProtoEntry[]>(grown);
            for (uint8_t i = 0; i < proto_count; i++) bigger[i] = proto_entries[i];
            proto_entries = std::move(bigger);
            proto_capacity = grown;
        }
        return &proto_entries[proto_count++];
    }
    bool proto_mega = false;

    // GetNamed on a primitive receiver. The prototype is fixed by the
    // primitive's type and the site's name is a compile-time constant, so one
    // entry per site is the entire cache -- there is no receiver shape to key a
    // table on. A builtin prototype method has to be non-enumerable and so
    // lives in the descriptor map, where the shape-slot caches cannot reach it.
    // The value is cached, not the descriptor's address: pointing into the map
    // looked cheaper but skipped whatever get_property_descriptor does on the
    // way to the same value, and the result was heap corruption that ASan's
    // allocator did not reproduce. This learns from what that call returned.
    // `prim_value` and `prim_proto` are real GC cells -- see BytecodeChunk::trace.

    // GetNamed on an OWN property that lives in the receiver's descriptor map
    // rather than in a shape slot. Every namespace builtin is one of these --
    // Math.floor, JSON.stringify -- because a builtin has to be non-enumerable
    // and a shape slot carries no attributes. Such a read reaches neither the
    // shape-slot cache nor the prototype cache, so it hashed the key and
    // searched the map for it twice over: once for the prototype gate's
    // "is there an override" question and once for the value itself.
    // A shape cannot key this entry -- descriptors_ is per-object, not
    // per-shape -- so the receiver's own identity is the key, and the global
    // descriptor epoch is what retires it, on exactly the terms a
    // from_descriptor prototype entry is retired: anything that could change
    // the value, a plain assignment included, moves that epoch.
    // `own_desc_receiver` and `own_desc_value` are real GC cells -- see
    // BytecodeChunk::trace and the barrier where this is learned.

    // What only one kind of site learns and nearly no site does: the literal's final shape of a DefineOwn site, a read of a primitive's method, a read of an own property that
    // lives in a descriptor map. The fields were in every body (72 of its 160 bytes); they are made by the first site that learns one, and read as empty until then.
    struct Rare {
        Shape* lit_shape = nullptr;
        uint32_t lit_slot = 0;
        Object* prim_proto = nullptr;
        Value prim_value;
        bool prim_is_getter = false;
        bool prim_valid = false;
        uint64_t prim_desc_epoch = 0;
        Object* own_desc_receiver = nullptr;
        Value own_desc_value;
        uint64_t own_desc_epoch = 0;
        // An own accessor that lives in the receiver's descriptor map (an ES module's exports as a bundler defines them, a class's static accessors): the receiver and its
        // getter, retired by the same epoch as the value above. Read only by get_named, so the tiers that fold own_desc_value as a constant never see it.
        Object* own_acc_receiver = nullptr;
        Object* own_acc_getter = nullptr;
        uint64_t own_acc_epoch = 0;
        // An own data property of a dictionary-mode object, read in place from the descriptor in its map (that node keeps its address while the key stays): a write moves
        // nothing, so a field that a script keeps assigning is as cheap to read as one that is not, and no copy of it is held to be retired.
        Object* dict_receiver = nullptr;
        const PropertyDescriptor* dict_desc = nullptr;
        uint64_t dict_epoch = 0;
    };
    std::unique_ptr<Rare> rare_;
    Rare& rare() { if (!rare_) rare_ = std::make_unique<Rare>(); return *rare_; }
    static inline const Value kNoValue{};
    Shape* lit_shape() const { return rare_ ? rare_->lit_shape : nullptr; }
    uint32_t lit_slot() const { return rare_ ? rare_->lit_slot : 0; }
    Object* prim_proto() const { return rare_ ? rare_->prim_proto : nullptr; }
    const Value& prim_value() const { return rare_ ? rare_->prim_value : kNoValue; }
    bool prim_is_getter() const { return rare_ && rare_->prim_is_getter; }
    bool prim_valid() const { return rare_ && rare_->prim_valid; }
    uint64_t prim_desc_epoch() const { return rare_ ? rare_->prim_desc_epoch : 0; }
    Object* own_desc_receiver() const { return rare_ ? rare_->own_desc_receiver : nullptr; }
    const Value& own_desc_value() const { return rare_ ? rare_->own_desc_value : kNoValue; }
    uint64_t own_desc_epoch() const { return rare_ ? rare_->own_desc_epoch : 0; }
    Object* own_acc_receiver() const { return rare_ ? rare_->own_acc_receiver : nullptr; }
    Object* own_acc_getter() const { return rare_ ? rare_->own_acc_getter : nullptr; }
    uint64_t own_acc_epoch() const { return rare_ ? rare_->own_acc_epoch : 0; }
    Object* dict_receiver() const { return rare_ ? rare_->dict_receiver : nullptr; }
    const PropertyDescriptor* dict_desc() const { return rare_ ? rare_->dict_desc : nullptr; }
    uint64_t dict_epoch() const { return rare_ ? rare_->dict_epoch : 0; }
};

// One cache site. Empty until the site learns something; see FeedbackBody.
struct FeedbackSlot {
    // Kept here as well so the many `FeedbackSlot::kMaxEntries` readers, and
    // the nested entry types they name, do not all have to be rewritten.
    static constexpr uint8_t kMaxEntries = FeedbackBody::kMaxEntries;
    using Entry = FeedbackBody::Entry;
    using TransitionEntry = FeedbackBody::TransitionEntry;
    using ProtoEntry = FeedbackBody::ProtoEntry;

    // Never null: a site that has learned nothing points at the shared empty
    // body, so the readers on the property-access path load it and look at it
    // without first asking whether it is there. The slot owns its body unless
    // it is that one.
    FeedbackBody* body_ = const_cast<FeedbackBody*>(&kEmpty);

    FeedbackSlot() = default;
    FeedbackSlot(const FeedbackSlot&) = delete;
    FeedbackSlot& operator=(const FeedbackSlot&) = delete;
    FeedbackSlot(FeedbackSlot&& o) noexcept : body_(o.body_) { o.body_ = const_cast<FeedbackBody*>(&kEmpty); }
    FeedbackSlot& operator=(FeedbackSlot&& o) noexcept {
        if (this != &o) { reset(); body_ = o.body_; o.body_ = const_cast<FeedbackBody*>(&kEmpty); }
        return *this;
    }
    ~FeedbackSlot() { reset(); }

    // The shared answer an untouched body gives to every question: a miss. A
    // namespace static, not a function-local one, so reading it costs no guard
    // on a path the interpreter takes for every property access.
    static const FeedbackBody kEmpty;
    // Null while the site has learned nothing, for the writers that want to know.
    FeedbackBody* peek() const { return body_ == &kEmpty ? nullptr : body_; }
    const FeedbackBody& read() const { return *body_; }
    FeedbackBody& ensure() {
        if (body_ == &kEmpty) body_ = new FeedbackBody();
        return *body_;
    }
    void reset() {
        if (body_ != &kEmpty) { delete body_; body_ = const_cast<FeedbackBody*>(&kEmpty); }
    }
};

// What a private field is stored under: the class that declares it (the address
// of the brand holder, which is what "#x@<brand>" spelled out) and the name.
// The name is an interned id, so telling two apart is two integer compares
// where the spelled-out form was a string hash and a string compare, and no
// instance has to build a string to hold one.
struct PrivateKey {
    uintptr_t holder = 0;
    uint32_t name = 0;  // NamePool id; 0 is never handed out for a real name
    bool operator==(const PrivateKey& o) const { return holder == o.holder && name == o.name; }
    bool valid() const { return name != 0; }
};

// Inline cache for one GetPrivate/SetPrivate site: the resolved key of the
// field it names. Once resolved, the per-access brand walk (CallStack scan +
// key concatenation) is gone; presence of the key on the receiver IS the brand
// check -- but that's only sound per class evaluation (the key encodes ITS
// declaring brand), and a chunk can now be shared across many Function
// instances from separate evaluations of the same class/function literal (see
// FunctionExecutable). So this struct is only chunk-owned for chunks that are
// inherently single-instance (the top-level script chunk); every other call
// routes through the calling Function's own instance_private_feedback()
// instead -- see Interpreter.cpp's private_feedback_data comment, the same
// routing as lookup_cache_data/instance_lookup_cache().
struct PrivateFeedback {
    PrivateKey key;  // not valid until the slow path resolves a data field
    // Where in a receiver's private fields the last hit sat. Instances of one
    // class lay theirs out the same way, so this is right for the next
    // receiver too, which a pointer to one receiver's slot never was.
    uint32_t hint = 0;
};

// Inline cache for one GetKeyed/SetKeyed site. FeedbackSlot (GetNamed/
// SetNamed) can cache on shape alone because the property name is a
// compile-time constant for that one bytecode site; a GetKeyed/SetKeyed
// site's key is read from a register and can differ on every execution of
// the SAME instruction, so each entry must validate the key too, not just
// the shape, before trusting a hit. No string interning exists yet in this
// codebase, so `key` is a plain owned std::string (compared by value)
// rather than a cheap pointer identity -- still avoids Shape::find_slot's
// hashtable probe on a hit, but pays up to kMaxEntries string comparisons
// instead of one pointer comparison. Own-property only -- no proto-entry
// equivalent, inherited property reads through a keyed site always take
// the slow path (deliberate: GetNamed's proto-cache wasn't judged worth
// replicating here yet).
struct KeyedFeedback {
    // `hash`: std::hash of the key (a String's own cached hash()), so a site that already holds the key's String passes over the entries of other keys without comparing text.
    // `type`: the receiver's object type (its shape word's low bits, Object::raw_shape_word), 0xFF where the learner did not say.
    struct Entry { Shape* shape = nullptr; std::string key; uint32_t slot_index = 0; size_t hash = 0; uint8_t type = 0xFF; };
    // Bigger budget than FeedbackBody's own kMaxEntries (8): a keyed site's
    // entries are keyed on (shape, key) instead of shape alone, so a single
    // site enumerating a wider object (`for (const k in o) sum += o[k]`,
    // any object with more than 8 own keys) legitimately needs one entry
    // per key, not per shape -- with 8 it went mega long before a
    // realistically-sized object's key set fit, and every access after
    // that paid a full Shape::find_slot hash lookup for keys the site
    // would otherwise have cached. 16 doubles the per-site footprint
    // (~976B -> ~1920B, KeyedFeedback is lazily allocated only for chunks
    // that actually use computed property access) in exchange for that.
    //
    // The budget is a ceiling, not a size: both tables start empty and grow
    // 4, 8, 16, 32 as a site learns more, because a fixed 32-slot pair was
    // near four kilobytes for a site that almost always sees one shape and
    // one key, and a GetKeyed site never uses the transition table at all.
    static constexpr uint8_t kMaxEntries = 32;
    std::unique_ptr<Entry[]> entries;
    uint8_t count = 0;
    uint8_t capacity = 0;
    bool mega = false;
    // Where the last hit sat, plus one: see find_keyed_entry.
    uint8_t hint = 0;
    // The entries by (key hash, shape), open addressing: an entry's number plus one, 0 for none. A site that holds the key's hash
    // (find_keyed_entry_hashed) finds its entry, or learns there is none, in a probe or two instead of a walk of up to 32 entries.
    static constexpr uint32_t kIndexSlots = 64;
    uint8_t index[kIndexSlots] = {};
    static uint32_t index_slot(size_t hash, const Shape* shape) {
        return static_cast<uint32_t>((hash ^ (reinterpret_cast<uintptr_t>(shape) >> 5)) & (kIndexSlots - 1));
    }
    // What an indexed access at this site has found at its receiver: 0 nothing yet, 1 + a TypedArrayBase::ArrayType for a plain
    // typed array of that type, 0xFF anything else or more than one kind. The optimizing tier compiles an element access for the
    // kind it names.
    uint8_t elem_kind = 0;
    // An indexed access at this site has read or written the elements of an ordinary object, or of an array that has holes (plain_element_slot / plain_element_store): the
    // optimizing tier compiles it for that.
    bool plain_elems = false;
    // An indexed access at this site met a receiver that is not a dense array. The optimizing tier assumes a dense array where neither this nor
    // plain_elems nor elem_kind says otherwise.
    bool other_receiver = false;
    // A unit's guard for the plain-element road failed here: the next build does not take it.
    bool plain_failed = false;
    // A read here has found a dense array and an index in it (the interpreter's element road, the baseline tier's stub): a cautious unit, which otherwise
    // does not trust an empty record (a site that never ran says the same), takes the site for a dense array's.
    bool saw_dense = false;

    // SetKeyed-only: mirrors FeedbackBody::TransitionEntry (caches adding a
    // brand-new own property, keyed by the shape BEFORE the add, the
    // receiver's prototype and proto_epoch -- see that struct's own comment
    // for why prototype/epoch matter), with `key` added since a keyed site's
    // key is read from a register and can differ on every execution, unlike
    // SetNamed's compile-time-constant name. Without this, `obj[k] = v` on a
    // freshly-shaped object -- the common `const o = {}; o[k] = v;` pattern
    // -- always missed `entries` above (which only matches a key the shape
    // already has) and fell all the way to Shape::transition(key)'s hash
    // lookup on every single call, never able to reuse a previous transition
    // the way a plain SetNamed site already could.
    struct TransitionEntry {
        Shape* from_shape = nullptr;
        std::string key;
        Shape* to_shape = nullptr;
        Object* prototype = nullptr;
        uint32_t slot_index = 0;
        uint64_t proto_epoch = 0;
    };
    std::unique_ptr<TransitionEntry[]> transitions;
    uint8_t transition_count = 0;
    uint8_t transition_capacity = 0;
    bool transition_mega = false;

    // GetKeyed-only: for a key read through this site that the entries above cannot answer (an inherited method, `fn[k]` where k is
    // "call"; a string's own `length`), a GetNamed cache of its own, so get_named learns and answers it as a site with that name would.
    // A few keys per site: a site that reads more names than that goes on without one.
    struct NamedRead { std::string key; FeedbackSlot slot; };
    static constexpr uint8_t kMaxNamedReads = 4;
    std::vector<std::unique_ptr<NamedRead>> named_reads;
    bool named_reads_mega = false;
    FeedbackSlot* named_read_slot(const std::string& key) {
        for (auto& r : named_reads) if (r->key == key) return &r->slot;
        if (named_reads_mega) return nullptr;
        if (named_reads.size() >= kMaxNamedReads) { named_reads_mega = true; return nullptr; }
        named_reads.push_back(std::make_unique<NamedRead>());
        named_reads.back()->key = key;
        return &named_reads.back()->slot;
    }

    // A slot to write the next entry into, or null once the budget is spent.
    Entry* next_entry() {
        if (count == capacity) {
            if (capacity == kMaxEntries) return nullptr;
            const uint8_t grown = capacity == 0 ? 4 : static_cast<uint8_t>(capacity * 2);
            auto bigger = std::make_unique<Entry[]>(grown);
            for (uint8_t i = 0; i < count; i++) bigger[i] = std::move(entries[i]);
            entries = std::move(bigger);
            capacity = grown;
        }
        return &entries[count++];
    }
    TransitionEntry* next_transition() {
        if (transition_count == transition_capacity) {
            if (transition_capacity == kMaxEntries) return nullptr;
            const uint8_t grown = transition_capacity == 0 ? 4 : static_cast<uint8_t>(transition_capacity * 2);
            auto bigger = std::make_unique<TransitionEntry[]>(grown);
            for (uint8_t i = 0; i < transition_count; i++) bigger[i] = std::move(transitions[i]);
            transitions = std::move(bigger);
            transition_capacity = grown;
        }
        return &transitions[transition_count++];
    }
};

// One try region: [start_pc, end_pc) -> handler_pc.
struct HandlerEntry {
    uint32_t start_pc;
    uint32_t end_pc;
    uint32_t handler_pc;
    // A generator .return() mid-suspend unwinds as a C++ exception, not a
    // catchable JS value, and must skip any catch clause -- so it needs its
    // own landing pad (finally-only) instead of reusing handler_pc. -1 when
    // this region has no suspend point in it (not a suspendable chunk, or no
    // finally to run).
    int32_t genreturn_pc = -1;
};

// One per compiled function body -- owned by a FunctionExecutable and shared
// by every Function instance built from that decl site (see
// FunctionExecutable), not just every call of a single instance.
struct BytecodeChunk {
    // Bytes this chunk holds (the interpreter's, the feedback's and the JIT's), for the profile; `parts` gets code, constants, feedback, caches and JIT code added to it.
    size_t approx_bytes(size_t parts[8]) const;
    // Built via a std::vector builder in BytecodeCompiler, frozen into these
    // FixedArray<T> (pointer+count, no capacity slack) exactly once at the
    // end of compile()/compile_script() -- see BytecodeCompiler.h's code_/
    // constants_/names_/feedback_ doc comment. feedback's element CONTENTS
    // still mutate at runtime (IC warming) even though its LENGTH is frozen;
    // FixedArray::operator[] hands out a non-const T& even through a const
    // BytecodeChunk&, so (unlike the old std::vector) no `mutable` is needed.
    // Where in the source each stretch of `code` came from: a statement or a call starts one. Entries
    // ascend by pc and are stored as varints (pc and column as steps, line as a signed step), so a
    // chunk pays a few bytes a statement; position_at() reads it back by walking it, which only an error's
    // stack trace does.
    FixedArray<uint8_t> positions;
    bool position_at(uint32_t pc, uint32_t& line, uint32_t& column) const;
    // Identifier names carried by name-bearing opcodes. Interned once at
    // compile end (Shape::intern, the same pool Shape's slot tables and
    // Environment::SlotMap::InlineEntry::key use), so an entry is one 8-byte
    // pointer instead of a 32-byte std::string -- and, more importantly, an
    // opcode holding one already has the interned key every binding lookup
    // wants: two interned keys are equal exactly when they are the same
    // pointer, which turns a scope-chain walk's per-entry string compare into
    // a pointer compare (see Environment::SlotMap::find_interned).
    // name_at(i) recovers the string itself for the paths that need it
    // (diagnostics, object environments, property access).
    FixedArray<const std::string*> names;
    const std::string& name_at(size_t i) const { return *names[i]; }
    FixedArray<FeedbackSlot> feedback; // written as call sites warm up

    // GetPrivate/SetPrivate and GetKeyed/SetKeyed sites are rare relative to
    // ordinary named property access -- lazily allocated together since both
    // are populated only by alloc_private_feedback()/alloc_keyed_feedback()
    // during compilation, never resized at runtime. unique_ptr::get() hands
    // out a non-const IcFeedback* even through a const BytecodeChunk&
    // (unlike std::vector, pointee constness isn't propagated), so runtime
    // readers need no `mutable` here.
    struct IcFeedback {
        // Where refill_binding_entry last found each captured name, from the frame's scope: the shadow epoch then (high 32 bits), the scopes walked out
        // (bits 16..31) and the binding's entry in that scope plus one (low 16). A closure made anew has an empty cache of its own, and its scope chain is laid
        // out as the last one's was: the binding is looked for there first, instead of asking every scope on the way.
        std::vector<uint64_t> lookup_hints;
        std::vector<PrivateFeedback> private_feedback;
        // One slot per keyed site, filled in the first time the site runs. A
        // KeyedFeedback is several kilobytes and most computed accesses in a
        // program never execute, so paying for one per site when the
        // function is compiled was most of what a large script's feedback
        // came to.
        std::vector<std::unique_ptr<KeyedFeedback>> keyed_feedback;
        // What an object literal learns about itself (see Op::CreateObjectT). Not serialized and not
        // shared between chunks; the shape is not a cell, it lives as long as the thread.
        struct LiteralTemplate {
            uint16_t count = 0;                 // properties, all of them plain static data properties
            uint8_t runs = 0;                   // evaluations seen before the shape could be learned
            bool refused = false;               // the sites did not form the chain a template needs
            Shape* shape = nullptr;             // the shape the object ends with, once learned
            std::vector<uint32_t> sites;        // each property's DefineOwn feedback slot, in order
            // The cell a literal of this template starts as, word by word (header, butterfly core, slots all undefined), copied for each new one instead of
            // constructing it: made from the first object built under `shape` with `count` properties and the prototype in `image_proto`, and used only
            // while all three are still what it was made from.
            mutable const Shape* image_shape = nullptr;
            mutable const void* image_proto = nullptr;
            mutable uint16_t image_count = 0;
            mutable std::vector<uint64_t> image;
        };
        std::vector<LiteralTemplate> literal_templates;
        // What each call site has called, recorded while the optimizing tier is on and the chunk is warming up.
        // `fn` is a strong edge (BytecodeChunk::trace visits it) so the optimizing tier can read the callee's
        // bytecode when it compiles; `id` is the identity a site is monomorphic on (the executable, or the
        // function itself for a native); `mega` once it has seen two.
        struct CallSite {
            static constexpr uint8_t kMaxTargets = 4;
            uint32_t pc = 0;
            bool mega = false;             // more targets than kMaxTargets
            uint8_t n = 0;
            class Function* fns[kMaxTargets] = {};
            const void* ids[kMaxTargets] = {};
        };
        std::vector<CallSite> call_sites;
        // Type feedback: a byte per bytecode offset, set when that instruction's slow path met an operand that is not a number (the fast paths, which take numbers
        // only, record nothing and so cost nothing). The optimizing tier does not assume numbers where one is set.
        std::unique_ptr<uint8_t[]> odd_operands;
        // What the optimizing tier's units of this chunk assumed and found not to hold (opt::Avoid); the next build reads it. Dies with the chunk.
        std::shared_ptr<void> deopt;
        // The optimizing tier's liveness of the chunk's registers before each instruction (opt::Builder::compute_liveness), kept for the next build of a unit
        // that reads the chunk: it depends on the bytecode alone. Read and written under opt's own lock (a build can run on the compile thread).
        std::shared_ptr<const std::vector<uint64_t>> live_cache;
        uint32_t live_cache_regs = 0;
        // The same for opt::exact_liveness (what the interpreter reads of each register other than through ToInt32).
        std::shared_ptr<const std::vector<uint64_t>> exact_cache;
        uint32_t exact_cache_regs = 0;
        std::shared_ptr<const std::vector<uint64_t>> sign_cache;     // (and for its weaker form, the sign of a zero)
        uint32_t sign_cache_regs = 0;
        // The optimizing tier's function-entry hook: the chunk's bytes with the entry stop at the front, for the
        // frames that start through it.
        std::unique_ptr<uint8_t[]> entry_code;
        // Calls a unit made of this chunk through the helper (the native entries of F3, Jit.inc): counted until a native unit is made for it; state 0 counting, 1 it has
        // native units (the helper looks for one), 2 no more are made.
        uint16_t native_calls = 0;
        uint8_t native_made = 0;
        uint8_t native_state = 0;
        // The same for the calls made with `new` (their own thunks, whose call is a construction).
        uint16_t native_new_calls = 0;
        uint8_t native_new_made = 0;
        uint8_t native_new_state = 0;
        KeyedFeedback* keyed(uint32_t index) {
            std::unique_ptr<KeyedFeedback>& slot = keyed_feedback[index];
            if (!slot) slot = std::make_unique<KeyedFeedback>();
            return slot.get();
        }
    };
    IcFeedback& ensure_ic_feedback() { if (!ic_feedback) ic_feedback = std::make_unique<IcFeedback>(); return *ic_feedback; }
    bool saw_odd_operand(uint32_t pc) const { return ic_feedback && ic_feedback->odd_operands && pc < code.size() && ic_feedback->odd_operands[pc]; }
    // The byte itself: bit 0 a value that is not a number, bit 1 (IteratorNextOrJump) a string walked in the index form.
    uint8_t odd_bits(uint32_t pc) const { return ic_feedback && ic_feedback->odd_operands && pc < code.size() ? ic_feedback->odd_operands[pc] : 0; }
    // Per-name outer-variable cache for LdaLookup/StaLookup: a resolved
    // stable binding pointer is only valid for the one captured-environment
    // chain it was resolved against, so this chunk-level vector is only used
    // directly for chunks that are inherently single-instance (the top-level
    // script chunk) -- every other call routes through the calling
    // Function's own instance_lookup_cache() instead (see Interpreter.cpp's
    // lookup_cache_data comment). See Environment::stable_binding_slot for
    // the guards.
    struct LookupCacheEntry {
        // Which form the entry holds; the three are exclusive, so they share one pointer (32 bytes an entry,
        // from 56: a chunk has one per name it mentions, and a page has hundreds of thousands of them).
        //   KSlot - a binding of a declarative environment: `slot` points at its value.
        //   KShape- the object-environment read form, for a global. The value lives in a shape slot of env's
        //           binding object, whose ADDRESS moves when the object grows, so the INDEX is cached and
        //           re-resolved through the object. Only LdaLookup takes it, since writing a global needs the
        //           full [[Set]] path. Valid while the object still has this shape (a property add or delete
        //           changes it) and descriptor_epoch has not moved (an accessor may have replaced the data
        //           property without changing the shape).
        //   KDict - a dictionary-mode global: an object past Shape::kMaxSlots has no shape and keeps every
        //           value in a node of its descriptor map, which stays put until that key is erased (every
        //           erase moves descriptor_epoch). Read through the descriptor so an in-place turn into an
        //           accessor is still seen.
        //   KGetter- an accessor of a dictionary-mode global (window.document, location): the descriptor, as for KDict, whose getter
        //           is called on the global object as the read through the chain would. Only the interpreter's LdaLookup reads this form;
        //           every other reader asks for one of the three above and finds none.
        enum Kind : uint8_t { KNone = 0, KSlot = 1, KShape = 2, KDict = 3, KGetter = 4 };
        Environment* env = nullptr;
        union {
            Value* slot_ = nullptr;
            class Shape* shape_;
            const PropertyDescriptor* dict_;
        };
        uint64_t descriptor_epoch = 0;
        // A resolved name can be shadowed later by a binding created in a scope closer than this one -- Annex B's
        // block function is the way that happens after code has already run. No shape or descriptor epoch shows
        // it, so the entry carries the binding-shadow epoch and is refused once it moves.
        uint32_t shadow_epoch = 0;
        uint16_t obj_slot_index = 0;     // Shape form (generated code reads this with the two bytes after it: it masks them off)
        uint8_t kind = KNone;
        // A const binding's value never changes, which makes it MORE cacheable to read, not less -- but LdaLookup
        // and StaLookup share this entry, and StaLookup's fast path stores through `slot` without asking anyone.
        // So the entry records whether writing through it is allowed; a store to a non-writable one falls back to
        // the slow path, which is where "Assignment to constant variable" is raised.
        bool writable = false;

        Value* slot() const { return kind == KSlot ? slot_ : nullptr; }
        class Shape* obj_shape() const { return kind == KShape ? shape_ : nullptr; }
        const PropertyDescriptor* dict_desc() const { return kind == KDict ? dict_ : nullptr; }
        const PropertyDescriptor* getter_desc() const { return kind == KGetter ? dict_ : nullptr; }
        static LookupCacheEntry make_getter(Environment* env, const PropertyDescriptor* dd, uint64_t epoch, uint32_t shadow) {
            LookupCacheEntry e; e.env = env; e.dict_ = dd; e.kind = dd ? KGetter : KNone;
            e.descriptor_epoch = epoch; e.writable = false; e.shadow_epoch = shadow; return e;
        }
        static LookupCacheEntry make_slot(Environment* env, Value* slot, bool writable, uint32_t shadow) {
            LookupCacheEntry e; e.env = env; e.slot_ = slot; e.kind = slot ? KSlot : KNone;
            e.writable = writable; e.shadow_epoch = shadow; return e;
        }
        static LookupCacheEntry make_shape(Environment* env, class Shape* shape, uint64_t epoch, uint32_t index,
                                           bool writable, uint32_t shadow) {
            LookupCacheEntry e; e.env = env; e.shape_ = shape; e.kind = shape ? KShape : KNone;
            e.descriptor_epoch = epoch; e.obj_slot_index = static_cast<uint16_t>(index);
            e.writable = writable; e.shadow_epoch = shadow; return e;
        }
        static LookupCacheEntry make_dict(Environment* env, const PropertyDescriptor* dd, uint64_t epoch, bool writable,
                                          uint32_t shadow) {
            LookupCacheEntry e; e.env = env; e.dict_ = dd; e.kind = dd ? KDict : KNone;
            e.descriptor_epoch = epoch; e.writable = writable; e.shadow_epoch = shadow; return e;
        }
    };
    // Same frozen-length/mutable-contents profile as feedback above -- only
    // ever `= FixedArray<...>::filled(names.size(), ...)` once at compile
    // end (BytecodeCompiler.cpp), individual entries written in place at
    // runtime via a cached .data() pointer (see Interpreter.cpp's
    // lookup_cache_data). No `mutable` needed, same reasoning as feedback.
    // What a call from a unit needs to enter this chunk's unit that starts at pc 0 without looking for it (Jit.inc: unit_call_direct), or
    // null while there is none, or when the unit was given up on. Owned by the unit (JitCode::OptUnit::direct).
    struct DirectCall {
        void* entry = nullptr;          // the unit's entry stub
        void* rt = nullptr;             // its JitRt
        const void* target = nullptr;   // the native address of pc 0
        const void* owner = nullptr;    // the thread that owns the code
        uint32_t ix = 0;                // its number in the JitCode's units
        uint32_t off = 0;               // the native offset of pc 0 in it
        bool plain = true;              // no inlined callees to rebuild frames for
        // The unit only reads: it stores nothing but to its own registers, calls nothing, allocates nothing, and cannot throw. Such a call needs no
        // frame of its own (unit_leaf_call): a guard that fails leaves it, with nothing done, to the ordinary call.
        bool leaf = false;
        uint8_t leaf_regs = 0;          // registers the leaf's frame needs
        uint8_t leaf_fails = 0;
        // The call of a unit that has been through the ordinary entry once (unit_call_direct) and met everything a closure of this declaration site has to meet:
        // what the per-call tests of inline_call_enter ask of the chunk is answered here, so a call asks only what the caller and the receiver decide.
        bool fast = false;
        bool strict = false;            // the callee runs strict
        bool sloppy_this = false;       // a sloppy callee that reads `this` (a primitive receiver is not this path's)
        bool no_closures = false;       // creates no closures: the outer environment need not be marked escaped
        bool uses_caches = false;       // reads a global/closure name or a private name (the instance caches)
        bool uses_lookup = false;       // ... a global/closure name: `names` entries
        bool uses_private = false;      // ... a private name
        bool inl_strict = false;        // the strictness the unit's inlined callees were checked against
        uint8_t verdict = 0;            // the chunk's inline_state when this was made
        uint32_t names = 0;
        uint32_t words = 0;             // words the frame holds on the side stack
        uint32_t nregs = 0;             // registers (at least the parameters)
        uint32_t inl_words = 0;         // what the frames of the inlined callees need, should the unit have to rebuild them
        uint32_t inl_depth = 0;
        const void* realm = nullptr;    // the realm the function belongs to
        // What the call stub (compiled_call_entry) reads of the chunk without walking its containers.
        const uint8_t* code = nullptr;
        const Value* constants = nullptr;
        LookupCacheEntry* lookup = nullptr;     // the chunk's own, for a callee that reads no name of its own
        uint32_t nparams = 0;
        bool osr_one = false;           // a frame starts with a budget of one back edge
        bool no_thunk = false;          // no native thunk is to be had for this callee: the stub takes its calls
        bool env = false;               // the callee runs in a call environment of its own, which the stub asks C++ to make
        bool arrow = false;             // an arrow: it runs with the `this` it was made with (compiled_arrow_this), not the receiver
    };
    static_assert(sizeof(LookupCacheEntry) == 32, "a lookup cache entry is 32 bytes (a chunk has one per name)");
    // What a call reads of a chunk, kept together so that a call touches one or two of its cache lines instead of one per field (jit_state, inline_state, register_count and
    // the like used to lie hundreds of bytes apart, and each call missed on several of them). The comments of each are where they used to be declared, above and below.
    FixedArray<uint8_t> code;
    FixedArray<Value> constants;   // GC-visible via Function::trace()
    FixedArray<LookupCacheEntry> lookup_cache; // indexed by name id
    std::unique_ptr<IcFeedback> ic_feedback;
    uint16_t register_count = 0;
    uint8_t parameter_count = 0;    // params occupy regs[0..parameter_count)
    mutable uint8_t jit_state = 0;
    mutable uint8_t inline_state = 0;
    mutable uint8_t opt_entry = 0;
    // Set by optimized code when an enclosing scope a unit read through a layout test (K::CheckEnvLayout) was laid out some other way: the chunk's reads are
    // built with their per-read tests from then on. A byte of its own: generated code stores to it.
    // Bit 2: set by optimized code when a shape guard that also stood for the slot stores after it met an object somebody inherits from (compute_proto_by_shape).
    mutable uint8_t no_env_layout = 0;
    mutable bool bl_compiled : 1 = false;
    // Whether each closure of the chunk keeps its own lookup cache (a name found in an enclosing call's scope is a different binding for each).
    // Mutable: a chunk that started with one shared cache (shared_lookups) turns to a cache per closure the first time a lookup finds such a binding.
    mutable bool uses_lookup_cache : 1 = false;
    // The chunk's lookups were expected to find only what every closure of it finds alike (the global object): its closures share the chunk's own
    // cache, which only ever holds such entries. A lookup that finds anything else is not cached there, and sets uses_lookup_cache for later closures.
    bool shared_lookups : 1 = false;
    // The scopes around the chunk can change while it runs: a direct eval (its own, or an enclosing function's) or a `with`. A name another closure of
    // the chunk found on the global object may then be bound closer in for this one, so a closure does not take another's entries.
    bool dynamic_scope : 1 = false;
    mutable const DirectCall* direct = nullptr;

    // Baseline JIT (Jit.inc). `jit` is the native translation of `code`, if
    // there is one; jit_state: 0 not decided yet, 1 compiled, 2 refused (an
    // op it cannot run, or compiling failed -- the interpreter owns the chunk
    // for good). jit_hotness counts calls until the decision is made.
    mutable std::unique_ptr<JitCode, JitCodeDeleter> jit;
    mutable uint16_t jit_hotness = 0;
    // Whether a call of this chunk may run stackless (Interpreter.cpp): 0 not decided, 1 never,
    // otherwise flag bits that say yes and what the per-call test still has to look at. Decided
    // once jit_state is, from properties of the declaration site that do not change.
    // The optimizing tier's function-entry unit (Interpreter.cpp, Jit.inc): 0 counting calls, 1 armed (frames
    // start at a stop that offers them to the tier), 2 the tier has declined for good.
    // A unit calls this chunk: a body too short to be worth entering from the interpreter is worth it from a unit, where the
    // alternative is a nested interpreter loop. entry_too_small: the tier declined for that reason alone.
    mutable bool unit_callee : 1 = false;
    mutable bool entry_too_small : 1 = false;
    // The helper that calls a function from generated code has decided this one will not get a native unit (bit 0 for a call, bit 1 for a `new`): it does not look again.
    mutable uint8_t native_off : 2 = 0;
    // A constructor whose body is only `this.name = <parameter or small constant>` stores (Interpreter.cpp, ctor_leaf_construct): 0 not looked at, 1 yes, 2 no, 3 yes but a call just failed.
    mutable uint8_t ctor_leaf : 2 = 0;
    // Whether the chunk is a `this.<name>.apply(this, arguments)` constructor (the optimizing tier's call helper, Opt.inc, apply_forwarder): 0 not looked at, 1 yes, 2 no.
    mutable uint8_t fwd_state : 2 = 0;
    // The baseline JIT has code for this chunk: a stackless frame of it is run in that code (Jit.inc, h_RunCompiledFrame).
    mutable uint8_t opt_loops = 0;     // 1: the tier has declined this chunk's loops, so a call no longer offers them at its first back edge
    mutable uint16_t opt_calls = 0;

    // A function whose whole body is `return <constant>`, `return this` or
    // `return this.name` is answered without a frame (VM::try_leaf_call). What the
    // body is, found on the first call: 0 not looked at yet, otherwise a LeafKind
    // (Interpreter.cpp). The name and feedback indices are `this.name`'s;
    // leaf_bits is the constant, as the bits of a Value.
    mutable uint8_t leaf_kind = 0;
    mutable uint16_t leaf_name = 0;
    mutable uint16_t leaf_feedback = 0;
    mutable uint64_t leaf_bits = 0;

    // env_mode: every local lives in ctx.get_lexical_environment() instead of
    // a register. env_params/env_locals seed function entry, via VM::run.
    bool env_mode : 1 = false;
    // Parameter lists with initializers get spec FunctionDeclarationInstantiation
    // ordering: params seeded uninitialized (TDZ), initialized left-to-right by
    // bytecode, and env_locals bound only afterwards (Op::BindEnvLocals), so a
    // default expression can't see a later parameter or a body-level binding.
    bool env_params_tdz : 1 = false;
    // Sloppy FDI step 29: the body's top-level lexical declarations live one
    // scope in from the variable environment, so a direct eval can tell that a
    // `var` it wants to add collides with one. Only a body with an eval in it
    // pays for the extra scope.
    bool lex_scope_split = false;
    // Top-level script chunk: the frame's lexical env is the PERSISTENT
    // script env (not per-call), so the lookup cache may point into it.
    bool script_mode : 1 = false;

    // Function::call materializes the real arguments object before VM::run
    // (skipped otherwise -- it dominated call-heavy benchmarks).
    bool needs_arguments : 1 = false;
    // Set by emit() when an Op::LdaLookup or Op::StaLookup goes into the code,
    // which are the only two readers of lookup_cache. A chunk that resolves
    // every name to a register or an env slot never touches the cache, so
    // neither the chunk-level array nor the per-instance copy is allocated --
    // and .data() is then null, so a missed emission site faults on the spot
    // instead of silently sharing one instance's resolved slots with another.
    // Set by emit() when an Op::CreateClosure goes into the code -- the only
    // opcode that instantiates a new Function (plain, arrow, async,
    // generator or class method/constructor all go through it, distinguished
    // by operand data rather than a separate opcode). A chunk without one can
    // never call capture_closure_context/capture_closure_environment during
    // its own execution, on any branch, so nothing it does can ever need its
    // own outer environment chain to survive past the call that's running it.
    bool has_nested_closures : 1 = false;
    // Set by emit() for the opcodes whose result keeps a pointer to the Context
    // that ran them: a class definition (its constructor and members are made
    // around the running Context) and a direct eval (the code it compiles is
    // instantiated against it). A call into such a chunk cannot borrow its
    // caller's Context. Closures are the other half of that answer and live
    // in shares_caller_context(), because it depends on what each template is.
    bool needs_own_context : 1 = false;
    // Set when the body can observe `this`, which is exactly when it emits
    // Op::LdaThis -- the only opcode that reads the frame's this. A call into
    // a chunk without it can skip setting one up, including the sloppy-mode
    // substitution that boxes a primitive or reaches for the global object.
    bool uses_this : 1 = false;
    // The part of uses_this that is not Op::LdaThis: super property access and
    // super calls, which read `this` from the Context rather than the frame.
    // Only these make a call write the Context's this_value.
    bool uses_super : 1 = false;
    // The part of uses_super that reads or writes through the Context rather than the frame: a super store (its receiver is the
    // Context's `this`) and a super call. A chunk without it reads super through its own function's home object and its frame's
    // `this`, which a stackless frame has as well as the general call's (see super_frame_ok).
    bool super_via_ctx : 1 = false;
    // Set by emit() when any opcode that can call await_value goes into the
    // code: Op::Await itself, Op::AsyncIteratorNextOrJump/AsyncIteratorClose
    // (for-await-of's own per-iteration await, a different opcode entirely
    // -- it never emits Op::Await), and Op::DisposeScope (an `await using`
    // resource's disposal is awaited when the scope unwinds; a plain
    // `using` in the same scope still emits this opcode, so its presence is
    // a conservative "maybe", not a precise one). These are the only
    // suspend sources a plain (non-generator) async function's body can
    // ever reach: SettleReturn's own await bit (set on every
    // `return <value>` in an async body) only suspends inside an async
    // GENERATOR (perform_return_completion gates it on
    // AsyncGenerator::get_current()), so it is not one of them.
    // AsyncFunction::call uses this to skip the fiber altogether for a body
    // that provably never awaits.
    bool has_await : 1 = false;

    // Closures/tree-walk escapes/destructuring/try-catch are each
    // independently rare (a chunk can have any one without the others), so
    // unlike IcFeedback these stay separate lazy pointers rather than one
    // bundle.

    // Function literals only (Op::CreateClosure). Separate from ast_nodes
    // because this is the permanent case: a literal always needs some
    // per-decl-site description to instantiate from. Holds prebuilt
    // ClosureTemplates rather than AST pointers, so creating a closure no
    // longer reaches back into the enclosing function's own body_ (V8's
    // CreateClosure reads a SharedFunctionInfo from the constant pool the
    // same way). Out of line: ClosureTemplate is only forward-declared here,
    // since its own header needs BytecodeChunk.
    std::unique_ptr<std::vector<ClosureTemplate>> closures;
    std::vector<ClosureTemplate>& ensure_closures();
    // Whether a call into this chunk may run on its caller's Context: nothing
    // it executes makes anything that outlives the call hold that Context.
    bool shares_caller_context() const;

    // Class definitions (Op::DefineClass). The node is read as the class's
    // description -- its members, their keys and flags -- not walked: every
    // expression a class definition owns is compiled and run.
    // The constructs still described by their own node: classes and module
    // declarations. Everything else the chunk needs was built at compile time.
    // What one `export` declaration says, settled while compiling. An export
    // is a record the grammar fixes, not code -- the only part that runs is a
    // default export's expression, which is emitted like any other.
    struct ExportRecord {
        struct Entry {
            std::string export_name;
            std::string local_name;
            // A name a declaration binds is exported only once it exists; a
            // name written in a specifier list has to exist.
            bool from_declaration = false;
        };
        std::vector<Entry> entries;
        std::string source_module;   // set only for a re-export
        std::string default_local;   // the name a default export also binds
        bool is_default = false;
        bool default_is_hoistable = false;
        bool is_re_export = false;
    };
    // Both are rare and neither is ever the only one worth a pointer of its
    // own, so one allocation carries them and the chunk stays its size.
    struct SideTables {
        std::vector<const ASTNode*> ast_nodes;
        std::vector<ExportRecord> exports;
    };
    std::unique_ptr<SideTables> side_tables;
    SideTables& ensure_side_tables() {
        if (!side_tables) side_tables = std::make_unique<SideTables>();
        return *side_tables;
    }
    std::vector<const ASTNode*>& ensure_ast_nodes() { return ensure_side_tables().ast_nodes; }
    std::vector<ExportRecord>& ensure_exports() { return ensure_side_tables().exports; }
    // Whether anything of the parse tree is still pointed at from here.
    bool keeps_ast_nodes() const { return side_tables && !side_tables->ast_nodes.empty(); }

    std::unique_ptr<std::vector<HandlerEntry>> handlers;
    std::vector<HandlerEntry>& ensure_handlers() { if (!handlers) handlers = std::make_unique<std::vector<HandlerEntry>>(); return *handlers; }

    // env_params/env_locals/loop_envs are only ever populated when env_mode
    // is true (see BytecodeCompiler), so they're bundled behind one lazy
    // pointer -- unlike closures/ast_nodes/handlers above,
    // these three share a single real trigger condition.
    struct EnvBundle {
        std::vector<std::string> env_params;
        // A function whose other names live in registers keeps its captured parameters in the environment too: the entry bytecode copies each one's argument
        // in, after the locals (BytecodeCompiler, late_bound_params). Their names and argument indices, so that the seed plan below binds them as well, in the
        // same place, and the copy finds its entry already there.
        std::vector<std::pair<std::string, uint16_t>> env_late_params;
        struct EnvLocal { std::string name; bool is_lexical; bool is_const; };
        std::vector<EnvLocal> env_locals;
        // The same names, interned once (Shape::intern). Every call through
        // this chunk binds the same list, and interning is a hash and a probe
        // per name per call -- so it is done once for the chunk instead. The
        // pointers are stable for the thread's lifetime, which is what makes
        // caching them safe. Filled on the first call; see VM::run.
        std::vector<const std::string*> env_param_keys;
        std::vector<const std::string*> env_local_keys;
        bool env_keys_ready = false;
        // Whether a call environment can be filled by writing the bindings straight into its
        // empty entries, in order, instead of creating them one by one: not a parameter scope
        // that starts uninitialised, nor a split lexical scope, which each build in a different
        // order. env_seed_plan is what creating them one by one comes to, worked out once: each
        // distinct name in first-appearance order, a repeated parameter name taking the value of
        // its last occurrence (the binding holds the last argument of that name), a local that
        // repeats an earlier name creating nothing.
        struct SeedEntry {
            const std::string* key;
            int16_t param_index;   // the argument it takes, -1 for a local
            uint8_t flags;         // locals: 1 lexical (starts uninitialised), 2 const
        };
        bool env_seed_ok = false;
        std::vector<SeedEntry> env_seed_plan;
        // The plan's Environment::register_layout id, stamped on every environment laid out by it (0: none, the plan is not used by index).
        uint32_t layout_id = 0;
        // Per-iteration Environment locals for one loop/block (Op::EnterLoopEnv).
        // copy_forward: a `for` header's own let/const carries across iterations;
        // everything else starts fresh each time.
        struct LoopEnvVar { std::string name; bool is_lexical; bool is_const; bool copy_forward; };
        std::vector<std::vector<LoopEnvVar>> loop_envs;
        // loop_envs' names interned once, same rationale and same lifetime as
        // env_param_keys above. This list is rebound on every iteration rather
        // than once per call, so paying the pool probe per name here cost the
        // most of any of them.
        std::vector<std::vector<const std::string*>> loop_env_keys;
        bool loop_env_keys_ready = false;
        // How many bindings this chunk seeds into the call's own environment,
        // in the order the slot indices above were predicted. The environment
        // is sized from it once, so a declared binding gets an index instead
        // of a hash node.
        uint16_t env_slot_total = 0;
        // The optimizing tier's image of a fresh call environment of this chunk, seeded (Environment::build_image): made once on the thread that runs
        // the chunk, the first time a unit inlines a call to it, and never changed after; 1 when there is one, 2 when it cannot be made.
        mutable uint8_t env_image_state = 0;
        mutable std::vector<uint64_t> env_image;
    };
    std::unique_ptr<EnvBundle> env;
    EnvBundle& ensure_env() { if (!env) env = std::make_unique<EnvBundle>(); return *env; }
    using LoopEnvVar = EnvBundle::LoopEnvVar; // BytecodeCompiler builds these before a chunk_ exists

    BytecodeChunk();
    // Out of line for the same reason ensure_closures is.
    ~BytecodeChunk();

    void trace(Visitor& v) const;
    // Forgets the cells the call sites' feedback has learned (see FunctionExecutable::drop_feedback_of).
    void drop_feedback() const;

    // The chunk as its compile left it, for a function of another realm compiled from the same tree: the code, its constants and names,
    // and the shape of its caches, with nothing a run has learned. `make_executables`: the closures it makes are this realm's own, each
    // template made again from what it was made from (ClosureTemplate::Remake); without it the templates have no executable, which a copy
    // kept for later (ScriptUnit::ChunkDonor) wants, as it belongs to no realm. Null where that cannot be done: a constant that is an object
    // (a tagged template's), which belongs to the realm that compiled it, or a template that cannot be made again. `lookup_cache_at_compile`:
    // what the compile set uses_lookup_cache to (a run can turn it on).
    std::unique_ptr<BytecodeChunk> copy_unrun(bool lookup_cache_at_compile, bool make_executables) const;
    // Whether copy_unrun can copy this chunk.
    bool copyable() const;
};

// Human-readable dump for QUANTA_VM_DISASM=1.
// Operand layout, for the passes that have to walk instructions without
// caring what any of them do: the peephole in BytecodeCompiler and anything
// else that needs to find instruction boundaries or an embedded jump offset.
int op_operand_bytes(Op op);
char op_operand_kind(Op op);
const char* op_name(Op op);

std::string disassemble_chunk(const BytecodeChunk& chunk, const std::string& name);

// Every register operand a chunk carries must name a register the chunk
// declared. The VM indexes its register bank with these bytes and does not
// re-check them, so a compiler that emitted one too large would write past
// the bank -- past the inline array in VM::run, into that frame's saved
// registers. Nothing at run time can tell that apart from correct code, and
// the check belongs where the bug is, in the compiler that just emitted it,
// not on a path taken millions of times a second. Compiled in only for
// -DQUANTA_VALIDATE_BYTECODE builds (debug and asan), where it runs once per
// chunk and aborts on the first bad operand.
#ifdef QUANTA_VALIDATE_BYTECODE
void validate_chunk_registers(const BytecodeChunk& chunk, const std::string& name);
#endif

}

#endif
