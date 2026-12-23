// -*- C++ -*-
/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

// Defined in Jit.inc: a call to a function that has a unit of its own, made without the interpreter's dispatch.
[[gnu::always_inline]] inline bool unit_call_direct(VM::Frame& caller, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out);
void note_unit_callee(const BytecodeChunk& chunk);
// Defined in Jit.inc: the address a unit calls a function it has no inline code for.
const void* compiled_call_entry();
const void* compiled_call_scan();
constexpr uint32_t kBoundCallMax = 32;
bool compiled_construct(VM::Frame& caller, Function* fn, const Value* argv, uint32_t argc, Value& out);

namespace opt {
// Whether the last unit built was a native thunk of a callee larger than an inline (Graph::thunk_big): such a thunk costs a lot to build, and is rebuilt only while it pays.
inline thread_local bool g_last_thunk_big = false;

constexpr int32_t kMem = -1;      // a variable whose value is the register bank's content
constexpr int32_t kUnset = -2;    // builder-internal: not looked up yet in this block
constexpr int32_t kNoRepl = -3;   // a node that has not been replaced by another

enum class Rep : uint8_t { None, Tagged, F64, I32, Bool, Ptr };

// The function a prototype's slot holds now, when it is one (a method): the unit takes it as a constant, under the prototype epoch the inherited read
// is guarded by already. A store that replaces a function in a prototype's slot moves that epoch (Object::note_slot_store), so the guard is all it needs.
// Whether the epoch checks can be compiled to no-ops that are patched when an epoch moves (Jit.inc: epoch_moved).
#if defined(__linux__) && defined(__x86_64__)
constexpr bool kPatchable = true;
#else
constexpr bool kPatchable = false;
#endif

inline const Value* held_method(const Object* holder, uint32_t slot) {
    if (!holder) return nullptr;
    const Value* p = holder->get_shape_slot_unchecked(slot);
    return p && p->is_function() ? p : nullptr;
}

enum class K : uint8_t {
    ConstTagged, ConstF64, ConstBool, ConstI32,
    LoadReg, LoadAcc,
    Phi,
    // Pseudo-ops the builder emits before representations are known; lowering replaces them.
    ToNum,        // any -> F64   (guards unless the input is already F64)
    ToTagged,     // any -> Tagged
    ToBool,       // any -> Bool
    // Lowered forms.
    CheckNum,     // Tagged -> F64, deopt unless a number
    BoxF64, BoxBool,
    ToI32,        // F64 -> I32 (ToInt32), deopt on the one case the hardware conversion cannot decide
    I32ToF64, U32ToF64,
    AddF, SubF, MulF, DivF, NegF,
    AndI, OrI, XorI, ShlI, SarI, ShrI, NotI,
    LtF, GtF, LeF, GeF, EqF, NeF,
    EqTag, NeTag,         // identity of two Tagged values (bits)
    NotBool,
    Truthy,               // Tagged -> Bool
    TruthyF,              // F64 -> Bool
    NotTdz,               // Tagged -> Tagged, deopt if it is the TDZ marker
    StoreReg, StoreAcc,   // write a Tagged value to the register bank / Frame::acc
    Step,                 // run the interpreter's handler for the instruction at aux; I32 result (next pc)
    StepExit,             // leave unless the step result equals the fall-through pc (imm)
    Poll,                 // GC safepoint poll
    // Objects. Ptr is a raw Object* (the payload of an object-tagged value); every access is guarded.
    CheckObj,             // Tagged -> Ptr, deopt unless an object
    CheckShape,           // guard: a's shape word == imm and it has no descriptor overrides
    LoadSlot,             // Ptr a -> Tagged, shape slot aux
    StoreSlot,            // Ptr a, Tagged b -> shape slot aux, with the collector's barrier when b can hold a cell
    CheckDense,           // guard: a is a verified dense Array
    ToIndex,              // F64 a -> I32, deopt unless a non-negative int32
    LoadElem,             // Ptr a, I32 b -> Tagged, deopt when b is out of range
    StoreElem,            // Ptr a, I32 b, Tagged c, deopt when b is out of range
    ArrayLen,             // Ptr a (a dense Array) -> F64
    ModF,                 // F64 a % b
    LoadThis,             // the frame's `this`, deopt unless it is resolved and needs no super lookup
    LoadEnv,              // Tagged, slot aux of the current lexical environment (key imm); deopt on a miss or a hole
    StoreEnv,             // Tagged a -> that slot, deopt on a miss, a hole or a constant; barrier
    NonNegI32,            // I32 a -> a, deopt when negative
    CheckFn,              // Tagged a: deopt unless it is a function whose executable is imm (aux 1: unless it is the function imm)
    CheckProto,           // Ptr a: deopt unless its prototype is imm
    CheckEpoch,           // deopt unless the global prototype epoch (aux 0), descriptor epoch (aux 1) or constant epoch (aux 4) is imm
    LoadHolder,           // Tagged, shape slot aux of the object at imm (a prototype that holds a method)
    LoadPoly,             // Tagged, a Ptr: the slot of the entry in polys[aux] whose shape word the object has (deopt if none)
    CheckNotNullish,      // Tagged a -> a, deopt when it is undefined or null
    IsFn,                 // Tagged a -> Bool: a function whose executable is imm (aux 1: the function imm itself)
    Trap,                 // always deoptimizes: the code after it has never run
    CheckBits,            // Tagged a: deopt unless it is exactly the word imm (an object known by identity)
    MathF,                // F64 a [, F64 b]: the Math function aux (kMathFns)
    CallNative,           // Tagged a (this), b, c (arguments): calls the native in the NativeDesc at imm, or deopts
    NewLiteral,           // Tagged: a fresh object literal of the learned template at imm (a LiteralTemplate*), or deopt
    NewObject,            // Tagged a (the constructor): a fresh object of the shape described by imm (NewDesc*), or deopt
    IsNullish,            // Tagged a -> Bool: undefined or null
    LoadLookup,           // Tagged, a name's cached binding (cache entry: imm; aux bits 0-1 the form, bit 8 set when imm is an offset from the frame's cache)
    LoadTyped,            // F64: element b (I32) of the typed array a (Ptr), whose element type is aux (TypedArrayBase::ArrayType); deopt unless it is a plain view of that type and the index is inside it
    StoreTyped,           // F64 c stored at element b (I32) of the typed array a, same conditions; also deopts when the value does not fit the integer type
    Rt,                   // Tagged: one of the interpreter's generic operations (aux: kRt*), operands a, b; runs without a step, may run script, may throw
    CallFn,               // Tagged a (the callee), b (this), c and ins (arguments, aux low byte: their count, the rest: the call's pc in the root): calls a JS function through the interpreter's call path; deopts (to the call) when a is not a function
    // Integers: a number that is an int32 for as long as the speculation holds, kept in a general register (see Builder::narrow_integers).
    AddI, SubI, MulI,     // I32 a, b -> I32; deopt when the result leaves the int32 range (MulI: or is a negative zero)
    CheckI32,             // Tagged -> I32, deopt unless a number whose value is an int32 and not a negative zero
    CmpI,                 // I32 a, I32 b -> Bool; aux: 0 <, 1 >, 2 <=, 3 >=, 4 ==, 5 !=
    NewArray,             // Tagged: a fresh array with room for aux elements (an array literal), or deopt
    LoadProtoPoly,        // Ptr a -> Tagged: a property found on the prototype chain, for the receiver shapes of g_.proto_polys[aux] (each with its prototype and where the value is), or deopt
    CheckDenseSt,         // CheckDense for a store: an array dense but for a tail of holes will do
    NewArrayConst,        // Tagged: a fresh array of the aux constants (imm: their address in the pool), or deopt
    DefineElem,           // Tagged a, Tagged b: the element of index aux of the array literal a, appended; deopt (before doing anything) when it is not the next one
    CheckLookupRes,       // deopt unless the name's cache entry (imm: as LoadLookup's; aux bit 8 set when imm is an offset from the frame's cache) is good for a store: the name resolves
    StoreLookup,          // Tagged a: store it through the name's cache entry (as CheckLookupRes), deopt (before doing anything) when the entry is not good
    CheckPlainElems,      // Ptr a: deopt unless it is an ordinary object or an array whose indexed properties are plain elements (no index descriptor, an element storage)
    LoadElemPlain,        // Ptr a, I32 b -> Tagged: the element, deopt when it is out of the storage or a hole (the interpreter asks the prototype chain)
    StoreElemPlain,       // Ptr a, I32 b, Tagged c: plain_element_store, deopt (before doing anything) when it declines
    StoreTrans,           // Ptr a (an object of the shape the guard before checked), Tagged b: adds the property: b into slot aux-1, the shape word becomes imm (a Shape*); deopt when the room is short
    NewEnv,               // Tagged a (the callee): the bits of the call environment of an inlined environment-mode callee, made the way a call makes it (the arguments are stored after); deopt when it cannot be made
    NewClosure,           // Tagged a (that environment's bits), Tagged b (the callee's `this`), imm: the ClosureTemplate: the closure the callee's CreateClosure makes; deopt when it cannot be made
    NewBlockEnv,          // Tagged a (the current environment's bits) -> Tagged: a block environment inside it for the bindings of loop_envs[aux] of the chunk imm (EnterLoopEnv); deopt when it cannot be made
    AdvanceEnv,           // Tagged a (the current block environment's bits) -> Tagged: the per-iteration copy of it (AdvanceLoopEnv), or the same one when nothing can tell them apart; deopt when it cannot be made
    EnvOuter,             // Tagged a (a block environment's bits) -> Tagged: the environment it was opened in (ExitLoopEnv)
    IterElem,             // Ptr a (the array a for-of runs over), F64 b (the index): the element, or the done mark when the index is at the end; deopt when the array is not dense or the index is no index
    IsIterDone,           // Tagged a (IterElem's result) -> Bool: the loop has run out
    LoadEnvName,          // [Tagged a: an environment's bits, else the frame's current one] -> Tagged: the binding named imm (an interned key) found by walking out through declarative environments; deopt when it is not plainly there
    InitEnvName,          // Tagged a (the value) [, Tagged b: an environment's bits, else the frame's]: initializes the binding named imm in that environment
    StoreEnvName,         // Tagged a (the value) [, Tagged b: an environment's bits, else the frame's]: assigns the binding named imm found by walking out; deopt (before doing anything) unless it is plainly assignable
    IsNum,                // Tagged a -> Bool: a number (a double, or the boxed NaN and infinities)
    CheckIterArray,       // Ptr a: deopt unless it is a dense array that for-of walks by index (the array iteration protector is intact)
    FnEnv,                // Tagged a (a function) -> Tagged: the bits of the environment it captured; deopt when it captured none
    FrameOp,              // aux: the opcode, imm: its operand; a scope or closure instruction of the root, done on the frame itself (nothing in registers is touched)
    CheckKey,             // Tagged a: deopt unless it is a flat string whose bytes are those of g_.keys[aux] (1 to 16 of them)
    CheckTyped,           // Ptr a: deopt unless it is a plain typed array view of element type aux (TypedArrayBase::ArrayType) on a buffer that is neither resizable nor detached
    TypedData,            // Ptr a (a view CheckTyped vouched for) -> Ptr: where its elements start; the same for as long as nothing runs script
    RawF64,               // Tagged a -> F64: its 64 bits as a double, unchecked. A number's own double, except that a boxed NaN or infinity and every value that is
                          // not a number read as a NaN or +Infinity (all ones in the exponent): equal to no whole number
    TruncKey,             // F64 a -> I32: truncated, unchecked (whatever the machine answers for a fraction, a NaN or out of range: only a compare against a
                          // whole number may use it, through I32ToF64)
    StorePoly,            // Ptr a, Tagged b: the store of b to the property store_polys[aux] names, by a's shape: into an own slot, or adding it along a transition
                          // (deopt for any other shape, an object with descriptors, a prototype, one not extensible, or one whose cell has no room)
    LoadBfly,             // Ptr a -> Ptr: the object's butterfly pointer (where its slots are), shared by the slot reads and writes value numbering finds it for; a memory
                          // load, so a store or a call takes it again (an append can move an array's storage)
    EnvHop,               // Tagged a (an environment's bits) -> the environment it hangs from (never reassigned once made), deopt when there is none
    CheckEnvLayout,       // Tagged a (an environment's bits) -> a, after the test that a seed plan laid it out (imm: the layout id; imm2: the chunk's no_env_layout byte, set on a failure)
    RootEnv,              // -> the environment the root's frame runs in (only where nothing in the root's chunk changes it), deopt when there is none
    StrLen,               // Ptr a (a string): its length in bytes, F64; deopt unless it is flat and single-byte (a for-of over it in the index form)
    StrElem,              // Ptr a (a string), I32 b: the one-character string of byte b, Tagged; deopt unless it is flat, single-byte and b is in it, or the thread's cell is not there
};

struct Node {
    K op;
    Rep rep = Rep::None;
    int32_t a = -1, b = -1, c = -1;
    uint32_t aux = 0;        // register index / pc
    uint64_t imm = 0;
    uint64_t imm2 = 0;       // CheckFn by executable: the function the site was built with (tested first, as a whole word)
    int32_t state = -1;      // deopt snapshot, for nodes that can deoptimize
    int32_t ofn = -1;        // a guard: the function and pc of the instruction it was emitted for (its state can be an earlier one's)
    uint32_t opc = 0;
    int32_t blk = -1;
    std::vector<int32_t> ins; // Phi operands (one per predecessor of the block, in order)
    int32_t rlo = INT32_MIN, rhi = INT32_MAX;     // an I32 node's value lies in [rlo, rhi] (compute_ranges); what a check of it need not ask
    bool dead = false;
    bool light = false;       // Step: only the registers the instruction reads were written back, and values stay live across it
};

// K::AddI / K::SubI with this imm: the 32-bit result that wraps, with no overflow check (its only reader wanted ToInt32 of the exact sum). (imm is in the value
// numbering's key: it is never merged with a checked one.)
constexpr uint64_t kWrapI32 = 0x57524150u;

enum class T : uint8_t { None, Jump, Branch, Return, StepBranch, Exit, Bail };

struct Term {
    T kind = T::None;
    int32_t cond = -1;       // Branch: Bool node; StepBranch: the Step node; Return: Tagged node
    int32_t t = -1, f = -1;  // successor blocks (Jump uses t)
    uint32_t tpc = 0, fpc = 0;   // StepBranch: pcs the step may continue at; Bail: the pc to resume at
};

struct State {
    int32_t func = 0;           // the function the pc belongs to (the innermost one, when inlined)
    uint32_t pc = 0;
    int32_t edge_var = -1;      // set when the guard is a phi's check on an incoming edge: the variable
    std::vector<std::pair<uint32_t, int32_t>> defs;   // (variable, node) for every dirty variable
};

struct Block {
    uint32_t start_pc = 0, end_pc = 0;   // [start, end) in bytecode; both 0 for synthetic blocks
    std::vector<int32_t> preds, succs;
    std::vector<int32_t> nodes;          // phis first
    Term term;
    std::vector<int32_t> def;            // per variable at the end of the block (kUnset until looked up)
    std::vector<std::pair<uint32_t, int32_t>> incomplete;   // (variable, phi) waiting for the block to seal
    bool sealed = false, built = false, reachable = false, loop_header = false, synthetic = false;
    int32_t filled_preds = 0;
    int32_t osr_pc = -1;                 // synthetic entry block: the bytecode pc it enters at
    int32_t exit_pc = -1;                // synthetic exit block: leaves the region, resuming at this pc
    int32_t first_insn = -1, last_insn = -1;   // [first, last] indices into the function's instructions
    int32_t func = 0;                    // which function's bytecode the block is made of
    bool cold = false;                   // a block of an inlined function that has never run: it only deoptimizes
    int32_t poly_kind = 0, poly_site = -1, poly_t = -1;   // 1: tests callee poly_t of a polymorphic call, 2: sets that callee up, 3: the call made through the runtime (no callee matched)
    int32_t ret_to = -1;                 // a block of an inlined function that returns: where it goes
};

struct Insn { uint32_t pc; uint8_t op; uint8_t len; };

// One function whose bytecode is part of the graph: the root, or a callee inlined into it. Variables are
// numbered across all of them, each function's registers followed by its accumulator.
struct Func {
    bool handlers = false;               // the (root) chunk has try regions: an exception leaves the unit with the registers written back, for the interpreter's handler
    const BytecodeChunk* chunk = nullptr;
    int32_t parent = -1;                 // the function it was inlined into
    uint32_t var_base = 0, nregs = 0, acc_var = 0;
    std::vector<Insn> insns;
    std::vector<int32_t> insn_at;
    std::vector<int32_t> block_at;       // pc -> block id (leaders only)
    std::vector<uint64_t> live_before;   // per instruction: the variables the interpreter may still read (local numbering)
    uint32_t live_words = 0;
    // Inlined instance only.
    uint32_t call_pc = 0, call_len = 0;  // the call instruction in the parent
    int32_t cont_block = -1;             // the parent's block that starts at the return pc
    int32_t entry_block = -1;
    const void* exe = nullptr;           // the executable the call site was seen to reach (guarded on entry)
    bool no_light = false;               // the function makes an arguments object, which can alias its registers: its steps write everything back
    Function* gbody = nullptr;           // (a forwarding constructor) the method whose body is inlined
    bool gctor = false;                  // a constructor of no plan: the object is made plain and the body is inlined as a function's
    bool ctor = false;                   // a constructor run for `new`: private to the new object, so a deoptimization leaves through the `new` itself
    bool derived = false;                // ... of a derived class: its super() is a call site too
    Function* ctor_body = nullptr;       // the constructor whose body this is (not fnp when fnp has none of its own)
    int32_t plan = -1;                   // its entry in Graph::ctors
    bool sloppy_this = false;            // reads a sloppy `this`: only an object may reach it as it is
    bool mixed_strict = false;           // runs in the other strictness than the unit's context: what would ask the context which (a store the runtime makes) is not compiled
    Function* fnp = nullptr;             // the function itself
    bool by_identity = false;            // the callee is recognized by the function, not its executable (its caches belong to it)
    BytecodeChunk::LookupCacheEntry* lookup = nullptr;   // the name cache its instructions use (the root's is the frame's)
    int32_t this_var = -1, fn_var = -1;  // variables holding the callee and its `this` (deoptimization rebuilds the frame from them)
    int32_t cur_env_var = -1;            // (and the variable after that: the environment open now, the call environment or a block one inside it)
    std::vector<int16_t> scope_of;       // per instruction: the loop_envs index of the block scope it runs in, -1 for the call environment itself
    int32_t env_var = -1;                // an environment-mode callee: the variable holding the bits of the environment the unit made for it (the one after the function's)
    bool leaf = false;                   // a body whose guards can deoptimize to the call itself: it has done nothing yet
    int32_t entry_state = -1;            // that state
    uint32_t params = 0;
    uint32_t argc = 0;                   // how many arguments the call passes (what `arguments.length` is here)
    int32_t args_var = -1;               // a body that passes its own arguments on (`f.apply(this, arguments)`): the first of argc variables holding them
    bool needs_argarr = false;           // a body that reads `arguments[i]` (Op::LdaArgAt): its arguments are also put in an array at the call (argarr)
    int32_t argarr = -1;                 // ... that array's node
    std::vector<std::pair<uint32_t, Function*>> cand;   // call pc -> what the feedback says it calls (and the tier may inline)
    std::vector<std::pair<uint32_t, int32_t>> sites;          // call pc -> the inlined instance
    struct PolySite {                                         // a call with several callees, told apart by identity checks
        uint32_t pc = 0;
        Insn call{};
        std::vector<int32_t> callees;                         // the instances, in the order they are tried
        int32_t fv = -1;                                      // the callee value, read once by the call block
        bool fallback = false;                                // a callee that is none of them is called through the runtime (the last check leads there), not left through a deopt
    };
    std::vector<PolySite> polys;
};

enum class EntryType : uint8_t { Unknown, Other, Number, Int32 };

struct Graph {
    bool root_handlers = false;               // the root chunk has try regions (see Func::handlers)
    const BytecodeChunk* chunk = nullptr;     // the root's
    const Frame* frame = nullptr;         // the activation the compile was triggered from
    // What its registers, and last its accumulator, held when the compile was asked for. The builder types the unit's entry by this and never reads the live ones.
    std::vector<EntryType> entry_types;
    void snapshot_entry(const Frame& f) {
        auto type = [](const Value& v) {
            if (!v.is_number()) return EntryType::Other;
            const double d = v.as_number();
            return d >= -2147483648.0 && d <= 2147483647.0 && d == std::floor(d) && !(d == 0 && std::signbit(d)) ? EntryType::Int32 : EntryType::Number;
        };
        entry_types.clear();
        for (uint32_t r = 0; r < chunk->register_count; r++) entry_types.push_back(type(f.regs[r]));
        entry_types.push_back(type(f.acc));
    }
    uint32_t entry_pc = 0;                // the requested entry (the one the frame is positioned at)
    uint32_t nvars = 0, acc_var = 0;          // all variables; the root's accumulator
    std::vector<Func> funcs;
    std::vector<Node> n;
    std::vector<Block> b;
    struct CtorPlan {
        std::vector<std::pair<uint32_t, uint32_t>> stores;
        // A class that derives: the stores of each body its super() chain runs, inlined on the same object; and, for `class B extends A {}`, the body that
        // stands in for the empty one.
        std::vector<std::pair<const BytecodeChunk*, std::vector<std::pair<uint32_t, uint32_t>>>> supers;
        Function* through = nullptr;
        uint64_t proto_epoch = 0;
        JitCode::OptUnit::NewDesc* desc = nullptr;
        // A constructor that only forwards to `this.<name>.apply(this, arguments)` (Prototype.js's Class.create):
        // the body that is inlined is that method's, found on the prototype chain and checked again at run time.
        Function* inner = nullptr;
        Object* holder = nullptr;
        uint32_t holder_slot = 0;
        uint64_t inner_bits = 0, desc_epoch = 0;
    };
    std::vector<CtorPlan> ctors;
    std::vector<std::unique_ptr<JitCode::OptUnit::NewDesc>> descs;
    std::vector<std::unique_ptr<JitCode::OptUnit::NativeDesc>> natives;
    std::vector<std::unique_ptr<JitCode::OptUnit::RtDesc>> rtdescs;
    // The shapes a guard of this unit relies on the facts of (Shape::facts), by shape: the facts it needs off (as its CheckEpoch kind 5 has them) and the
    // prototype they say every object of the shape has (when kFactMixed is among them). Read on the JS thread when the guard was built.
    std::unordered_map<uint64_t, std::pair<uint8_t, uint64_t>> shape_facts;
    // A patched epoch check (kinds 0, 1 and 5) that value numbering found another one dominating with nothing between that can move either: made by that
    // one's site, as more of what it checks (by node: its aux and imm).
    std::unordered_map<int32_t, std::vector<std::pair<uint32_t, uint64_t>>> epoch_extra;
    std::vector<uint8_t> store_noproto;   // per node: a StoreSlot into an object whose guarded shape no prototype has had (cse)
    uint8_t facts_of(uint64_t word) const {
        auto it = shape_facts.find(word & ~uint64_t(31));
        return it == shape_facts.end() ? 0 : it->second.first;
    }
    std::vector<Object*> keep_objs;       // objects the code holds as constants (a global's or a constant object's property it was compiled as): kept alive with it
    std::unordered_map<int32_t, const void*> env_exe;   // NewEnv (aux bit 16): the executable its function is known to run
    std::vector<Function*> keep_fns;      // getters copied into the unit (their chunks' templates and feedback are read by its code): kept alive with it
    std::vector<std::unique_ptr<JitCallIC>> call_ics;
    struct Poly { uint8_t n = 0; uint64_t word[4] = {}; uint32_t slot[4] = {}; JitCode::OptUnit::RtDesc* miss = nullptr; };   // miss: the name, for a receiver of none of the shapes (helper_poly_miss)
    std::vector<Poly> polys;             // the shapes a polymorphic property read serves
    // A property read of several receiver shapes that find it on the prototype chain: for each, the receiver's shape word, the prototype it has, and where the value is
    // (kind 0 a slot of a holder, 1 a value the site has cached, 2 absent: undefined, 3 the function a holder's slot has now: a constant under the proto epoch).
    struct ProtoPoly { uint8_t n = 0; uint64_t word[4] = {}; uint64_t proto[4] = {}; uint8_t kind[4] = {}; uint64_t holder[4] = {}; uint32_t slot[4] = {}; uint64_t value[4] = {}; uint64_t exe[4] = {}; bool same_shape = false; };   // exe: kinds 1 and 3, the executable of the function value[k] is (read on the thread that builds)   // same_shape: a CheckShape before it vouches for word[0], which every case shares (the cases differ by prototype only)
    std::vector<ProtoPoly> proto_polys;
    // A named store of a few receiver shapes (K::StorePoly): for each, the shape word, and either the own slot (kind 0) or the transition (kind 1: the
    // prototype the object must have, the shape it goes to and its slot count, the new property's slot being the last).
    struct StorePolyDesc { uint8_t n = 0; uint64_t word[4] = {}; uint8_t kind[4] = {}; uint32_t slot[4] = {}; uint64_t proto[4] = {}; uint64_t to[4] = {}; };
    std::vector<StorePolyDesc> store_polys;
    struct KeyBytes { uint32_t len; uint64_t q1, q2; };
    std::vector<KeyBytes> keys;          // the keys CheckKey compares with
    std::vector<State> states;
    std::vector<int32_t> entries;        // synthetic entry blocks
    std::vector<int32_t> rpo;
    std::vector<int32_t> repl;           // node replacement (forward pointers; may point at kMem)
    const char* why = nullptr;
    // Inlining: the arena words and frames the deepest chain of inlined callees needs once a deoptimization
    // rebuilds them, the strictness they were checked against, and the call site whose callee needed a step.
    bool fn_entry = false;                // the unit is for the whole function, entered at its first instruction
    bool thunk_big = false;               // the thunk's callee is larger than a callee is inlined at (thunk_insns): its body's calls are sized as its own unit's
    bool native_thunk = false;            // the unit is a native thunk: its one call is of the callee the entry was found for (the call site's cache and the helper's lookup say so)
    uint32_t inl_words = 0, inl_depth = 0, inl_count = 0;
    bool inl_strict = false;
    std::pair<const BytecodeChunk*, uint32_t> failed_site{nullptr, 0};
    // What the back half of a compile (finalize and the emitter) would otherwise read of the JS thread or of what it goes on changing: captured on that thread when the graph is
    // made, so that the back half can run on the compile thread (see CompileJob).
    struct ThreadView {
        const void* realm = nullptr;            // &g_current_realm
        const void* live_engines = nullptr;     // &Engine::live_heaps_ (the heaps on the thread)
        const void* desc_epoch = nullptr;       // JitObjectLayout::descriptor_epoch_addr()
        const void* proto_epoch = nullptr;      // JitObjectLayout::proto_epoch_addr()
        const void* const_epoch = nullptr;      // Object::const_epoch_addr()
        const uint8_t* const_slots = nullptr;   // Object::const_slot_table()
        const void* call_entry = nullptr;       // compiled_call_entry()
        const void* call_scan = nullptr;        // compiled_call_scan(): the shared cold side of a call (null: each call writes its own)
        const void* sweep_gen = nullptr;        // &Collector::sweep_generation_
        const void* heap_active = nullptr;      // Heap::active_addr()
        const void* char_owner = nullptr, *char_cells = nullptr, *unit_owner = nullptr, *unit_cells = nullptr;   // String::jit_single_cells
        const void* chain_head = nullptr;       // Object::chain_memo_addresses: proto_chain_has_no_indices()'s memo
        const void* chain_epoch = nullptr;
        const void* chain_answer = nullptr;
        Heap::JitAlloc alloc;                   // the JS thread's allocation words (Heap::jit_alloc_base)
    } tv;
    uint32_t max_helper_calls = 0;              // config().max_helper_calls (a thunk's build changes it for its own compile)
    bool unit_callee = false;                   // chunk->unit_callee
    bool too_small = false;                     // finalize found the function too small to enter: chunk->entry_too_small is set when the result is taken
    void capture_thread();
};

inline const char* kname(K k) {
    static const char* names[] = {
        "ConstTagged", "ConstF64", "ConstBool", "ConstI32", "LoadReg", "LoadAcc", "Phi", "ToNum", "ToTagged", "ToBool", "CheckNum", "BoxF64", "BoxBool", "ToI32", "I32ToF64", "U32ToF64", "AddF", "SubF", "MulF", "DivF", "NegF", "AndI", "OrI", "XorI", "ShlI", "SarI", "ShrI", "NotI", "LtF", "GtF", "LeF", "GeF", "EqF", "NeF", "EqTag", "NeTag", "NotBool", "Truthy", "TruthyF", "NotTdz", "StoreReg", "StoreAcc", "Step", "StepExit", "Poll", "CheckObj", "CheckShape", "LoadSlot", "StoreSlot", "CheckDense", "ToIndex", "LoadElem", "StoreElem", "ArrayLen", "ModF", "LoadThis", "LoadEnv", "StoreEnv", "NonNegI32", "CheckFn", "CheckProto", "CheckEpoch", "LoadHolder", "LoadPoly", "CheckNotNullish", "IsFn", "Trap", "CheckBits", "MathF", "CallNative", "NewLiteral", "NewObject", "IsNullish", "LoadLookup", "LoadTyped", "StoreTyped", "Rt", "CallFn", "AddI", "SubI", "MulI", "CheckI32", "CmpI", "NewArray", "LoadProtoPoly", "CheckDenseSt", "NewArrayConst", "DefineElem", "CheckLookupRes", "StoreLookup", "CheckPlainElems", "LoadElemPlain", "StoreElemPlain", "StoreTrans", "NewEnv", "NewClosure", "NewBlockEnv", "AdvanceEnv", "EnvOuter", "IterElem", "IsIterDone", "LoadEnvName", "InitEnvName", "StoreEnvName", "IsNum", "CheckIterArray", "FnEnv", "FrameOp", "CheckKey", "CheckTyped", "TypedData", "RawF64", "TruncKey", "StorePoly", "LoadBfly", "EnvHop", "CheckEnvLayout", "RootEnv", "StrLen", "StrElem"};
    return names[static_cast<int>(k)];
}
inline const char* rname(Rep r) {
    switch (r) { case Rep::Tagged: return "T"; case Rep::F64: return "f"; case Rep::I32: return "i"; case Rep::Bool: return "b"; case Rep::Ptr: return "p"; default: return "-"; }
}

inline bool is_pure_removable(K k) {
    switch (k) {
    case K::StoreReg: case K::StoreAcc: case K::Step: case K::StepExit: case K::Poll:
    case K::CheckNum: case K::ToI32: case K::NotTdz:      // guards stay even when their value is unused
    case K::StoreSlot: case K::StoreElem: case K::CheckObj: case K::CheckShape: case K::CheckDense:
    case K::CheckEnvLayout:
    case K::ToIndex: case K::LoadElem: case K::LoadThis: case K::LoadEnv: case K::StoreEnv: case K::NonNegI32: case K::CheckFn: case K::CheckProto: case K::CheckEpoch: case K::Trap: case K::CheckNotNullish:
    case K::CallNative: case K::CheckBits: case K::CheckKey: case K::CallFn: case K::Rt: case K::LoadTyped: case K::StoreTyped: case K::CheckI32: case K::DefineElem: case K::CheckDenseSt: case K::CheckTyped:
    case K::CheckLookupRes: case K::StoreLookup: case K::CheckPlainElems: case K::LoadElemPlain: case K::StoreElemPlain: case K::StoreTrans: case K::StorePoly: case K::IterElem: case K::CheckIterArray: case K::LoadEnvName: case K::InitEnvName: case K::StoreEnvName: case K::FrameOp:
    case K::StrLen: case K::StrElem:
        return false;
    default: return true;
    }
}

// The frame slots a call through the runtime (K::CallFn) lays out: the arguments, the receiver, the argument count with the pc and flags, the site's cache.
constexpr uint32_t kCallFnMaxArgs = 15;     // (a construction stays at 4: a five-argument one through the runtime miscompiled RayTrace's scene set-up, not yet understood)
constexpr uint32_t kCallFnRecvSlot = kCallFnMaxArgs, kCallFnMetaSlot = kCallFnMaxArgs + 1, kCallFnIcSlot = kCallFnMaxArgs + 2, kCallFnAreaSlots = kCallFnMaxArgs + 4;

constexpr uint64_t kTdzBits = 0x7FFC000000000000ull;      // QUIET_NAN | TAG_VM_TDZ
constexpr uint32_t kNoPc = 0xFFFFFFFFu;

// What deoptimization taught about a chunk: instructions whose speculation kept failing (compiled as
// steps from now on) and loop-carried variables that turned out not to be numbers (kept tagged).
struct Avoid {
    std::set<uint32_t> pcs;
    // A chunk that keeps leaving its units: the speculations that fail by the dozen in such code (above all that int32 arithmetic stays in range, and that
    // a key is a number where nothing says so) are not made again. Learning them site by site takes a rebuild each.
    bool soft = false;
    uint32_t soft_fails = 0;
    std::set<uint32_t> nonarrow;                      // pcs of arithmetic (and loop headers) whose int32 speculation failed: kept as doubles
    std::set<std::pair<uint32_t, uint32_t>> phis;     // (loop header pc, variable)
    std::set<uint32_t> phis_all;                      // loop headers where a second variable was not the number it was taken for: none of their phis is one
    std::set<std::pair<const BytecodeChunk*, uint32_t>> phis_in;     // (inlined callee, loop header pc): a loop of a callee whose number phi failed its edge check keeps its phis tagged
    std::set<std::pair<const BytecodeChunk*, uint32_t>> no_inline;   // call sites (chunk, pc) that are not worth inlining
    std::set<std::pair<const BytecodeChunk*, uint32_t>> fallback;    // inlined call sites whose callee check failed: what matches none of the callees is called through the runtime
    std::set<std::pair<const BytecodeChunk*, uint32_t>> warm_in;      // blocks of inlined callees (chunk, first pc) that a unit left through its cold-block trap (in a native thunk): built as code the next time
    std::set<std::pair<const BytecodeChunk*, uint32_t>> generic_in;   // instructions of inlined callees (chunk, pc) whose speculation failed (in a native thunk): made through the interpreter's generic operation
    std::set<std::pair<const BytecodeChunk*, uint32_t>> no_generic;   // ... and those the unit could not be built with that way: nothing to learn there again
    std::set<std::pair<const BytecodeChunk*, uint32_t>> nonarrow_in;  // arithmetic of inlined callees (chunk, pc) whose int32 speculation failed: the call stays inlined
    std::set<std::pair<const BytecodeChunk*, uint32_t>> loose_failed;   // `==` sites (chunk, pc) whose speculation on objects and nullish values failed: the generic operation
    std::set<uint32_t> nohoist;                                      // pcs of loop headers whose hoisted checks failed before entering the loop: nothing is hoisted out of those
    std::set<uint32_t> typed_failed;                                 // pcs of element accesses whose typed-array speculation failed (see translate_fast's typed_site)
    bool fallback_all = false;                                       // one did: every inlined call of this chunk's units is built that way (the profile was too short for this chunk's callees)
    uint32_t epoch_rebuilds = 0;                        // builds made again for a moved epoch
    // Polymorphic loads (chunk, pc) that met a receiver shape their unit did not know: the interpreter has added it to the site's feedback, so the next build
    // speculates on the larger set. Counted, so that a site that keeps meeting new shapes is given up on (made generic) after a few.
    std::map<std::pair<const BytecodeChunk*, uint32_t>, uint8_t> poly_retry;
    bool no_global_split = false;
    uint32_t global_split_fails = 0;     // how many times a guard of a split global read failed (see no_global_split)        // a unit's guard on the global object's shape failed: its globals are read through their cache entries again
    // A chunk that has had units die waits a little longer for each before the next is made: `wait` offers are turned away (the interpreter goes on
    // and meets more of what the next build will guess at).
    uint32_t deaths = 0, wait = 0;
    // A unit of one of the chunk's loops kept being left at the loop's exit (frames that came in at the loop and go on in the interpreter after it): the next
    // loop units take in the rest of the function (Config::osr_rest).
    bool osr_rest = false;
};
inline Avoid& deopt_feedback(const BytecodeChunk& chunk) {
    BytecodeChunk::IcFeedback& ic = const_cast<BytecodeChunk&>(chunk).ensure_ic_feedback();
    if (!ic.deopt) ic.deopt = std::make_shared<Avoid>();
    return *static_cast<Avoid*>(ic.deopt.get());
}

// What an optimized unit's entry function returns.
// The two words a key of 1 to 16 bytes is compared by, which between them hold every byte: 8 to 16 bytes, the first eight and the last eight; 4 to 7, the first
// four and the last four; 1 to 3, the first byte, and the last byte with the middle one above it. The generated code computes the same from the key's cell.
inline void keyed_key_words(const char* d, size_t n, uint64_t& q1, uint64_t& q2) noexcept {
    if (n >= 8) { std::memcpy(&q1, d, 8); std::memcpy(&q2, d + n - 8, 8); return; }
    if (n >= 4) { uint32_t a, b; std::memcpy(&a, d, 4); std::memcpy(&b, d + n - 4, 4); q1 = a; q2 = b; return; }
    q1 = static_cast<uint8_t>(d[0]);
    q2 = static_cast<uint64_t>(static_cast<uint8_t>(d[n - 1])) | static_cast<uint64_t>(static_cast<uint8_t>(d[n >> 1])) << 8;
}
// Where a flat string's bytes are, for the generated code (String::jit_flat_layout); off when the layout is not the one it reads.
struct KeyIcLayout { bool on = false; uint32_t flags_offset = 0; uint8_t cons_bit = 0; };
inline const KeyIcLayout& keyic_layout() noexcept {
    static const KeyIcLayout l = [] {
        KeyIcLayout r;
        const char* env = std::getenv("QUANTA_OPT_KEYIC");
        if (env && env[0] == '0') return r;
        r.on = String::jit_flat_layout(r.flags_offset, r.cons_bit);
        return r;
    }();
    return l;
}
constexpr uint32_t kRtBinary = 0, kRtTypeof = 1, kRtGetNamed = 2, kRtSetNamed = 3, kRtGetSuper = 4, kRtGetKeyed = 5, kRtRegExp = 6, kRtNewObject = 7, kRtArgLength = 8, kRtIterClose = 9, kRtSetKeyed = 10, kRtUnary = 11, kRtDefineOwn = 12, kRtSetFnName = 13, kRtFinComputed = 14, kRtNameComputed = 15, kRtToPropKey = 16;
constexpr uint64_t kStatusFinished = 0, kStatusRethrow = 1, kStatusResume = 2, kStatusDeopt = 3;
constexpr uint64_t kStatusThrew = 4;      // (a native unit) it finished with an exception pending in the context

struct Config {
    bool init = false;
    bool enabled = true;       // on unless QUANTA_OPT=0
    bool log = false;          // QUANTA_OPT_LOG
    bool dump = false;         // QUANTA_OPT_DUMP: print the IR of every chunk an offer is made for
    std::string bin_dir;       // QUANTA_OPT_BIN=dir: the machine code of every unit is written to dir/unit_<n>.bin, one line per unit in dir/index.txt (tools/jit/disasm.py reads them)
    uint32_t max_insns = 65536;
    uint32_t stress = 0;              // QUANTA_OPT_DEOPT_STRESS=N: every Nth guard evaluation deoptimizes (testing)
    uint32_t skip = 0, limit = 0xFFFFFFFFu, seen = 0;   // QUANTA_OPT_SKIP / QUANTA_OPT_LIMIT: bisect which compiles are allowed
    bool shadow_patch = true;         // QUANTA_OPT_SHADOW_PATCH=0: the binding shadow epoch is loaded and compared at each check, not patched (see epoch_patch)
    bool slot_alias = true;           // QUANTA_OPT_SLOT_ALIAS=0: a store to a named slot forgets every read of memory, not only the reads of its own index (and the butterfly loads)
    bool store_forward = true;        // QUANTA_OPT_STORE_FORWARD=0: a read of a slot just stored is made again instead of being the value stored
    bool thread_bools = true;         // QUANTA_OPT_THREAD_BOOLS=0: `if (a || b)` makes the boolean and branches on it, instead of each way going straight to its side
    bool forward_jumps = true;        // QUANTA_OPT_FORWARD_JUMPS=0: a jump to a block that only jumps on goes there first
    bool poly_branch = true;          // QUANTA_OPT_POLY_BRANCH=0: a method read by receiver shape makes its word, and the callee test after it compares it
    bool thread_same_cond = true;     // QUANTA_OPT_THREAD_SAME=0: a second test of a condition that each way in already decided is made again
    bool implicit_obj = true;         // QUANTA_OPT_IMPLICIT_OBJ=0: an object check before a shape check compares the tag itself, instead of leaving it to the shape check's load (Linux x86-64)
    bool const_instanceof = true;     // QUANTA_OPT_CONST_INSTANCEOF=0: `x instanceof F` of a known F saves the live registers and marshals its operands like any other
    bool desc_by_proto = true;        // QUANTA_OPT_DESC_BY_PROTO=0: a shape check tests the descriptor flag itself even when a prototype check of the same object follows
    bool global_const = true;         // QUANTA_OPT_GLOBAL_CONST=0: a global on the object that nothing has changed is read from its slot instead of being the value it holds (Object::fold_global_slot)
    bool const_props = true;          // QUANTA_OPT_CONST_PROPS=0: an own property of an object the unit knows (a global function's static) is read from its slot instead of being the value it holds
    bool global_split = true;         // QUANTA_OPT_GLOBAL_SPLIT=0: a global on the object read through its cache entry, instead of guards a region shares and a slot read
    bool cse_merge = true;            // QUANTA_OPT_CSE_MERGE=0: blocks where paths meet start with nothing known, and polymorphic reads stay so after a shape guard
    uint32_t poly_retries = 2;        // QUANTA_OPT_POLY_RETRIES: builds made again for a polymorphic load that met a new receiver shape before the site is made generic
    bool soft_env_store = true;       // QUANTA_OPT_SOFT_ENV_STORE=0: a store into the running scope that misses its slot leaves the unit instead of storing by name
    uint32_t soft_after = 2, soft_bytes = 1000;   // QUANTA_OPT_SOFT_AFTER, _BYTES: rebuilds of a chunk of this size before its units are made cautious
    uint32_t max_epoch_rebuilds = 48;  // QUANTA_OPT_EPOCH_REBUILDS: a chunk's units built again because a global epoch moved
    uint32_t split_retries = 1;        // QUANTA_OPT_SPLIT_RETRIES: split global reads made again after their guard failed, before the chunk gives them up
    uint32_t max_deopts = 40;         // guard failures before a loop is given up on
    bool entry = true;                // QUANTA_OPT_ENTRY=0 turns the function-entry units off
    bool cold = false;                // QUANTA_OPT_COLD=1 prunes never-executed blocks (they deopt when reached: measured worse on RayTrace -18% and Splay -9%)
    bool light = false;               // QUANTA_OPT_LIGHT=1: steps write back only what they read (a case in test262 harness/deepEqual-primitives with several steps was wrong with it on)
    bool allow_calls = false;         // QUANTA_OPT_CALLS=1: function-entry units may keep calls as steps
    uint32_t poly_max = 4;            // QUANTA_OPT_POLY=n: most callees one call site may have and still be inlined (1: monomorphic only)
    bool natives = true;              // QUANTA_OPT_NATIVES=0 keeps native calls as steps
    bool inl = true;                  // QUANTA_OPT_INLINE=0 turns call inlining off
    bool typed = true;                // QUANTA_OPT_TYPED=0: typed array elements are stepped
    bool int32 = true;                // QUANTA_OPT_INT32=0: numbers that stay int32 are kept as doubles (no AddI/SubI/MulI, no int32 loop variables)
    bool small_callee = true;          // a short function a unit calls is given a unit of its own, so that the call goes unit to unit (QUANTA_OPT_SMALLCALLEE=0 turns it off)
    bool callee_env = true;           // QUANTA_OPT_CALLENV=0: an inlined callee's reads of enclosing variables are steps
    bool callee_envmode = true;       // QUANTA_OPT_ENVCALLEE=0: a callee that runs in an environment of its own is not inlined
    bool alloc_prefetch = true;       // QUANTA_OPT_PREFETCH=0: an inline allocation does not ask for the lines of the cells after it
    bool rt = true;                   // QUANTA_OPT_RT=0: what the tier cannot compile is stepped
    uint32_t rt_mask = 127;            // QUANTA_OPT_RTMASK: which generic operations: 1 binary, 2 typeof, 4 get named, 8 set named, 16 get keyed
    bool fast_enter = true;           // QUANTA_OPT_FASTENTER=0: the frame of a unit's callee is made by the general entry
    bool direct = true;               // QUANTA_OPT_DIRECT=0: a call from a unit goes through the interpreter's call path
    uint32_t callfn = 1;              // QUANTA_OPT_CALLFN: 0 a call the tier does not inline stays a step; 1 it is made from the unit; 2 only when feedback names JS functions it reaches
    bool sta_lookup = false;          // QUANTA_OPT_STALOOKUP=1: an assignment to a global is compiled (CheckLookupRes, StoreLookup); off: it stays a step (an inlined callee that has one is not inlined). On, DeltaBlue and EarleyBoyer lose ~12 % (the callee that holds the hot loop is inlined into its caller's unit and the loop does worse than as a unit of its own): not understood yet
    bool inline_loops = true;         // QUANTA_OPT_LOOPS=0: callees with loops are not inlined
    uint32_t entry_min_insns = 24;    // smallest loop-free body a function-entry unit is built for
    uint32_t inline_insns = 250;      // largest callee (decoded instructions)
    uint32_t inline_total = 1500;      // all the callees of one unit together
    bool thunk_env = true;              // a native thunk inlines environment-mode callees too (QUANTA_OPT_THUNK_ENV)
    bool thunk_warm = true;             // a native thunk compiles its callee's cold blocks too (QUANTA_OPT_THUNK_WARM)
    uint32_t thunk_insns = 3000;       // a native thunk's own callee (the whole of the unit: no larger than the callee's own unit would be)
    bool inline_new = true;            // QUANTA_OPT_INLINE_NEW=0: `new F` always calls helper_new_object
    bool inline_instanceof = true;     // QUANTA_OPT_INSTANCEOF=0: `instanceof` always calls the runtime
    bool instanceof_bool = true;       // QUANTA_OPT_INSTANCEOF_BOOL=0: the result of `instanceof` is kept as a tagged value
    bool inline_apply = true;          // QUANTA_OPT_INLINE_APPLY=0: `f.apply(this, arguments)` in an inlined callee is not inlined
    bool strict_any = true;            // QUANTA_OPT_STRICT_ANY=0: `===` assumes numbers unless one side is undefined, null or a boolean
    bool inline_charcode = true;       // QUANTA_OPT_CHARCODE=0: s.charCodeAt(i) always calls the helper
    bool inline_truthy_str = true;     // QUANTA_OPT_TRUTHY_STR=0: a string's truth is the helper's
    bool callee_env_names = true;      // QUANTA_OPT_CALLEE_ENV_NAMES=0: an inlined callee's by-name read of its own scope asks the runtime each time (as before)
    bool live_cache = true;            // QUANTA_OPT_LIVE_CACHE=0: each build works out the liveness of every chunk it reads again
    uint32_t made_offers = 512;        // QUANTA_OPT_MADE_OFFERS: offers of one chunk, past the code-made allowance, before it grows by a step for it (0: never)
    // QUANTA_OPT_OSR_REST: 0 a loop's unit is the loop alone, left at its exit (as before); 1 (the default) it takes in what the function does after the
    // loop once a unit of the chunk's loops has been left at an exit osr_rest_after times; 2 always.
    uint32_t osr_rest = 1;
    uint32_t osr_rest_after = 16;      // QUANTA_OPT_OSR_REST_AFTER
    uint32_t step_call_insns = 500;    // QUANTA_OPT_STEP_CALL_INSNS: a whole function's unit may keep one call as a step per this many instructions (0: none, as before)
    bool shared_call_scan = true;      // QUANTA_OPT_CALL_SCAN=0: each call's cold side compares the site cache's other ways itself (as before)
    bool cold_live = true;             // QUANTA_OPT_COLD_LIVE=0: a slow path that calls C++ keeps every register the unit uses (as before), not only those live at its node
    bool native_specials = true;       // QUANTA_OPT_NATIVE_SPECIALS=0: fromCharCode, String indexOf and isNaN always call the native
    bool unwrap_bound_call = true;     // QUANTA_OPT_UNWRAP_BOUND_CALL=0: a bound Function.prototype.call is called as the native
    size_t wide_learn_bytes = 131072;  // QUANTA_OPT_WIDE_LEARN_BYTES (0: off): a unit of this much code that dies learns wide (all of the loop's variables, caution about numbers)
    bool wide_soft = false;            // QUANTA_OPT_WIDE_SOFT=1: such a unit's chunk is made cautious about numbers at its first failure about one
    bool env_alias = true;             // QUANTA_OPT_ENV_ALIAS=0: a store to an environment slot forgets every read of an environment slot, not only those of its binding's name
    bool typed_relearn = true;         // QUANTA_OPT_TYPED_RELEARN=0: an element access whose dense-array guard failed stays the generic one, even where the site has met a typed array since
    bool forwarder_new = true;         // QUANTA_OPT_FORWARDER_NEW=0: `new` of a `this.m.apply(this, arguments)` constructor that a unit leaves to the runtime is the general construct
    bool proto_setter_call = true;     // QUANTA_OPT_PROTO_SETTER=0: a store that runs a setter found on the prototype goes to the runtime's store
    bool proto_global_store = true;    // QUANTA_OPT_PROTO_GLOBAL_STORE=0: a store to a global of a watched global object that is also a prototype always goes to the runtime
    bool loose_bool_eq = true;         // QUANTA_OPT_LOOSE_BOOL_EQ=0: the objects' `==` (TestEq) leaves for a boolean instead of comparing it
    bool parseint_num = true;
    bool desc_miss_read = true;
    bool desc_known_own = true;
    bool coalesce_add = true;
    bool coalesce_bits = true;
    bool share_phi_slots = true;     // a spilled value and a phi it feeds share a stack slot where their lives do not meet (QUANTA_OPT_SHARE_PHI_SLOTS)       // the same for and, or, xor, the shifts and not (QUANTA_OPT_COALESCE_BITS)        // an integer add or subtract takes its first operand's register where that operand's life ends (QUANTA_OPT_COALESCE_ADD)      // a constant receiver with descriptors, none for the name: its own slot read under the descriptor epoch      // a runtime read of an object with descriptors, none for the name, answered from the site's entries          // QUANTA_OPT_PARSEINT_NUM=0: parseInt(x) of a number is the native's call, not computed in the unit
    bool soft_keyed_seen = true;       // QUANTA_OPT_SOFT_KEYED_SEEN=0: a cautious unit reads every element through the generic keyed read, even where the site has only read dense arrays
    bool keyed_own_desc = true;        // QUANTA_OPT_KEYED_OWN_DESC=0: F[k] of an own property in F's descriptor map stays the generic keyed read
    bool wrap_add = true;              // QUANTA_OPT_WRAP_ADD=0: ToInt32 of a sum of two int32 values stays a double sum and a conversion
    bool fn_key_memo = true;           // QUANTA_OPT_FN_KEY_MEMO=0: a keyed read of a function's property is looked up again at each read
    bool keep_no_inline = true;        // QUANTA_OPT_KEEP_NO_INLINE=0: a call site found not inlinable is forgotten with the build that found it
    bool bound_shortcut = true;        // QUANTA_OPT_BOUND_SHORTCUT=0: helper_call_fn unwraps a bound Function.prototype.call each time
    bool bound_natives = true;         // QUANTA_OPT_BOUND_NATIVES=0: Function.prototype.call.bind(native)(t, ...) is not taken as t.native(...)
    bool keyed_more = true;            // QUANTA_OPT_KEYED_MORE=0: a keyed read of a string's length or method, a typed array's length or a function's own property is the slow path's
    bool inline_pushpop = true;        // QUANTA_OPT_PUSHPOP=0: a.push(x) and a.pop() always call the helper
    bool push_chain_guard = true;      // QUANTA_OPT_PUSH_CHAIN=0: a push asks proto_chain_has_no_indices()'s memo at run time, not the unit's prototype epoch
    bool lean_result = true;           // QUANTA_OPT_LEAN_RESULT=0: an inlined push makes its result (the new length) even where nothing reads it
    bool inline_array_const = true;    // QUANTA_OPT_ARRAY_CONST=0: an array literal of constants always calls helper_new_array_const
    bool isfn_consts = true;           // QUANTA_OPT_ISFN_CONSTS=0: the callee test of a method read by receiver shape always looks at the function
    bool fuse_truthy = true;           // QUANTA_OPT_FUSE_TRUTHY=0: a branch on a tagged value's truth tests the truth K::Truthy made
    bool fuse_not = true;              // QUANTA_OPT_FUSENOT=0: a branch on the not of a comparison tests the not's value
    bool direct_slots = true;          // QUANTA_OPT_DIRECTSLOT=0: a slot is always read through the butterfly pointer
    bool bool_phis = true;             // QUANTA_OPT_BOOLPHIS=0: a phi of booleans stays tagged (boxed on the way in, tested generically after)
    bool poly_fallback = false;       // QUANTA_OPT_POLY_FALLBACK=1: a polymorphic call is built with the call through the runtime from the start
    bool inline_typeof = true;        // QUANTA_OPT_INLINE_TYPEOF=0: typeof in the unit always calls helper_rt_typeof
    bool soft_keyed = true;           // QUANTA_OPT_SOFT_KEYED=0: a cautious unit speculates its element reads are of dense arrays as any other unit does
    bool truthy_bits = true;          // QUANTA_OPT_TRUTHY_BITS=0: a branch on a tagged value's truth compares its tag with each kind in turn
    bool str_eq4 = true;              // QUANTA_OPT_STR_EQ4=0: two short strings' bytes are compared with two registers and memory
    bool rt_key_early = true;         // QUANTA_OPT_RT_KEY_EARLY=0: a generic keyed read's machine-code cache is read only after the registers are saved
    bool rt_const_key = true;         // QUANTA_OPT_RT_CONST_KEY=0: a generic keyed read of a known short key takes the general road
    bool str_prepare = true;          // QUANTA_OPT_STR_PREPARE=0: a unit walking a string made of pieces leaves instead of flattening it
    bool eq_boxed = true;             // QUANTA_OPT_EQ_BOXED=0: a strict comparison of two boxed doubles stays the tagged comparison
    bool wide_phis = true;            // QUANTA_OPT_WIDE_PHIS=0: a loop whose number variables were wrong twice still learns them one at a time
    bool wide_mul = true;             // QUANTA_OPT_WIDE_MUL=0: a multiplication that left the int32 range makes only itself a double, not every one of its function
    bool const_key_shape = true;      // QUANTA_OPT_CONST_KEY_SHAPE=0: a keyed read of a known key stays the site's generic read, not GetNamed's shape check and slot load
    bool soft_stores = false;         // QUANTA_OPT_SOFT_STORES=1: a cautious unit's element stores take the generic keyed store too
    bool rt_keyic_once = true;        // QUANTA_OPT_RT_KEYIC_ONCE=0: a generic keyed read whose cache was read before saving reads it again after
    bool num_stub = true;             // QUANTA_OPT_NUM_STUB=0: each CheckNum tells NaN and the infinities apart in a slow side of its own
    bool shared_exits = true;         // QUANTA_OPT_SHARED_EXITS=0: each call that can throw has exits of its own
    bool rt_key_int = true;           // QUANTA_OPT_RT_KEY_INT=0: a generic element read whose key was made from an int32 converts the boxed double back
    bool root_env_layout = true;      // QUANTA_OPT_ROOT_ENV_LAYOUT=0: a root's read of its own scopes tests each entry's key, not the scope's layout
    bool rt_key_trim = true;          // QUANTA_OPT_RT_KEY_TRIM=0: a generic element read or store tests its key's exponent before converting it
    bool snap_reuse = true;           // QUANTA_OPT_SNAP_REUSE=0: every guard works out its state again, even with nothing written since the last
    bool soft_generic_set = true;     // QUANTA_OPT_SOFT_GENERIC_SET=0: a cautious unit steps an element store whose key is not known to be a number
    bool rt_propkey = true;           // QUANTA_OPT_RT_PROPKEY=0: ToPropertyKey of anything but a number, and ToPropertyKeyStrict, step the interpreter
    bool rt_fincomputed = true;       // QUANTA_OPT_RT_FINCOMPUTED=0: an object literal's computed property steps the interpreter
    bool str_iter = true;             // QUANTA_OPT_STR_ITER=0: a for-of over a string steps the interpreter at each turn
    bool truthy_str_first = true;     // QUANTA_OPT_TRUTHY_STR_FIRST=0: a branch on a tagged value's truth asks about a string after the other kinds
    bool rt_dense_store = true;       // QUANTA_OPT_RT_DENSE_STORE=0: a generic keyed store always calls its helper
    bool rt_dense_index = true;       // QUANTA_OPT_RT_DENSE_INDEX=0: a generic keyed read always calls its helper
    bool root_brands = true;          // QUANTA_OPT_ROOT_BRANDS=0: once any class has private names, no root closure is made from an image
    bool inline_arrows = true;        // QUANTA_OPT_INLINE_ARROWS=0: an arrow is made by the helper (or the root's handler), never from an image
    bool keyed_own = true;            // QUANTA_OPT_KEYED_OWN=0: arr["length"], fn["name of a static"] and a read past a dense array's end go the long way
    bool inline_fromcharcode = true;  // QUANTA_OPT_INLINE_FROMCHARCODE=0: String.fromCharCode(c) always asks the helper
    bool root_closures = true;        // QUANTA_OPT_ROOT_CLOSURES=0: the root's closures are made by the interpreter's handler (K::FrameOp)
    bool indexof_table = true;        // QUANTA_OPT_INDEXOF_TABLE=0: s.indexOf(c) of one character always asks the helper
    bool root_env = true;             // QUANTA_OPT_ROOT_ENV=0: each of the root's reads of a scope variable finds the frame's scope (and walks out) itself
    bool strict_const = true;         // QUANTA_OPT_STRICT_CONST=0: `x === 5` and `x === "lit"` take the comparison of any two values
    bool inline_str_bytes = true;     // QUANTA_OPT_STR_BYTES=0: two strings of up to 16 bytes compared by a call (or by leaving), not in the unit
    bool inline_atom_eq = true;       // QUANTA_OPT_ATOM_EQ=0: string equality in the unit always saves the registers and asks the helper first
    bool spill_cache = true;          // QUANTA_OPT_SPILL_CACHE=0: a spilled value is always read back from its slot
    bool env_hops = true;             // QUANTA_OPT_ENV_HOPS=0: an outer scope's variable is reached by a walk made inside its read or write
    bool env_chains = true;           // QUANTA_OPT_ENV_CHAINS=0: an outer scope's variable is always found by walking the scope chain at run time
    bool fresh_env_ext = true;
    bool proto_by_shape = true;       // QUANTA_OPT_PROTO_BY_SHAPE=0: every slot store tests the prototype flag itself
    bool env_layout = true;           // QUANTA_OPT_ENV_LAYOUT=0: an enclosing scope's entry is tested for its key at every read and write
    bool fn_env_nodes = true;         // QUANTA_OPT_FN_ENV_NODES=0: an inlined callee with no scope of its own finds its function's scope inside each read and write
    bool fresh_literal_barrier = true; // QUANTA_OPT_FRESH_LITERAL_BARRIER=0: the elements written into an array literal the unit just made filter through the barrier
    bool env_fn_known = true;         // QUANTA_OPT_ENV_FN_KNOWN=0: a scope made in place tests its function's code even where a guard has
    bool env_seen = true;             // QUANTA_OPT_ENV_SEEN=0: a scope made in place is not put in the barrier filter's table (the filter finds it unmarked at its first store)
    bool inline_closure = true;       // QUANTA_OPT_INLINE_CLOSURE=0: every closure an inlined callee makes comes from helper_new_closure
    bool dense_prefix = true;         // QUANTA_OPT_DENSE_PREFIX=0: an array with a tail of holes goes through the runtime for each store into it (as before)
    uint32_t new_array_room = 4096;   // QUANTA_OPT_NEW_ARRAY_ROOM: `new Array(n)` up to this n gets its room at once
    bool fresh_env_barrier = true;    // QUANTA_OPT_FRESH_ENV_BARRIER=0: a store into an environment the unit has just made filters through the barrier like any other        // QUANTA_OPT_FRESH_ENV_EXT=0: a binding past the inline ones of an environment the unit made is tested like any other
    bool hoist_fields = true;         // QUANTA_OPT_HOIST_FIELDS=0: a named slot read stays in its loop
    bool poly_facts = true;           // QUANTA_OPT_POLY_FACTS=0: the inlined body of a polymorphic call checks its receiver's shape again
    bool warm_inlined = true;         // QUANTA_OPT_WARM_INLINED=0: an inlined callee's cold block that was entered stops the call being inlined (as before)
    bool inline_env = true;            // QUANTA_OPT_INLINE_ENV=0: an inlined call's environment always comes from helper_new_call_env
    bool inline_new_plain = true;      // QUANTA_OPT_NEW_PLAIN=0: `new F` of a constructor of no plan always calls helper_new_object
    bool native_effects = true;        // QUANTA_OPT_NATIVE_EFFECTS=0: every whitelisted native call breaks everything a pass keeps (as before)
    bool inline_getters = true;        // QUANTA_OPT_GETTERS=0: a getter found on the prototype is always called (no straight-line copy of a simple one)
    uint32_t tiny_insns = 16;          // QUANTA_OPT_TINY: a callee this small may still go in once the unit's budgets are spent, up to twice them (a call costs more than its body)
    uint32_t hoist_mask = 15;         // QUANTA_OPT_HOIST_MASK: which kinds are moved out of loops (1 object and array checks, 2 number checks and index conversions, 4 loads of variables, 8 arithmetic)
    bool hoist_every = false;         // QUANTA_OPT_HOIST=2: from every loop, not only a hot one or one inside another (a test mode)
    bool hoist_pure = true;           // QUANTA_OPT_HOIST_PURE=0: a loop that can run script keeps everything (as before)
    bool poly_miss = true;
    bool fresh_barrier = true;         // QUANTA_OPT_FRESH_BARRIER=0: a store into an object the unit just made takes the whole barrier            // QUANTA_OPT_POLY_MISS=0: a polymorphic read that meets a receiver of none of its shapes leaves the unit at once (as before)
    uint32_t poly_miss_max = 1024;    // QUANTA_OPT_POLY_MISS_MAX: how many such receivers one read serves through helper_poly_miss before the unit is left and built again
    bool const_method = true;         // QUANTA_OPT_CONST_METHOD=0: a method found on a prototype is loaded and checked each time instead of being the function the prototype holds now (Object::note_slot_store keeps that honest)
    bool epoch_gvn = true;            // QUANTA_OPT_EPOCH_GVN=0: an epoch check is repeated after every store (as before)
    bool entry_only = true;           // QUANTA_OPT_ENTRY_ONLY=0: a function's entry unit also has a way into each of its loops (as before)
    bool native_calls = true;         // QUANTA_OPT_NATIVECALLS=0: a call that a native entry could take is made through the helper
    bool loop_phis = true;            // QUANTA_OPT_LOOPPHIS=0: a loop variable that is a number on every turn is a double from its entry, whatever the entry holds (checked on its edge)
    bool hoist = true;                // QUANTA_OPT_HOIST=0: what a loop checks and loads again and again that cannot change in it is not moved before it
    bool fallback_every = false;      // QUANTA_OPT_FALLBACK=2: every inlined call is built so (a test mode)
    bool proto_poly_shape = true;     // QUANTA_OPT_PROTOPOLY_SHAPE=0: a prototype-polymorphic read of one receiver shape checks the shape in every case, not once before
    bool fresh_env = true;            // QUANTA_OPT_FRESH_ENV=0: a variable of an environment the unit made is tested (key, flags) like any other
    bool arraylen_i32 = true;         // QUANTA_OPT_ARRAYLEN_I32=0: a dense array's length is read as a double
    bool share_bfly = true;           // QUANTA_OPT_SHARE_BFLY=0: each slot read tests where the slots are, and each write loads the butterfly pointer
    bool hoist_epochs = true;         // QUANTA_OPT_HOIST_EPOCHS=0: a prototype, descriptor or shape-fact check stays in a loop that cannot move it
    bool loose_obj_eq = true;         // QUANTA_OPT_LOOSE_OBJ_EQ=0: `==` of values not known to be numbers goes to the runtime
    bool split_ranges = false;        // QUANTA_OPT_SPLIT_RANGES=1: a value that only frame states keep alive after its last use gives its register up there (read from a slot); off: ~1% on DeltaBlue for 5% more compile time
    bool split_conds = true;          // QUANTA_OPT_SPLIT_CONDS=0: a branch on a comparison used elsewhere too tests the boolean it made
    bool merge_epochs = true;         // QUANTA_OPT_MERGE_EPOCHS=0: a patched epoch check is a site of its own even with one before it that nothing between can move
    bool merge_epoch_sites = true;    // QUANTA_OPT_MERGE_EPOCH_SITES=0: each patched epoch check is a no-op of its own, also right after another
    bool shape_facts = true;          // QUANTA_OPT_SHAPE_FACTS=0: a shape guard does not stand for the prototype and the flags its shape's objects have all had (Shape::facts)
    bool epoch_patch = true;          // QUANTA_OPT_EPOCH_PATCH=0: a prototype or descriptor epoch check loads and compares, instead of a no-op patched into a jump when the epoch moves
    bool code_ways = true;            // QUANTA_OPT_CODE_WAYS=0: a call site's cache names its callees by identity only (no ways by code, JitCallIC::kCodeWays)
    bool fallback = true;             // QUANTA_OPT_FALLBACK=0: an inlined call whose callee is none of those inlined leaves the unit
    bool proto_poly = true;           // QUANTA_OPT_PROTOPOLY=0: a method read of several receiver shapes goes through the runtime
    bool unwrap_call = true;          // QUANTA_OPT_UNWRAPCALL=0: a call of Function.prototype.call known to the unit is made to call itself
    bool set_transition_rt = true;    // QUANTA_OPT_SETRT=0: a store site that adds and overwrites is compiled on its first entry
    bool store_poly = true;           // QUANTA_OPT_STOREPOLY=0: a store site of several shapes, or one that adds the property, goes through the runtime
    bool leaf = true;                 // QUANTA_OPT_LEAF=0: a unit that only reads is entered like any other
    bool gctor = true;                // QUANTA_OPT_GCTOR=0: a constructor of no plan is not inlined
    bool mixed_strict = true;         // QUANTA_OPT_MIXSTRICT=0: a callee of the other strictness (a class method called from sloppy code) is not inlined
    uint32_t deopt_ratio = 16;        // QUANTA_OPT_DEOPT_RATIO=n: a unit is given up on once it has left more than max_deopts times AND more than one run in n
    uint32_t poly_insns = 300;        // QUANTA_OPT_POLYINSNS=n: all the callees of one polymorphic site together (a monomorphic one is not held to it)
    // QUANTA_OPT_POLYDEEP=n: the largest callee of a polymorphic site below the root (deep_insns for a monomorphic one). A call that can go to several functions is
    // the one whose cost is the call itself (Richards' task.run, four handlers of about sixty instructions each called two million times): inlined, it is a few checks.
    uint32_t poly_deep_insns = 100;
    uint32_t inline_depth = 6;         // QUANTA_OPT_DEPTH (6: Richards' handlers call the scheduler's small methods two levels below the call that picks the handler)
    // Below the first level of inlining only small callees go in: large bodies nested inside large bodies cost more in code and in guards that fail than the calls they save.
    uint32_t deep_from = 1, deep_insns = 40;       // QUANTA_OPT_DEEPFROM / QUANTA_OPT_DEEPINSNS
    uint32_t inline_recursion = 99;   // QUANTA_OPT_RECUR: how many times a function may stand inside itself in the chain of inlined calls (the root counts)
    uint32_t inline_vars = 150;       // variables the inlined callees add (the deopt scratch buffer is sized to them)
    uint32_t entry_arm_at = 256, entry_compile_at = 256;   // QUANTA_OPT_ARM / QUANTA_OPT_PROFILE: calls before a function is watched, and watched before it is compiled
    bool env_direct = true;           // QUANTA_OPT_ENVDIRECT=0: a unit calls an environment-mode function through the general call
    bool reclaim = true;              // QUANTA_OPT_RECLAIM=0: units that do not run are not given back
    uint32_t budget_offers = 8192;    // QUANTA_OPT_BUDGET_OFFERS: offers of one chunk, past the budget, before the budget grows for it
    size_t code_rate = 4u << 20;      // QUANTA_OPT_BUDGET_RATE_MB: bytes of code the tier may make per second past the grace period, above the budget
    double code_grace = 5.0;          // QUANTA_OPT_BUDGET_GRACE_S: seconds from the first compile in which the budget does not grow (a page that is still loading is held to it)
    size_t code_step = 1u << 20;      // QUANTA_OPT_BUDGET_STEP_KB: what the budget grows by each time
    size_t code_extra_max = 32u << 20; // QUANTA_OPT_BUDGET_EXTRA_MB: the most the budget grows by in all
    size_t code_budget = 16u << 20;   // QUANTA_OPT_BUDGET_MB: no unit is built while the code of the units alive adds up to this much
    uint32_t max_helper_calls = 256;  // QUANTA_OPT_MAXHELPERCALLS: refuse a region that leaves more calls than this to the call helper
    uint32_t max_step_percent = 40;   // refuse a region in which more than this share of the instructions are plain steps
};
inline Config g_config_storage;
inline void config_init();
[[gnu::always_inline]] inline Config& config() {
    if (__builtin_expect(!g_config_storage.init, 0)) config_init();
    return g_config_storage;
}
inline void config_init() {
    Config& c = g_config_storage;
    if (!c.init) {
        c.init = true;
        if (const char* e = std::getenv("QUANTA_OPT")) c.enabled = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_LOG")) c.log = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DUMP")) { c.dump = e[0] && e[0] != '0'; }
        if (const char* e = std::getenv("QUANTA_OPT_BIN")) { if (e[0]) c.bin_dir = e; }
        if (const char* e = std::getenv("QUANTA_OPT_MAXINSNS")) c.max_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_DEOPT_STRESS")) { c.stress = static_cast<uint32_t>(std::atoi(e)); c.max_deopts = 0x7FFFFFFF; }
        if (const char* e = std::getenv("QUANTA_OPT_SKIP")) c.skip = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_LIMIT")) c.limit = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_MAXDEOPTS")) c.max_deopts = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_ENTRY")) c.entry = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENTRY_MIN")) c.entry_min_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_COLD")) c.cold = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_NATIVES")) c.natives = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ARM")) c.entry_arm_at = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_PROFILE")) c.entry_compile_at = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_LIGHT")) c.light = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CALLS")) c.allow_calls = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY")) c.poly_max = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_INLINE")) c.inl = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENVDIRECT")) c.env_direct = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_BUDGET_RATE_MB")) c.code_rate = static_cast<size_t>(std::atoi(e)) << 20;
        if (const char* e = std::getenv("QUANTA_OPT_RECLAIM")) c.reclaim = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_BUDGET_GRACE_S")) c.code_grace = std::atof(e);
        if (const char* e = std::getenv("QUANTA_OPT_BUDGET_OFFERS")) c.budget_offers = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_BUDGET_STEP_KB")) c.code_step = static_cast<size_t>(std::atoi(e)) << 10;
        if (const char* e = std::getenv("QUANTA_OPT_BUDGET_EXTRA_MB")) c.code_extra_max = static_cast<size_t>(std::atoi(e)) << 20;
        if (const char* e = std::getenv("QUANTA_OPT_BUDGET_MB")) c.code_budget = static_cast<size_t>(std::atoi(e)) << 20;
        if (const char* e = std::getenv("QUANTA_OPT_MAXHELPERCALLS")) c.max_helper_calls = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_MAXSTEPS")) c.max_step_percent = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_ENV_STORE")) c.soft_env_store = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_GLOBAL_SPLIT")) c.global_split = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_GLOBAL_CONST")) c.global_const = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SHADOW_PATCH")) c.shadow_patch = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SLOT_ALIAS")) c.slot_alias = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DESC_BY_PROTO")) c.desc_by_proto = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CONST_INSTANCEOF")) c.const_instanceof = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_IMPLICIT_OBJ")) c.implicit_obj = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_THREAD_BOOLS")) c.thread_bools = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_THREAD_SAME")) c.thread_same_cond = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY_BRANCH")) c.poly_branch = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FORWARD_JUMPS")) c.forward_jumps = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STORE_FORWARD")) c.store_forward = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CONST_PROPS")) c.const_props = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CSE_MERGE")) c.cse_merge = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY_RETRIES")) c.poly_retries = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_AFTER")) c.soft_after = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_BYTES")) c.soft_bytes = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_EPOCH_REBUILDS")) c.max_epoch_rebuilds = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_SPLIT_RETRIES")) c.split_retries = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_TYPED")) c.typed = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SMALLCALLEE")) c.small_callee = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CALLENV")) c.callee_env = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENVCALLEE")) c.callee_envmode = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_PREFETCH")) c.alloc_prefetch = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT")) c.rt = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RTMASK")) c.rt_mask = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_FASTENTER")) c.fast_enter = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DIRECT")) c.direct = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CALLFN")) c.callfn = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_LOOPS")) c.inline_loops = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STALOOKUP")) c.sta_lookup = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INT32")) c.int32 = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DEEPFROM")) c.deep_from = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_DEEPINSNS")) c.deep_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_DEPTH")) c.inline_depth = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_RECUR")) c.inline_recursion = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_HOIST")) { c.hoist = e[0] && e[0] != '0'; c.hoist_every = e[0] == '2'; }
        if (const char* e = std::getenv("QUANTA_OPT_ENTRY_ONLY")) c.entry_only = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_HOIST_PURE")) c.hoist_pure = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_EPOCH_GVN")) c.epoch_gvn = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY_MISS")) c.poly_miss = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY_MISS_MAX")) c.poly_miss_max = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_CONST_METHOD")) c.const_method = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_NATIVECALLS")) c.native_calls = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_LOOPPHIS")) c.loop_phis = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_HOIST_MASK")) c.hoist_mask = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_PROTOPOLY_SHAPE")) c.proto_poly_shape = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FRESH_ENV")) c.fresh_env = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ARRAYLEN_I32")) c.arraylen_i32 = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SHARE_BFLY")) c.share_bfly = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_EPOCH_PATCH")) c.epoch_patch = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_HOIST_EPOCHS")) c.hoist_epochs = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_LOOSE_OBJ_EQ")) c.loose_obj_eq = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SPLIT_RANGES")) c.split_ranges = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SPLIT_CONDS")) c.split_conds = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_MERGE_EPOCHS")) c.merge_epochs = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_MERGE_EPOCH_SITES")) c.merge_epoch_sites = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SHAPE_FACTS")) c.shape_facts = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CODE_WAYS")) c.code_ways = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FALLBACK")) { c.fallback = e[0] && e[0] != '0'; c.fallback_every = e[0] == '2'; }
        if (const char* e = std::getenv("QUANTA_OPT_PROTOPOLY")) c.proto_poly = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_UNWRAPCALL")) c.unwrap_call = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SETRT")) c.set_transition_rt = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STOREPOLY")) c.store_poly = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_MIXSTRICT")) c.mixed_strict = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_LEAF")) c.leaf = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DEOPT_RATIO")) c.deopt_ratio = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_GCTOR")) c.gctor = e[0] && e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLYINSNS")) c.poly_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_POLYDEEP")) c.poly_deep_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_INSNS")) c.inline_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_TOTAL")) c.inline_total = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_THUNK_WARM")) c.thunk_warm = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_THUNK_ENV")) c.thunk_env = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_THUNK_INSNS")) c.thunk_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_CHARCODE")) c.inline_charcode = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_TRUTHY_STR")) c.inline_truthy_str = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_COLD_LIVE")) c.cold_live = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_CALL_SCAN")) c.shared_call_scan = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_CALLEE_ENV_NAMES")) c.callee_env_names = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_LIVE_CACHE")) c.live_cache = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_MADE_OFFERS")) c.made_offers = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_OSR_REST")) c.osr_rest = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_OSR_REST_AFTER")) c.osr_rest_after = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_STEP_CALL_INSNS")) c.step_call_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_NATIVE_SPECIALS")) c.native_specials = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_UNWRAP_BOUND_CALL")) c.unwrap_bound_call = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_BOUND_NATIVES")) c.bound_natives = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_WIDE_LEARN_BYTES")) c.wide_learn_bytes = static_cast<size_t>(std::atoll(e));
        if (const char* e = std::getenv("QUANTA_OPT_WIDE_SOFT")) c.wide_soft = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_KEYED_SEEN")) c.soft_keyed_seen = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_PARSEINT_NUM")) c.parseint_num = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_DESC_MISS_READ")) c.desc_miss_read = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_DESC_KNOWN_OWN")) c.desc_known_own = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_COALESCE_ADD")) c.coalesce_add = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_COALESCE_BITS")) c.coalesce_bits = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_SHARE_PHI_SLOTS")) c.share_phi_slots = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_LOOSE_BOOL_EQ")) c.loose_bool_eq = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_PROTO_GLOBAL_STORE")) c.proto_global_store = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_PROTO_SETTER")) c.proto_setter_call = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_FORWARDER_NEW")) c.forwarder_new = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_TYPED_RELEARN")) c.typed_relearn = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_ENV_ALIAS")) c.env_alias = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_KEYED_OWN_DESC")) c.keyed_own_desc = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_WRAP_ADD")) c.wrap_add = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_FN_KEY_MEMO")) c.fn_key_memo = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_KEEP_NO_INLINE")) c.keep_no_inline = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_BOUND_SHORTCUT")) c.bound_shortcut = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_STR_ITER")) c.str_iter = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_RT_FINCOMPUTED")) c.rt_fincomputed = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_RT_PROPKEY")) c.rt_propkey = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_GENERIC_SET")) c.soft_generic_set = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_KEYED_MORE")) c.keyed_more = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_PUSHPOP")) c.inline_pushpop = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_PUSH_CHAIN")) c.push_chain_guard = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_LEAN_RESULT")) c.lean_result = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_ARRAY_CONST")) c.inline_array_const = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_ISFN_CONSTS")) c.isfn_consts = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_FUSENOT")) c.fuse_not = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_FUSE_TRUTHY")) c.fuse_truthy = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DIRECTSLOT")) c.direct_slots = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_BOOLPHIS")) c.bool_phis = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_NEW_PLAIN")) c.inline_new_plain = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_NATIVE_EFFECTS")) c.native_effects = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_GETTERS")) c.inline_getters = std::atoi(e) != 0;
        if (const char* e = std::getenv("QUANTA_OPT_INSTANCEOF")) c.inline_instanceof = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FRESH_BARRIER")) c.fresh_barrier = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INSTANCEOF_BOOL")) c.instanceof_bool = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_APPLY")) c.inline_apply = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STRICT_ANY")) c.strict_any = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_NEW")) c.inline_new = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_ENV")) c.inline_env = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_WARM_INLINED")) c.warm_inlined = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY_FACTS")) c.poly_facts = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_HOIST_FIELDS")) c.hoist_fields = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SPILL_CACHE")) c.spill_cache = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ATOM_EQ")) c.inline_atom_eq = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STR_BYTES")) c.inline_str_bytes = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STRICT_CONST")) c.strict_const = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ROOT_ENV")) c.root_env = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INDEXOF_TABLE")) c.indexof_table = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ROOT_CLOSURES")) c.root_closures = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_FROMCHARCODE")) c.inline_fromcharcode = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_KEYED_OWN")) c.keyed_own = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_ARROWS")) c.inline_arrows = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ROOT_BRANDS")) c.root_brands = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT_DENSE_INDEX")) c.rt_dense_index = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT_DENSE_STORE")) c.rt_dense_store = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_TRUTHY_STR_FIRST")) c.truthy_str_first = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SNAP_REUSE")) c.snap_reuse = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT_KEY_TRIM")) c.rt_key_trim = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ROOT_ENV_LAYOUT")) c.root_env_layout = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT_KEY_INT")) c.rt_key_int = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SHARED_EXITS")) c.shared_exits = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_NUM_STUB")) c.num_stub = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT_KEYIC_ONCE")) c.rt_keyic_once = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_STORES")) c.soft_stores = e[0] == '1';
        if (const char* e = std::getenv("QUANTA_OPT_RT_CONST_KEY")) c.rt_const_key = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_CONST_KEY_SHAPE")) c.const_key_shape = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_WIDE_MUL")) c.wide_mul = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_WIDE_PHIS")) c.wide_phis = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_EQ_BOXED")) c.eq_boxed = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STR_PREPARE")) c.str_prepare = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_RT_KEY_EARLY")) c.rt_key_early = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_STR_EQ4")) c.str_eq4 = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_TRUTHY_BITS")) c.truthy_bits = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_SOFT_KEYED")) c.soft_keyed = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_TYPEOF")) c.inline_typeof = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FRESH_ENV_EXT")) c.fresh_env_ext = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FN_ENV_NODES")) c.fn_env_nodes = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENV_LAYOUT")) c.env_layout = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_PROTO_BY_SHAPE")) c.proto_by_shape = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_DENSE_PREFIX")) c.dense_prefix = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_INLINE_CLOSURE")) c.inline_closure = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENV_SEEN")) c.env_seen = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENV_FN_KNOWN")) c.env_fn_known = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FRESH_LITERAL_BARRIER")) c.fresh_literal_barrier = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_NEW_ARRAY_ROOM")) c.new_array_room = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_ENV_CHAINS")) c.env_chains = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_ENV_HOPS")) c.env_hops = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_FRESH_ENV_BARRIER")) c.fresh_env_barrier = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_POLY_FALLBACK")) c.poly_fallback = e[0] != '0';
        if (const char* e = std::getenv("QUANTA_OPT_TINY")) c.tiny_insns = static_cast<uint32_t>(std::atoi(e));
        if (const char* e = std::getenv("QUANTA_OPT_VARS")) c.inline_vars = static_cast<uint32_t>(std::atoi(e));
    }
}


// A property of one object that a unit reads as a constant (a method of String.prototype, of a builtin namespace) is the unit's while the descriptor epoch stands. The epoch moves for any object's new descriptor, anywhere, so when it
// has moved the property itself is looked at: the same function still there means the unit goes on (and the cell takes the new epoch). Cells live as long as
// the thread: a unit that is dropped leaves its few words behind.
struct HeldPropertyGuard { uint64_t epoch; Object* holder; const std::string* key; uint64_t bits; };
inline HeldPropertyGuard* make_held_property_guard(uint64_t epoch, Object* holder, const std::string* key, const Value& value) {
    static thread_local std::deque<HeldPropertyGuard> cells;
    cells.push_back({epoch, holder, key, std::bit_cast<uint64_t>(value)});
    return &cells.back();
}
inline QUANTA_JIT_ABI uint64_t helper_held_property(HeldPropertyGuard* guard) noexcept {
    // Marked as held again, as the interpreter's cache marks it: only a marked value moves the epoch when it is assigned, and one assigned since it was
    // first held is not to be held at all.
    if (!guard->holder->note_descriptor_value_cached(*guard->key)) return 0;
    const PropertyDescriptor d = guard->holder->get_property_descriptor(*guard->key);
    if (!d.is_data_descriptor() || std::bit_cast<uint64_t>(d.get_value()) != guard->bits) return 0;
    guard->epoch = Object::descriptor_epoch();
    return 1;
}

// (Defined with the helpers below.)
inline void seed_call_env(Environment* e, const void* plan_p);

class Builder {
public:
    using Site = std::pair<const BytecodeChunk*, uint32_t>;
    // `no_inline`: call sites the caller has found not to be worth (or able to be) inlined, besides what the Avoid table says.
    explicit Builder(Graph& g, const std::set<Site>* no_inline = nullptr) : g_(g), no_inline_(no_inline) {
        if (g.chunk->ic_feedback) avoid_ = static_cast<const Avoid*>(g.chunk->ic_feedback->deopt.get());
    }

    // Decodes, builds the CFG for the region reachable from `entry_pcs`, constructs SSA, picks
    // representations. False (with g.why set) when the chunk is not something the tier takes.
    bool build(const std::vector<uint32_t>& entry_pcs, size_t max_insns);
    // The back half on its own: build() stops before finalize() when asked to, and finish() runs it (on the compile thread, with the Avoid it was given a copy of).
    void defer_finalize() { defer_finalize_ = true; }
    void set_avoid(const Avoid* a) { avoid_ = a; }
    bool finish() { finalize(); return g_.why == nullptr; }

private:
    Graph& g_;
    const std::set<Site>* no_inline_ = nullptr;
    int32_t cb_ = -1;              // block being built
    int32_t cf_ = 0;               // the function it belongs to
    Func& F() { return g_.funcs[cf_]; }
    const Func& F() const { return g_.funcs[cf_]; }
    int32_t cur_state_ = -1;
    uint32_t cur_pc_ = 0;
    bool state_valid_ = false;

    uint32_t u16(uint32_t at) const { return read_u16(F().chunk->code.data(), at); }
    int16_t i16(uint32_t at) const { return read_i16(F().chunk->code.data(), at); }

    bool fail(const char* why) { if (!g_.why) g_.why = why; return false; }

    // ---- graph plumbing ----
    int32_t new_block(uint32_t start, uint32_t end) {
        Block blk;
        blk.start_pc = start; blk.end_pc = end;
        blk.def.assign(g_.nvars, kUnset);
        g_.b.push_back(std::move(blk));
        return static_cast<int32_t>(g_.b.size() - 1);
    }
    int32_t add_node(int32_t blk, K op, Rep rep, int32_t a = -1, int32_t b = -1, uint32_t aux = 0, uint64_t imm = 0, int32_t c = -1) {
        Node nd;
        nd.op = op; nd.rep = rep; nd.a = a; nd.b = b; nd.c = c; nd.aux = aux; nd.imm = imm; nd.blk = blk;
        g_.n.push_back(std::move(nd));
        g_.repl.push_back(kNoRepl);
        return static_cast<int32_t>(g_.n.size() - 1);
    }
    int32_t emit_in(int32_t blk, K op, Rep rep, int32_t a = -1, int32_t b = -1, uint32_t aux = 0, uint64_t imm = 0, int32_t c = -1) {
        const int32_t id = add_node(blk, op, rep, a, b, aux, imm, c);
        g_.b[blk].nodes.push_back(id);
        return id;
    }
    int32_t emit(K op, Rep rep, int32_t a = -1, int32_t b = -1, uint32_t aux = 0, uint64_t imm = 0, int32_t c = -1) {
        return emit_in(cb_, op, rep, a, b, aux, imm, c);
    }
    int32_t resolve(int32_t id) const {
        while (id >= 0 && g_.repl[id] != kNoRepl) id = g_.repl[id];
        return id;
    }

    // ---- SSA construction (Braun et al.), with kMem as a first-class definition ----
    int32_t read_var(uint32_t v, int32_t blk);
    int32_t read_var_recursive(uint32_t v, int32_t blk);
    int32_t new_phi(uint32_t v, int32_t blk);
    int32_t add_phi_operands(uint32_t v, int32_t phi);
    int32_t try_remove_trivial(int32_t phi);
    void seal(int32_t blk);
    void write_var(uint32_t v, int32_t blk, int32_t def) { g_.b[blk].def[v] = def; var_writes_++; }
    // snapshot_at's last answer, good while no variable has been written since (the same block, function, pc and edge give the same state).
    uint64_t var_writes_ = 0;
    struct LastSnap { int32_t blk = -1, fi = -1, edge = 0, index = -1; uint32_t pc = 0; uint64_t writes = 0; } last_snap_;
    // A load of the variable from the register bank, made while the bank still held what it holds now: only then is
    // the variable's value "what is in memory". A light step rewrites the registers it produces, so a load made before
    // one (and copied into another variable since) says nothing about the bank any more -- hence the version.
    static constexpr uint64_t kAnyVersion = ~0ull;
    std::vector<uint64_t> memver_;
    bool is_own_load(uint32_t v, int32_t d) const {
        if (d < 0) return false;
        const Node& nd = g_.n[d];
        if (!((nd.op == K::LoadReg && nd.aux == v) || (nd.op == K::LoadAcc && v == g_.acc_var))) return false;
        return nd.imm == kAnyVersion || nd.imm == (v < memver_.size() ? memver_[v] : 0);
    }
    // A load of the variable itself is the memory state, whichever block made it.
    int32_t norm(uint32_t v, int32_t d) const {
        d = resolve(d);
        return is_own_load(v, d) ? kMem : d;
    }
    // The definition of `v` as an operand: loads it if it is the memory state.
    int32_t value(uint32_t v) {
        int32_t d = resolve(read_var(v, cb_));
        if (d == kMem && v > g_.acc_var) { if (config().log) std::fprintf(stderr, "[opt] inlined var %u (var_base %u, cf %d, params %u) read before set at pc %u\n", v, F().var_base, cf_, (unsigned)F().chunk->parameter_count, cur_pc_); fail("an inlined variable read before it was set"); return emit(K::ConstTagged, Rep::Tagged, -1, -1, 0, 0); }
        if (d == kMem) {
            d = (v == g_.acc_var) ? emit(K::LoadAcc, Rep::Tagged, -1, -1, 0, memver_[v]) : emit(K::LoadReg, Rep::Tagged, -1, -1, v, memver_[v]);
            write_var(v, cb_, d);
        }
        return d;
    }
    void set(uint32_t v, int32_t d) { write_var(v, cb_, d); state_valid_ = false; }

    // ---- deopt state ----
    int32_t snapshot_at(int32_t blk, int32_t fi, uint32_t pc, int32_t edge_var = -1);
    void compute_liveness();
    // Whether the variable (a global number) may still be read by the interpreter at `pc` of function `fi`.
    bool live_at_f(int32_t fi, uint32_t pc, uint32_t v) const {
        const Func& fn = g_.funcs[fi];
        const uint32_t lv = v - fn.var_base;
        if (pc >= fn.insn_at.size()) return true;      // not a pc of this function: assume it is live
        const int32_t i = fn.insn_at[pc];
        return i < 0 || (fn.live_before[static_cast<size_t>(i) * fn.live_words + (lv >> 6)] >> (lv & 63)) & 1;
    }
    bool live_at(uint32_t pc, uint32_t v) const { return live_at_f(cf_, pc, v); }
    // The variables a deoptimization at `pc` of function `fi` must write back: that function's live ones, and
    // at each enclosing function the ones live where it resumes after the call.
    void state_vars(int32_t fi, uint32_t pc, std::vector<uint32_t>& out) const {
        for (;;) {
            const Func& fn = g_.funcs[fi];
            // (The live set's bits, a word at a time: a large function has hundreds of registers and few of them live at a guard.)
            const int32_t at = pc < fn.insn_at.size() ? fn.insn_at[pc] : -1;
            if (at < 0) {
                for (uint32_t l = 0; l <= fn.nregs; l++) out.push_back(fn.var_base + l);
            } else {
                const uint64_t* lw = &fn.live_before[static_cast<size_t>(at) * fn.live_words];
                for (uint32_t w = 0; w < fn.live_words; w++)
                    for (uint64_t bits = lw[w]; bits; bits &= bits - 1) {
                        const uint32_t l = w * 64 + static_cast<uint32_t>(__builtin_ctzll(bits));
                        if (l <= fn.nregs) out.push_back(fn.var_base + l);
                    }
            }
            if (fn.parent < 0) break;
            out.push_back(static_cast<uint32_t>(fn.this_var));
            out.push_back(static_cast<uint32_t>(fn.fn_var));
            if (fn.env_var >= 0) out.push_back(static_cast<uint32_t>(fn.env_var));
            if (fn.cur_env_var >= 0) out.push_back(static_cast<uint32_t>(fn.cur_env_var));
            if (fn.args_var >= 0) for (uint32_t a = 0; a < fn.argc; a++) out.push_back(static_cast<uint32_t>(fn.args_var) + a);
            pc = fn.call_pc + fn.call_len;
            fi = fn.parent;
        }
    }
    int32_t snapshot() {
        if (!state_valid_) { cur_state_ = snapshot_at(cb_, cf_, cur_pc_); state_valid_ = true; }
        return cur_state_;
    }
    // ---- inlining ----
    bool inline_targets(int32_t fi, const Insn& in, std::vector<Function*>& out);
    bool ctor_plan(Function* fn, Graph::CtorPlan& plan, uint32_t& insns, bool make_desc);
    bool block_is_cold(int32_t fi, int32_t blk) const;
    bool native_call(const Insn& in);
    bool native_by_rules(Function* fn, int32_t callee_node, Function* check_fn, int32_t this_node, uint32_t start, uint32_t argc, const std::function<void()>& pre);
    void map_scopes(Func& fx);
    int scope_slot(Func& fx, uint32_t pc, const std::string* key);
    int typed_kind(uint32_t fb_pc) const;
    static bool typed_int32_kind(int kind) {
        using AT = TypedArrayBase::ArrayType;
        const auto t = static_cast<AT>(kind);
        return t == AT::INT8 || t == AT::UINT8 || t == AT::INT16 || t == AT::UINT16 || t == AT::INT32;
    }
    bool plain_keyed(uint32_t fb_pc) const;
    bool call_fn(const Insn& in);
    bool call_via(const Insn& in);
    bool call_fn_ok(int32_t fi, const Insn& in) const;
    bool numeric_arg(int32_t x) { const Node& nd = g_.n[resolve(x)]; return nd.rep != Rep::Bool && nd.rep != Rep::I32 && nd.op != K::ConstTagged; }
    bool inline_scan(const Function* fn, const BytecodeChunk& c, uint32_t& insns);
    bool expand_inline(int32_t blk, std::vector<int32_t>& added);
    bool inline_enter(const Insn& in, int32_t callee, bool& ended);
    bool inline_define(const Insn& in, int32_t ci, int32_t fv, bool guard);
    bool ctor_generic_ok(Function* fn, uint32_t& insns, Graph::CtorPlan* out = nullptr);
    bool resolve_forwarder(Function* fn, Object* proto, Graph::CtorPlan& plan);
    bool poly_dispatch(int32_t site, int32_t t, bool& ended);
    int32_t make_instance(int32_t fi, const Insn& call, Function* target, std::vector<int32_t>& added);
    int32_t inline_plain_getter(Function* getter, uint64_t receiver_word, int32_t obj, int32_t thisv);
    int32_t poly_of(int32_t fi, uint32_t pc) const {
        const auto& ps = g_.funcs[fi].polys;
        for (size_t k = 0; k < ps.size(); k++) if (ps[k].pc == pc) return static_cast<int32_t>(k);
        return -1;
    }
    int32_t site_of(int32_t fi, uint32_t pc) const {
        for (auto& [p, c] : g_.funcs[fi].sites) if (p == pc) return c;
        return -1;
    }
    // Whether `in` (a CallViaFunctionApply of function `fi`) is `f.apply(t, arguments)` with the frame's own arguments (the marker stored just before it), in an
    // inlined callee whose arguments the unit holds: then it is a call of f with those arguments.
    bool frame_apply(int32_t fi, const Insn& in) const {
        const Func& fn = g_.funcs[fi];
        if (fi == 0 || fn.args_var < 0 || !config().inline_apply) return false;
        const int32_t i = fn.insn_at[in.pc];
        if (i < 2) return false;
        const uint8_t* code = fn.chunk->code.data();
        const Insn& st = fn.insns[i - 1];
        const Insn& mk = fn.insns[i - 2];
        return static_cast<Op>(st.op) == Op::Star && static_cast<Op>(mk.op) == Op::LdaFrameArgsMarker && code[st.pc + 1] == static_cast<uint8_t>(code[in.pc + 2] + 1);
    }
    uint32_t inline_insns_ = 0, inline_vars_ = 0;
    struct IterPending { int32_t arr, idx; uint32_t pc, next_r; bool str = false; };
    std::unordered_map<int32_t, IterPending> iter_pending_;      // block -> what a for-of step before it leaves to be read when the loop goes on
    // The scope chain an inlined callee reads starts at its function's captured environment. A body that keeps no scope of
    // its own reads it directly; one that runs in an environment of its own with nothing bound in it has that empty scope
    // as the first hop, which is not there to count.
    // The read or write of entry `slot` (key `key`) of an enclosing scope of an inlined callee, `env` being that scope's node: when the scope the sample
    // function's chain has there was laid out by a seed plan that holds `key` in that entry, the node is wrapped in a test of that layout (K::CheckEnvLayout,
    // which value numbering shares between the reads of one scope and a loop takes out), and the access is told what the plan says of the entry (aux bits:
    // 18 the key is known, 19 initialized for good, 20 mutable). `sample`: that scope in the sample, or null.
    int32_t layout_tested(int32_t env, const Environment* sample, uint32_t slot, const std::string* key, uint32_t& aux) {
        if (!config().env_layout || !sample || (F().chunk->no_env_layout & 1)) return env;
        const uint32_t id = sample->layout_id();
        const Environment::LayoutRecord* rec = Environment::layout_record(id);
        if (!rec || slot >= rec->keys.size() || rec->keys[slot] != key) return env;
        const int32_t g = guarded(K::CheckEnvLayout, Rep::Tagged, env, -1, 0, id);
        g_.n[g].imm2 = reinterpret_cast<uint64_t>(&F().chunk->no_env_layout);
        aux |= 0x40000u | ((rec->flags[slot] & 1) ? 0x80000u : 0u) | ((rec->flags[slot] & 2) ? 0x100000u : 0u);
        return g;
    }
    // The root's scope `hops` steps out from the one its frame runs in, as nodes value numbering shares and a loop takes out (K::RootEnv, K::EnvHop), or -1
    // when the root's chunk has anything that changes which scope its frame runs in (a block or loop scope, a with, a direct eval, a try's saved scope).
    int root_env_ok_ = -1;
    int32_t root_env(uint32_t hops, bool pinned_ok = false) {
        if (cf_ != 0 || !config().root_env || !config().env_hops) return -1;
        if (root_env_ok_ < 0) {
            root_env_ok_ = 1;
            const BytecodeChunk& c = *F().chunk;
            for (uint32_t at = 0; at < c.code.size(); at += 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(c.code[at])))) {
                switch (static_cast<Op>(c.code[at])) {
                case Op::BindEnvLocals: if (at + 1 < c.code.size() && c.code[at + 1] != 0) root_env_ok_ = 0; break;
                case Op::EnterLoopEnv: case Op::AdvanceLoopEnv: case Op::ExitLoopEnv: case Op::SaveEnv: case Op::RestoreEnv: case Op::PopEnvSave:
                case Op::PushWithEnv: case Op::CallDirectEval: case Op::EnterParamEval: case Op::SetDirectEval: case Op::PushDisposeScope: case Op::DisposeScope:
                    root_env_ok_ = 0; break;
                default: break;
                }
                if (!root_env_ok_) break;
            }
        }
        if (!root_env_ok_) {
            // (The scope the frame runs in at this instruction, read here and nowhere else, for a closure the root makes: aux 1, which no pass shares or moves.)
            if (!pinned_ok || hops != 0) return -1;
            return guarded(K::RootEnv, Rep::Tagged, -1, -1, 1, 0);
        }
        int32_t env = guarded(K::RootEnv, Rep::Tagged, -1, -1, 0, 0);
        for (; hops > 0; hops--) env = guarded(K::EnvHop, Rep::Tagged, env, -1, 0, 0);
        return env;
    }
    // The scope `hops` steps out from the one the sample function closed over (F().fnp), or null.
    // The root's scope `hops` steps out from the one the activation the compile was asked from runs in (what K::RootEnv and its hops read), or null.
    const Environment* root_sample(uint32_t hops) const {
        if (!config().root_env_layout || !g_.frame || g_.frame->chunk != g_.chunk) return nullptr;
        const Environment* e = frame_lexical_env(const_cast<Frame&>(*g_.frame));
        for (; e && hops > 0; hops--) e = e->get_outer();
        return e;
    }
    const Environment* sample_scope(uint32_t hops) const {
        const Environment* e = F().fnp ? F().fnp->get_closure_environment() : nullptr;
        for (; e && hops > 0; hops--) e = e->get_outer();
        return e;
    }
    bool callee_env_hops(uint32_t& hops, bool deeper) const {
        if (!config().callee_env) return false;
        const BytecodeChunk& c = *F().chunk;
        if (!c.env_mode) return true;
        if (c.env && (!c.env->env_params.empty() || !c.env->env_locals.empty())) return false;
        if (!deeper || hops == 0) return false;
        hops--;
        return true;
    }
    // What the interpreter met at the site, never what a register holds as the unit is built: a dense array unless it recorded something else.
    bool dense_array_receiver(uint32_t fb_pc) const {
        const BytecodeChunk::IcFeedback* ic = F().chunk->ic_feedback.get();
        if (!ic) return true;
        const uint32_t kfi = read_u16(F().chunk->code.data(), fb_pc);
        const KeyedFeedback* kf = kfi < ic->keyed_feedback.size() ? ic->keyed_feedback[kfi].get() : nullptr;
        return !kf || !(kf->plain_elems || kf->other_receiver);
    }
    void begin_op(uint32_t pc) { cur_pc_ = pc; state_valid_ = false; }
    // A check of one of the global epochs. Its state is a copy marked edge_var -2: failing it only means the world
    // changed since the unit was built, so the unit is rebuilt (the epoch it checks is read again) instead of the
    // site being given up on.
    // (edge_var -4 instead: a guard of a global read split into guards and a slot read, see LdaLookup -- its failure turns the split off for the unit)
    void epoch_guard(uint32_t which, uint64_t value, int32_t evar = -2) {
        const int32_t id = emit(K::CheckEpoch, Rep::None, -1, -1, which, value);
        State s = g_.states[snapshot()];
        s.edge_var = evar;
        g_.states.push_back(std::move(s));
        g_.n[id].state = static_cast<int32_t>(g_.states.size() - 1);
    }

    // ---- typing helpers (builder time) ----
    // The value as an F64, or -1 when it can never be one (a boolean, a non-number constant).
    int32_t num(int32_t x);
    int32_t tagged(int32_t x);
    int32_t to_i32(int32_t x);
    int32_t boolean(int32_t x);
    int32_t const_of(const Value& v);
    // A value the unit may be compiled as (Object::fold_slot): a primitive with no cell, a function or an object (kept alive with the unit).
    static bool foldable(const Value& v) { return v.is_number() || v.is_boolean() || v.is_undefined() || v.is_null() || v.is_function() || v.is_object(); }
    int32_t const_kept(const Value& v) {
        if (v.is_function() || v.is_object()) {
            Object* o = v.is_function() ? static_cast<Object*>(v.as_function()) : v.as_object();
            if (std::find(g_.keep_objs.begin(), g_.keep_objs.end(), o) == g_.keep_objs.end()) g_.keep_objs.push_back(o);
        }
        return const_of(v);
    }
    // An own data property of an object the unit holds as a constant (a global function's static, `Strength.REQUIRED`): the value it holds now, under
    // the constant epoch (a store of another value into the slot moves it) and the descriptor epoch (the property removed or redefined); -1 otherwise.
    int32_t const_own(int32_t rcv, const FeedbackBody::Entry& e, const std::string* key);
    int32_t guarded(K op, Rep rep, int32_t a, int32_t b = -1, uint32_t aux = 0, uint64_t imm = 0, int32_t c = -1) {
        const int32_t id = emit(op, rep, a, b, aux, imm, c);
        g_.n[id].state = snapshot();
        g_.n[id].ofn = cf_;
        g_.n[id].opc = cur_pc_;
        if (op == K::CheckShape && aux == 0 && config().shape_facts) shape_facts_guard(imm);
        return id;
    }
    // A shape guard's companion: the facts of the shape (Shape::facts) that are off now, checked by a patched no-op that a change of them turns into a
    // deoptimization. While it holds, the guard says what every object of the shape has (its prototype, no descriptor map, nobody's prototype) as well.
    void shape_facts_guard(uint64_t word) {
        const uint64_t sw = word & ~uint64_t(JitObjectLayout::kShapeTypeMask);
        if (!sw) return;
        auto it = g_.shape_facts.find(sw);
        if (it == g_.shape_facts.end()) {
            const Shape* sh = reinterpret_cast<const Shape*>(sw);
            const uint8_t f = sh->facts();
            uint8_t deps = static_cast<uint8_t>(~f & (Shape::kFactDesc | Shape::kFactProto));
            if ((f & Shape::kFactHinted) && !(f & Shape::kFactMixed)) deps |= Shape::kFactMixed;
            it = g_.shape_facts.emplace(sw, std::pair<uint8_t, uint64_t>{deps, reinterpret_cast<uint64_t>(sh->proto_hint())}).first;
        }
        if (it->second.first) epoch_guard(5, sw | it->second.first);
    }

    // A runtime call, which can throw: in a chunk with try regions it keeps the state to write back, so that the handler finds the registers.
    int32_t runtime(int32_t a, int32_t b, uint32_t which, uint64_t imm) {
        return g_.root_handlers ? guarded(K::Rt, Rep::Tagged, a, b, which, imm) : emit(K::Rt, Rep::Tagged, a, b, which, imm);
    }

    void flush_all(int32_t live_pc = -1);
    bool setup_func(int32_t fi, size_t max_insns);
    size_t total_insns_ = 0;
    bool translate_block(int32_t blk);
    // True when handled natively; false means the caller steps the instruction.
    bool translate(const Insn& in, bool& ended);
    bool translate_fast(const Insn& in, bool& ended);
    bool loose_only_ = false;       // this `==` takes only the speculation on objects (its speculation on numbers failed): see TestEq
    bool generic_op(const Insn& in);
    bool avoided(uint32_t pc) const { return avoid_ && avoid_->pcs.count(pc); }
    bool soft() const { return avoid_ && avoid_->soft; }
    // Whether the arithmetic at `pc` of the function being translated has left the int32 range before.
    bool kept_double(uint32_t pc) const {
        if (!avoid_) return false;
        return cf_ == 0 ? avoid_->nonarrow.count(pc) != 0 : !avoid_->nonarrow_in.empty() && avoid_->nonarrow_in.count({g_.funcs[cf_].chunk, pc});
    }
    const Avoid* avoid_ = nullptr;
    bool defer_finalize_ = false;
    void step(const Insn& in, bool& ended);
    // What the unit does not do itself and an inlined callee can still have, as a call of the generic operation: a keyed read, a regular expression literal.
    // No registers to write back and read again.
    bool runtime_op(const Insn& in);

    void finalize();
    void complete_defs();
    bool frozen_ = false;      // SSA construction is over: nothing may create a phi any more
    void materialize_mem_operands();
    void remove_trivial_phis();
    void remove_dead_phis();
    void select_representations();
    // The type of what a register read at the entry of the unit held: a loop's entry frame, or -- for a whole function -- the call's arguments, read before anything
    // in the first block wrote them. Unknown where nothing is (the speculation that follows it is checked by the unit).
    EntryType entry_type(const Node& on) const {
        if (g_.entry_types.empty() || (on.op != K::LoadReg && on.op != K::LoadAcc)) return EntryType::Unknown;
        const Block& B = g_.b[on.blk];
        if (g_.fn_entry) {
            if (on.op != K::LoadReg || B.synthetic || B.start_pc != 0 || on.aux >= 256) return EntryType::Unknown;
        } else if (!B.synthetic || B.osr_pc != static_cast<int32_t>(g_.entry_pc)) return EntryType::Unknown;
        const size_t at = on.op == K::LoadAcc ? g_.entry_types.size() - 1 : on.aux;
        return at < g_.entry_types.size() ? g_.entry_types[at] : EntryType::Unknown;
    }
    void narrow_integers();
    void compute_ranges();
    void hoist_invariants();
    void apply_replacements();
    void lower();
    void eliminate_dead();
    void thread_bool_phis();
    void thread_same_conds();
    uint32_t thread_same_hits_ = 0;
    void split_branch_conds();
    void resolve_env_chains();
    void fold();
    void cse();
    void optimize() { fold(); cse(); fold(); }
    void split_butterflies();
    bool late_slots_ = false;
    std::vector<int32_t> compute_rpo();

    // Bytecode registers 0..nregs-1 plus the accumulator.
    uint32_t acc() const { return F().acc_var; }
};


// ===========================================================================
// Register liveness over the whole chunk
// ===========================================================================
//
// What the interpreter may still read of the register file at each instruction. An instruction the
// tier knows the operands of reads exactly those; anything else reads everything, which is what keeps
// the analysis safe -- an opcode's handler is free to look at any register, and a step runs one.
// Used to leave dead temporaries out of phis, out of entry guards and out of deoptimization states.

struct Effects {
    bool read_all = false;
    uint8_t nr = 0, nw = 0;
    uint16_t r[40], w[3];
    void rd(uint32_t v) { if (nr < 40) r[nr++] = static_cast<uint16_t>(v); else read_all = true; }
    void wr(uint32_t v) { w[nw++] = static_cast<uint16_t>(v); }
};

inline Effects op_effects(Op op, const uint8_t* code, uint32_t pc, uint32_t acc, uint32_t nregs) {
    Effects e;
    auto R = [&](uint32_t at) { e.rd(code[at]); };
    auto W = [&](uint32_t at) { e.wr(code[at]); };
    switch (op) {
    case Op::LdaConst: case Op::LdaZero: case Op::LdaSmi: case Op::LdaUndefined: case Op::LdaNull:
    case Op::LdaTrue: case Op::LdaFalse: case Op::LdaThis: case Op::LdaLookup: case Op::LdaEnvSlot:
        e.wr(acc); break;
    case Op::LdaEnvSlotAt: e.wr(acc); break;
    case Op::Ldar: R(pc + 1); e.wr(acc); break;
    case Op::Star: e.rd(acc); W(pc + 1); break;
    case Op::Mov: R(pc + 1); W(pc + 2); break;
    case Op::LdarStar: R(pc + 1); e.wr(acc); W(pc + 2); break;
    case Op::LdaSmiStar: e.wr(acc); W(pc + 2); break;
    case Op::LdaZeroStar: case Op::LdaThisStar: e.wr(acc); W(pc + 1); break;
    case Op::LdaConstStar: case Op::LdaLookupStar: e.wr(acc); W(pc + 3); break;
    case Op::LdaEnvSlotStar: e.wr(acc); W(pc + 4); break;
    case Op::LdarChecked: R(pc + 1); e.wr(acc); break;
    case Op::StarChecked: e.rd(acc); R(pc + 1); W(pc + 1); break;
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Exp:
    case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::Sar:
    case Op::TestEq: case Op::TestNe: case Op::TestStrictEq: case Op::TestStrictNe:
    case Op::TestLt: case Op::TestGt: case Op::TestLe: case Op::TestGe:
        R(pc + 1); e.rd(acc); e.wr(acc); break;
    case Op::Neg: case Op::LogicalNot: case Op::BitNot: case Op::ToNumber: case Op::ToNumeric: case Op::Inc: case Op::Dec:
        e.rd(acc); e.wr(acc); break;
    case Op::Jump: break;
    case Op::JumpIfTrue: case Op::JumpIfFalse: case Op::Return: case Op::JumpIfNullish: case Op::JumpIfNotNullish:
    case Op::JumpIfNotUndefined: case Op::JumpIfNotNumber: case Op::JumpIfNotInt32: e.rd(acc); break;
    case Op::GetNamed: R(pc + 1); e.wr(acc); break;
    case Op::GetNamedStar: R(pc + 1); e.wr(acc); W(pc + 6); break;
    case Op::SetNamed: R(pc + 1); e.rd(acc); break;
    case Op::GetKeyed: R(pc + 1); e.rd(acc); e.wr(acc); break;
    case Op::SetKeyed: R(pc + 1); R(pc + 2); e.rd(acc); break;
    case Op::StaEnvSlotAt: case Op::StaEnvSlot: case Op::StaEnvSlotInit: case Op::StaEnv: case Op::StaEnvInit: case Op::StaLookup:
    case Op::CheckObjectCoercible:
        e.rd(acc); break;
    case Op::LdaEnv: case Op::CreateClosure: case Op::CreateObject: case Op::CreateObjectT: case Op::CreateArray: case Op::CreateArrayConst: case Op::LdaTdz:
        e.wr(acc); break;
    case Op::LdaEnvStar: e.wr(acc); W(pc + 3); break;
    case Op::LdaTdzStar: e.wr(acc); W(pc + 1); break;
    case Op::TypeOf: case Op::ToPropertyKey: case Op::ToTemplateString: e.rd(acc); e.wr(acc); break;
    case Op::EnterLoopEnv: case Op::AdvanceLoopEnv: case Op::ExitLoopEnv: break;
    case Op::GetIterator: W(pc + 1); e.rd(acc); break;
    case Op::IteratorNextOrJump: R(pc + 1); R(pc + 2); W(pc + 2); e.wr(acc); break;      // (the accumulator is set only when the loop goes on; the translation refuses a loop whose exit reads it)
    case Op::DefineOwn: R(pc + 1); e.rd(acc); break;
    case Op::DefineElement: R(pc + 1); R(pc + 2); e.rd(acc); break;
    case Op::CheckLookupResolvable: e.wr(acc); break;
    case Op::CreateRegExp: case Op::LdaNewTarget: case Op::LdaArgLength: e.wr(acc); break;
    case Op::SetFunctionNameIfUnnamed: e.rd(acc); break;
    case Op::ToPropertyKeyStrict: case Op::LdaArgAt: e.rd(acc); e.wr(acc); break;
    case Op::FinalizeStaticProperty: case Op::IteratorClose: case Op::ObjectSpreadInto: R(pc + 1); e.rd(acc); break;
    case Op::FinalizeComputedProperty: case Op::FinalizeComputedAccessor: R(pc + 1); R(pc + 2); R(pc + 3); e.rd(acc); break;
    case Op::SaveEnv: case Op::PopEnvSave: case Op::DeclareFunction: break;
    case Op::ForInKeyPresent: R(pc + 1); R(pc + 2); R(pc + 3); e.wr(acc); break;
    case Op::SpreadInto: R(pc + 1); R(pc + 2); e.rd(acc); W(pc + 2); break;
    case Op::DeleteKeyed: R(pc + 1); e.rd(acc); e.wr(acc); break;
    case Op::DeleteNamed: R(pc + 1); e.wr(acc); break;
    case Op::GetSuper: e.wr(acc); break;
    case Op::StaLookupChecked: R(pc + 1); e.rd(acc); break;
    case Op::Call: {
        R(pc + 1);
        const uint32_t start = code[pc + 2], argc = code[pc + 3];
        for (uint32_t i = 0; i < argc; i++) e.rd(start + i);
        e.wr(acc);
        break;
    }
    case Op::Construct: {
        R(pc + 1);
        const uint32_t start = code[pc + 2], argc = code[pc + 3];
        for (uint32_t i = 0; i < argc; i++) e.rd(start + i);
        e.wr(acc);
        break;
    }
    case Op::CallResolved: {
        R(pc + 1); R(pc + 2);
        const uint32_t start = code[pc + 3], argc = code[pc + 4];
        for (uint32_t i = 0; i < argc; i++) e.rd(start + i);
        e.wr(acc);
        break;
    }
    default:
        e.read_all = true;
        break;
    }
    (void)nregs;
    return e;
}

inline std::mutex& live_cache_mutex() { static std::mutex m; return m; }
inline void Builder::compute_liveness() {
    const BytecodeChunk& c = *F().chunk;
    const uint8_t* code = c.code.data();
    const size_t n = F().insns.size();
    const uint32_t fvars = F().nregs + 1;
    const uint32_t words = (fvars + 63) / 64;
    F().live_words = words;
    // What an earlier build of a unit that reads this chunk found (it depends on the bytecode alone): a chunk is built into many units (as a root, a loop's,
    // an inlined callee of others) and a large one's fixed point is most of what reading it costs.
    if (config().live_cache && c.ic_feedback) {
        std::shared_ptr<const std::vector<uint64_t>> have;
        {
            std::lock_guard<std::mutex> lock(live_cache_mutex());
            if (c.ic_feedback->live_cache_regs == F().nregs) have = c.ic_feedback->live_cache;
        }
        if (have && have->size() == n * words) { F().live_before = *have; return; }
    }
    F().live_before.assign(n * words, 0);
    std::vector<Effects> eff(n);
    for (size_t i = 0; i < n; i++) eff[i] = op_effects(static_cast<Op>(F().insns[i].op), code, F().insns[i].pc, F().nregs, F().nregs);
    // Successors of an instruction: fall-through unless it ends a path, plus a branch target.
    auto succs = [&](size_t i, int32_t out[2]) {
        const Insn& in = F().insns[i];
        const Op op = static_cast<Op>(in.op);
        int k = 0;
        const int pos = branch_offset_pos(op);
        if (pos >= 0) {
            const int64_t t = static_cast<int64_t>(in.pc) + in.len + i16(in.pc + pos);
            if (t >= 0 && t < static_cast<int64_t>(c.code.size()) && F().insn_at[t] >= 0) out[k++] = F().insn_at[t];
        }
        if (op != Op::Jump && op != Op::Return && op != Op::Throw && i + 1 < n) out[k++] = static_cast<int32_t>(i + 1);
        return k;
    };
    // An instruction in a try region can throw into its handler before it has written anything: the handler's live registers are live before it.
    std::vector<int32_t> handler_of(n, -1);
    if (c.handlers) for (size_t i = 0; i < n; i++) {
        uint32_t best_width = UINT32_MAX;
        for (const auto& h : *c.handlers) {
            const uint32_t pc = F().insns[i].pc;
            if (pc < h.start_pc || pc >= h.end_pc || h.handler_pc >= c.code.size() || F().insn_at[h.handler_pc] < 0) continue;
            if (h.end_pc - h.start_pc < best_width) { best_width = h.end_pc - h.start_pc; handler_of[i] = F().insn_at[h.handler_pc]; }
        }
    }
    std::vector<uint64_t> tmp(words);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t ri = n; ri-- > 0;) {
            std::fill(tmp.begin(), tmp.end(), 0);
            int32_t sc[2];
            const int ns = succs(ri, sc);
            for (int k = 0; k < ns; k++)
                for (uint32_t w = 0; w < words; w++) tmp[w] |= F().live_before[static_cast<size_t>(sc[k]) * words + w];
            const Effects& e = eff[ri];
            if (!e.read_all) {
                for (uint8_t k = 0; k < e.nw; k++) tmp[e.w[k] >> 6] &= ~(1ull << (e.w[k] & 63));
                for (uint8_t k = 0; k < e.nr; k++) if (e.r[k] < fvars) tmp[e.r[k] >> 6] |= 1ull << (e.r[k] & 63);
            } else {
                for (uint32_t v = 0; v < fvars; v++) tmp[v >> 6] |= 1ull << (v & 63);
            }
            if (handler_of[ri] >= 0)
                for (uint32_t w = 0; w < words; w++) tmp[w] |= F().live_before[static_cast<size_t>(handler_of[ri]) * words + w];
            uint64_t* dst = &F().live_before[ri * words];
            for (uint32_t w = 0; w < words; w++)
                if (dst[w] != tmp[w]) { dst[w] = tmp[w]; changed = true; }
        }
    }
    if (config().live_cache && c.ic_feedback) {
        auto made = std::make_shared<const std::vector<uint64_t>>(F().live_before);
        std::lock_guard<std::mutex> lock(live_cache_mutex());
        c.ic_feedback->live_cache = std::move(made);
        c.ic_feedback->live_cache_regs = F().nregs;
    }
}

// ===========================================================================
// SSA construction
// ===========================================================================

inline int32_t Builder::new_phi(uint32_t v, int32_t blk) {
    if (frozen_) fail("phi created after construction");
    const int32_t id = add_node(blk, K::Phi, Rep::Tagged, -1, -1, v);
    auto& nodes = g_.b[blk].nodes;
    // Phis stay at the front, in creation order.
    size_t at = 0;
    while (at < nodes.size() && g_.n[nodes[at]].op == K::Phi) at++;
    nodes.insert(nodes.begin() + at, id);
    return id;
}

inline int32_t Builder::read_var(uint32_t v, int32_t blk) {
    const int32_t d = g_.b[blk].def[v];
    if (d != kUnset) return resolve(d);
    return resolve(read_var_recursive(v, blk));
}

inline int32_t Builder::read_var_recursive(uint32_t v, int32_t blk) {
    int32_t val;
    if (!g_.b[blk].sealed) {
        // Operands are filled in when the block seals (every predecessor has been built).
        val = new_phi(v, blk);
        g_.b[blk].incomplete.push_back({v, val});
    } else if (g_.b[blk].preds.empty()) {
        val = kMem;
    } else if (g_.b[blk].preds.size() == 1) {
        val = read_var(v, g_.b[blk].preds[0]);
    } else {
        val = new_phi(v, blk);
        write_var(v, blk, val);   // breaks cycles
        val = add_phi_operands(v, val);
    }
    write_var(v, blk, val);
    return val;
}

inline int32_t Builder::add_phi_operands(uint32_t v, int32_t phi) {
    const int32_t blk = g_.n[phi].blk;
    const size_t np = g_.b[blk].preds.size();
    for (size_t i = 0; i < np; i++) {
        const int32_t p = g_.b[blk].preds[i];
        const int32_t d = norm(v, read_var(v, p));
        g_.n[phi].ins.push_back(d);
    }
    return try_remove_trivial(phi);
}

inline int32_t Builder::try_remove_trivial(int32_t phi) {
    int32_t same = kUnset;
    for (int32_t op : g_.n[phi].ins) {
        op = resolve(op);
        if (op == same || op == phi) continue;
        if (same != kUnset) return phi;
        same = op;
    }
    if (same == kUnset) same = kMem;   // only itself: reads as memory
    if (same == kMem) {
        // Every path into the block has the variable in the register bank, so the phi is a load of
        // it. Uses that already name the phi resolve to this load; it goes right after the phis, so
        // it runs before anything in the block that could change the bank.
        const uint32_t v = g_.n[phi].aux;
        const int32_t blk = g_.n[phi].blk;
        same = add_node(blk, v == g_.acc_var ? K::LoadAcc : K::LoadReg, Rep::Tagged, -1, -1, v, memver_[v]);
        auto& nodes = g_.b[blk].nodes;
        size_t at = 0;
        while (at < nodes.size() && g_.n[nodes[at]].op == K::Phi) at++;
        nodes.insert(nodes.begin() + at, same);
    }
    g_.repl[phi] = same;
    g_.n[phi].dead = true;
    return same;
}

inline void Builder::seal(int32_t blk) {
    std::vector<std::pair<uint32_t, int32_t>> pending = std::move(g_.b[blk].incomplete);
    g_.b[blk].incomplete.clear();
    g_.b[blk].sealed = true;
    for (auto& [v, phi] : pending) {
        if (g_.n[phi].dead) continue;
        add_phi_operands(v, phi);
    }
}

inline int32_t Builder::snapshot_at(int32_t blk, int32_t fi, uint32_t pc, int32_t edge_var) {
    // A callee whose every guard can leave through the call itself (it has done nothing observable yet).
    if (g_.funcs[fi].leaf && g_.funcs[fi].entry_state >= 0) return g_.funcs[fi].entry_state;
    if (config().snap_reuse && last_snap_.blk == blk && last_snap_.fi == fi && last_snap_.pc == pc && last_snap_.edge == edge_var && last_snap_.writes == var_writes_ &&
        last_snap_.index >= 0 && last_snap_.index + 1 == static_cast<int32_t>(g_.states.size()))
        return last_snap_.index;
    State s;
    s.func = fi;
    s.pc = pc;
    s.edge_var = edge_var;
    std::vector<uint32_t> vars;
    state_vars(fi, pc, vars);        // the variables the interpreter may read: the rest need no write-back
    for (uint32_t v : vars) {
        const int32_t d = resolve(read_var(v, blk));
        if (d == kMem || is_own_load(v, d)) continue;
        s.defs.push_back({v, d});
    }
    if (!g_.states.empty() && g_.states.back().func == s.func && g_.states.back().pc == s.pc && g_.states.back().edge_var == s.edge_var && g_.states.back().defs == s.defs) {
        last_snap_ = {blk, fi, edge_var, static_cast<int32_t>(g_.states.size() - 1), pc, var_writes_};
        return static_cast<int32_t>(g_.states.size() - 1);
    }
    g_.states.push_back(std::move(s));
    last_snap_ = {blk, fi, edge_var, static_cast<int32_t>(g_.states.size() - 1), pc, var_writes_};
    return static_cast<int32_t>(g_.states.size() - 1);
}

// ===========================================================================
// Typing helpers
// ===========================================================================

inline int32_t Builder::const_own(int32_t rcv, const FeedbackBody::Entry& e, const std::string* key) {
    if (!config().const_props || e.is_accessor || (e.word & FeedbackBody::Entry::kSlow)) return -1;
    const Node& rn = g_.n[resolve(rcv)];
    if (rn.op != K::ConstTagged) return -1;
    Value rv;
    std::memcpy(&rv, &rn.imm, 8);
    Object* ro = rv.is_function() ? static_cast<Object*>(rv.as_function()) : rv.is_object() ? rv.as_object() : nullptr;
    if (!ro || ro->raw_shape_word() != e.word || !ro->get_shape()) return -1;
    const Value* sp = ro->get_shape_slot_unchecked(e.slot_index);
    if (!sp || !foldable(*sp) || (ro->has_any_descriptor_override() && (!key || ro->has_descriptor_override(*key)))) return -1;
    const Value sv = *sp;
    if (!Object::fold_slot(ro, e.slot_index)) return -1;
    epoch_guard(1, Object::descriptor_epoch());
    epoch_guard(4, Object::const_epoch());
    return const_kept(sv);
}

inline int32_t Builder::const_of(const Value& v) {
    if (v.is_number()) {
        const double d = v.as_number();
        uint64_t bits;
        std::memcpy(&bits, &d, 8);
        return emit(K::ConstF64, Rep::F64, -1, -1, 0, bits);
    }
    if (v.is_boolean()) return emit(K::ConstBool, Rep::Bool, -1, -1, 0, v.as_boolean() ? 1 : 0);
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    return emit(K::ConstTagged, Rep::Tagged, -1, -1, 0, bits);
}

inline int32_t Builder::num(int32_t x) {
    x = resolve(x);
    const Node& nd = g_.n[x];
    if (nd.rep == Rep::F64) return x;
    if (nd.rep == Rep::Bool || nd.rep == Rep::I32) return -1;
    if (nd.op == K::ConstTagged) return -1;   // undefined, null, a string...: not a number
    return guarded(K::ToNum, Rep::F64, x);
}

// ToInt32 of a double that was made from an int32 (or a uint32: the same 32 bits) is that integer: no conversion back and no check.
inline int32_t Builder::to_i32(int32_t x) {
    const int32_t r = resolve(x);
    if (r >= 0 && (g_.n[r].op == K::I32ToF64 || g_.n[r].op == K::U32ToF64) && g_.n[resolve(g_.n[r].a)].rep == Rep::I32) return resolve(g_.n[r].a);
    return guarded(K::ToI32, Rep::I32, x);
}

inline int32_t Builder::tagged(int32_t x) {
    x = resolve(x);
    if (g_.n[x].rep == Rep::Tagged && g_.n[x].op != K::Phi) return x;
    return emit(K::ToTagged, Rep::Tagged, x);
}

inline int32_t Builder::boolean(int32_t x) {
    x = resolve(x);
    if (g_.n[x].rep == Rep::Bool) return x;
    return emit(K::ToBool, Rep::Bool, x);
}

// ===========================================================================
// Builder
// ===========================================================================

inline void Builder::flush_all(int32_t live_pc) {
    for (uint32_t v = 0; v <= g_.acc_var; v++) {         // only the root has a register bank to write back to
        const int32_t d = resolve(read_var(v, cb_));
        if (d == kMem) continue;
        if (!is_own_load(v, d) && (live_pc < 0 || live_at(static_cast<uint32_t>(live_pc), v))) {
            const int32_t t = tagged(d);
            if (v == g_.acc_var) emit(K::StoreAcc, Rep::None, t);
            else emit(K::StoreReg, Rep::None, t, -1, v);
        }
        write_var(v, cb_, kMem);
    }
    state_valid_ = false;
}

inline void Builder::step(const Insn& in, bool& ended) {
    const Op op = static_cast<Op>(in.op);
    const int pos = branch_offset_pos(op);
    // An instruction whose registers are all known (op_effects) is a light step: only what it reads is written back,
    // and the other values stay in the unit's registers across it; what it writes is read from the bank afterwards.
    // One that may leave the unit's road (a branch, or an exception in a chunk with try regions) writes back what it writes
    // too, so that the bank is right whichever way it goes, and in a try region it keeps the state to write back the rest of.
    const uint32_t next_pc = in.pc + in.len;
    const int64_t target_pc = pos >= 0 ? static_cast<int64_t>(in.pc) + in.len + i16(in.pc + pos) : -1;
    Effects eff;
    bool light = false;
    if (config().light && cf_ == 0 && !F().no_light && op != Op::Throw && op != Op::Return) {
        eff = op_effects(op, F().chunk->code.data(), in.pc, F().nregs, F().nregs);
        light = !eff.read_all;
    }
    // (A handler that starts where the instruction goes on anyway cannot be told apart from it by the pc.)
    if (light && F().handlers)
        for (const HandlerEntry& h : *F().chunk->handlers)
            if (h.handler_pc == next_pc || static_cast<int64_t>(h.handler_pc) == target_pc) light = false;
    int32_t leave_state = -1;
    if (light) {
        auto write_back = [&](uint32_t v) {
            const int32_t d = resolve(read_var(v, cb_));
            if (d == kMem || is_own_load(v, d)) return;
            const int32_t t = tagged(d);
            if (v == g_.acc_var) emit(K::StoreAcc, Rep::None, t);
            else emit(K::StoreReg, Rep::None, t, -1, v);
        };
        for (uint8_t k = 0; k < eff.nr; k++) write_back(eff.r[k]);
        if (pos >= 0 || F().handlers)
            for (uint8_t k = 0; k < eff.nw; k++) write_back(eff.w[k]);
        if (F().handlers) {
            State st = g_.states[snapshot()];
            auto replaced = [&](const std::pair<uint32_t, int32_t>& def) {
                if (def.first == g_.acc_var) return true;      // (the handler finds the exception there)
                for (uint8_t k = 0; k < eff.nw; k++) if (eff.w[k] == def.first) return true;
                return false;
            };
            st.defs.erase(std::remove_if(st.defs.begin(), st.defs.end(), replaced), st.defs.end());
            g_.states.push_back(std::move(st));
            leave_state = static_cast<int32_t>(g_.states.size() - 1);
        }
    } else {
        flush_all(in.pc);       // what the interpreter may still read at this instruction
    }
    const int32_t s = emit(K::Step, Rep::I32, -1, -1, in.pc, pos >= 0 ? static_cast<uint64_t>(target_pc) : kNoPc);
    g_.n[s].light = light;
    if (light) {
        for (uint8_t k = 0; k < eff.nw; k++) { write_var(eff.w[k], cb_, kMem); memver_[eff.w[k]]++; }
        state_valid_ = false;
    }
    Block& B = g_.b[cb_];
    if (op == Op::Throw) {
        // Nothing falls out of this: the step always leaves.
        emit(K::StepExit, Rep::None, s, -1, 0, kNoPc);
        B.term.kind = T::Exit;
        ended = true;
        return;
    }
    if (pos >= 0) {
        if (leave_state >= 0) g_.n[emit(K::StepExit, Rep::None, s, -1, static_cast<uint32_t>(target_pc) + 1, next_pc)].state = leave_state;
        B.term.kind = T::StepBranch;
        B.term.cond = s;
        B.term.tpc = static_cast<uint32_t>(target_pc);
        B.term.fpc = next_pc;
        B.term.t = B.succs[0];
        B.term.f = B.succs[1];
        ended = true;
        return;
    }
    const int32_t leave = emit(K::StepExit, Rep::None, s, -1, 0, next_pc);
    g_.n[leave].state = leave_state;
}

// ===========================================================================
// Translation of the opcodes the tier handles itself
// ===========================================================================

// What the tier cannot compile to machine code it still does not have to step: the interpreter's own generic operations
// (rt_*) are called with the operands as values, so the unit keeps what it knows about its variables.
// What a body run in the other strictness than the unit's context may not have compiled: the instructions whose runtime road asks the context whether a failed
// store throws (a binding by name or in an environment: a read-only one, an unresolvable one; a delete; a store into a super or private name).
inline bool mixed_strict_sensitive(Op op) {
    switch (op) {
    case Op::StaEnv: case Op::StaEnvSlot: case Op::StaEnvSlotAt: case Op::StaLookup: case Op::StaLookupChecked: case Op::CheckLookupResolvable:
    case Op::DeleteNamed: case Op::DeleteKeyed: case Op::DeleteLookup: case Op::SetSuper: case Op::SetSuperKeyed: case Op::SetPrivate: case Op::SetPrivateWide:
        return true;
    default:
        return false;
    }
}
// A callee of the other strictness is inlined only when none of its instructions is one of those (the stores by name and element it has are compiled as guarded
// ones, or it is not inlined after all: see translate).
inline bool mixed_strict_ok(const BytecodeChunk& c) {
    if (c.needs_arguments || c.env_mode) return false;
    for (uint32_t at = 0; at < c.code.size(); at += 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(c.code[at]))))
        if (mixed_strict_sensitive(static_cast<Op>(c.code[at]))) return false;
    return true;
}

inline bool Builder::runtime_op(const Insn& in) {
    if (static_cast<Op>(in.op) == Op::CreateRegExp) {
        const uint8_t* code = F().chunk->code.data();
        const uint32_t pat = read_u16(code, in.pc + 1), flg = read_u16(code, in.pc + 3);
        if (cf_ == 0 || !config().rt || pat >= F().chunk->names.size() || flg >= F().chunk->names.size()) return false;   // (the root steps it: the same work)
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->name = F().chunk->names[pat];
        d->flags = F().chunk->names[flg];
        for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) d->pc = g_.funcs[k].call_pc;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        set(F().acc_var, runtime(-1, -1, kRtRegExp, reinterpret_cast<uint64_t>(dp)));
        return true;
    }
    if (static_cast<Op>(in.op) != Op::GetKeyed || !(config().rt_mask & 16)) return false;
    const uint8_t* code = F().chunk->code.data();
    const uint32_t pc = in.pc, rcv = F().var_base + code[pc + 1];
    const uint32_t kfi = read_u16(code, pc + 2);
    if (rcv >= F().acc_var || !F().chunk->ic_feedback || kfi >= F().chunk->ic_feedback->keyed_feedback.size()) return false;
    BytecodeChunk::IcFeedback& ic = *F().chunk->ic_feedback;
    // `F[key]` where the site has only ever read one key, an own property in F's descriptor map (`String[k]` of String.fromCharCode, every builtin namespace
    // function): the key checked by its bytes, F by identity, and the value a constant while the descriptor epoch holds, as GetNamed reads such a property.
    // A call of it is then a call of a known native.
    if (const KeyedFeedback* kf = ic.keyed(kfi); config().keyed_own_desc && kf && kf->count == 0 && !kf->mega && !kf->named_reads_mega && kf->named_reads.size() == 1 &&
        keyic_layout().on && !(cf_ == 0 ? avoided(pc) : (avoid_ && avoid_->generic_in.count({F().chunk, pc}))) && g_.n[resolve(value(rcv))].rep == Rep::Tagged) {
        const auto& nr = *kf->named_reads[0];
        const FeedbackBody* nb = nr.slot.peek();
        if (nb && !nr.key.empty() && nr.key.size() <= 16 && nb->count == 0 && nb->own_desc_receiver() && nb->own_desc_epoch() == Object::descriptor_epoch()) {
            Object* r = nb->own_desc_receiver();
            const Value rv = r->get_type() == Object::ObjectType::Function ? Value(static_cast<Function*>(r)) : Value(r);
            const Node& rn = g_.n[resolve(value(rcv))];
            if (rn.op != K::ConstTagged || rn.imm == std::bit_cast<uint64_t>(rv)) {
                Graph::KeyBytes kb{static_cast<uint32_t>(nr.key.size()), 0, 0};
                keyed_key_words(nr.key.data(), nr.key.size(), kb.q1, kb.q2);
                g_.keys.push_back(kb);
                guarded(K::CheckKey, Rep::None, tagged(value(F().acc_var)), -1, static_cast<uint32_t>(g_.keys.size() - 1));
                if (rn.op != K::ConstTagged) guarded(K::CheckBits, Rep::None, tagged(value(rcv)), -1, 0, std::bit_cast<uint64_t>(rv));
                epoch_guard(2, reinterpret_cast<uint64_t>(make_held_property_guard(nb->own_desc_epoch(), r, &nr.key, nb->own_desc_value())));
                set(F().acc_var, const_of(nb->own_desc_value()));
                return true;
            }
        }
    }
    // `obj[key]` where the site has only ever read one key, found on the receiver's prototype chain (`F[name]` of a method, `fn[CALL]`): the key is checked by
    // its bytes and the property read as GetNamed reads an inherited one, under the receiver's shape and prototype and the epochs.
    if (const KeyedFeedback* kf = ic.keyed(kfi); kf && kf->count == 0 && !kf->mega && !kf->named_reads_mega && kf->named_reads.size() == 1 && keyic_layout().on &&
        !(cf_ == 0 ? avoided(pc) : (avoid_ && avoid_->generic_in.count({F().chunk, pc}))) && [&] { const Node& nd = g_.n[resolve(value(rcv))]; if (nd.rep != Rep::Tagged) return false; if (nd.op != K::ConstTagged) return true; const Value cv = std::bit_cast<Value>(nd.imm);
            // (a known object whose own properties have descriptors fails the shape guard every time: its read stays the runtime's)
            return (cv.is_object() || cv.is_function()) && !cv.as_object()->has_any_descriptor_override(); }()) {
        const auto& nr = *kf->named_reads[0];
        const FeedbackBody* nb = nr.slot.peek();
        const FeedbackBody::ProtoEntry* inh = nullptr;
        if (nb && !nr.key.empty() && nr.key.size() <= 16 && nb->count == 0 && !nb->mega && !nb->proto_mega && nb->proto_count == 1) {
            const FeedbackBody::ProtoEntry& pe = nb->proto_entries[0];
            if (!pe.is_getter && !pe.absent && !pe.is_setter && pe.receiver_word && pe.prototype && pe.proto_epoch == Object::proto_epoch() &&
                (pe.from_descriptor ? pe.desc_epoch == Object::descriptor_epoch() : pe.holder != nullptr))
                inh = &pe;
        }
        if (inh) {
            const Node& rn = g_.n[resolve(value(rcv))];
            if (rn.op == K::ConstTagged && std::bit_cast<Value>(rn.imm).as_object()->raw_shape_word() != inh->receiver_word) inh = nullptr;     // (a known receiver of another shape)
        }
        if (inh && config().log) {
            const Node& rn = g_.n[resolve(value(rcv))];
            std::fprintf(stderr, "[opt] keyed inherited \"%s\" pc %u kfi %u recv word %llx const %d", nr.key.c_str(), pc, kfi, (unsigned long long)inh->receiver_word, rn.op == K::ConstTagged);
            if (rn.op == K::ConstTagged) std::fprintf(stderr, " const word %llx", (unsigned long long)std::bit_cast<Value>(rn.imm).as_object()->raw_shape_word());
            std::fprintf(stderr, "\n");
        }
        if (inh) {
            Graph::KeyBytes kb{static_cast<uint32_t>(nr.key.size()), 0, 0};
            keyed_key_words(nr.key.data(), nr.key.size(), kb.q1, kb.q2);
            g_.keys.push_back(kb);
            guarded(K::CheckKey, Rep::None, tagged(value(F().acc_var)), -1, static_cast<uint32_t>(g_.keys.size() - 1));
            const bool fnrecv = (inh->receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
            const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, fnrecv ? 3 : 0);
            guarded(K::CheckShape, Rep::None, obj, -1, 0, inh->receiver_word);
            guarded(K::CheckProto, Rep::None, obj, -1, 0, reinterpret_cast<uint64_t>(inh->prototype));
            epoch_guard(0, inh->proto_epoch);
            int32_t v;
            if (inh->from_descriptor) {
                epoch_guard(1, inh->desc_epoch);
                v = const_of(inh->cached_value);
            } else if (const Value* hv = config().const_method ? held_method(inh->holder, inh->slot_index) : nullptr) {
                v = const_of(*hv);
            } else {
                v = emit(K::LoadHolder, Rep::Tagged, -1, -1, inh->slot_index, reinterpret_cast<uint64_t>(inh->holder));
            }
            set(F().acc_var, v);
            return true;
        }
    }
    // `obj["name"]` with the name known here (a literal the compiler left keyed, a decoder's answer folded to a constant): the site's own-property entries
    // for that name are what a GetNamed site of it would hold, so the read is GetNamed's: the shape checked against the one or few it has seen, and the slot
    // loaded. (Not for a shape some object of which has had a descriptor map: that object's guard would fail every time.)
    if (config().const_key_shape && !(cf_ == 0 ? avoided(pc) : (avoid_ && avoid_->generic_in.count({F().chunk, pc})))) {
        const Node& kn = g_.n[resolve(value(F().acc_var))];
        const KeyedFeedback* kf = ic.keyed(kfi);
        uint32_t idx_unused;
        if (kn.op == K::ConstTagged && kf && !kf->mega && kf->count > 0 && [&] { const Node& nd = g_.n[resolve(value(rcv))]; if (nd.rep != Rep::Tagged) return false; if (nd.op != K::ConstTagged) return true; const Value cv = std::bit_cast<Value>(nd.imm); return cv.is_object() || cv.is_function(); }()) {
            const Value kv = std::bit_cast<Value>(kn.imm);
            if (kv.is_string() && !kv.as_string()->is_link() && !array_index_key(kv, idx_unused)) {
                const std::string& kstr = kv.as_string()->str();
                Graph::Poly p;
                bool ok = true;
                for (uint8_t i = 0; i < kf->count && ok; i++) {
                    const KeyedFeedback::Entry& e = kf->entries[i];
                    if (e.key != kstr) continue;
                    if (e.type != static_cast<uint8_t>(Object::ObjectType::Ordinary) || !e.shape || p.n == 4 || (e.shape->facts() & Shape::kFactDesc)) { ok = false; break; }
                    p.word[p.n] = reinterpret_cast<uint64_t>(e.shape) | e.type;
                    p.slot[p.n] = e.slot_index;
                    p.n++;
                }
                if (ok && p.n >= 1) {
                    const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, 0);
                    int32_t v;
                    if (p.n == 1) {
                        guarded(K::CheckShape, Rep::None, obj, -1, 0, p.word[0]);
                        v = emit(K::LoadSlot, Rep::Tagged, obj, -1, p.slot[0]);
                    } else {
                        if (config().shape_facts) for (uint8_t k = 0; k < p.n; k++) shape_facts_guard(p.word[k]);
                        g_.polys.push_back(p);
                        v = guarded(K::LoadPoly, Rep::Tagged, obj, -1, static_cast<uint32_t>(g_.polys.size() - 1));
                    }
                    set(F().acc_var, v);
                    return true;
                }
            }
        }
    }
    auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
    d->owner = F().gbody ? F().gbody : (F().fnp ? F().fnp : (g_.frame ? g_.frame->owner : nullptr));
    d->kf = ic.keyed(kfi);
    d->pc = pc;
    for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) d->pc = g_.funcs[k].call_pc;   // (an error is placed at the root's call)
    JitCode::OptUnit::RtDesc* dp = d.get();
    g_.rtdescs.push_back(std::move(d));
    const int32_t kraw = resolve(value(F().acc_var));
    const int32_t rt = runtime(tagged(value(rcv)), tagged(value(F().acc_var)), kRtGetKeyed, reinterpret_cast<uint64_t>(dp));
    // A key made from an int32 (`a[i]` in a loop): the integer goes along as the third operand, and the element read's way tests and uses it as it is,
    // instead of converting the boxed double back.
    if (config().rt_key_int && kraw >= 0 && g_.n[kraw].op == K::I32ToF64 && g_.n[kraw].a >= 0 && g_.n[resolve(g_.n[kraw].a)].rep == Rep::I32)
        g_.n[rt].c = resolve(g_.n[kraw].a);
    set(F().acc_var, rt);
    return true;
}

inline bool Builder::translate(const Insn& in, bool& ended) {
    if (F().mixed_strict && mixed_strict_sensitive(static_cast<Op>(in.op))) return false;
    if (translate_fast(in, ended)) return true;
    return config().rt && generic_op(in);
}

// Which block scope each instruction runs in, by walking the code in order (the scopes nest as the code does; a name looked up in the wrong one is told by the
// key check at run time).
inline void Builder::map_scopes(Func& fx) {
    fx.scope_of.assign(fx.insns.size(), -1);
    std::vector<int16_t> st;
    for (size_t k = 0; k < fx.insns.size(); k++) {
        fx.scope_of[k] = st.empty() ? int16_t(-1) : st.back();
        const Op o = static_cast<Op>(fx.insns[k].op);
        if (o == Op::EnterLoopEnv) st.push_back(static_cast<int16_t>(read_u16(fx.chunk->code.data(), fx.insns[k].pc + 1)));
        else if (o == Op::ExitLoopEnv && !st.empty()) st.pop_back();
    }
}

// The entry of `key` in the scope the instruction at `pc` runs in, as the compiler laid that scope's names out, or -1. Whoever uses it compares the entry's key.
inline int Builder::scope_slot(Func& fx, uint32_t pc, const std::string* key) {
    if (!fx.chunk->env) return -1;
    if (fx.scope_of.empty()) map_scopes(fx);
    const int32_t sc = fx.scope_of[fx.insn_at[pc]];
    if (sc >= 0) {
        const auto& keys = loop_env_keys_for(*fx.chunk, static_cast<uint16_t>(sc));
        for (size_t i = 0; i < keys.size() && i < JitEnvLayout::kMaxSlots; i++) if (keys[i] == key) return static_cast<int>(i);
    } else {
        const auto& plan = fx.chunk->env->env_seed_plan;
        for (size_t i = 0; i < plan.size() && i < JitEnvLayout::kMaxSlots; i++) if (plan[i].key == key) return static_cast<int>(i);
    }
    return -1;
}

inline bool Builder::translate_fast(const Insn& in, bool& ended) {
    const uint8_t* code = F().chunk->code.data();
    const Op op = static_cast<Op>(in.op);
    const uint32_t pc = in.pc;
    // (A site the dense-array guards kept failing at is a step, unless the interpreter has met the plain-element road there: that is compiled for what it is.)
    const bool plain_site = (op == Op::GetKeyed && plain_keyed(pc + 2)) || (op == Op::SetKeyed && plain_keyed(pc + 3));
    // (An element access whose dense-array guard failed and whose site has met a typed array since -- a site nobody had run when the unit was made reads as a
    // dense array's -- is made for the typed array the next time, unless that speculation failed as well.)
    const bool typed_site = config().typed_relearn && cf_ == 0 && (op == Op::GetKeyed || op == Op::SetKeyed) && typed_kind(pc + (op == Op::GetKeyed ? 2 : 3)) >= 0 &&
                            !(avoid_ && avoid_->typed_failed.count(pc));
    const bool generic_here = cf_ != 0 && avoid_ && !avoid_->generic_in.empty() && avoid_->generic_in.count({F().chunk, pc});
    // A lookup whose cached entry keeps failing is read by name rather than left to a step, if the name is a declarative binding.
    if ((op == Op::LdaLookup || op == Op::LdaLookupStar) && ((cf_ == 0 && avoided(pc)) || generic_here)) {
        const uint32_t nidx = u16(pc + 1);
        const bool fused = op == Op::LdaLookupStar;
        const uint32_t dst = fused ? F().var_base + code[pc + 3] : 0;
        Environment* sample = cf_ == 0 ? (g_.frame ? g_.frame->current_lexical_env : nullptr) : (F().fnp ? F().fnp->get_closure_environment() : nullptr);
        Value seen;
        if (sample && nidx < F().chunk->names.size() && (!fused || dst < F().acc_var) && sample->try_read_declarative_chain(F().chunk->names[nidx], seen)) {
            int32_t scope = -1;
            if (cf_ != 0) scope = F().cur_env_var >= 0 ? tagged(value(static_cast<uint32_t>(F().cur_env_var))) : guarded(K::FnEnv, Rep::Tagged, tagged(value(static_cast<uint32_t>(F().fn_var))), -1, 0, 0);
            const int32_t v = guarded(K::LoadEnvName, Rep::Tagged, scope, -1, 0, reinterpret_cast<uint64_t>(F().chunk->names[nidx]));
            set(acc(), v);
            if (fused) set(dst, v);
            return true;
        }
    }
    // `obj[k] = v` with no element store to speculate on (a string key seen, or the speculation failed) goes through the runtime store, which assumes nothing.
    const bool can_generic_set = op == Op::SetKeyed && (config().rt_mask & 8) && !F().ctor && !F().mixed_strict && F().chunk->ic_feedback && u16(pc + 3) < F().chunk->ic_feedback->keyed_feedback.size();
    bool generic_keyed_set = false;
    if (can_generic_set) {
        const KeyedFeedback* kfb = F().chunk->ic_feedback->keyed(u16(pc + 3));
        const bool named_seen = kfb && (kfb->count || kfb->transition_count || kfb->mega || kfb->transition_mega);
        const bool element_seen = kfb && (kfb->elem_kind || kfb->plain_elems || dense_array_receiver(pc + 3) || plain_keyed(pc + 3));
        if ((cf_ == 0 && avoided(pc)) || generic_here || (named_seen && !element_seen)) generic_keyed_set = true;
    }
    // (A `==` whose speculation on numbers failed is speculated on objects next, unless that failed too: TestEq.)
    loose_only_ = (op == Op::TestEq || op == Op::TestNe) && config().loose_obj_eq && ((cf_ == 0 && avoided(pc)) || generic_here) &&
                  !(avoid_ && avoid_->loose_failed.count({F().chunk, pc}));
    if (cf_ == 0 && avoided(pc) && !plain_site && !typed_site && !generic_keyed_set && !loose_only_) { if (config().log) std::fprintf(stderr, "[opt] pc %u avoided\n", pc); return false; }
    if (generic_here && !plain_site && !generic_keyed_set && !loose_only_) { if (config().log) std::fprintf(stderr, "[opt] callee pc %u made generic\n", pc); return false; }
    auto reg = [&](uint32_t at) -> uint32_t { return F().var_base + code[at]; };
    auto ok_reg = [&](uint32_t r) { return r < F().acc_var; };
    // Looks at a node and lets go of it before anything is emitted (emitting can move g_.n).
    auto numeric_value = [&](int32_t x) { const Node& nd = g_.n[resolve(x)]; return nd.rep != Rep::Bool && nd.rep != Rep::I32 && nd.op != K::ConstTagged; };
    // (A constant is one when it is an object or a function: a global or a property the unit was compiled as, see Object::fold_slot.)
    auto object_value = [&](int32_t x) {
        const Node& nd = g_.n[resolve(x)];
        if (nd.rep != Rep::Tagged) return false;
        if (nd.op != K::ConstTagged) return true;
        Value c;
        std::memcpy(&c, &nd.imm, 8);
        return c.is_object() || c.is_function();
    };
    // Both operands numbers, or the instruction is not ours.
    auto number_operands = [&](int32_t l, int32_t r, int32_t& a, int32_t& b) {
        auto numeric = [&](int32_t x) { const Node& nd = g_.n[resolve(x)]; return nd.rep != Rep::Bool && nd.rep != Rep::I32 && nd.op != K::ConstTagged; };
        if (!numeric(l) || !numeric(r)) return false;
        a = num(l);
        b = num(r);
        return true;
    };

    // Where the interpreter has met something that is not a number, a number is not assumed: the instruction is made through the generic operation from the start.
    static const bool use_types = !std::getenv("QUANTA_OPT_TYPES") || std::getenv("QUANTA_OPT_TYPES")[0] != '0';
    if (can_generic_set && use_types && F().chunk->saw_odd_operand(pc)) generic_keyed_set = true;
    // (At a for-of step, only bit 0: bit 1 alone says a single string walked in the index form, which the step's own case takes.)
    if (use_types && !generic_keyed_set && F().chunk->saw_odd_operand(pc) && !(op == Op::IteratorNextOrJump && F().chunk->odd_bits(pc) == 2 && config().str_iter)) {
        switch (op) {
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Sar: case Op::Shr:
        case Op::TestLt: case Op::TestGt: case Op::TestLe: case Op::TestGe: case Op::TestStrictEq: case Op::TestStrictNe: case Op::Inc: case Op::Dec: case Op::GetKeyed: case Op::SetKeyed: case Op::GetIterator: case Op::IteratorNextOrJump: return false;
        default: break;
        }
    }
    if (soft() && cf_ == 0 && avoided(pc) && !generic_keyed_set && !loose_only_) return false;   // (also a site with a plain form, which speculates like the one that failed)
    if (soft()) {
        auto known = [&](uint32_t var) { return g_.n[resolve(value(var))].rep == Rep::F64; };
        switch (op) {
        case Op::GetKeyed: if (!known(F().acc_var)) return false; break;
        case Op::SetKeyed:
            // A key not known to be a number: the store goes through the runtime (helper_rt_setkeyed, which takes any receiver and key) rather than a step.
            if (!generic_keyed_set && (!ok_reg(reg(pc + 2)) || !known(reg(pc + 2)))) {
                if (can_generic_set && config().soft_generic_set) generic_keyed_set = true;
                else return false;
            }
            break;
        default: break;
        }
    }

    // `arguments.length` where no arguments object is made: an inlined call's count is in its code; the root's is what its frame was given.
    if (op == Op::LdaArgLength && config().rt) {
        set(acc(), cf_ != 0 ? const_of(Value(static_cast<double>(F().argc))) : runtime(-1, -1, kRtArgLength, 0));
        return true;
    }

    // An object literal the interpreter keeps no template for (an empty one, above all): made by the call, with nothing of the frame written back.
    if (op == Op::CreateObject && config().rt) {
        set(acc(), runtime(-1, -1, kRtNewObject, read_u16(code, pc + 1)));
        return true;
    }

    switch (op) {
    case Op::LdaConst: {
        const uint32_t k = u16(pc + 1);
        if (k >= F().chunk->constants.size()) return false;
        set(acc(), const_of(F().chunk->constants[k]));
        return true;
    }
    case Op::LdaZero: set(acc(), const_of(Value(0.0))); return true;
    case Op::LdaSmi: set(acc(), const_of(Value(static_cast<double>(static_cast<int8_t>(code[pc + 1]))))); return true;
    case Op::LdaUndefined: set(acc(), const_of(Value())); return true;
    case Op::LdaNull: set(acc(), const_of(Value::null())); return true;
    case Op::LdaTrue: set(acc(), const_of(Value(true))); return true;
    case Op::LdaFalse: set(acc(), const_of(Value(false))); return true;
    case Op::Ldar: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        set(acc(), value(r));
        return true;
    }
    case Op::Star: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) { if (config().log) std::fprintf(stderr, "[opt] Star r%u not ok (acc_var %u var_base %u, cf %d)\n", r, F().acc_var, F().var_base, cf_); return false; }
        set(r, value(acc()));
        return true;
    }
    case Op::Mov: {
        const uint32_t src = reg(pc + 1), dst = reg(pc + 2);
        if (!ok_reg(src) || !ok_reg(dst)) return false;
        set(dst, value(src));
        return true;
    }
    case Op::LdarStar: {
        const uint32_t src = reg(pc + 1), dst = reg(pc + 2);
        if (!ok_reg(src) || !ok_reg(dst)) return false;
        const int32_t v = value(src);
        set(acc(), v);
        set(dst, v);
        return true;
    }
    case Op::LdaSmiStar: {
        const uint32_t dst = reg(pc + 2);
        if (!ok_reg(dst)) return false;
        const int32_t v = const_of(Value(static_cast<double>(static_cast<int8_t>(code[pc + 1]))));
        set(acc(), v);
        set(dst, v);
        return true;
    }
    case Op::LdaZeroStar: {
        const uint32_t dst = reg(pc + 1);
        if (!ok_reg(dst)) return false;
        const int32_t v = const_of(Value(0.0));
        set(acc(), v);
        set(dst, v);
        return true;
    }
    case Op::LdaConstStar: {
        const uint32_t k = u16(pc + 1), dst = reg(pc + 3);
        if (k >= F().chunk->constants.size() || !ok_reg(dst)) return false;
        const int32_t v = const_of(F().chunk->constants[k]);
        set(acc(), v);
        set(dst, v);
        return true;
    }
    case Op::LdarChecked: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        const int32_t v = guarded(K::NotTdz, Rep::Tagged, value(r));
        set(acc(), v);
        return true;
    }
    case Op::StarChecked: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        const int32_t a = value(acc());
        guarded(K::NotTdz, Rep::Tagged, value(r));
        set(r, a);
        return true;
    }

    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        int32_t a, b;
        if (!number_operands(value(r), value(acc()), a, b)) return false;
        const K k = op == Op::Add ? K::AddF : op == Op::Sub ? K::SubF : op == Op::Mul ? K::MulF : op == Op::Mod ? K::ModF : K::DivF;
        // Add, subtract and multiply carry the frame state of this instruction: narrow_integers may turn them into int32 operations that leave the unit when the
        // result leaves the int32 range (the state is dropped from those that stay doubles). aux: the pc, which the avoid table is asked about.
        if (config().int32 && !soft() && (k == K::AddF || k == K::SubF || k == K::MulF) && !kept_double(in.pc)) {
            set(acc(), guarded(k, Rep::F64, a, b, in.pc));
            return true;
        }
        set(acc(), emit(k, Rep::F64, a, b));
        return true;
    }
    case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Sar: case Op::Shr: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        int32_t a, b;
        if (!number_operands(value(r), value(acc()), a, b)) return false;
        const int32_t ia = to_i32(a);
        const int32_t ib = to_i32(b);
        K k = K::AndI;
        switch (op) {
        case Op::BitOr: k = K::OrI; break;
        case Op::BitXor: k = K::XorI; break;
        case Op::Shl: k = K::ShlI; break;
        case Op::Sar: k = K::SarI; break;
        case Op::Shr: k = K::ShrI; break;
        default: break;
        }
        const int32_t res = emit(k, Rep::I32, ia, ib);
        set(acc(), emit(op == Op::Shr ? K::U32ToF64 : K::I32ToF64, Rep::F64, res));
        return true;
    }
    case Op::TestLt: case Op::TestGt: case Op::TestLe: case Op::TestGe: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        int32_t a, b;
        if (!number_operands(value(r), value(acc()), a, b)) return false;
        const K k = op == Op::TestLt ? K::LtF : op == Op::TestGt ? K::GtF : op == Op::TestLe ? K::LeF : K::GeF;
        set(acc(), emit(k, Rep::Bool, a, b));
        return true;
    }
    case Op::TestEq: case Op::TestNe: {
        // Two numbers compare the same loose as strict; anything else is the interpreter's.
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        const int32_t l = value(r), rr = value(acc());
        auto nullish_const = [&](int32_t x) {
            const Node& nd = g_.n[resolve(x)];
            if (nd.op != K::ConstTagged) return false;
            Value v;
            std::memcpy(&v, &nd.imm, 8);
            return v.is_undefined() || v.is_null();
        };
        // `x == null` and `x == undefined` hold for exactly those two.
        if (nullish_const(rr) || nullish_const(l)) {
            const int32_t other = nullish_const(rr) ? l : rr;
            const int32_t is = emit(K::IsNullish, Rep::Bool, tagged(other));
            set(acc(), op == Op::TestEq ? is : emit(K::NotBool, Rep::Bool, is));
            return true;
        }
        int32_t a, b;
        // (Where the interpreter has met operands that are not numbers, numbers are not assumed.)
        if (!loose_only_ && !(use_types && F().chunk->saw_odd_operand(pc) && config().loose_obj_eq) && number_operands(l, rr, a, b)) {
            set(acc(), emit(op == Op::TestEq ? K::EqF : K::NeF, Rep::Bool, a, b));
            return true;
        }
        // Objects (and functions) compared loosely with each other or with null or undefined, which is most of `==` that is not about numbers: the same bits
        // are equal, null and undefined are, and an object is equal to nothing else. Anything else (a number, a string) leaves, and the site is made the generic
        // way from then on.
        auto string_const = [&](int32_t x) {
            const Node& nd = g_.n[resolve(x)];
            return nd.op == K::ConstTagged && std::bit_cast<Value>(nd.imm).is_string();
        };
        auto known_num = [&](int32_t x) { const Node& nd = g_.n[resolve(x)]; return nd.rep == Rep::F64 || nd.rep == Rep::I32; };
        if (config().loose_obj_eq && !string_const(l) && !string_const(rr) && !known_num(l) && !known_num(rr) &&
            !(avoid_ && avoid_->loose_failed.count({F().chunk, pc}))) {
            set(acc(), guarded(op == Op::TestEq ? K::EqTag : K::NeTag, Rep::Bool, tagged(l), tagged(rr), 2));
            return true;
        }
        return false;
    }
    case Op::TestStrictEq: case Op::TestStrictNe: {
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        const bool eq = op == Op::TestStrictEq;
        const int32_t l = value(r), rr = value(acc());
        auto is_id_const = [&](int32_t x) {   // undefined, null or a boolean: strict equality is bit identity
            const Node& nd = g_.n[resolve(x)];
            if (nd.op == K::ConstBool) return true;
            if (nd.op != K::ConstTagged) return false;
            Value v;
            std::memcpy(&v, &nd.imm, 8);
            return v.is_undefined() || v.is_null();
        };
        int32_t a, b;
        if (is_id_const(l) || is_id_const(rr)) {
            set(acc(), emit(eq ? K::EqTag : K::NeTag, Rep::Bool, tagged(l), tagged(rr)));
            return true;
        }
        // Numbers are assumed only where one side is one already: the interpreter does not say what it compared (its quick path takes anything but two strings),
        // and an object or `undefined` met where a number was assumed would cost the unit. Otherwise the comparison takes any two values, and leaves only for two strings.
        auto known_num = [&](int32_t x) { const Node& nd = g_.n[resolve(x)]; return nd.rep == Rep::F64 || nd.rep == Rep::I32; };
        if (config().strict_const) {
            // A number constant other than 0 and NaN (and the infinities, which a box need not have made canonical): equal only to the same bits, whatever
            // the other side is. An atom (a string literal): the same cell, or a string of the same bytes.
            auto num_const = [&](int32_t x, uint64_t& bits) {
                const Node& nd = g_.n[resolve(x)];
                double d;
                if (nd.op == K::ConstF64) std::memcpy(&d, &nd.imm, 8);
                else if (nd.op == K::ConstI32) d = static_cast<double>(static_cast<int32_t>(nd.imm));
                else if (nd.op == K::ConstTagged) { Value v; std::memcpy(&v, &nd.imm, 8); if (!v.is_number()) return false; d = v.as_number(); }
                else return false;
                if (d != d || d == 0 || std::isinf(d)) return false;
                const Value v(d);
                std::memcpy(&bits, &v, 8);
                return true;
            };
            auto atom_const = [&](int32_t x) {
                const Node& nd = g_.n[resolve(x)];
                if (nd.op != K::ConstTagged) return false;
                Value v;
                std::memcpy(&v, &nd.imm, 8);
                return v.is_string() && v.as_string()->interned();
            };
            uint64_t cb;
            for (int side = 0; side < 2; side++) {
                const int32_t c = side ? l : rr, o = side ? rr : l;
                if (known_num(o)) continue;
                if (num_const(c, cb)) {
                    set(acc(), emit(eq ? K::EqTag : K::NeTag, Rep::Bool, tagged(o), emit(K::ConstTagged, Rep::Tagged, -1, -1, 0, cb)));
                    return true;
                }
                if (atom_const(c)) {
                    set(acc(), guarded(eq ? K::EqTag : K::NeTag, Rep::Bool, tagged(o), tagged(c), 4));
                    return true;
                }
            }
        }
        if (config().strict_any && !known_num(l) && !known_num(rr)) {
            set(acc(), guarded(eq ? K::EqTag : K::NeTag, Rep::Bool, tagged(l), tagged(rr), 1));
            return true;
        }
        if (config().strict_any && (!known_num(l) || !known_num(rr))) {
            // One side a number: the other is compared as it is (an undefined, an object or a string is simply not equal to it).
            set(acc(), guarded(eq ? K::EqTag : K::NeTag, Rep::Bool, tagged(l), tagged(rr), 1));
            return true;
        }
        if (number_operands(l, rr, a, b)) {
            set(acc(), emit(eq ? K::EqF : K::NeF, Rep::Bool, a, b));
            return true;
        }
        return false;
    }
    case Op::Neg: {
        if (!numeric_value(value(acc()))) return false;
        set(acc(), emit(K::NegF, Rep::F64, num(value(acc()))));
        return true;
    }
    case Op::Inc: case Op::Dec: {
        if (!numeric_value(value(acc()))) return false;
        const int32_t a = num(value(acc()));
        const int32_t one = const_of(Value(1.0));
        if (config().int32 && !soft() && !kept_double(in.pc)) {
            set(acc(), guarded(op == Op::Inc ? K::AddF : K::SubF, Rep::F64, a, one, in.pc));      // (see Add)
            return true;
        }
        set(acc(), emit(op == Op::Inc ? K::AddF : K::SubF, Rep::F64, a, one));
        return true;
    }
    case Op::BitNot: {
        if (!numeric_value(value(acc()))) return false;
        const int32_t ia = to_i32(num(value(acc())));
        set(acc(), emit(K::I32ToF64, Rep::F64, emit(K::NotI, Rep::I32, ia)));
        return true;
    }
    case Op::LogicalNot: {
        set(acc(), emit(K::NotBool, Rep::Bool, boolean(value(acc()))));
        return true;
    }
    case Op::ToNumber: case Op::ToNumeric: {
        if (!numeric_value(value(acc()))) return false;
        set(acc(), num(value(acc())));
        return true;
    }

    case Op::LdaThis: case Op::LdaThisStar: {
        if (cf_ == 0 && !g_cfg.this_needs_super_inline) return false;
        const bool fused = op == Op::LdaThisStar;
        const uint32_t dst = fused ? reg(pc + 1) : 0;
        if (fused && !ok_reg(dst)) return false;
        const int32_t v = cf_ != 0 ? value(static_cast<uint32_t>(F().this_var)) : guarded(K::LoadThis, Rep::Tagged, -1);
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::LdaEnvSlot: case Op::LdaEnvSlotStar: {
        uint32_t no_hops = 0;
        const bool eo = cf_ != 0 && F().cur_env_var >= 0;       // an environment-mode callee: its own environment is the unit's NewEnv
        if (cf_ != 0 && !eo && !callee_env_hops(no_hops, false)) return false;
        const bool fused = op == Op::LdaEnvSlotStar;
        const uint32_t slot = code[pc + 1], nidx = u16(pc + 2);
        const uint32_t dst = fused ? reg(pc + 4) : 0;
        if ((fused && !ok_reg(dst)) || nidx >= F().chunk->names.size() || slot >= JitEnvLayout::kMaxSlots) return false;
        int32_t env0 = cf_ != 0 ? tagged(value(static_cast<uint32_t>(eo ? F().cur_env_var : F().fn_var))) : -1;
        bool as_env = eo;
        // (A callee with no environment of its own: the scope its function closed over, as a node of its own that value numbering shares and a loop takes out.)
        uint32_t laux = 0;
        if (cf_ != 0 && !eo && config().fn_env_nodes) {
            env0 = guarded(K::FnEnv, Rep::Tagged, env0, -1, 0, 0);
            as_env = true;
            env0 = layout_tested(env0, sample_scope(0), slot, F().chunk->names[nidx], laux);
        }
        if (cf_ == 0) if (const int32_t re = root_env(0); re >= 0) { env0 = layout_tested(re, root_sample(0), slot, F().chunk->names[nidx], laux); as_env = true; laux |= 0x200000u; }
        const int32_t v = guarded(K::LoadEnv, Rep::Tagged, env0, -1, slot | laux | (as_env ? 0x10000u : 0u), reinterpret_cast<uint64_t>(F().chunk->names[nidx]));
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::LdaEnvSlotAt: {
        uint32_t hops = code[pc + 1];
        const bool eo = cf_ != 0 && F().cur_env_var >= 0;
        if (cf_ != 0 && !eo && !callee_env_hops(hops, true)) return false;
        const uint32_t slot = code[pc + 2], nidx = u16(pc + 3);
        if (nidx >= F().chunk->names.size() || slot >= JitEnvLayout::kMaxSlots || hops > 16) return false;
        int32_t env = cf_ != 0 ? tagged(value(static_cast<uint32_t>(eo ? F().cur_env_var : F().fn_var))) : -1;
        bool as_env = eo;
        const bool fn_scope = cf_ != 0 && !eo && config().fn_env_nodes && config().env_hops;
        // (The sample's scope there: from the function's own scope for a callee with none, from the scope the callee's call made for one that has one and
        // reads from where it was made.)
        const bool from_made = eo && F().env_var >= 0 && F().cur_env_var >= 0 && value(static_cast<uint32_t>(F().cur_env_var)) == value(static_cast<uint32_t>(F().env_var)) && hops >= 1;
        const Environment* sample = fn_scope ? sample_scope(hops) : from_made ? sample_scope(hops - 1) : nullptr;
        if (fn_scope) { env = guarded(K::FnEnv, Rep::Tagged, env, -1, 0, 0); as_env = true; }
        uint32_t laux = 0;
        if (as_env && config().env_hops) {
            // The scopes outward as nodes of their own: value numbering shares them between the reads of one scope, and a loop takes them out with it.
            for (; hops > 0; hops--) env = guarded(K::EnvHop, Rep::Tagged, env, -1, 0, 0);
            env = layout_tested(env, sample, slot, F().chunk->names[nidx], laux);
        }
        if (cf_ == 0) if (const int32_t re = root_env(hops); re >= 0) { env = layout_tested(re, root_sample(hops), slot, F().chunk->names[nidx], laux); as_env = true; hops = 0; laux |= 0x200000u; }
        set(acc(), guarded(K::LoadEnv, Rep::Tagged, env, -1, slot | laux | (hops << 8) | (as_env ? 0x10000u : 0u), reinterpret_cast<uint64_t>(F().chunk->names[nidx])));
        return true;
    }
    case Op::StaEnvSlotAt: {
        uint32_t hops = code[pc + 1];
        // An inlined callee's variables are found from the function it was called as (its closure's scope chain), as a load's are.
        const bool eo = cf_ != 0 && F().cur_env_var >= 0;
        if (cf_ != 0 && !eo && !callee_env_hops(hops, true)) return false;
        const uint32_t slot = code[pc + 2], nidx = u16(pc + 3);
        if (nidx >= F().chunk->names.size() || slot >= JitEnvLayout::kMaxSlots || hops > 16) return false;
        const int32_t val = tagged(value(acc()));
        int32_t env = cf_ != 0 ? tagged(value(static_cast<uint32_t>(eo ? F().cur_env_var : F().fn_var))) : -1;
        bool as_env = eo;
        const bool fn_scope = cf_ != 0 && !eo && config().fn_env_nodes && config().env_hops;
        const bool from_made = eo && F().env_var >= 0 && F().cur_env_var >= 0 && value(static_cast<uint32_t>(F().cur_env_var)) == value(static_cast<uint32_t>(F().env_var)) && hops >= 1;
        const Environment* sample = fn_scope ? sample_scope(hops) : from_made ? sample_scope(hops - 1) : nullptr;
        if (fn_scope) { env = guarded(K::FnEnv, Rep::Tagged, env, -1, 0, 0); as_env = true; }
        uint32_t laux = 0;
        if (as_env && config().env_hops) {
            for (; hops > 0; hops--) env = guarded(K::EnvHop, Rep::Tagged, env, -1, 0, 0);
            env = layout_tested(env, sample, slot, F().chunk->names[nidx], laux);
        }
        guarded(K::StoreEnv, Rep::None, val, env, slot | laux | (hops << 8) | (as_env ? 0x10000u : 0u), reinterpret_cast<uint64_t>(F().chunk->names[nidx]));
        return true;
    }
    case Op::LdaEnv: case Op::LdaEnvStar: {
        // A binding looked up by name in the environment the code is in now (or, in an inlined callee, the one the unit holds).
        const bool eo = cf_ != 0 && F().cur_env_var >= 0;
        if (cf_ != 0 && !eo) return false;
        const bool fused = op == Op::LdaEnvStar;
        const uint32_t nidx = u16(pc + 1), dst = fused ? reg(pc + 3) : 0;
        if ((fused && !ok_reg(dst)) || nidx >= F().chunk->names.size()) return false;
        // The name's place in the innermost scope is where the compiler laid that scope's names out, whether or not it predicted a slot for the name (one bound
        // in several blocks gets none). The entry's key is compared, so a wrong place costs a lookup by name and nothing else; an outer scope is not guessed at.
        // An inlined callee's scope is the one the unit holds (its own, or a block's it made): the same place, read from that scope, which the entry's key is
        // tested in (a scope laid out another way leaves the unit, as a slot read of an inlined callee does).
        const int slot = (cf_ == 0 || (eo && config().callee_env_names)) ? scope_slot(F(), pc, F().chunk->names[nidx]) : -1;
        const int32_t re = cf_ == 0 && slot >= 0 ? root_env(0) : -1;
        const int32_t v = guarded(slot >= 0 ? K::LoadEnv : K::LoadEnvName, Rep::Tagged, eo ? tagged(value(static_cast<uint32_t>(F().cur_env_var))) : re, -1,
                                  slot >= 0 ? static_cast<uint32_t>(slot) | (eo || re >= 0 ? 0x10000u : 0u) | (re >= 0 ? 0x200000u : 0u) : 0, reinterpret_cast<uint64_t>(F().chunk->names[nidx]));
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::StaEnv: {
        const bool eo = cf_ != 0 && F().cur_env_var >= 0;
        if (cf_ != 0 && !eo) return false;
        const uint32_t nidx = u16(pc + 1);
        if (nidx >= F().chunk->names.size()) return false;
        guarded(K::StoreEnvName, Rep::None, tagged(value(acc())), eo ? tagged(value(static_cast<uint32_t>(F().cur_env_var))) : -1, 0, reinterpret_cast<uint64_t>(F().chunk->names[nidx]));
        return true;
    }
    case Op::StaEnvInit: case Op::StaEnvSlotInit: {
        // The first assignment of a binding of an inlined environment-mode callee's own environment: it is found in the chunk's seed plan, and stored initialized.
        if (cf_ == 0 && op == Op::StaEnvInit) {
            // (the root's own current environment, whichever it is: by name, since a block scope may be open)
            const uint32_t nidx0 = u16(pc + 1);
            if (nidx0 >= F().chunk->names.size()) return false;
            const std::string* key0 = F().chunk->names[nidx0];
            const int at = scope_slot(F(), pc, key0);
            if (at >= 0) guarded(K::StoreEnv, Rep::None, tagged(value(acc())), -1, static_cast<uint32_t>(at) | 0x20000u, reinterpret_cast<uint64_t>(key0));
            else guarded(K::InitEnvName, Rep::None, tagged(value(acc())), -1, 0, reinterpret_cast<uint64_t>(key0));
            return true;
        }
        if (cf_ == 0 || F().cur_env_var < 0 || !F().chunk->env) { if (config().log) std::fprintf(stderr, "[opt] StaEnvInit: cf %d env_var %d\n", cf_, F().env_var); return false; }
        const uint32_t nidx = op == Op::StaEnvInit ? u16(pc + 1) : u16(pc + 2);
        if (nidx >= F().chunk->names.size()) return false;
        const std::string* key = F().chunk->names[nidx];
        uint32_t slot = 0, nslots = 0;
        if (op == Op::StaEnvSlotInit) {
            slot = code[pc + 1];        // (the compiler's predicted slot: the key check at run time tells a wrong one)
            nslots = slot + 1;
        } else {
            const int32_t sc = !F().scope_of.empty() ? F().scope_of[F().insn_at[pc]] : -1;
            if (sc >= 0) {
                const auto& keys = loop_env_keys_for(*F().chunk, static_cast<uint16_t>(sc));
                nslots = static_cast<uint32_t>(keys.size());
                for (; slot < nslots; slot++) if (keys[slot] == key) break;
            } else if (F().env_var >= 0) {
                const auto& plan = F().chunk->env->env_seed_plan;
                nslots = static_cast<uint32_t>(plan.size());
                for (; slot < nslots; slot++) if (plan[slot].key == key) break;
            }
        }
        const size_t plan_size_for_log = nslots;
        if (slot >= nslots || slot >= JitEnvLayout::kMaxSlots) { if (config().log) std::fprintf(stderr, "[opt] StaEnvInit '%s' not in the seed plan (%zu entries)\n", key->c_str(), plan_size_for_log); return false; }
        guarded(K::StoreEnv, Rep::None, tagged(value(acc())), tagged(value(static_cast<uint32_t>(F().cur_env_var))), slot | 0x10000u | 0x20000u, reinterpret_cast<uint64_t>(key));
        return true;
    }
    case Op::StaEnvSlot: {
        uint32_t no_hops = 0;
        const bool eo = cf_ != 0 && F().cur_env_var >= 0;
        if (cf_ != 0 && !eo && !callee_env_hops(no_hops, false)) return false;
        const uint32_t slot = code[pc + 1], nidx = u16(pc + 2);
        if (nidx >= F().chunk->names.size() || slot >= JitEnvLayout::kMaxSlots) return false;
        const int32_t val = tagged(value(acc()));
        guarded(K::StoreEnv, Rep::None, val, cf_ != 0 ? tagged(value(static_cast<uint32_t>(eo ? F().cur_env_var : F().fn_var))) : -1, slot | (eo ? 0x10000u : 0u), reinterpret_cast<uint64_t>(F().chunk->names[nidx]));
        return true;
    }

    case Op::LdaLookup: case Op::LdaLookupStar: {
        const bool fused = op == Op::LdaLookupStar;
        const uint32_t nidx = u16(pc + 1), dst = fused ? reg(pc + 3) : 0;
        if ((fused && !ok_reg(dst)) || nidx >= F().chunk->names.size() || nidx >= F().chunk->lookup_cache.size()) { if (config().log) std::fprintf(stderr, "[opt] LdaLookup '%s': bad operands (fused %d ok_dst %d nidx %u names %zu cache %zu)\n", nidx < F().chunk->names.size() ? F().chunk->names[nidx]->c_str() : "?", int(fused), int(!fused || ok_reg(dst)), nidx, F().chunk->names.size(), size_t(F().chunk->lookup_cache.size())); return false; }
        const BytecodeChunk::LookupCacheEntry* base = cf_ == 0 ? (g_.frame ? g_.frame->lookup_cache_data : nullptr) : F().lookup;
        if (!base) { if (config().log) std::fprintf(stderr, "[opt] LdaLookup '%s': no cache base (cf %d frame %d)\n", F().chunk->names[nidx]->c_str(), cf_, int(g_.frame != nullptr)); return false; }
        const BytecodeChunk::LookupCacheEntry* ep = &base[nidx];
        const uint64_t cur_epoch = Environment::binding_shadow_epoch();
        const bool root = cf_ == 0;
        // The frame's own entry says which way the name was found; a closure that has not run the instruction yet has none, and the chunk's shared entry (a
        // name found on the global object, the same for every closure of the chunk) tells instead: the unit fills the closure's entry from it as it runs.
        // A site nobody has run yet (or one whose entry is from before the last change of the bindings) gets the form that reads the entry as it is when
        // the unit runs: it leaves once, the interpreter fills the entry, and from then on the unit has it.
        bool refresh = root;   // (an entry that is stale when the unit runs is filled again rather than left at)
        uint32_t form = 3;
        if (ep->shadow_epoch == cur_epoch && (ep->dict_desc() || ep->obj_shape() || ep->slot())) {
            form = ep->dict_desc() ? 2 : ep->obj_shape() ? 1 : 0;
            refresh = refresh && form != 0;
        } else if (const BytecodeChunk::LookupCacheEntry* sh = F().chunk->uses_lookup_cache && !F().chunk->dynamic_scope ? &F().chunk->lookup_cache.data()[nidx] : nullptr;
                   root && sh && sh->shadow_epoch == cur_epoch && (sh->dict_desc() || sh->obj_shape())) {
            form = sh->dict_desc() ? 2 : 1;
        }
        // A global that lives in a slot of the global object (the entry, the frame's or the chunk's, says so now): the facts the entry is checked against at run
        // time become guards of their own -- no binding has come to shadow it (the shadow epoch), no descriptor has been defined (the descriptor epoch), the object
        // has the shape it has now -- which every global the region reads shares, and the value is that slot of that object.
        if (form == 1 && config().global_split && !(avoid_ && avoid_->no_global_split)) {
            const BytecodeChunk::LookupCacheEntry* src = nullptr;
            if (ep->shadow_epoch == cur_epoch && ep->obj_shape()) src = ep;
            else if (root && F().chunk->uses_lookup_cache && !F().chunk->dynamic_scope && F().chunk->lookup_cache.data()[nidx].shadow_epoch == cur_epoch && F().chunk->lookup_cache.data()[nidx].obj_shape()) src = &F().chunk->lookup_cache.data()[nidx];
            Object* bo = src && src->env ? src->env->get_binding_object() : nullptr;
            if (bo && bo->get_shape() == src->obj_shape() && src->descriptor_epoch == Object::descriptor_epoch() && bo->get_shape_slot_unchecked(src->obj_slot_index) &&
                bo->get_type() != Object::ObjectType::Function) {
                // A slot that has held the same primitive since the watch began: the value itself, kept honest by the constant epoch (moved by a store of
                // another value into a slot a unit was compiled from) and by the descriptor epoch (a property removed, redefined, or the object made a dictionary).
                const Value sv = *bo->get_shape_slot_unchecked(src->obj_slot_index);
                if (config().global_const && foldable(sv) && Object::fold_global_slot(bo, src->obj_slot_index)) {
                    epoch_guard(3 | 0x10, cur_epoch, -4);
                    epoch_guard(1 | 0x10, Object::descriptor_epoch(), -4);
                    epoch_guard(4, Object::const_epoch());
                    const int32_t v = const_kept(sv);
                    set(acc(), v);
                    if (fused) set(dst, v);
                    return true;
                }
                uint64_t word;
                std::memcpy(&word, reinterpret_cast<const uint8_t*>(bo) + JitObjectLayout::shape(), 8);
                // (aux 0x10 marks them: they are not merged with the unit's other epoch guards, whose failures are learned from another way)
                epoch_guard(3 | 0x10, cur_epoch, -4);
                epoch_guard(1 | 0x10, Object::descriptor_epoch(), -4);
                const int32_t po = guarded(K::CheckObj, Rep::Ptr, const_of(Value(bo)), -1, 0);
                const int32_t sg = emit(K::CheckShape, Rep::None, po, -1, 1, word);
                State st = g_.states[snapshot()];
                st.edge_var = -4;
                g_.states.push_back(std::move(st));
                g_.n[sg].state = static_cast<int32_t>(g_.states.size() - 1);
                const int32_t v = emit(K::LoadSlot, Rep::Tagged, po, -1, src->obj_slot_index);
                // (marked: what writes or reshapes a property of the global object -- a store by name at run time included -- is what moves them, see cse)
                g_.n[sg].imm2 = 1;
                g_.n[v].imm2 = 1;
                set(acc(), v);
                if (fused) set(dst, v);
                return true;
            }
        }
        const BytecodeChunk::LookupCacheEntry& e = *ep;
        const int32_t v = guarded(K::LoadLookup, Rep::Tagged, -1, -1, form | (root ? 0x100u : 0u) | (refresh ? 0x200u : 0u),
                                  root ? static_cast<uint64_t>(nidx) * JitLookupLayout::kSize : reinterpret_cast<uint64_t>(&e));
        // The name (an interned pointer): what an entry that went stale is checked again with at run time (a root's is checked through the frame), and what tells
        // the loop pass which stores in a loop can reach this binding.
        g_.n[v].imm2 = reinterpret_cast<uint64_t>(F().chunk->names[nidx]);
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::CheckLookupResolvable: case Op::StaLookup: case Op::StaLookupChecked: {
        // An assignment to a name that is not a local: the check that it resolves (before the right side runs) and the store, through the same cache entry LdaLookup reads.
        // An entry that is not good when the code runs leaves (before anything is done) and the interpreter's own handler does the whole thing.
        // Off (the default) still compiles the store in the unit's own function: what lost with it on was an
        // inlined callee that assigns a global (it got inlined, where as a step it refuses the inline).
        if (!config().sta_lookup && cf_ != 0) return false;
        const bool checked = op == Op::StaLookupChecked;
        const uint32_t nidx = u16(pc + (checked ? 2 : 1));
        if (nidx >= F().chunk->names.size() || nidx >= F().chunk->lookup_cache.size()) return false;
        if (checked) {
            const uint32_t rr = reg(pc + 1);
            if (!ok_reg(rr)) return false;
            const Node& rn = g_.n[resolve(value(rr))];
            if (rn.op != K::ConstBool || rn.imm != 1) return false;      // the verdict this unit made itself
        }
        const BytecodeChunk::LookupCacheEntry* base = cf_ == 0 ? (g_.frame ? g_.frame->lookup_cache_data : nullptr) : F().lookup;
        if (!base) return false;
        const bool root = cf_ == 0;
        const uint64_t limm = root ? static_cast<uint64_t>(nidx) * JitLookupLayout::kSize : reinterpret_cast<uint64_t>(&base[nidx]);
        const uint32_t laux = root ? 0x100u : 0u;
        if (op == Op::CheckLookupResolvable) {
            guarded(K::CheckLookupRes, Rep::None, -1, -1, laux, limm);
            set(acc(), const_of(Value(true)));
            return true;
        }
        const int32_t val = tagged(value(acc()));
        const int32_t st = guarded(K::StoreLookup, Rep::None, val, -1, laux, limm);
        if (st >= 0) g_.n[st].imm2 = reinterpret_cast<uint64_t>(F().chunk->names[nidx]);     // (see LdaLookup)
        return true;
    }
    case Op::GetNamed: case Op::GetNamedStar: {
        const bool fused = op == Op::GetNamedStar;
        const uint32_t rcv = reg(pc + 1), fbi = u16(pc + 4);
        const uint32_t dst = fused ? reg(pc + 6) : 0;
        if (!ok_reg(rcv) || (fused && !ok_reg(dst)) || fbi >= F().chunk->feedback.size()) return false;
        if (F().ctor && resolve(value(rcv)) == resolve(value(static_cast<uint32_t>(F().this_var)))) return false;   // mid-construction shapes
        const FeedbackBody& fb = F().chunk->feedback[fbi].read();
        // (A slow entry is of a receiver whose word no guard matches: a host object. A unit that speculated on it would leave every time.)
        const bool own = fb.count >= 1 && !fb.mega && !fb.entries[0].is_accessor && !(fb.entries[0].word & FeedbackBody::Entry::kSlow);
        const bool array_len = !own && fb.array_length && fb.count == 0;
        // A property in the receiver's own descriptor map (every builtin namespace function): the receiver is known by
        // identity and the value by the descriptor epoch.
        const bool own_desc = !own && !array_len && fb.count == 0 && fb.own_desc_receiver() && fb.own_desc_epoch() == Object::descriptor_epoch();
        // A method (or other data property) found on a prototype: the receiver's shape and prototype and the global
        // epochs are what the interpreter's entry is valid under.
        const FeedbackBody::ProtoEntry* inh = nullptr;
        if (!own && !array_len && fb.count == 0 && !fb.mega && !fb.proto_mega && fb.proto_count == 1) {
            const FeedbackBody::ProtoEntry& pe = fb.proto_entries[0];
            if (!pe.is_getter && !pe.absent && !pe.is_setter && pe.receiver_word && pe.prototype && pe.proto_epoch == Object::proto_epoch() &&
                (pe.from_descriptor ? pe.desc_epoch == Object::descriptor_epoch() : pe.holder != nullptr))
                inh = &pe;
        }
        // A property the receiver and its chain do not have (reading it is undefined): the same facts as an inherited one, without a holder.
        const FeedbackBody::ProtoEntry* absent = nullptr;
        if (!own && !array_len && !inh && fb.count == 0 && !fb.mega && !fb.proto_mega && fb.proto_count == 1) {
            const FeedbackBody::ProtoEntry& pe = fb.proto_entries[0];
            if (pe.absent && !pe.is_getter && !pe.is_setter && pe.receiver_word && pe.prototype && pe.proto_epoch == Object::proto_epoch()) absent = &pe;
        }
        // The same of a site that has seen several receiver shapes (a method of a class hierarchy: each class has its own prototype).
        bool proto_poly = false;
        Graph::ProtoPoly pp;
        if (config().proto_poly && !own && !array_len && !inh && !absent && fb.count == 0 && !fb.mega && !fb.proto_mega && fb.proto_count >= 2 && fb.proto_count <= 4) {
            proto_poly = true;
            const bool first_fn = (fb.proto_entries[0].receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
            for (uint8_t k = 0; k < fb.proto_count && proto_poly; k++) {
                const FeedbackBody::ProtoEntry& pe = fb.proto_entries[k];
                const bool fnk = (pe.receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
                if (pe.is_getter || pe.is_setter || !pe.receiver_word || !pe.prototype || pe.proto_epoch != Object::proto_epoch() || fnk != first_fn) { proto_poly = false; break; }
                pp.word[k] = pe.receiver_word;
                pp.proto[k] = reinterpret_cast<uint64_t>(pe.prototype);
                if (pe.absent) { pp.kind[k] = 2; }
                else if (pe.from_descriptor) {
                    if (pe.desc_epoch != Object::descriptor_epoch()) { proto_poly = false; break; }
                    pp.kind[k] = 1;
                    std::memcpy(&pp.value[k], &pe.cached_value, 8);
                    if (pe.cached_value.is_function()) pp.exe[k] = reinterpret_cast<uint64_t>(pe.cached_value.as_function()->get_executable().get());
                } else if (const Value* hv = pe.holder && config().const_method ? held_method(pe.holder, pe.slot_index) : nullptr) {
                    // (A method the prototype holds now: the function itself, as for one receiver shape; the proto epoch moves if the slot is written.)
                    pp.kind[k] = 3;
                    std::memcpy(&pp.value[k], hv, 8);
                    if (hv->is_function()) pp.exe[k] = reinterpret_cast<uint64_t>(hv->as_function()->get_executable().get());
                } else if (pe.holder) { pp.kind[k] = 0; pp.holder[k] = reinterpret_cast<uint64_t>(pe.holder); pp.slot[k] = pe.slot_index; }
                else { proto_poly = false; break; }
            }
            pp.n = fb.proto_count;
        }
        if (proto_poly) {
            if (!object_value(value(rcv))) return false;
            const bool fnrecv = (pp.word[0] & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
            const int32_t pobj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, fnrecv ? 3 : 0);
            epoch_guard(0, Object::proto_epoch());
            bool any_desc = false;
            for (uint8_t k = 0; k < pp.n; k++) any_desc |= pp.kind[k] == 1;
            if (any_desc) epoch_guard(1, Object::descriptor_epoch());
            // Receivers of one shape whose prototypes differ (instances of a class hierarchy built alike): the shape is checked once, as a guard of its own that the
            // callees' reads of the receiver share, and the cases tell the prototypes apart.
            pp.same_shape = config().proto_poly_shape;
            for (uint8_t k = 1; k < pp.n; k++) if (pp.word[k] != pp.word[0]) pp.same_shape = false;
            if (pp.same_shape) guarded(K::CheckShape, Rep::None, pobj, -1, 0, pp.word[0]);
            // (Each receiver shape's facts, so that a case can stand for its prototype and the descriptor flag: Shape::facts.)
            else if (config().shape_facts) for (uint8_t k = 0; k < pp.n; k++) shape_facts_guard(pp.word[k]);
            g_.proto_polys.push_back(pp);
            const int32_t pv = guarded(K::LoadProtoPoly, Rep::Tagged, pobj, -1, static_cast<uint32_t>(g_.proto_polys.size() - 1));
            set(acc(), pv);
            if (fused) set(dst, pv);
            return true;
        }
        if (config().log && !own && !array_len && !inh && fb.count == 0 && fb.proto_count >= 1) {
            const FeedbackBody::ProtoEntry& pe = fb.proto_entries[0];
            std::fprintf(stderr, "[opt]   proto entry: getter=%d absent=%d setter=%d recv=%d proto=%d epoch_ok=%d (entry %llu now %llu) desc=%d holder=%d mega=%d\n", pe.is_getter, pe.absent, pe.is_setter,
                         pe.receiver_word != 0, pe.prototype != nullptr, pe.proto_epoch == Object::proto_epoch(), (unsigned long long)pe.proto_epoch,
                         (unsigned long long)Object::proto_epoch(), pe.from_descriptor, pe.holder != nullptr, fb.proto_mega);
        }
        if (config().log) std::fprintf(stderr, "[opt] GetNamed pc=%u fb: count=%u mega=%d accessor=%d array_length=%d proto_count=%u\n", pc, fb.count, fb.mega, fb.count ? fb.entries[0].is_accessor : -1, fb.array_length, fb.proto_count);
        if (own_desc) {
            if (!object_value(value(rcv))) return false;
            Object* r = fb.own_desc_receiver();
            const Value rv = r->get_type() == Object::ObjectType::Function ? Value(static_cast<Function*>(r)) : Value(r);
            uint64_t rbits;
            std::memcpy(&rbits, &rv, 8);
            guarded(K::CheckBits, Rep::None, tagged(value(rcv)), -1, 0, rbits);
            epoch_guard(2, reinterpret_cast<uint64_t>(make_held_property_guard(fb.own_desc_epoch(), r, F().chunk->names[u16(pc + 2)], fb.own_desc_value())));
            const int32_t v = const_of(fb.own_desc_value());
            set(acc(), v);
            if (fused) set(dst, v);
            return true;
        }
        // A method of String.prototype read from a string: the site has the function, valid while the descriptor epoch stands.
        if (!own && !array_len && !inh && fb.prim_valid() && !fb.prim_is_getter() && fb.prim_value().is_function() &&
            fb.prim_proto() == Context::primitive_prototype(Context::PrimitiveKind::String) && fb.prim_desc_epoch() == Object::descriptor_epoch()) {
            if (!object_value(value(rcv))) return false;
            guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, 2);
            epoch_guard(2, reinterpret_cast<uint64_t>(make_held_property_guard(fb.prim_desc_epoch(), fb.prim_proto(), F().chunk->names[u16(pc + 2)], fb.prim_value())));
            const int32_t v = const_of(fb.prim_value());
            set(acc(), v);
            if (fused) set(dst, v);
            return true;
        }
        if (absent) {
            if (!object_value(value(rcv))) return false;
            const int32_t aobj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, (absent->receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function) ? 3 : 0);
            guarded(K::CheckShape, Rep::None, aobj, -1, 0, absent->receiver_word);
            guarded(K::CheckProto, Rep::None, aobj, -1, 0, reinterpret_cast<uint64_t>(absent->prototype));
            epoch_guard(0, absent->proto_epoch);
            const int32_t av = const_of(Value());
            set(acc(), av);
            if (fused) set(dst, av);
            return true;
        }
        // A getter found on the prototype (a class's `get x()`): the entry holds under the receiver's shape and prototype and the two epochs, which are the unit's
        // guards, and the read is a call of that function with the receiver as `this` -- made like any other call the unit leaves to the runtime, so a getter with a unit
        // of its own is entered natively and one that throws leaves the way a call that threw does.
        if (!own && !array_len && !inh && fb.count == 0 && !fb.mega && !fb.proto_mega && fb.proto_count == 1 && config().callfn == 1 && !F().no_light) {
            const FeedbackBody::ProtoEntry& ge = fb.proto_entries[0];
            if (ge.is_getter && !ge.absent && !ge.is_setter && ge.receiver_word && ge.prototype && ge.proto_epoch == Object::proto_epoch() &&
                ge.desc_epoch == Object::descriptor_epoch() && ge.cached_value.is_function() && !ge.cached_value.as_function()->is_native() &&
                object_value(value(rcv))) {
                const int32_t gobj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, (ge.receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function) ? 3 : 0);
                guarded(K::CheckShape, Rep::None, gobj, -1, 0, ge.receiver_word);
                guarded(K::CheckProto, Rep::None, gobj, -1, 0, reinterpret_cast<uint64_t>(ge.prototype));
                epoch_guard(0, ge.proto_epoch);
                epoch_guard(1, ge.desc_epoch);
                // A getter that only reads own data properties of `this` and builds a literal of them (`get loc() { return {line: this.line, ...}; }`, `get x() { return this._x; }`)
                // is copied in straight: nothing in it runs script, throws or can be seen before it returns, so every check it needs is made here, before the read, and one that
                // fails leaves at this read -- which the interpreter then makes as the call of the getter it is.
                if (config().inline_getters) {
                    const int32_t got = inline_plain_getter(ge.cached_value.as_function(), ge.receiver_word, gobj, tagged(value(rcv)));
                    if (got >= 0) {
                        set(acc(), got);
                        if (fused) set(dst, got);
                        return true;
                    }
                }
                uint32_t root_pc = pc;
                for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) root_pc = g_.funcs[k].call_pc;
                const int32_t calleev = const_of(ge.cached_value);
                const int32_t thisv = tagged(value(rcv));
                const int32_t id = guarded(K::CallFn, Rep::Tagged, calleev, thisv, 0u | (root_pc << 8), 0, const_of(Value()));
                set(acc(), id);
                if (fused) set(dst, id);
                return true;
            }
        }
        if (!own && !array_len && !inh) return false;
        if (!object_value(value(rcv))) return false;
        // A function's own property (a static, `F.superConstructor`): the receiver is a function value, whose word carries that type.
        const auto is_fn_word = [](uint64_t w) { return (w & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function); };
        const bool fnrecv = own && !(fb.entries[0].word & FeedbackBody::Entry::kSlow) && is_fn_word(fb.entries[0].word);
        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, fnrecv ? 3 : 0);
        int32_t v;
        if (own && fb.count >= 2 && fb.count <= 4) {
            Graph::Poly p;
            bool plain = true;
            for (uint8_t k = 0; k < fb.count; k++) {
                if (fb.entries[k].is_accessor || (fb.entries[k].word & FeedbackBody::Entry::kSlow) || is_fn_word(fb.entries[k].word) != fnrecv) plain = false;
                p.word[k] = fb.entries[k].word;
                p.slot[k] = fb.entries[k].slot_index;
            }
            p.n = fb.count;
            if (plain) {
                if (config().poly_miss) {
                    auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
                    d->name = F().chunk->names[u16(pc + 2)];
                    p.miss = d.get();
                    g_.rtdescs.push_back(std::move(d));
                }
                if (config().shape_facts) for (uint8_t k = 0; k < p.n; k++) shape_facts_guard(p.word[k]);      // (Shape::facts: the descriptor flag)
                g_.polys.push_back(p);
                v = guarded(K::LoadPoly, Rep::Tagged, obj, -1, static_cast<uint32_t>(g_.polys.size() - 1));
                set(acc(), v);
                if (fused) set(dst, v);
                return true;
            }
        }
        if (inh) {
            guarded(K::CheckShape, Rep::None, obj, -1, 0, inh->receiver_word);
            guarded(K::CheckProto, Rep::None, obj, -1, 0, reinterpret_cast<uint64_t>(inh->prototype));
            epoch_guard(0, inh->proto_epoch);
            if (inh->from_descriptor) {
                epoch_guard(1, inh->desc_epoch);
                v = const_of(inh->cached_value);
            } else if (const Value* hv = config().const_method ? held_method(inh->holder, inh->slot_index) : nullptr) {
                v = const_of(*hv);
            } else {
                v = emit(K::LoadHolder, Rep::Tagged, -1, -1, inh->slot_index, reinterpret_cast<uint64_t>(inh->holder));
            }
        } else if (own && (v = const_own(value(rcv), fb.entries[0], F().chunk->names[u16(pc + 2)])) >= 0) {
        } else if (own) {
            // An object the unit holds as a constant whose own descriptor map does not name the property (a page's `window`, defined into with defineProperty):
            // its shape guard need not ask for the map, and the map gaining the name moves the descriptor epoch, which is checked instead.
            const Node& rn = g_.n[resolve(value(rcv))];
            Object* known = nullptr;
            if (config().desc_known_own && rn.op == K::ConstTagged && !fb.entries[0].is_accessor && !(fb.entries[0].word & FeedbackBody::Entry::kSlow)) {
                const Value cv = std::bit_cast<Value>(rn.imm);
                Object* o = cv.is_function() ? static_cast<Object*>(cv.as_function()) : cv.is_object() ? cv.as_object() : nullptr;
                if (o && o->has_any_descriptor_override() && o->raw_shape_word() == fb.entries[0].word && !o->find_descriptor_override(*F().chunk->names[u16(pc + 2)]) &&
                    !Object::is_binding_object(o))
                    known = o;
            }
            if (config().log) std::fprintf(stderr, "[opt]   own read: receiver %s, %s\n", rn.op == K::ConstTagged ? "known" : "not known", known ? "descriptors without the name" : "the usual guard");
            if (known) {
                epoch_guard(1, Object::descriptor_epoch());
                guarded(K::CheckShape, Rep::None, obj, -1, 1, fb.entries[0].word);
            } else {
                guarded(K::CheckShape, Rep::None, obj, -1, 0, fb.entries[0].word);
            }
            v = emit(K::LoadSlot, Rep::Tagged, obj, -1, fb.entries[0].slot_index);
        } else {
            guarded(K::CheckDense, Rep::None, obj);
            // (An int32: a dense array's elements are all in its storage, which no memory holds 2^31 of. A loop's `i < a.length` then compares integers.)
            v = config().arraylen_i32 ? emit(K::I32ToF64, Rep::F64, emit(K::ArrayLen, Rep::I32, obj, -1, 1)) : emit(K::ArrayLen, Rep::F64, obj);      // (aux 1: the int32 one, which value numbering keeps apart; widened, it compares as an integer)
        }
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::SetNamed: {
        const uint32_t rcv = reg(pc + 1), fbi = u16(pc + 4);
        if (!ok_reg(rcv) || fbi >= F().chunk->feedback.size()) return false;
        if (F().ctor) {
            // `this.name = value` in an inlined constructor: the object already has its final shape.
            uint32_t slot = 0;
            bool found = false;
            const Graph::CtorPlan& cp = g_.ctors[F().plan];
            const std::vector<std::pair<uint32_t, uint32_t>>* list = &cp.stores;
            for (const auto& [chunk, stores] : cp.supers) if (chunk == F().chunk) list = &stores;
            for (auto& [spc, sslot] : *list) if (spc == pc) { slot = sslot; found = true; }
            if (!found || resolve(value(rcv)) != resolve(value(static_cast<uint32_t>(F().this_var)))) return false;
            const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
            const int32_t val = tagged(value(acc()));
            emit(K::StoreSlot, Rep::None, obj, val, slot);
            return true;
        }
        if (F().gctor && F().this_var >= 0 && F().fnp && resolve(value(rcv)) == resolve(value(static_cast<uint32_t>(F().this_var)))) {
            // `this.name = value` in an inlined constructor of no plan: the fresh object has the shape the site's one learned transition starts from, so the store is the
            // transition: the value into the next slot and the new shape word, when the cell has the room.
            const FeedbackBody& tfb = F().chunk->feedback[fbi].read();
            if (tfb.transition_count == 1 && !tfb.transition_mega) {
                const auto& te = tfb.transitions[0];
                const Value pv = F().fnp->constructor_prototype();
                Object* pobj = pv.is_function() ? static_cast<Object*>(pv.as_function()) : pv.is_object() ? pv.as_object() : nullptr;
                const uint32_t nc = te.to_shape ? te.to_shape->slot_count() : 0;
                if (te.from_shape && te.to_shape && nc >= 1 && nc <= 64 && pobj && te.prototype == pobj && te.proto_epoch == Object::proto_epoch() &&
                    object_value(value(rcv))) {
                    const int32_t tobj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
                    epoch_guard(0, te.proto_epoch);
                    guarded(K::CheckShape, Rep::None, tobj, -1, 0, (reinterpret_cast<uint64_t>(te.from_shape) & ~JitObjectLayout::kShapeTypeMask) | static_cast<uint64_t>(Object::ObjectType::Ordinary));
                    Object::note_shape_proto(te.to_shape, pobj);      // (objects the code moves to the shape: Shape::facts)
                    guarded(K::StoreTrans, Rep::None, tobj, tagged(value(acc())), nc, reinterpret_cast<uint64_t>(te.to_shape) & ~JitObjectLayout::kShapeTypeMask);
                    return true;
                }
            }
        }
        const FeedbackBody& fb = F().chunk->feedback[fbi].read();
        if (config().store_poly && !fb.mega && !fb.transition_mega && (fb.transition_count > 0 || fb.count >= 2) && fb.count + fb.transition_count <= 4 &&
            object_value(value(rcv))) {
            // A store of a few receiver shapes (an object that has the property, or one it is added to along a learned transition), each by its own shape word
            // (K::StorePoly). Only ordinary objects: a function's or an array's header is other.
            Graph::StorePolyDesc sp;
            bool plain = true;
            const uint64_t ord = static_cast<uint64_t>(Object::ObjectType::Ordinary);
            for (uint8_t k = 0; k < fb.count && plain; k++) {
                const auto& e = fb.entries[k];
                if (e.is_accessor || (e.word & FeedbackBody::Entry::kSlow) || (e.word & FeedbackBody::Entry::kTypeBits) != ord) { plain = false; break; }
                sp.word[sp.n] = e.word; sp.kind[sp.n] = 0; sp.slot[sp.n] = e.slot_index; sp.n++;
            }
            uint64_t epoch = 0;
            for (uint8_t k = 0; k < fb.transition_count && plain; k++) {
                const auto& te = fb.transitions[k];
                const uint32_t nc = te.to_shape ? te.to_shape->slot_count() : 0;
                if (!te.from_shape || !te.to_shape || !te.prototype || nc < 1 || nc > 64 || te.proto_epoch != Object::proto_epoch()) { plain = false; break; }
                epoch = te.proto_epoch;
                sp.word[sp.n] = (reinterpret_cast<uint64_t>(te.from_shape) & ~JitObjectLayout::kShapeTypeMask) | ord;
                sp.kind[sp.n] = 1; sp.slot[sp.n] = nc;
                sp.proto[sp.n] = reinterpret_cast<uint64_t>(te.prototype);
                sp.to[sp.n] = reinterpret_cast<uint64_t>(te.to_shape) & ~JitObjectLayout::kShapeTypeMask;
                Object::note_shape_proto(te.to_shape, te.prototype);      // (objects the code moves to the shape: Shape::facts)
                sp.n++;
            }
            if (plain && sp.n >= 1) {
                const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
                if (fb.transition_count) epoch_guard(0, epoch);
                g_.store_polys.push_back(sp);
                guarded(K::StorePoly, Rep::None, obj, tagged(value(acc())), static_cast<uint32_t>(g_.store_polys.size() - 1));
                return true;
            }
        }
        // A setter found on the prototype (`set x(v)` of a class, or one defined with Object.defineProperty): the entry holds under the receiver's shape and prototype and
        // the two epochs, as a getter's does (see GetNamed), and the store is the call of that function with the receiver as `this` and the value as its argument; the
        // accumulator keeps the value.
        if (config().proto_setter_call && fb.count == 0 && !fb.mega && !fb.proto_mega && fb.proto_count == 1 && config().callfn == 1 && !F().no_light && !F().ctor) {
            const FeedbackBody::ProtoEntry& se = fb.proto_entries[0];
            if (se.is_setter && !se.is_getter && !se.absent && se.receiver_word && se.prototype && se.proto_epoch == Object::proto_epoch() &&
                se.desc_epoch == Object::descriptor_epoch() && se.cached_value.is_function() && !se.cached_value.as_function()->is_native() && object_value(value(rcv))) {
                const int32_t sobj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, (se.receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function) ? 3 : 0);
                guarded(K::CheckShape, Rep::None, sobj, -1, 0, se.receiver_word);
                guarded(K::CheckProto, Rep::None, sobj, -1, 0, reinterpret_cast<uint64_t>(se.prototype));
                epoch_guard(0, se.proto_epoch);
                epoch_guard(1, se.desc_epoch);
                uint32_t root_pc = pc;
                for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) root_pc = g_.funcs[k].call_pc;
                const int32_t calleev = const_of(se.cached_value);
                const int32_t thisv = tagged(value(rcv));
                const int32_t a0 = tagged(value(acc()));
                guarded(K::CallFn, Rep::Tagged, calleev, thisv, 1u | (root_pc << 8), 0, a0);
                return true;
            }
        }
        // The same of a site that has seen a few receiver shapes (each with the setter on its prototype): the receiver's shape and prototype pick the setter (as a
        // method read of several shapes does, K::LoadProtoPoly), and the call is made with it.
        if (config().proto_setter_call && config().proto_poly && fb.count == 0 && !fb.mega && !fb.proto_mega && fb.proto_count >= 2 && fb.proto_count <= 4 &&
            config().callfn == 1 && !F().no_light && !F().ctor && object_value(value(rcv))) {
            Graph::ProtoPoly pp;
            bool ok = true;
            const bool first_fn = (fb.proto_entries[0].receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
            for (uint8_t k = 0; k < fb.proto_count && ok; k++) {
                const FeedbackBody::ProtoEntry& se = fb.proto_entries[k];
                const bool fnk = (se.receiver_word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
                if (!se.is_setter || se.is_getter || se.absent || !se.receiver_word || !se.prototype || se.proto_epoch != Object::proto_epoch() ||
                    se.desc_epoch != Object::descriptor_epoch() || !se.cached_value.is_function() || se.cached_value.as_function()->is_native() || fnk != first_fn) { ok = false; break; }
                pp.word[k] = se.receiver_word;
                pp.proto[k] = reinterpret_cast<uint64_t>(se.prototype);
                pp.kind[k] = 1;
                std::memcpy(&pp.value[k], &se.cached_value, 8);
                pp.exe[k] = reinterpret_cast<uint64_t>(se.cached_value.as_function()->get_executable().get());
            }
            if (ok) {
                pp.n = fb.proto_count;
                const int32_t pobj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, first_fn ? 3 : 0);
                epoch_guard(0, Object::proto_epoch());
                epoch_guard(1, Object::descriptor_epoch());
                pp.same_shape = config().proto_poly_shape;
                for (uint8_t k = 1; k < pp.n; k++) if (pp.word[k] != pp.word[0]) pp.same_shape = false;
                if (pp.same_shape) guarded(K::CheckShape, Rep::None, pobj, -1, 0, pp.word[0]);
                else if (config().shape_facts) for (uint8_t k = 0; k < pp.n; k++) shape_facts_guard(pp.word[k]);
                g_.proto_polys.push_back(pp);
                const int32_t setter = guarded(K::LoadProtoPoly, Rep::Tagged, pobj, -1, static_cast<uint32_t>(g_.proto_polys.size() - 1));
                uint32_t root_pc = pc;
                for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) root_pc = g_.funcs[k].call_pc;
                const int32_t thisv = tagged(value(rcv));
                const int32_t a0 = tagged(value(acc()));
                guarded(K::CallFn, Rep::Tagged, setter, thisv, 1u | (root_pc << 8), 0, a0);
                return true;
            }
        }
        if (fb.count < 1 || fb.mega || fb.entries[0].is_accessor || (fb.entries[0].word & FeedbackBody::Entry::kSlow)) return false;
        // A site that also adds the property (a constructor's `this.x = ...` sees both: an object that has it, and a new one) would leave the unit for every object
        // of the other kind; the runtime's store does both.
        if (config().set_transition_rt && fb.transition_count > 0) return false;
        if (!object_value(value(rcv))) return false;
        const bool fnrecv = (fb.entries[0].word & FeedbackBody::Entry::kTypeBits) == static_cast<uint64_t>(Object::ObjectType::Function);
        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)), -1, fnrecv ? 3 : 0);
        guarded(K::CheckShape, Rep::None, obj, -1, 0, fb.entries[0].word);
        const int32_t val = tagged(value(acc()));
        emit(K::StoreSlot, Rep::None, obj, val, fb.entries[0].slot_index);
        return true;
    }
    case Op::GetKeyed: {
        const uint32_t rcv = reg(pc + 1);
        if (!ok_reg(rcv)) return false;
        if (const int kind = typed_kind(pc + 2); kind >= 0) {
            if (!object_value(value(rcv)) || !numeric_value(value(acc()))) return false;
            const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(acc())));
            const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
            // The view's checks and where its elements start are values of their own: the same view read twice checks once, and a loop over a view
            // that does not change checks it before the loop. An element that is an int32 whatever it holds comes out as one.
            guarded(K::CheckTyped, Rep::None, obj, -1, static_cast<uint32_t>(kind));
            const int32_t data = emit(K::TypedData, Rep::Ptr, obj);
            if (typed_int32_kind(kind)) set(acc(), emit(K::I32ToF64, Rep::F64, guarded(K::LoadTyped, Rep::I32, obj, idx, static_cast<uint32_t>(kind), 0, data)));
            else set(acc(), guarded(K::LoadTyped, Rep::F64, obj, idx, static_cast<uint32_t>(kind), 0, data));
            return true;
        }
        // A cautious unit (a large chunk that keeps leaving its units) reads its own elements through the generic keyed read, which reads a dense array's
        // element itself with no call: a site that has never run says "dense array" like one that has, and learning them one rebuild of a large unit at a time costs more.
        if (cf_ == 0 && soft() && config().soft_keyed && config().rt_dense_index &&
            !(config().soft_keyed_seen && [&] { const KeyedFeedback* kf = F().chunk->ic_feedback && read_u16(code, pc + 2) < F().chunk->ic_feedback->keyed_feedback.size() ? F().chunk->ic_feedback->keyed_feedback[read_u16(code, pc + 2)].get() : nullptr;
                                                 return kf && kf->saw_dense && !kf->other_receiver && !kf->plain_elems && kf->elem_kind == 0 && !kf->plain_failed; }()))
            return false;   // (a site that has read a dense array's element, KeyedFeedback::saw_dense, is taken for one all the same)
        if (!dense_array_receiver(pc + 2) || (plain_site && (cf_ == 0 ? avoided(pc) : generic_here))) {
            // (What was a step: not a dense array just now, and the interpreter has met the plain-element road at this site.)
            if (plain_keyed(pc + 2) && object_value(value(rcv)) && numeric_value(value(acc()))) {
                const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(acc())));
                const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
                guarded(K::CheckPlainElems, Rep::None, obj, -1, 1);      // (a read: an arguments object's elements too, as plain_element_slot reads them)
                JitCode::OptUnit::RtDesc* pdesc = nullptr;
                {
                    auto pd = std::make_unique<JitCode::OptUnit::RtDesc>();
                    pd->owner = F().gbody ? F().gbody : (F().fnp ? F().fnp : (g_.frame ? g_.frame->owner : nullptr));
                    pd->kf = F().chunk->ic_feedback->keyed(read_u16(code, pc + 2));
                    pdesc = pd.get();
                    g_.rtdescs.push_back(std::move(pd));
                }
                set(acc(), guarded(K::LoadElemPlain, Rep::Tagged, obj, idx, 0, reinterpret_cast<uint64_t>(pdesc)));
                return true;
            }
            if (config().log) std::fprintf(stderr, "[opt] GetKeyed pc %u: receiver r%u not a dense array (plain feedback %d, object %d, numeric key %d)\n", in.pc, rcv, int(plain_keyed(pc + 2)), int(object_value(value(rcv))), int(numeric_value(value(acc()))));
            return false;
        }
        if (!object_value(value(rcv)) || !numeric_value(value(acc()))) { if (config().log) std::fprintf(stderr, "[opt] GetKeyed pc %u: receiver object=%d (node %s rep %s) key numeric=%d\n", in.pc, int(object_value(value(rcv))), kname(g_.n[resolve(value(rcv))].op), rname(g_.n[resolve(value(rcv))].rep), int(numeric_value(value(acc())))); return false; }
        const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(acc())));
        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
        guarded(K::CheckDense, Rep::None, obj);
        set(acc(), guarded(K::LoadElem, Rep::Tagged, obj, idx));
        return true;
    }
    case Op::SetKeyed: {
        if (F().ctor) return false;
        const uint32_t rcv = reg(pc + 1), kreg = reg(pc + 2);
        if (!ok_reg(rcv) || !ok_reg(kreg)) return false;
            // Any other receiver and key (`table[name] = fn`): Op::SetKeyed as the interpreter's handler does it, through helper_rt_setkeyed, the value
            // in the frame's accumulator.
        auto generic_set = [&]() -> bool {
            if ((config().rt_mask & 8) && !F().mixed_strict && F().chunk->ic_feedback && read_u16(code, pc + 3) < F().chunk->ic_feedback->keyed_feedback.size()) {
                auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
                d->owner = F().gbody ? F().gbody : (F().fnp ? F().fnp : (g_.frame ? g_.frame->owner : nullptr));
                d->kf = F().chunk->ic_feedback->keyed(read_u16(code, pc + 3));
                d->pc = pc;
                for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) d->pc = g_.funcs[k].call_pc;
                JitCode::OptUnit::RtDesc* dp = d.get();
                g_.rtdescs.push_back(std::move(d));
                const int32_t a = tagged(value(rcv)), b = tagged(value(kreg)), c = tagged(value(acc()));
                if (g_.root_handlers) guarded(K::Rt, Rep::Tagged, a, b, kRtSetKeyed, reinterpret_cast<uint64_t>(dp), c);
                else emit(K::Rt, Rep::Tagged, a, b, kRtSetKeyed, reinterpret_cast<uint64_t>(dp), c);
                return true;
            }
            return false;
        };
        // `obj["name"] = v` with the name known here: the site's own-slot entries and learned transitions for that name are what a SetNamed site of it would
        // hold, so the store is SetNamed's of a few shapes (K::StorePoly), each by its shape word. Only ordinary objects, as there.
        if (config().const_key_shape && !((cf_ == 0 && avoided(pc)) || generic_here) && F().chunk->ic_feedback && u16(pc + 3) < F().chunk->ic_feedback->keyed_feedback.size()) {
            const Node& kn = g_.n[resolve(value(kreg))];
            const KeyedFeedback* kf = F().chunk->ic_feedback->keyed(u16(pc + 3));
            uint32_t idx_unused;
            if (kn.op == K::ConstTagged && kf && !kf->mega && !kf->transition_mega && object_value(value(rcv))) {
                const Value kv = std::bit_cast<Value>(kn.imm);
                if (kv.is_string() && !kv.as_string()->is_link() && !array_index_key(kv, idx_unused)) {
                    const std::string& kstr = kv.as_string()->str();
                    Graph::StorePolyDesc sp;
                    bool plain = true;
                    const uint64_t ord = static_cast<uint64_t>(Object::ObjectType::Ordinary);
                    for (uint8_t k = 0; k < kf->count && plain; k++) {
                        const KeyedFeedback::Entry& e = kf->entries[k];
                        if (e.key != kstr) continue;
                        if (e.type != static_cast<uint8_t>(Object::ObjectType::Ordinary) || !e.shape || sp.n == 4) { plain = false; break; }
                        sp.word[sp.n] = (reinterpret_cast<uint64_t>(e.shape) & ~JitObjectLayout::kShapeTypeMask) | ord;
                        sp.kind[sp.n] = 0; sp.slot[sp.n] = e.slot_index; sp.n++;
                    }
                    uint64_t epoch = 0;
                    bool any_trans = false;
                    for (uint8_t k = 0; k < kf->transition_count && plain; k++) {
                        const KeyedFeedback::TransitionEntry& te = kf->transitions[k];
                        if (te.key != kstr) continue;
                        const uint32_t nc = te.to_shape ? te.to_shape->slot_count() : 0;
                        if (sp.n == 4 || !te.from_shape || !te.to_shape || !te.prototype || nc < 1 || nc > 64 || te.proto_epoch != Object::proto_epoch()) { plain = false; break; }
                        epoch = te.proto_epoch;
                        any_trans = true;
                        sp.word[sp.n] = (reinterpret_cast<uint64_t>(te.from_shape) & ~JitObjectLayout::kShapeTypeMask) | ord;
                        sp.kind[sp.n] = 1; sp.slot[sp.n] = nc;
                        sp.proto[sp.n] = reinterpret_cast<uint64_t>(te.prototype);
                        sp.to[sp.n] = reinterpret_cast<uint64_t>(te.to_shape) & ~JitObjectLayout::kShapeTypeMask;
                        sp.n++;
                    }
                    if (plain && sp.n >= 1) {
                        for (uint8_t k = 0; k < sp.n; k++)
                            if (sp.kind[k] == 1) Object::note_shape_proto(reinterpret_cast<const Shape*>(sp.to[k]), reinterpret_cast<Object*>(sp.proto[k]));
                        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
                        if (any_trans) epoch_guard(0, epoch);
                        g_.store_polys.push_back(sp);
                        guarded(K::StorePoly, Rep::None, obj, tagged(value(acc())), static_cast<uint32_t>(g_.store_polys.size() - 1));
                        return true;
                    }
                }
            }
        }
        if (generic_keyed_set) return generic_set();
        if (const int kind = typed_kind(pc + 3); kind >= 0) {
            if (!object_value(value(rcv)) || !numeric_value(value(kreg)) || !numeric_value(value(acc()))) return false;
            const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(kreg)));
            const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
            const int32_t val = num(value(acc()));
            guarded(K::CheckTyped, Rep::None, obj, -1, static_cast<uint32_t>(kind));
            // An int32 stored to an integer element is its low bits, which is what the double's truncation would give: no conversion back (imm 1).
            const int32_t vi = resolve(val);
            const bool from_int = kind != static_cast<int>(TypedArrayBase::ArrayType::FLOAT32) && kind != static_cast<int>(TypedArrayBase::ArrayType::FLOAT64) &&
                                  g_.n[vi].op == K::I32ToF64;
            if (from_int) guarded(K::StoreTyped, Rep::None, obj, idx, static_cast<uint32_t>(kind), 1, resolve(g_.n[vi].a));
            else guarded(K::StoreTyped, Rep::None, obj, idx, static_cast<uint32_t>(kind), 0, val);
            return true;
        }
        // (A cautious unit's element stores too, as its reads: see GetKeyed.)
        if (cf_ == 0 && soft() && config().soft_stores && config().rt_dense_store && generic_set()) return true;
        if (!dense_array_receiver(pc + 3) || (plain_site && (cf_ == 0 ? avoided(pc) : generic_here))) {
            if (config().log && !(plain_keyed(pc + 3) && object_value(value(rcv)) && numeric_value(value(kreg)))) std::fprintf(stderr, "[opt] SetKeyed pc %u: not dense; plain feedback %d, receiver object %d (node %s), key numeric %d\n", in.pc, int(plain_keyed(pc + 3)), int(object_value(value(rcv))), kname(g_.n[resolve(value(rcv))].op), int(numeric_value(value(kreg))));
            if (plain_keyed(pc + 3) && !F().mixed_strict && object_value(value(rcv)) && numeric_value(value(kreg))) {
                const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(kreg)));
                const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
                guarded(K::CheckPlainElems, Rep::None, obj);
                JitCode::OptUnit::RtDesc* pdesc = nullptr;
                {
                    auto pd = std::make_unique<JitCode::OptUnit::RtDesc>();
                    pd->owner = F().gbody ? F().gbody : (F().fnp ? F().fnp : (g_.frame ? g_.frame->owner : nullptr));
                    pd->kf = F().chunk->ic_feedback->keyed(read_u16(code, pc + 3));
                    pdesc = pd.get();
                    g_.rtdescs.push_back(std::move(pd));
                }
                guarded(K::StoreElemPlain, Rep::None, obj, idx, 0, reinterpret_cast<uint64_t>(pdesc), tagged(value(acc())));
                return true;
            }
            if (generic_set()) return true;
            return false;
        }
        if (!object_value(value(rcv)) || !numeric_value(value(kreg)) || avoided(pc)) return generic_set();
        const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(kreg)));
        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
        guarded(K::CheckDenseSt, Rep::None, obj);
        const int32_t val = tagged(value(acc()));
        guarded(K::StoreElem, Rep::None, obj, idx, 0, 0, val);
        return true;
    }

    case Op::Jump: {
        Block& B = g_.b[cb_];
        B.term.kind = T::Jump;
        B.term.t = B.succs[0];
        ended = true;
        return true;
    }
    case Op::LdaTdz: case Op::LdaTdzStar: {
        const bool fused = op == Op::LdaTdzStar;
        const uint32_t dst = fused ? reg(pc + 1) : 0;
        if (fused && !ok_reg(dst)) return false;
        uint64_t tdz = kTdzBits;
        const int32_t v = emit(K::ConstTagged, Rep::Tagged, -1, -1, 0, tdz);
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::ToPropertyKey: case Op::ToPropertyKeyStrict: {
        // A number is left alone (the keyed access that follows converts it) where the profile has seen only numbers; anything else goes through the runtime, which
        // the unit skips for a string (and for ToPropertyKey a number), the key as it is.
        if (op == Op::ToPropertyKey && numeric_value(value(acc())) && !F().chunk->saw_odd_operand(pc)) {
            set(acc(), num(value(acc())));
            return true;
        }
        if (!config().rt_propkey) return op == Op::ToPropertyKey && numeric_value(value(acc())) ? (set(acc(), num(value(acc()))), true) : false;
        uint32_t key_root_pc = pc;
        for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) key_root_pc = g_.funcs[k].call_pc;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->pc = key_root_pc;
        d->t_type = op == Op::ToPropertyKeyStrict ? 1 : 0;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        set(acc(), runtime(tagged(value(acc())), -1, kRtToPropKey, reinterpret_cast<uint64_t>(dp)));
        return true;
    }
    case Op::CheckObjectCoercible: {
        const int32_t v = tagged(value(acc()));
        set(acc(), guarded(K::CheckNotNullish, Rep::Tagged, v));
        return true;
    }
    case Op::JumpIfNotNumber: {
        // The dispatch of a switch over numbers: leaves for the branch target unless the accumulator is a number.
        // (the test is "a number", its two ways the other way round: no negation for the branch to test)
        const int32_t c = emit(K::IsNum, Rep::Bool, tagged(value(acc())));
        Block& B = g_.b[cb_];
        B.term.kind = T::Branch;
        B.term.cond = c;
        B.term.t = B.succs[1];
        B.term.f = B.succs[0];
        ended = true;
        return true;
    }
    case Op::JumpIfNotInt32: {
        // The dispatch of a switch whose cases are all int32 values: stays only for a whole number in int32 range. Its bits as a double truncated and widened
        // again are that double exactly for such a number and for no other value (anything else reads as a fraction, out of range, a NaN or +Infinity), so the
        // test needs no type check. On the way that stays the discriminant is that widened whole number, which the binary search's compares then narrow to
        // integer compares (a -0 becomes +0, equal to the same cases).
        const int32_t v = tagged(value(acc()));
        const int32_t f = emit(K::RawF64, Rep::F64, v);
        const int32_t w = emit(K::I32ToF64, Rep::F64, emit(K::TruncKey, Rep::I32, f));
        const int32_t c = emit(K::EqF, Rep::Bool, w, f);
        Block& B = g_.b[cb_];
        B.term.kind = T::Branch;
        B.term.cond = c;
        B.term.t = B.succs[1];
        B.term.f = B.succs[0];
        // Only the switch's own copy (the temporary the Ldar before this read) and the accumulator are rebound, and only on the way that stays, when it is
        // entered from here alone.
        const int32_t ft = B.succs[1];
        Block& S = g_.b[ft];
        if (S.preds.size() == 1 && !S.synthetic) {
            write_var(acc(), ft, w);
            const int32_t i = in.pc < F().insn_at.size() ? F().insn_at[in.pc] : -1;
            if (i >= 1) {
                const Insn& prev = F().insns[i - 1];
                if (static_cast<Op>(prev.op) == Op::Ldar) {
                    const uint32_t r = reg(prev.pc + 1);
                    if (ok_reg(r) && resolve(value(r)) == resolve(v)) write_var(r, ft, w);
                }
            }
        }
        ended = true;
        return true;
    }
    case Op::JumpIfNullish: case Op::JumpIfNotNullish: case Op::JumpIfNotUndefined: {
        const int32_t v = tagged(value(acc()));
        int32_t c;
        if (op == Op::JumpIfNotUndefined) {
            const int32_t undef = const_of(Value());
            c = emit(K::NotBool, Rep::Bool, emit(K::EqTag, Rep::Bool, v, undef));
        } else {
            c = emit(K::IsNullish, Rep::Bool, v);
        }
        // (JumpIfNotNullish branches on "nullish" with its two ways the other way round: the branch can then be the comparison itself)
        const bool flip = op == Op::JumpIfNotNullish;
        Block& B = g_.b[cb_];
        B.term.kind = T::Branch;
        B.term.cond = c;
        B.term.t = B.succs[flip ? 1 : 0];       // the branch target; the fall-through is succs[1]
        B.term.f = B.succs[flip ? 0 : 1];
        ended = true;
        return true;
    }
    case Op::CreateObjectT: {
        const uint32_t ti = u16(pc + 1);
        const auto* ic = F().chunk->ic_feedback.get();
        if (!ic || ti >= ic->literal_templates.size() || !ic->literal_templates[ti].shape) return false;
        set(acc(), guarded(K::NewLiteral, Rep::Tagged, -1, -1, 0, reinterpret_cast<uint64_t>(&ic->literal_templates[ti])));
        return true;
    }
    case Op::CreateArrayConst: {
        const uint32_t start = u16(pc + 1), count = u16(pc + 3);
        if (count == 0 || count > 64 || start + count > F().chunk->constants.size()) return false;
        set(acc(), guarded(K::NewArrayConst, Rep::Tagged, -1, -1, count, reinterpret_cast<uint64_t>(F().chunk->constants.data() + start)));
        return true;
    }
    case Op::CreateArray: {
        const uint32_t n = u16(pc + 1);
        if (n > 64) return false;
        set(acc(), guarded(K::NewArray, Rep::Tagged, -1, -1, n));
        return true;
    }
    case Op::DefineElement: {
        // An element of an array literal, at an index the code made out of a constant: appended where the array stands.
        const uint32_t rcv = reg(pc + 1), kreg = reg(pc + 2);
        if (!ok_reg(rcv) || !ok_reg(kreg) || !object_value(value(rcv))) return false;
        const Node& kn = g_.n[resolve(value(kreg))];
        if (kn.op != K::ConstF64) return false;
        double d;
        std::memcpy(&d, &kn.imm, 8);
        if (!(d >= 0 && d < 65536 && d == std::floor(d))) return false;
        const int32_t obj = tagged(value(rcv));
        const int32_t val = tagged(value(acc()));
        guarded(K::DefineElem, Rep::None, obj, val, static_cast<uint32_t>(d));
        return true;
    }
    case Op::DefineOwn: {
        // A property of a literal made from a template: the object has its final shape, the value goes in its slot.
        const uint32_t rcv = reg(pc + 1), fbi = u16(pc + 4);
        if (!ok_reg(rcv) || fbi >= F().chunk->feedback.size()) return false;
        const FeedbackBody* fb = F().chunk->feedback[fbi].peek();
        if (!fb || !fb->lit_shape() || !object_value(value(rcv))) return false;
        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, tagged(value(rcv)));
        guarded(K::CheckShape, Rep::None, obj, -1, 0, reinterpret_cast<uint64_t>(fb->lit_shape()) | JitObjectLayout::kOrdinaryType);
        emit(K::StoreSlot, Rep::None, obj, tagged(value(acc())), fb->lit_slot());
        return true;
    }
    case Op::JumpIfTrue: case Op::JumpIfFalse: {
        Block& B = g_.b[cb_];
        const int32_t c = boolean(value(acc()));
        B.term.kind = T::Branch;
        B.term.cond = c;
        // succs[0] is the branch target, succs[1] the fall-through.
        B.term.t = op == Op::JumpIfTrue ? B.succs[0] : B.succs[1];
        B.term.f = op == Op::JumpIfTrue ? B.succs[1] : B.succs[0];
        ended = true;
        return true;
    }
    case Op::Return: {
        int32_t v = tagged(value(acc()));
        if (cf_ != 0 && (F().ctor || F().gctor)) {
            // `new` yields the object unless the constructor returns another: only a body that returns nothing is inlined.
            const Node& rn = g_.n[resolve(v)];
            if (rn.op != K::ConstTagged || rn.imm != std::bit_cast<uint64_t>(Value())) return false;
            v = tagged(value(static_cast<uint32_t>(F().this_var)));
        }
        Block& B = g_.b[cb_];
        if (cf_ != 0) {
            // An inlined callee: the result is the caller's accumulator and control goes on after the call.
            if (B.succs.size() != 1) return fail("inlined return without its continuation");
            B.term.kind = T::Jump;
            B.term.t = B.succs[0];
            set(g_.funcs[F().parent].acc_var, v);
            ended = true;
            return true;
        }
        B.term.kind = T::Return;
        B.term.cond = v;
        ended = true;
        return true;
    }
    case Op::CallViaFunctionCallWide:
        return call_via(in);
    case Op::SuperCall: {
        const int32_t callee = site_of(cf_, pc);
        if (callee < 0) return false;
        if (!inline_enter(in, callee, ended)) {
            if (!g_.failed_site.first) g_.failed_site = {F().chunk, pc};
            fail("super() could not be entered");
            g_.b[cb_].term.kind = T::Bail;
            ended = true;
        }
        return true;
    }
    case Op::LdaArgAt: {
        if (cf_ == 0 || F().argarr < 0 || !numeric_value(value(acc()))) return false;
        const int32_t idx = guarded(K::ToIndex, Rep::I32, num(value(acc())));
        const int32_t obj = guarded(K::CheckObj, Rep::Ptr, F().argarr);
        guarded(K::CheckDense, Rep::None, obj);
        set(acc(), guarded(K::LoadElem, Rep::Tagged, obj, idx));
        return true;
    }
    case Op::LdaFrameArgsMarker: {
        // The marker that stands for the frame's own arguments (the next CallViaFunctionApply reads them): an inlined callee whose arguments the unit holds keeps it as a
        // value, which a deoptimization writes back as it is, to a frame rebuilt with those arguments.
        if (cf_ == 0 || F().args_var < 0) return false;
        set(acc(), const_of(Value::vm_tdz_sentinel()));
        return true;
    }
    case Op::CallViaFunctionApply: {
        if (cf_ == 0 || !frame_apply(cf_, in)) return false;
        const int32_t callee = site_of(cf_, pc);
        if (callee < 0) return false;
        // (the arguments register still holds the marker: nothing between them wrote it)
        const uint32_t ar = F().var_base + code[pc + 2] + 1;
        if (ar >= F().acc_var) return false;
        const Node& an = g_.n[resolve(value(ar))];
        if (an.op != K::ConstTagged || an.imm != std::bit_cast<uint64_t>(Value::vm_tdz_sentinel())) return false;
        if (!inline_enter(in, callee, ended)) {
            if (!g_.failed_site.first) g_.failed_site = {F().chunk, pc};
            fail("an inlined call could not be entered");
            g_.b[cb_].term.kind = T::Bail;
            ended = true;
        }
        return true;
    }
    case Op::CallViaFunctionCall: {
        const int32_t callee = site_of(cf_, pc);
        if (callee < 0) {
            const int32_t poly = poly_of(cf_, pc);
            if (poly >= 0) {
                if (!poly_dispatch(poly, 0, ended)) {
                    if (!g_.failed_site.first) g_.failed_site = {F().chunk, pc};
                    fail("a polymorphic call could not be entered");
                    g_.b[cb_].term.kind = T::Bail;
                    ended = true;
                }
                return true;
            }
            return call_via(in);
        }
        if (!inline_enter(in, callee, ended)) {
            if (!g_.failed_site.first) g_.failed_site = {F().chunk, pc};
            fail("an inlined call could not be entered");
            g_.b[cb_].term.kind = T::Bail;
            ended = true;
        }
        return true;
    }
    case Op::GetIterator: {
        // for-of over a dense array: walked by index, the register that would hold `next` holds the number 0 (what ForOfStatement::get_iterator hands back for it).
        if (cf_ != 0) return false;
        const uint32_t next_r = reg(pc + 1);
        if (!ok_reg(next_r)) return false;
        const int32_t arr = guarded(K::CheckObj, Rep::Ptr, tagged(value(acc())));
        guarded(K::CheckIterArray, Rep::None, arr);
        set(next_r, const_of(Value(0.0)));
        return true;
    }
    case Op::IteratorNextOrJump: {
        // A for-of over a dense array, or a step of an array pattern over one (the index form). The element is read at the start
        // of the block that continues (see iter_pending_): the loop's end is decided here, by the index and the length.
        if (cf_ != 0) return false;
        const uint32_t iter_r = reg(pc + 1), next_r = reg(pc + 2);
        Block& B = g_.b[cb_];
        if (!ok_reg(iter_r) || !ok_reg(next_r) || B.succs.size() != 2) return false;
        const uint32_t target_pc = static_cast<uint32_t>(static_cast<int64_t>(pc) + in.len + i16(pc + 3));
        // Neither the accumulator nor the index is written at the end (the element and the index after it are set where the loop goes on), so the
        // exit path may read both: the next step of an array pattern reads the index behind its `done` test, and a handler around the loop counts
        // the accumulator as live.
        (void)target_pc;
        if (g_.b[B.succs[1]].preds.size() != 1) return false;   // (what is set where the loop goes on must be for this step alone)
        const int32_t idxn = num(value(next_r));
        if (idxn < 0) return false;
        if (config().str_iter && F().chunk->odd_bits(pc) == 2) {
            // A string in the index form (the interpreter noted one here): the number is a byte offset, and a single-byte string's bytes are its characters.
            const int32_t str = guarded(K::CheckObj, Rep::Ptr, tagged(value(iter_r)), -1, 2);
            const int32_t slen = guarded(K::StrLen, Rep::F64, str);
            const int32_t sdone = emit(K::GeF, Rep::Bool, idxn, slen);
            iter_pending_[B.succs[1]] = {str, idxn, pc, next_r, true};
            B.term.kind = T::Branch;
            B.term.cond = sdone;
            B.term.t = B.succs[0];
            B.term.f = B.succs[1];
            ended = true;
            return true;
        }
        const int32_t arr = guarded(K::CheckObj, Rep::Ptr, tagged(value(iter_r)));
        guarded(K::CheckDense, Rep::None, arr);
        const int32_t len = emit(K::ArrayLen, Rep::F64, arr);
        const int32_t done = emit(K::GeF, Rep::Bool, idxn, len);
        iter_pending_[B.succs[1]] = {arr, idxn, pc, next_r};
        B.term.kind = T::Branch;
        B.term.cond = done;
        B.term.t = B.succs[0];
        B.term.f = B.succs[1];
        ended = true;
        return true;
    }
    case Op::EnterLoopEnv: case Op::AdvanceLoopEnv: {
        if (!F().chunk->env) return false;
        const uint32_t idx = u16(pc + 1);
        if (idx >= F().chunk->env->loop_envs.size()) return false;
        if (cf_ == 0) {
            if (op != Op::EnterLoopEnv) return false;
            emit(K::FrameOp, Rep::None, -1, -1, static_cast<uint32_t>(op), idx);
            return true;
        }
        if (F().cur_env_var < 0 || F().chunk->env->loop_envs[idx].size() > 8) return false;
        const int32_t ne = guarded(op == Op::EnterLoopEnv ? K::NewBlockEnv : K::AdvanceEnv, Rep::Tagged, tagged(value(static_cast<uint32_t>(F().cur_env_var))), -1, idx, reinterpret_cast<uint64_t>(F().chunk));
        set(static_cast<uint32_t>(F().cur_env_var), ne);
        return true;
    }
    case Op::ExitLoopEnv: {
        if (cf_ == 0) {
            emit(K::FrameOp, Rep::None, -1, -1, static_cast<uint32_t>(op), 0);
            return true;
        }
        if (F().cur_env_var < 0) return false;
        set(static_cast<uint32_t>(F().cur_env_var), emit(K::EnvOuter, Rep::Tagged, tagged(value(static_cast<uint32_t>(F().cur_env_var)))));
        return true;
    }
    case Op::CreateClosure: {
        if (!F().chunk->closures) return false;
        const uint32_t idx = u16(pc + 1);
        if (idx >= F().chunk->closures->size()) return false;
        if (cf_ == 0) {
            // A plain function (no arrow: it would take the frame's `this` and new.target) the root makes in the scope its frame runs in: made as an
            // inlined callee's are, from the template's image, with that scope as a node of its own.
            const ClosureTemplate& rtpl = (*F().chunk->closures)[idx];
            const bool rarrow = rtpl.plain_closure_state == 3 && rtpl.jit_arrow_image && config().inline_arrows;
            const int32_t re = config().root_closures && ((rtpl.plain_closure_state == 1 && rtpl.jit_image) || rarrow) ? root_env(0, true) : -1;
            if (re < 0) {
                set(acc(), guarded(K::FrameOp, Rep::Tagged, -1, -1, static_cast<uint32_t>(op), idx));
                return true;
            }
            // (aux: the template's index, for a frame with no call info of its own, whose closures capture its own context: the handler's way, K::FrameOp's
            // helper. imm2 bit 0 says so.)
            const int32_t id = guarded(K::NewClosure, Rep::Tagged, re, const_of(Value()), idx, reinterpret_cast<uint64_t>(&rtpl));
            g_.n[id].imm2 = (config().inline_closure ? reinterpret_cast<uint64_t>(rarrow ? rtpl.jit_arrow_image.get() : rtpl.jit_image.get()) : 0) | 1 | (rarrow ? 2 : 0);
            set(acc(), id);
            return true;
        }
        if (F().ctor || F().gctor || F().this_var < 0) return false;   // (an arrow made in a construction captures its new.target)
        // A callee with no environment of its own runs in the one its function closed over, which is what its closures capture.
        int32_t scope;
        if (F().cur_env_var >= 0) scope = tagged(value(static_cast<uint32_t>(F().cur_env_var)));
        else if (!F().chunk->env_mode && F().fn_var >= 0) scope = guarded(K::FnEnv, Rep::Tagged, tagged(value(static_cast<uint32_t>(F().fn_var))), -1, 0, 0);
        else return false;
        const ClosureTemplate& ctpl = (*F().chunk->closures)[idx];
        const int32_t id = guarded(K::NewClosure, Rep::Tagged, scope, tagged(value(static_cast<uint32_t>(F().this_var))), 0,
                                   reinterpret_cast<uint64_t>(&ctpl));
        // (imm2: the template's image of a closure, read here: the emitter may run on the compile thread. Made once and never changed, it lives as long as the template.)
        if (config().inline_closure && ctpl.plain_closure_state == 1 && ctpl.jit_image) g_.n[id].imm2 = reinterpret_cast<uint64_t>(ctpl.jit_image.get());
        else if (config().inline_closure && config().inline_arrows && ctpl.plain_closure_state == 3 && ctpl.jit_arrow_image)
            g_.n[id].imm2 = reinterpret_cast<uint64_t>(ctpl.jit_arrow_image.get()) | 2;      // (bit 1: an arrow, whose `this` is the operand)
        set(acc(), id);
        return true;
    }
    case Op::Call: case Op::CallResolved: case Op::Construct: {
        const int32_t callee = site_of(cf_, pc);
        if (callee < 0) {
            const int32_t poly = poly_of(cf_, pc);
            if (poly >= 0) {
                if (!poly_dispatch(poly, 0, ended)) {
                    if (!g_.failed_site.first) g_.failed_site = {F().chunk, pc};
                    fail("a polymorphic call could not be entered");
                    g_.b[cb_].term.kind = T::Bail;
                    ended = true;
                }
                return true;
            }
            return op == Op::Construct ? call_fn(in) : (native_call(in) || call_fn(in));
        }
        if (!inline_enter(in, callee, ended)) {
            // The blocks of the callee are already wired in: it is all or nothing, so build again without this site.
            if (!g_.failed_site.first) g_.failed_site = {F().chunk, pc};
            fail("an inlined call could not be entered");
            g_.b[cb_].term.kind = T::Bail;
            ended = true;
        }
        return true;
    }
    default:
        return false;
    }
}

inline bool Builder::translate_block(int32_t blk) {
    cb_ = blk;
    Block& B0 = g_.b[blk];
    cf_ = B0.func;
    if (B0.exit_pc >= 0) {
        flush_all(B0.exit_pc);
        g_.b[blk].term.kind = T::Bail;
        g_.b[blk].term.tpc = static_cast<uint32_t>(B0.exit_pc);
        return true;
    }
    if (B0.poly_kind) {
        auto& ps = F().polys[B0.poly_site];
        begin_op(ps.call.pc);
        bool ended = false;
        bool ok;
        if (B0.poly_kind == 1) {
            ok = poly_dispatch(B0.poly_site, B0.poly_t, ended);
        } else if (B0.poly_kind == 3) {
            ok = call_fn(ps.call);
            Block& B = g_.b[blk];
            B.term.kind = T::Jump;
            B.term.t = B.succs[0];
        } else {
            const bool last = !ps.fallback && static_cast<size_t>(B0.poly_t) + 1 == ps.callees.size();
            ok = inline_define(ps.call, ps.callees[B0.poly_t], ps.fv, last);
            Block& B = g_.b[blk];
            B.term.kind = T::Jump;
            B.term.t = B.succs[0];
        }
        if (!ok) {
            if (!g_.failed_site.first) g_.failed_site = {F().chunk, ps.pc};
            fail("a polymorphic call could not be entered");
            g_.b[blk].term.kind = T::Bail;
        }
        return true;
    }
    if (B0.synthetic || B0.first_insn < 0) {
        // Entry block or landing block: nothing to translate. The terminator is a jump to the only successor.
        B0.term.kind = T::Jump;
        B0.term.t = B0.succs[0];
        return true;
    }
    // (A native thunk's own callee is the unit's whole body: its cold blocks are compiled as well, generically where there is nothing to go by. Left as traps, each one
    // the body met would throw the thunk away and build it again.)
    const bool thunk_body = g_.native_thunk && g_.thunk_big && cf_ != 0 && F().parent == 0 && config().thunk_warm;
    if (B0.cold && !thunk_body && !(cf_ != 0 && avoid_ && !avoid_->warm_in.empty() && avoid_->warm_in.count({F().chunk, F().insns[B0.first_insn].pc}))) {
        // Never executed: reaching it means the speculation was wrong; leave through the deopt path (which, in a callee,
        // rebuilds the interpreter frames).
        begin_op(F().insns[B0.first_insn].pc);
        guarded(K::Trap, Rep::None, -1);
        g_.b[blk].term.kind = T::Bail;
        g_.b[blk].term.tpc = F().insns[B0.first_insn].pc;
        return true;
    }
    if (B0.loop_header) emit(K::Poll, Rep::None);
    if (auto ip = iter_pending_.find(blk); ip != iter_pending_.end()) {
        // The loop goes on: the element, and the index after it. A hole or an element out of the storage leaves for the interpreter, which has not moved the index.
        const IterPending p = ip->second;
        begin_op(p.pc);
        const int32_t i32 = guarded(K::ToIndex, Rep::I32, p.idx);
        const int32_t el = guarded(p.str ? K::StrElem : K::LoadElem, Rep::Tagged, p.arr, i32);
        set(acc(), el);
        set(p.next_r, emit(K::AddF, Rep::F64, p.idx, const_of(Value(1.0))));
    }
    bool ended = false;
    for (int32_t i = B0.first_insn; i <= B0.last_insn && !ended; i++) {
        const Insn in = F().insns[i];
        begin_op(in.pc);
        if (!translate(in, ended) && !runtime_op(in)) {
            if (cf_ != 0) {
                // A callee is only worth inlining when all of it is ours: there is no register bank to step it in.
                if (config().log) std::fprintf(stderr, "[opt] callee step %s (env_mode=%d params=%zu locals=%zu hops=%u)\n", op_name(static_cast<Op>(in.op)), F().chunk->env_mode, F().chunk->env ? F().chunk->env->env_params.size() : 0, F().chunk->env ? F().chunk->env->env_locals.size() : 0, static_cast<Op>(in.op) == Op::LdaEnvSlotAt ? F().chunk->code[in.pc + 1] : 0u);
                if (!g_.failed_site.first) g_.failed_site = {g_.funcs[F().parent].chunk, F().call_pc};
                return fail("an inlined callee needs a step");
            }
            step(in, ended);
        }
    }
    if (!ended) {
        Block& B = g_.b[blk];
        if (B.succs.size() != 1) return fail("block falls off the end");
        B.term.kind = T::Jump;
        B.term.t = B.succs[0];
    }
    return true;
}

// ===========================================================================
// build()
// ===========================================================================

inline std::vector<int32_t> Builder::compute_rpo() {
    std::vector<int32_t> post;
    std::vector<uint8_t> seen(g_.b.size(), 0);
    std::vector<std::pair<int32_t, size_t>> stack;
    for (int32_t e : g_.entries) {
        if (seen[e]) continue;
        seen[e] = 1;
        stack.push_back({e, 0});
        while (!stack.empty()) {
            auto& [blk, idx] = stack.back();
            if (idx < g_.b[blk].succs.size()) {
                const int32_t s = g_.b[blk].succs[idx++];
                if (!seen[s]) { seen[s] = 1; stack.push_back({s, 0}); }
            } else {
                post.push_back(blk);
                stack.pop_back();
            }
        }
    }
    std::reverse(post.begin(), post.end());
    return post;
}

// ---- inlining ----

// What the feedback says the call at `in` reaches (up to CallSite::kMaxTargets functions), when the tier can take every
// one of those bodies in: plain bytecode (no try regions, no loops), small, in this realm, that the interpreter could run
// stackless (so a deoptimization can rebuild its frame) or that is a leaf (so a deoptimization can leave through the call).
// One target is inlined behind an identity check; several are told apart by a chain of checks.
inline bool via_call_pristine_in(const BytecodeChunk& chunk, uint32_t pc, const Value& target);
inline bool via_apply_pristine_in(const BytecodeChunk& chunk, uint32_t pc, const Value& target);

inline bool Builder::inline_targets(int32_t fi, const Insn& in, std::vector<Function*>& out) {
    auto no = [&](int why) {
        if (config().log) std::fprintf(stderr, "[opt] call at pc %u of chunk %p not inlinable: %d (entry state %u, verdict %u, calls %u)\n", in.pc, static_cast<const void*>(g_.funcs[fi].chunk), why, g_.funcs[fi].chunk->opt_entry, g_.funcs[fi].chunk->inline_state, g_.funcs[fi].chunk->opt_calls);
        if (config().log && why == 12) std::fprintf(stderr, "[opt]   sites recorded: %zu\n", g_.funcs[fi].chunk->ic_feedback ? g_.funcs[fi].chunk->ic_feedback->call_sites.size() : 0);
        if (config().log && g_.funcs[fi].chunk->ic_feedback) {
            for (const auto& cs : g_.funcs[fi].chunk->ic_feedback->call_sites)
                if (cs.pc == in.pc) {
                    std::fprintf(stderr, "[opt]   site n=%u mega=%d callees:", cs.n, cs.mega);
                    for (uint8_t t = 0; t < cs.n; t++) std::fprintf(stderr, " %s", cs.fns[t] ? cs.fns[t]->get_name().c_str() : "?");
                    std::fprintf(stderr, "\n");
                }
        }
        return false;
    };
    const Func& P = g_.funcs[fi];
    uint32_t depth = 0;
    for (int32_t k = fi; g_.funcs[k].parent >= 0; k = g_.funcs[k].parent) depth++;
    // A native thunk's one call is its callee's body standing as the unit: that call is sized as a unit (thunk_insns), and the calls in the body are at the
    // depths they have in the callee's own unit.
    const bool thunk_root = g_.native_thunk && fi == 0;
    if (g_.native_thunk && g_.thunk_big && depth) depth--;
    if (depth >= config().inline_depth || in.pc + in.len >= P.chunk->code.size()) return no(1);
    const Site key{P.chunk, in.pc};
    // A call whose guards kept failing (the Avoid table holds its pc) is left as it is: a step.
    if ((no_inline_ && no_inline_->count(key)) || (avoid_ && (avoid_->no_inline.count(key) || (fi == 0 && avoid_->pcs.count(in.pc))))) return no(2);
    const auto* fb = P.chunk->ic_feedback.get();
    if (!fb) return no(3);
    for (const auto& cs : fb->call_sites) {
        if (cs.pc != in.pc) continue;
        const bool construct = static_cast<Op>(in.op) == Op::Construct;
        const bool apply = static_cast<Op>(in.op) == Op::CallViaFunctionApply;
        if (cs.mega || cs.n == 0 || cs.n > config().poly_max || ((construct || apply) && cs.n != 1)) return no(4);
        uint32_t poly_total = 0;
        for (uint8_t t = 0; t < cs.n; t++) {
            Function* fn = cs.fns[t];
            if (!fn || fn->get_function_kind() != Function::FunctionKind::Plain) return no(4);
            // (`new` of a class with no body of its own runs the one it stands in for.)
            Function* const runs = static_cast<Op>(in.op) == Op::Construct && fn->is_class_constructor() ? fn->construct_body() : fn;
            const FunctionExecutable* exe = runs->get_executable().get();
            if (!exe || !exe->bytecode_chunk || exe->owner_realm() != g_current_realm) return no(5);
            // An arrow has no `this`, `arguments`, `new.target` or `super` of its own, and a call does not give it any: one whose body reads none of them is
            // a plain function as far as the call goes, and inlines as one. (What it closes over is read the way a function's is.)
            if (fn->is_arrow()) {
                const BytecodeChunk& ac = *exe->bytecode_chunk;
                if (ac.uses_this || ac.uses_super || ac.needs_arguments || fn->has_internal_slot("__arrow_new_target__")) return no(4);
                // The site is checked against the body, so another instance of it can run here: one with a new.target, or made where `this` still waits for super(). The frame made
                // when a guard fails inside it (opt_materialize) has neither, which a body must have no way to see: it reads no new.target and makes no function that could.
                if (ac.has_nested_closures) return no(4);
                for (uint32_t at = 0; at < ac.code.size(); at += 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(ac.code[at])))) {
                    if (static_cast<Op>(ac.code[at]) == Op::LdaNewTarget) return no(4);
                }
            }
            const BytecodeChunk& c = *exe->bytecode_chunk;
            if (!construct) {
                // A function inlined into itself (a recursion): each level is another copy of its guards, and one that fails takes the whole unit with it.
                uint32_t same = 0;
                for (int32_t k = fi; k >= 0; k = g_.funcs[k].parent) if (g_.funcs[k].chunk == &c) same++;
                if (same > config().inline_recursion) return no(15);
            }
            if (construct) {
                Graph::CtorPlan plan;
                uint32_t n = 0;
                const bool sc = fn->stackless_constructible() && (!fn->is_class_constructor() || fn->plain_class_ctor());
                const bool ok = (sc || (fn->is_class_constructor() && fn->class_frame_constructible())) && ctor_plan(fn, plan, n, false);
                // A class with literal fields: its object is made with them (helper_new_object), and its body inlined as a function's.
                const bool gsc = sc || (fn->stackless_constructible() && fn->const_fields_class());
                if (config().log) std::fprintf(stderr, "[opt] new at pc %u: constructible=%d plan=%d (%s, plan.inner %s)\n", in.pc, sc, ok, fn->get_name().c_str(), plan.inner ? plan.inner->get_name().c_str() : "-");
                if (!ok && !(gsc && ctor_generic_ok(fn, n))) return no(6);
                out.push_back(fn);
                continue;
            }
            uint8_t v = c.inline_state;
            if (v & kInlineNever) return no(7);
            if (!(v & (kInlineOk | kInlineLeaf))) v = inline_classify(*exe, c, fn);
            if (v & kInlineNever || !(v & (kInlineOk | kInlineLeaf))) return no(8);
            // A method reading super.x (its home object's prototype, the frame's `this`) is inlined as itself: each closure has its own home object.
            if (c.uses_super && (c.super_via_ctx || !fn->class_slots().home_object || fn->is_arrow() || fn->is_class_constructor())) return no(8);
            if (v & kInlineEnv) {
                // An environment-mode callee the unit can make the environment of itself: seedable by index, a few bindings.
                if (!config().callee_envmode || (g_.native_thunk && !config().thunk_env) || !fn->fast_env_callable() || !c.env || !c.env->env_seed_ok || !c.env->env_keys_ready || c.env->env_seed_plan.size() > 24 || c.env_params_tdz || c.needs_arguments) return no(8);
            }
            const bool strict = (v & kInlineLeaf) ? (fn->is_strict() || exe->fast_strict) : (v & kInlineStrict) != 0;
            if (!(v & kInlineLeaf) && g_.frame->ctx->is_strict_mode() != strict && !(config().mixed_strict && mixed_strict_ok(c))) return no(9);
            // A sloppy body that reads `this` boxes a primitive receiver: only a method call can promise an object.
            if (!strict && c.uses_this && static_cast<Op>(in.op) != Op::CallResolved && static_cast<Op>(in.op) != Op::CallViaFunctionCall && !apply) return no(10);
            // `fn.apply(t, arguments)` likewise, while `apply` is Function.prototype.apply.
            if (apply && !via_apply_pristine_in(*P.chunk, in.pc, Value(fn))) return no(14);
            // `fn.call(...)` is the call of fn only while `call` is still Function.prototype.call (the unit checks that again: the epochs and fn's shape).
            if (static_cast<Op>(in.op) == Op::CallViaFunctionCall && !via_call_pristine_in(*P.chunk, in.pc, Value(fn))) return no(14);
            uint32_t n = 0;
            if (!inline_scan(fn, c, n)) return no(11);
            if (thunk_root ? n > config().thunk_insns : (n > config().inline_insns || (depth >= config().deep_from && n > (cs.n > 1 ? std::max(config().deep_insns, config().poly_deep_insns) : config().deep_insns)))) { if (config().log) std::fprintf(stderr, "[scan] too-big %u\n", n); return no(11); }
            if (thunk_root && n > config().inline_insns) g_.thunk_big = true;
            poly_total += n;
            out.push_back(fn);
        }
        if (cs.n > 1 && poly_total > config().poly_insns) { out.clear(); return no(13); }
        return true;
    }
    return no(12);
}

// ---- natives ----

// The Math functions the tier computes itself (kMathFns), by name and arity.
constexpr struct { const char* name; uint8_t arity; } kMathNames[] = {
    {"floor", 1}, {"ceil", 1}, {"trunc", 1}, {"round", 1}, {"sqrt", 1}, {"abs", 1}, {"min", 2}, {"max", 2}, {"pow", 2}, {"imul", 2},
    {"sin", 1}, {"cos", 1}, {"tan", 1}, {"atan", 1}, {"atan2", 2}, {"exp", 1}, {"log", 1}, {"asin", 1}, {"acos", 1}};
constexpr uint32_t kMathCount = sizeof(kMathNames) / sizeof(kMathNames[0]);
constexpr uint32_t kMathParseInt = kMathCount;      // kMathFns' entry after the Math ones: parseInt of a number (math_parseint)

// Natives a unit calls without a frame, and what each may be given. The helper checks these before it calls, and
// hands the call back to the interpreter (a deoptimization) for anything else: a receiver or argument that could run
// script, or a call that throws. None of these changes anything before it can throw, so running the call again there is
// the same call. recv: 1 string, 2 array, 4 plain object, 8 anything (a static function).
constexpr struct { const char* name; uint8_t recv; bool any_arg; uint8_t max_args; } kNativeRules[] = {
    {"charCodeAt", 1, false, 1}, {"charAt", 1, false, 1}, {"codePointAt", 1, false, 1}, {"indexOf", 3, false, 2},
    {"lastIndexOf", 1, false, 2}, {"slice", 3, false, 2}, {"substring", 1, false, 2}, {"substr", 1, false, 2},
    {"toLowerCase", 1, false, 0}, {"toUpperCase", 1, false, 0}, {"trim", 1, false, 0}, {"startsWith", 1, false, 2},
    {"endsWith", 1, false, 2}, {"includes", 1, false, 2}, {"fromCharCode", 8, false, 2}, {"isArray", 8, true, 1},
    {"hasOwnProperty", 4, false, 1}, {"push", 2, true, 1}, {"pop", 2, false, 0}, {"sin", 8, false, 1}, {"cos", 8, false, 1},
    {"tan", 8, false, 1}, {"atan", 8, false, 1}, {"atan2", 8, false, 2}, {"exp", 8, false, 1}, {"log", 8, false, 1},
    {"hasOwn", 8, true, 2}, {"isNaN", 8, false, 1}};

// What a call of a whitelisted native (K::CallNative) can do besides answer, for the passes that ask what a node breaks: 0 nothing (s.charCodeAt(i) and
// Array.isArray(x), which read and allocate at most: the helper's other cases run the native on a string receiver and primitive arguments, or on a proxy,
// and neither runs script); 1 what a store to an element does (a.push(x) and a.pop() write their array's elements and length, and a push may move the
// prototype epoch, but neither changes a shape, a density or a prototype, nor runs script: the helper deoptimizes whatever its dense case does not take);
// 2 anything (the call runs the native, which may run script).
inline int native_effect(const Node& nd) {
    if (nd.op != K::CallNative) return 2;
    const auto* d = reinterpret_cast<const JitCode::OptUnit::NativeDesc*>(nd.imm);
    if (!d || !config().native_effects) return 2;
    if (d->special == 1 || d->special == 5) return 0;
    if (d->special == 2 || d->special == 6) return 1;
    return 2;
}
// The node's op as the passes that ask what it breaks should see it.
inline K effect_op(const Node& nd) {
    if (nd.op != K::CallNative) return nd.op;
    const int e = native_effect(nd);
    return e == 0 ? K::ConstI32 : e == 1 ? K::StoreElem : K::CallNative;
}

inline bool Builder::generic_op(const Insn& in) {
    if (F().no_light) return false;
    const uint8_t* code = F().chunk->code.data();
    const Op op = static_cast<Op>(in.op);
    const uint32_t pc = in.pc;
    auto reg = [&](uint32_t at) -> uint32_t { return F().var_base + code[at]; };
    auto ok_reg = [&](uint32_t r) { return r < F().acc_var; };
    uint32_t root_pc = pc;
    for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) root_pc = g_.funcs[k].call_pc;
    int bop = -1;
    switch (op) {
    case Op::Add: bop = static_cast<int>(BinaryExpression::Operator::ADD); break;
    case Op::Sub: bop = static_cast<int>(BinaryExpression::Operator::SUBTRACT); break;
    case Op::Mul: bop = static_cast<int>(BinaryExpression::Operator::MULTIPLY); break;
    case Op::Div: bop = static_cast<int>(BinaryExpression::Operator::DIVIDE); break;
    case Op::Mod: bop = static_cast<int>(BinaryExpression::Operator::MODULO); break;
    case Op::Exp: bop = static_cast<int>(BinaryExpression::Operator::EXPONENT); break;
    case Op::BitAnd: bop = static_cast<int>(BinaryExpression::Operator::BITWISE_AND); break;
    case Op::BitOr: bop = static_cast<int>(BinaryExpression::Operator::BITWISE_OR); break;
    case Op::BitXor: bop = static_cast<int>(BinaryExpression::Operator::BITWISE_XOR); break;
    case Op::Shl: bop = static_cast<int>(BinaryExpression::Operator::LEFT_SHIFT); break;
    case Op::Sar: bop = static_cast<int>(BinaryExpression::Operator::RIGHT_SHIFT); break;
    case Op::Shr: bop = static_cast<int>(BinaryExpression::Operator::UNSIGNED_RIGHT_SHIFT); break;
    case Op::TestEq: bop = static_cast<int>(BinaryExpression::Operator::EQUAL); break;
    case Op::TestNe: bop = static_cast<int>(BinaryExpression::Operator::NOT_EQUAL); break;
    case Op::TestStrictEq: bop = static_cast<int>(BinaryExpression::Operator::STRICT_EQUAL); break;
    case Op::TestStrictNe: bop = static_cast<int>(BinaryExpression::Operator::STRICT_NOT_EQUAL); break;
    case Op::TestLt: bop = static_cast<int>(BinaryExpression::Operator::LESS_THAN); break;
    case Op::TestGt: bop = static_cast<int>(BinaryExpression::Operator::GREATER_THAN); break;
    case Op::TestLe: bop = static_cast<int>(BinaryExpression::Operator::LESS_EQUAL); break;
    case Op::TestGe: bop = static_cast<int>(BinaryExpression::Operator::GREATER_EQUAL); break;
    case Op::TestInstanceOf: bop = static_cast<int>(BinaryExpression::Operator::INSTANCEOF); break;
    case Op::TestIn: bop = static_cast<int>(BinaryExpression::Operator::IN); break;
    default: break;
    }
    if (bop >= 0) {
        if (!(config().rt_mask & 1)) return false;
        if (op == Op::TestInstanceOf && !(config().rt_mask & 16)) return false;
        if (op >= Op::TestEq && op <= Op::TestGe && !(config().rt_mask & 32)) return false;
        if (op >= Op::Add && op <= Op::Shr && !(config().rt_mask & 64)) return false;
        const uint32_t r = reg(pc + 1);
        if (!ok_reg(r)) return false;
        const int32_t l = tagged(value(r)), rr = tagged(value(acc()));
        const int32_t v = runtime(l, rr, kRtBinary, (static_cast<uint64_t>(root_pc) << 8) | static_cast<uint64_t>(bop));
        // `instanceof` answers a boolean whatever its operands: the unit takes it as one, so a branch on it (`if (x instanceof C)`, `!(x instanceof C)`)
        // tests the bit instead of asking a tagged value whether it is truthy.
        if (op == Op::TestInstanceOf && config().inline_instanceof && config().instanceof_bool) g_.n[v].rep = Rep::Bool;
        set(acc(), v);
        return true;
    }
    switch (op) {
    case Op::TypeOf:
        if (!(config().rt_mask & 2)) return false;
    {
        const int32_t tv = runtime(tagged(value(acc())), -1, kRtTypeof, 0);
        // (imm2: the thread's typeof answers, read here on the thread that runs the unit, for the inline typeof)
        if (config().inline_typeof) g_.n[tv].imm2 = reinterpret_cast<uint64_t>(Value::typeof_names());
        set(acc(), tv);
        return true;
    }
    case Op::CreateObjectT: {
        // A literal whose template has no shape (yet, or for good): an ordinary object of the template's size, its properties added one by one.
        const uint32_t ti = read_u16(code, pc + 1);
        const auto* ic = F().chunk->ic_feedback.get();
        if (!(config().rt_mask & 2) || !ic || ti >= ic->literal_templates.size()) return false;
        set(acc(), runtime(-1, -1, kRtNewObject, ic->literal_templates[ti].count));
        return true;
    }
    case Op::SetFunctionNameIfUnnamed: {
        // `f = function () {}`: the closure takes the binding's name when it has none of its own (helper_rt_setfnname, as the handler does).
        const uint32_t nidx = read_u16(code, pc + 1);
        static const bool off = std::getenv("QUANTA_OPT_NO_SETFNNAME") != nullptr;
        if (off || nidx >= F().chunk->names.size()) return false;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->name = F().chunk->names[nidx];
        d->pc = root_pc;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        {
            // A closure this unit makes in place, of a template with no name of its own whose executable already holds this one (a function expression bound to
            // a variable, made again): taking the name is clearing its name_is_empty_ bit, which the closure's own code does (K::NewClosure, aux: the desc + 1).
            const int32_t cv = value(acc());
            if (config().inline_closure && cv >= 0 && g_.n[cv].op == K::NewClosure && g_.n[cv].imm2 && !(g_.n[cv].imm2 & 3) && g_.n[cv].aux == 0) {
                const auto* ctpl = reinterpret_cast<const ClosureTemplate*>(g_.n[cv].imm);
                if (ctpl->name.empty() && ctpl->executable && !ctpl->executable->name.empty() && ctpl->executable->name == *dp->name) {
                    g_.n[cv].aux = static_cast<uint32_t>(g_.rtdescs.size());
                    return true;
                }
            }
        }
        set(acc(), runtime(tagged(value(acc())), -1, kRtSetFnName, reinterpret_cast<uint64_t>(dp)));
        return true;
    }
    case Op::FinalizeComputedProperty: {
        // An object literal's computed property (not a class member, not a method): made through the runtime, with no step.
        const uint32_t objr = reg(pc + 1), keyr = reg(pc + 2);
        const uint8_t raw_kind = code[pc + 4];
        if (!config().rt_fincomputed || !ok_reg(objr) || !ok_reg(keyr) || (raw_kind & 0x8) || (raw_kind & 0x3) > 1) return false;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->pc = root_pc;
        d->t_type = raw_kind;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        const int32_t accv = tagged(value(acc())), keyv = tagged(value(keyr));
        if ((raw_kind & 0x3) == 1) {
            const uint32_t rawr = reg(pc + 3);
            if (!ok_reg(rawr)) return false;
            const int32_t rawv = tagged(value(rawr));
            if (g_.root_handlers) guarded(K::Rt, Rep::Tagged, accv, rawv, kRtNameComputed, reinterpret_cast<uint64_t>(dp), keyv);
            else emit(K::Rt, Rep::Tagged, accv, rawv, kRtNameComputed, reinterpret_cast<uint64_t>(dp), keyv);
        }
        if (g_.root_handlers) guarded(K::Rt, Rep::Tagged, tagged(value(objr)), keyv, kRtFinComputed, reinterpret_cast<uint64_t>(dp), accv);
        else emit(K::Rt, Rep::Tagged, tagged(value(objr)), keyv, kRtFinComputed, reinterpret_cast<uint64_t>(dp), accv);
        return true;
    }
    case Op::DefineOwn: {
        const uint32_t rcv = reg(pc + 1), nidx = read_u16(code, pc + 2), fbi = read_u16(code, pc + 4);
        if (!(config().rt_mask & 2) || !ok_reg(rcv) || nidx >= F().chunk->names.size() || fbi >= F().chunk->feedback.size()) return false;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->name = F().chunk->names[nidx];
        d->slot = const_cast<FeedbackSlot*>(&F().chunk->feedback[fbi]);
        d->pc = root_pc;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        runtime(tagged(value(rcv)), tagged(value(acc())), kRtDefineOwn, reinterpret_cast<uint64_t>(dp));
        return true;
    }
    case Op::BuildTemplateString: {
        // The pieces (strings all: Op::ToTemplateString made them so) joined left to right, as `+` joins two strings.
        const uint32_t start = reg(pc + 1), count = code[pc + 2];
        if (!(config().rt_mask & 2) || count == 0 || !ok_reg(start + count - 1)) return false;
        int32_t v = tagged(value(start));
        for (uint32_t i = 1; i < count; i++)
            v = runtime(v, tagged(value(start + i)), kRtBinary, (static_cast<uint64_t>(root_pc) << 8) | static_cast<uint64_t>(BinaryExpression::Operator::ADD));
        set(acc(), v);
        return true;
    }
    case Op::Neg: case Op::ToNumber: case Op::ToNumeric: case Op::ToTemplateString: {
        if (!(config().rt_mask & 2)) return false;
        const uint64_t kind = op == Op::Neg ? 0 : op == Op::ToNumber ? 1 : op == Op::ToNumeric ? 2 : 3;
        set(acc(), runtime(tagged(value(acc())), -1, kRtUnary, (static_cast<uint64_t>(root_pc) << 8) | kind));
        return true;
    }
    case Op::GetNamed: case Op::GetNamedStar: {
        if (!(config().rt_mask & 4)) return false;
        const bool fused = op == Op::GetNamedStar;
        const uint32_t rcv = reg(pc + 1), nidx = read_u16(code, pc + 2), fbi = read_u16(code, pc + 4);
        const uint32_t dst = fused ? reg(pc + 6) : 0;
        if (!ok_reg(rcv) || (fused && !ok_reg(dst)) || nidx >= F().chunk->names.size() || fbi >= F().chunk->feedback.size()) return false;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->name = F().chunk->names[nidx];
        d->slot = const_cast<FeedbackSlot*>(&F().chunk->feedback[fbi]);
        d->owner = F().gbody ? F().gbody : (F().fnp ? F().fnp : (g_.frame ? g_.frame->owner : nullptr));   // (the function whose executable holds this site's feedback: a forwarding constructor's body, not the forwarder; the unit keeps it alive, see jit_trace)
        d->pc = root_pc;
        d->is_length = *d->name == "length";
        d->is_prototype = *d->name == "prototype";
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        const int32_t v = runtime(tagged(value(rcv)), -1, kRtGetNamed, reinterpret_cast<uint64_t>(dp));
        set(acc(), v);
        if (fused) set(dst, v);
        return true;
    }
    case Op::GetSuper: {
        // `super.name` in an inlined method: read from the prototype of the method's home object, with the method's `this` as the receiver of a getter.
        if (!(config().rt_mask & 4) || cf_ == 0 || !F().fnp || F().gctor || F().ctor || !F().fnp->class_slots().home_object || F().this_var < 0 || F().fn_var < 0) return false;
        const uint32_t nidx = read_u16(code, pc + 1);
        if (nidx >= F().chunk->names.size()) return false;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->name = F().chunk->names[nidx];
        d->owner = F().fnp;
        d->pc = root_pc;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        // The home object is read from the running function, not the one the unit was built for: closures of one method (an object
        // literal made in a loop) share the unit, each with its own home object.
        set(acc(), runtime(tagged(value(static_cast<uint32_t>(F().this_var))), tagged(value(static_cast<uint32_t>(F().fn_var))), kRtGetSuper, reinterpret_cast<uint64_t>(dp)));
        return true;
    }
    case Op::IteratorClose: {
        // The normal close (mode 0) of a loop or an array pattern; the close with a pending throw belongs to a handler, which steps.
        const uint32_t it = reg(pc + 1);
        if (code[pc + 2] != 0 || !ok_reg(it)) return false;
        runtime(tagged(value(it)), -1, kRtIterClose, root_pc);
        return true;
    }
    case Op::SetNamed: {
        if (!(config().rt_mask & 8) || F().ctor || F().mixed_strict) return false;
        const uint32_t rcv = reg(pc + 1), nidx = read_u16(code, pc + 2), fbi = read_u16(code, pc + 4);
        if (!ok_reg(rcv) || nidx >= F().chunk->names.size() || fbi >= F().chunk->feedback.size()) return false;
        auto d = std::make_unique<JitCode::OptUnit::RtDesc>();
        d->name = F().chunk->names[nidx];
        d->slot = const_cast<FeedbackSlot*>(&F().chunk->feedback[fbi]);
        d->owner = F().gbody ? F().gbody : (F().fnp ? F().fnp : (g_.frame ? g_.frame->owner : nullptr));   // (the function whose executable holds this site's feedback: a forwarding constructor's body, not the forwarder; the unit keeps it alive, see jit_trace)
        d->pc = root_pc;
        JitCode::OptUnit::RtDesc* dp = d.get();
        g_.rtdescs.push_back(std::move(d));
        runtime(tagged(value(rcv)), tagged(value(acc())), kRtSetNamed, reinterpret_cast<uint64_t>(dp));
        return true;
    }
    default:
        return false;
    }
}

// The element type of the typed array the keyed access whose feedback index sits at `fb_pc` has only ever seen, or -1 when
// there is none the tier compiles (not seen, mixed, a clamped or BigInt array, or a target without the code for it).
// Whether the interpreter has taken an indexed access at this site through its plain-element road (an ordinary object's elements, or an array with holes).
inline bool Builder::plain_keyed(uint32_t fb_pc) const {
    if (g_.root_handlers) return false;       // (its helper can throw, and leaves with no registers written back)
    const auto* ic = F().chunk->ic_feedback.get();
    if (!ic) return false;
    const uint32_t fbi = read_u16(F().chunk->code.data(), fb_pc);
    return fbi < ic->keyed_feedback.size() && ic->keyed_feedback[fbi] && ic->keyed_feedback[fbi]->plain_elems && !ic->keyed_feedback[fbi]->plain_failed && ic->keyed_feedback[fbi]->elem_kind == 0;
}

inline int Builder::typed_kind(uint32_t fb_pc) const {
    if (!config().typed) return -1;
    const auto* ic = F().chunk->ic_feedback.get();
    if (!ic) return -1;
    const uint32_t fbi = read_u16(F().chunk->code.data(), fb_pc);
    if (fbi >= ic->keyed_feedback.size() || !ic->keyed_feedback[fbi]) return -1;
    const uint8_t k = ic->keyed_feedback[fbi]->elem_kind;
    if (k == 0 || k == 0xFF) return -1;
    switch (static_cast<TypedArrayBase::ArrayType>(k - 1)) {
    case TypedArrayBase::ArrayType::INT8: case TypedArrayBase::ArrayType::UINT8: case TypedArrayBase::ArrayType::INT16:
    case TypedArrayBase::ArrayType::UINT16: case TypedArrayBase::ArrayType::INT32: case TypedArrayBase::ArrayType::UINT32:
    case TypedArrayBase::ArrayType::FLOAT32: case TypedArrayBase::ArrayType::FLOAT64:
        return k - 1;
    default:
        return -1;
    }
}

inline bool Builder::native_call(const Insn& in) {
    if (!config().natives || !g_.frame) return false;
    const auto* fbk = F().chunk->ic_feedback.get();
    if (!fbk) return false;
    Function* fn = nullptr;
    for (const auto& cs : fbk->call_sites) if (cs.pc == in.pc && !cs.mega && cs.n == 1) fn = cs.fns[0];
    if (!fn) return false;
    // `Function.prototype.call.bind(native)` (an obfuscator's way to call a method): the bound function does nothing but call the native with its first
    // argument as the receiver and the rest as the arguments, so the call is that native's, one place along. The identity check is on the bound function,
    // whose target, receiver and arguments never change.
    Function* const callee_fn = fn;
    bool shifted = false;
    if (const BoundInfo* b = fn->bound()) {
        if (!config().bound_natives || !config().unwrap_bound_call || !b->args.empty() || !b->target || !b->this_value.is_function()) return false;
        const Context* home = b->target->get_closure_context();
        const Realm* realm = home ? home->realm() : nullptr;
        if (!realm || realm->pristine_call != b->target) return false;
        fn = b->this_value.as_function();
        if (fn->bound()) return false;
        shifted = true;
    }
    if (!fn->is_native()) return false;
    if (avoid_ && avoid_->fallback.count({F().chunk, in.pc})) return false;      // its identity check failed (the callee is not always that native): the call is made through the runtime
    const uint8_t* code = F().chunk->code.data();
    const bool resolved = static_cast<Op>(in.op) == Op::CallResolved;
    const uint32_t callee_r = F().var_base + code[in.pc + 1];
    uint32_t this_r = resolved ? F().var_base + code[in.pc + 2] : 0;
    uint32_t start = F().var_base + code[in.pc + (resolved ? 3 : 2)];
    uint32_t argc = code[in.pc + (resolved ? 4 : 3)];
    if (callee_r >= F().acc_var || (resolved && this_r >= F().acc_var) || start + argc > F().acc_var) return false;
    bool this_from_arg = false;
    if (shifted) {
        if (argc == 0) return false;
        this_r = start;
        this_from_arg = true;
        start++;
        argc--;
    }
    const std::string& name = fn->get_name();
    // parseInt(x) of a number, with no radix, is computed here too (the global's own parseInt).
    if (config().parseint_num && !shifted && argc == 1 && name == "parseInt" && numeric_arg(value(start))) {
        Object* global = g_.frame->ctx->get_global_object();
        const Value pi = global ? global->get_property("parseInt") : Value();
        if (pi.is_function() && pi.as_function() == fn) {
            guarded(K::CheckFn, Rep::None, tagged(value(callee_r)), -1, 1, reinterpret_cast<uint64_t>(fn));
            set(acc(), emit(K::MathF, Rep::F64, num(value(start)), -1, kMathParseInt));
            return true;
        }
    }
    // Math functions are computed here, so the function must be the real one.
    for (uint32_t k = 0; k < kMathCount && !shifted; k++) {
        if (name != kMathNames[k].name || argc != kMathNames[k].arity) continue;
        Object* global = g_.frame->ctx->get_global_object();
        const Value m = global ? global->get_property("Math") : Value();
        if (!m.is_object()) break;
        const Value mf = m.as_object()->get_property(name);
        if (!mf.is_function() || mf.as_function() != fn) break;
        if (!numeric_arg(value(start)) || (argc == 2 && !numeric_arg(value(start + 1)))) return false;
        guarded(K::CheckFn, Rep::None, tagged(value(callee_r)), -1, 1, reinterpret_cast<uint64_t>(fn));
        const int32_t a = num(value(start));
        const int32_t b = argc == 2 ? num(value(start + 1)) : -1;
        set(acc(), emit(K::MathF, Rep::F64, a, b, k));
        return true;
    }
    const int32_t this_node = (resolved || this_from_arg) ? tagged(value(this_r)) : const_of(Value());
    return native_by_rules(fn, tagged(value(callee_r)), callee_fn, this_node, start, argc, nullptr);
}

// The whitelisted natives (kNativeRules) as K::CallNative: `fn` is the native called, `callee_node` the value checked to be `check_fn` (the native itself,
// or the bound function or the native whose call this is), `pre` any guard that must come before that check. False, with nothing emitted, for a native no rule takes.
inline bool Builder::native_by_rules(Function* fn, int32_t callee_node, Function* check_fn, int32_t this_node, uint32_t start, uint32_t argc, const std::function<void()>& pre) {
    const std::string& name = fn->get_name();
    for (const auto& rule : kNativeRules) {
        if (name != rule.name || argc > rule.max_args) continue;
        auto d = std::make_unique<JitCode::OptUnit::NativeDesc>();
        d->fn = fn;
        d->argc = static_cast<uint8_t>(argc);
        d->recv = rule.recv;
        d->any_arg = rule.any_arg;
        d->special = name == "charCodeAt" ? 1 : name == "push" ? 2 : name == "pop" && argc == 0 ? 6 : 0;
        if (name == "hasOwn") {
            // Object.hasOwn(o, key) is answered in place for an ordinary object and a string key; it must be the real one for that.
            Object* global = g_.frame->ctx->get_global_object();
            const Value oc = global ? global->get_property("Object") : Value();
            const Value ho = oc.is_function() ? oc.as_function()->get_property("hasOwn") : Value();
            if (argc != 2 || !ho.is_function() || ho.as_function() != fn) continue;
            d->special = 3;
        }
        if (name == "isArray" && argc == 1) {
            // Array.isArray(x) is answered in place for anything but a proxy (special 5); it must be the real one for that.
            Object* global = g_.frame->ctx->get_global_object();
            const Value ac = global ? global->get_property("Array") : Value();
            const Value ia = ac.is_function() ? ac.as_function()->get_property("isArray") : Value();
            if (ia.is_function() && ia.as_function() == fn) d->special = 5;
        }
        // String.fromCharCode(c) for one code below 128 (special 7), str.indexOf(s[, from]) on single-byte strings (special 8) and isNaN(x) or
        // Number.isNaN(x) of a number (special 9, where the two agree) are answered in place; anything else is the native's call.
        if (name == "fromCharCode" && argc == 1) {
            Object* global = g_.frame->ctx->get_global_object();
            const Value sc = global ? global->get_property("String") : Value();
            const Value fc = sc.is_function() ? sc.as_function()->get_property("fromCharCode") : Value();
            if (fc.is_function() && fc.as_function() == fn) d->special = 7;
        }
        if (name == "indexOf" && argc >= 1) {
            Object* global = g_.frame->ctx->get_global_object();
            const Value sc = global ? global->get_property("String") : Value();
            const Value sp = sc.is_function() ? sc.as_function()->get_property("prototype") : Value();
            const Value io = sp.is_object() ? sp.as_object()->get_property("indexOf") : Value();
            if (io.is_function() && io.as_function() == fn) d->special = 8;
        }
        if (name == "isNaN" && argc == 1) d->special = 9;
        if (name == "slice" && argc >= 1) {
            // String.prototype.slice is cut in place for a single-byte string and number bounds (special 4); the array one stays a call.
            Object* global = g_.frame->ctx->get_global_object();
            const Value sc = global ? global->get_property("String") : Value();
            const Value sp = sc.is_function() ? sc.as_function()->get_property("prototype") : Value();
            const Value sl = sp.is_object() ? sp.as_object()->get_property("slice") : Value();
            if (sl.is_function() && sl.as_function() == fn) d->special = 4;
        }
        JitCode::OptUnit::NativeDesc* dp = d.get();
        g_.natives.push_back(std::move(d));
        if (pre) pre();
        guarded(K::CheckFn, Rep::None, callee_node, -1, 1, reinterpret_cast<uint64_t>(check_fn));
        const int32_t thisv = this_node;
        const int32_t a0 = argc >= 1 ? tagged(value(start)) : -1;
        const int32_t a1 = argc >= 2 ? tagged(value(start + 1)) : -1;
        // A push onto an array of Array.prototype's: that no object of the chain has an index (what the inlined push asks the memo of
        // proto_chain_has_no_indices() at run time) is answered here, and stands while the prototype epoch does; the code compares the prototype word alone.
        uint64_t push_head = 0;
        if (dp->special == 2 && argc == 1 && config().push_chain_guard && config().inline_pushpop) {
            Object* global = g_.frame->ctx->get_global_object();
            const Value ac = global ? global->get_property("Array") : Value();
            const Value ap = ac.is_function() ? ac.as_function()->get_property("prototype") : Value();
            if (ap.is_object() && Object::chain_has_no_indices_from(ap.as_object())) {
                epoch_guard(0, Object::proto_epoch());
                push_head = reinterpret_cast<uint64_t>(ap.as_object());
            }
        }
        const int32_t cn = guarded(K::CallNative, Rep::Tagged, thisv, a0, 0, reinterpret_cast<uint64_t>(dp), a1);
        g_.n[cn].imm2 = push_head;
        set(acc(), cn);
        return true;
    }
    return false;
}

// A call the tier does not inline, made without leaving the unit: the callee, receiver and arguments are handed to the
// interpreter's call path as values, and nothing is written back to the register bank, so what the unit knows about its
// variables survives the call (a step forgets all of it). The callee may do anything to the heap, which the memory epoch
// of the common-subexpression pass accounts for. A callee that is not a function deoptimizes to the call before anything
// has happened; an exception leaves the unit the way a step's does.
// Whether the call `in` of function `fi` can be made through the runtime (K::CallFn): what call_fn asks of it.
inline bool Builder::call_fn_ok(int32_t fi, const Insn& in) const {
    const Func& F_ = g_.funcs[fi];
    if (config().callfn != 1 || F_.no_light) return false;
    const uint8_t* code = F_.chunk->code.data();
    const Op op = static_cast<Op>(in.op);
    if (op != Op::Call && op != Op::CallResolved && op != Op::Construct) return false;
    const bool resolved = op == Op::CallResolved;
    const uint32_t callee_r = F_.var_base + code[in.pc + 1];
    const uint32_t this_r = resolved ? F_.var_base + code[in.pc + 2] : 0;
    const uint32_t start = F_.var_base + code[in.pc + (resolved ? 3 : 2)];
    const uint32_t argc = code[in.pc + (resolved ? 4 : 3)];
    return !(argc > kCallFnMaxArgs || (op == Op::Construct && argc > 4) || callee_r >= F_.acc_var || (resolved && this_r >= F_.acc_var) || start + argc > F_.acc_var);
}

inline bool Builder::call_fn(const Insn& in) {
    if (!config().callfn || F().no_light) { if (config().log) std::fprintf(stderr, "[opt] call_fn refused: callfn=%u no_light=%d\n", config().callfn, (int)F().no_light); return false; }
    if (config().callfn == 2) {
        // Only a call the profile has seen reach plain JS functions (not a native, not a site of many callees).
        bool known = false;
        if (const auto* fbk = F().chunk->ic_feedback.get())
            for (const auto& cs : fbk->call_sites)
                if (cs.pc == in.pc && !cs.mega && cs.n >= 1) {
                    known = true;
                    for (uint8_t t = 0; t < cs.n; t++) if (!cs.fns[t] || cs.fns[t]->is_native()) known = false;
                }
        if (!known) return false;
    }
    const uint8_t* code = F().chunk->code.data();
    const bool construct = static_cast<Op>(in.op) == Op::Construct;
    const bool resolved = static_cast<Op>(in.op) == Op::CallResolved;
    const uint32_t callee_r = F().var_base + code[in.pc + 1];
    const uint32_t this_r = resolved ? F().var_base + code[in.pc + 2] : 0;
    const uint32_t start = F().var_base + code[in.pc + (resolved ? 3 : 2)];
    const uint32_t argc = code[in.pc + (resolved ? 4 : 3)];
    if (argc > kCallFnMaxArgs || (construct && argc > 4) || callee_r >= F().acc_var || (resolved && this_r >= F().acc_var) || start + argc > F().acc_var) { if (config().log) std::fprintf(stderr, "[opt] call_fn refused at pc %u: argc=%u construct=%d callee_r=%u acc_var=%u start=%u\n", in.pc, argc, (int)construct, callee_r, F().acc_var, start); return false; }
    // The pc recorded for stack traces is the root's: a callee's own instructions have no frame to name.
    uint32_t root_pc = in.pc;
    for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) root_pc = g_.funcs[k].call_pc;
    // Every operand is made (converted to a Tagged value) before the call node exists: a conversion emits a node of its
    // own, and it has to come before the call that uses it.
    const int32_t calleev = tagged(value(callee_r));
    const int32_t thisv = resolved ? tagged(value(this_r)) : const_of(Value());
    const int32_t a0 = argc >= 1 ? tagged(value(start)) : const_of(Value());
    std::vector<int32_t> rest;
    for (uint32_t i = 1; i < argc; i++) rest.push_back(tagged(value(start + i)));
    if (config().log) {
        std::fprintf(stderr, "[opt] call_fn at pc %u of a %zu-byte chunk (depth %d, argc %u) ->", in.pc, F().chunk->code.size(), cf_, argc);
        if (const auto* fbk = F().chunk->ic_feedback.get())
            for (const auto& cs : fbk->call_sites)
                if (cs.pc == in.pc)
                    for (uint8_t t = 0; t < cs.n; t++) {
                        const FunctionExecutable* e = cs.fns[t] ? cs.fns[t]->get_executable().get() : nullptr;
                        std::fprintf(stderr, " [%zu bytes%s]", e && e->bytecode_chunk ? e->bytecode_chunk->code.size() : 0, cs.fns[t] && cs.fns[t]->is_native() ? " native" : "");
                    }
        std::fprintf(stderr, "\n");
    }
    // A call of the realm's own Function.prototype.call known to the unit (a constant: the read of `.call` was compiled under the epochs) calls its receiver,
    // with the first argument as the receiver and the rest as the arguments: the call is made to the receiver directly (`F.call.call(f, t, a, b)` is a call of f).
    // A receiver that cannot be called is the helper's "not a function", and the unit leaves to the instruction, which throws as the native would.
    int32_t calleef = calleev, thisf = thisv, a0f = a0;
    uint32_t argcf = argc;
    if (!construct && config().unwrap_call) {
        const uint64_t call_bits = std::bit_cast<uint64_t>(Value(ObjectFactory::get_pristine_function_call()));
        auto is_call = [&](int32_t x) { const Node& nd = g_.n[resolve(x)]; return nd.op == K::ConstTagged && nd.imm == call_bits; };
        while (is_call(calleef)) {
            calleef = thisf;
            if (argcf == 0) { thisf = const_of(Value()); break; }
            thisf = a0f;
            argcf--;
            if (argcf) { a0f = rest[0]; rest.erase(rest.begin()); } else a0f = const_of(Value());
        }
    }
    const int32_t id = guarded(K::CallFn, Rep::Tagged, calleef, thisf, argcf | (construct ? 0x10u : 0u) | (root_pc << 8), 0, a0f);
    g_.n[id].ins = std::move(rest);
    set(acc(), id);
    return true;
}

// `fn.call(thisArg, ...)`: a call of fn with the receiver and the arguments the instruction names, once the helper has seen that `call` is still the
// real one (the check is the interpreter's own, made at every call). Only in the root function: the check reads the instruction's feedback by its pc.
inline bool Builder::call_via(const Insn& in) {
    if (!config().callfn || F().no_light) return false;
    const uint8_t* code = F().chunk->code.data();
    // `native.call(t, ...)` where the site has only ever called one whitelisted native that way: t.native(...) in place (K::CallNative), once the unit's own
    // checks have seen that `call` is still the real one for it (the two epochs and the native's shape, as for an inlined callee below) and that it is that native.
    if (static_cast<Op>(in.op) == Op::CallViaFunctionCall && config().bound_natives && g_.frame && !(avoid_ && avoid_->fallback.count({F().chunk, in.pc}))) {
        Function* nat = nullptr;
        if (const auto* fbk = F().chunk->ic_feedback.get())
            for (const auto& cs : fbk->call_sites) if (cs.pc == in.pc && cs.n == 1 && !cs.mega) nat = cs.fns[0];
        const uint32_t callee_r = F().var_base + code[in.pc + 1];
        const uint32_t start = F().var_base + code[in.pc + 2];
        const uint32_t total = code[in.pc + 3];
        if (nat && nat->is_native() && !nat->bound() && total >= 1 && callee_r < F().acc_var && start + total <= F().acc_var &&
            via_call_pristine_in(*F().chunk, in.pc, Value(nat))) {
            const int32_t calleev = tagged(value(callee_r));
            auto pre = [&]() {
                epoch_guard(0, Object::proto_epoch());
                epoch_guard(1, Object::descriptor_epoch());
                const int32_t fobj = guarded(K::CheckObj, Rep::Ptr, calleev, -1, 3);
                guarded(K::CheckShape, Rep::None, fobj, -1, 0, static_cast<Object*>(nat)->raw_shape_word());
            };
            if (native_by_rules(nat, calleev, nat, tagged(value(start)), start + 1, total - 1, pre)) return true;
        }
    }
    // In an inlined callee the helper cannot read the site's feedback (it knows the root's chunk): the checks are the unit's own, for the function the profile saw
    // (the two epochs and the function's shape), and the call that follows is an ordinary one.
    Function* seen = nullptr;
    if (cf_ != 0) {
        if (static_cast<Op>(in.op) != Op::CallViaFunctionCall) return false;
        const auto* fbk = F().chunk->ic_feedback.get();
        if (!fbk) return false;
        for (const auto& cs : fbk->call_sites) if (cs.pc == in.pc && cs.n >= 1 && !cs.mega) seen = cs.fns[0];
        if (!seen || seen->is_native() || !via_call_pristine_in(*F().chunk, in.pc, Value(seen))) return false;
    }
    const uint32_t callee_r = F().var_base + code[in.pc + 1];
    const uint32_t start = F().var_base + code[in.pc + 2];
    const uint32_t total = code[in.pc + 3];
    if (total > 5 || callee_r >= F().acc_var || start + total > F().acc_var) return false;
    const uint32_t argc = total > 0 ? total - 1 : 0;
    const int32_t calleev = tagged(value(callee_r));
    const int32_t thisv = total > 0 ? tagged(value(start)) : const_of(Value());
    const int32_t a0 = argc >= 1 ? tagged(value(start + 1)) : const_of(Value());
    std::vector<int32_t> rest;
    for (uint32_t i = 1; i < argc; i++) rest.push_back(tagged(value(start + 1 + i)));
    uint32_t root_pc = in.pc;
    for (int32_t k = cf_; k > 0; k = g_.funcs[k].parent) root_pc = g_.funcs[k].call_pc;
    if (cf_ != 0) {
        epoch_guard(0, Object::proto_epoch());
        epoch_guard(1, Object::descriptor_epoch());
        const int32_t fobj = guarded(K::CheckObj, Rep::Ptr, calleev, -1, 3);
        guarded(K::CheckShape, Rep::None, fobj, -1, 0, static_cast<Object*>(seen)->raw_shape_word());
    }
    const int32_t id = guarded(K::CallFn, Rep::Tagged, calleev, thisv, argc | (cf_ == 0 ? 0x20u : 0u) | (root_pc << 8), 0, a0);
    g_.n[id].ins = std::move(rest);
    set(acc(), id);
    return true;
}

// A block that has not run, going by what its property accesses have learned: a site that has seen no receiver of any
// kind belongs to code nobody has executed. (A receiver the caches do not learn from -- a Proxy -- looks the same, which
// costs speed and never correctness: the block is left to the interpreter.)
inline bool Builder::block_is_cold(int32_t fi, int32_t blk) const {
    const Func& fn = g_.funcs[fi];
    const Block& B = g_.b[blk];
    if (B.first_insn < 0 || B.synthetic) return false;
    const BytecodeChunk& c = *fn.chunk;
    for (int32_t i = B.first_insn; i <= B.last_insn; i++) {
        const Insn& in = fn.insns[i];
        const Op op = static_cast<Op>(in.op);
        if (op != Op::GetNamed && op != Op::GetNamedStar && op != Op::SetNamed) continue;
        const uint32_t fbi = read_u16(c.code.data(), in.pc + 4);
        if (fbi >= c.feedback.size()) continue;
        const FeedbackBody* fb = c.feedback[fbi].peek();
        if (!fb) return true;
        if (fb->count == 0 && fb->proto_count == 0 && !fb->array_length && !fb->prim_valid() && !fb->own_desc_receiver() &&
            !fb->mega && !fb->proto_mega && fb->transition_count == 0 && !fb->transition_mega)
            return true;
    }
    return false;
}

// What a constructor must look like for `new` to be inlined: a single block of straight-line code that does nothing outside
// the object it makes (its only stores are `this.name = value` adding properties along transitions the site has seen).
// Then every guard in it can leave through the `new` itself, and the object can be made with its final shape.
static bool fail_plan(int why) { if (config().log) std::fprintf(stderr, "[opt] ctor plan refused: %d\n", why); return false; }
// Where, in a chunk apply_forwarder takes, its GetNamedStar and its CallViaFunctionApply are.
inline const uint32_t kFwdNamePc = 1 + static_cast<uint32_t>(op_operand_bytes(Op::LdaThisStar));
inline const uint32_t kFwdApplyPc = kFwdNamePc + 1 + static_cast<uint32_t>(op_operand_bytes(Op::GetNamedStar)) + 1 + static_cast<uint32_t>(op_operand_bytes(Op::LdarStar)) +
                                    1 + static_cast<uint32_t>(op_operand_bytes(Op::LdaFrameArgsMarker)) + 1 + static_cast<uint32_t>(op_operand_bytes(Op::Star));
// Whether `c` is exactly `function () { this.<name>.apply(this, arguments); }`; the name's index when it is.
inline bool apply_forwarder(const BytecodeChunk& c, uint32_t& name_index) {
    static constexpr Op kShape[] = {Op::LdaThisStar, Op::GetNamedStar, Op::LdarStar, Op::LdaFrameArgsMarker, Op::Star,
                                    Op::CallViaFunctionApply, Op::LdaUndefined, Op::Return};
    if (c.handlers && !c.handlers->empty()) return false;
    const uint8_t* code = c.code.data();
    const uint32_t size = static_cast<uint32_t>(c.code.size());
    uint32_t pc = 0;
    for (Op want : kShape) {
        if (pc >= size || code[pc] != static_cast<uint8_t>(want)) return false;
        if (want == Op::GetNamedStar) name_index = read_u16(code, pc + 2);
        pc += 1 + static_cast<uint32_t>(op_operand_bytes(want));
    }
    return pc == size;
}

// Whether a constructor that has no plan (its body calls, or does more than store) can be inlined all the same: a plain function (not a class or a derived
// class) whose body is loop-free and small, runs in this realm and strictness (so a deoptimization can rebuild its frame, as a stackless `new` makes it), does not
// read new.target or use super, and returns nothing (the object is the result). The object is made plain; the body's stores are ordinary ones.
inline bool Builder::ctor_generic_ok(Function* fn, uint32_t& insns, Graph::CtorPlan* out) {
    auto gfail = [&](int w) { if (config().log) std::fprintf(stderr, "[opt] generic ctor refused: %d\n", w); return false; };
    if (!config().gctor || !g_.frame || (fn->is_class_constructor() && !fn->plain_class_ctor() && !fn->const_fields_class()) || fn->is_arrow()) return gfail(1);
    const Value pv = fn->constructor_prototype();
    Object* proto = pv.is_function() ? static_cast<Object*>(pv.as_function()) : pv.is_object() ? pv.as_object() : nullptr;
    if (!proto) return gfail(2);
    Graph::CtorPlan plan;
    if (!resolve_forwarder(fn, proto, plan)) return gfail(3);
    Function* body = plan.inner ? plan.inner : fn;
    const FunctionExecutable* exe = body->get_executable().get();
    if (!exe || !exe->bytecode_chunk || exe->owner_realm() != g_current_realm || exe->fast_uses_super) return gfail(4);
    const BytecodeChunk& c = *exe->bytecode_chunk;
    uint8_t v = c.inline_state;
    if (v & kInlineNever) return gfail(5);
    if (!(v & (kInlineOk | kInlineLeaf))) v = inline_classify(*exe, c, body);
    if (!(v & kInlineOk) || (v & kInlineEnv) || (v & kInlineNever)) return gfail(6);
    if (g_.frame->ctx->is_strict_mode() != ((v & kInlineStrict) != 0)) return gfail(7);
    if (!inline_scan(body, c, insns) || insns > config().inline_insns) return gfail(8);
    const uint8_t* code = c.code.data();
    const uint32_t size = static_cast<uint32_t>(c.code.size());
    for (uint32_t pc = 0; pc < size;) {
        const Op op = static_cast<Op>(code[pc]);
        if (op == Op::LdaNewTarget || op == Op::SuperCall || op == Op::SuperCallSpread || op == Op::GetSuper || op == Op::SetSuper) return gfail(9);
        if (op == Op::Return && (pc == 0 || static_cast<Op>(code[pc - 1]) != Op::LdaUndefined)) return gfail(10);
        pc += 1 + static_cast<uint32_t>(op_operand_bytes(op));
    }
    if (out) *out = plan;
    return true;
}

// A constructor that is exactly `function () { this.<name>.apply(this, arguments); }` forwards to a method: plan.inner is that method (as a plain data property of the
// prototype chain, with the epoch that says `apply` is still the real one). Nothing is set for any other constructor. False when it is a forwarder that cannot be followed.
inline bool Builder::resolve_forwarder(Function* fn, Object* proto, Graph::CtorPlan& plan) {
    const FunctionExecutable* exe = fn->get_executable().get();
    plan.inner = nullptr;
    uint32_t name_index = 0;
    if (apply_forwarder(*exe->bytecode_chunk, name_index)) {
        // The method the forwarder calls, as a plain data property in a shape slot of the prototype or an ancestor.
        const std::string& name = *exe->bytecode_chunk->names[name_index];
        for (Object* o = proto; o && !plan.inner; o = o->get_prototype_raw()) {
            Shape* sh = o->get_shape();
            if (!sh || o->has_descriptor_override(name)) return fail_plan(21);
            const int32_t slot = sh->find_slot(name);
            if (slot < 0) continue;
            if (sh->is_accessor_slot(name)) return fail_plan(22);
            const Value* sv = o->get_shape_slot_unchecked(static_cast<uint32_t>(slot));
            if (!sv || !sv->is_function()) return fail_plan(23);
            plan.inner = sv->as_function();
            plan.holder = o;
            plan.holder_slot = static_cast<uint32_t>(slot);
            plan.inner_bits = std::bit_cast<uint64_t>(*sv);
        }
        Function* in = plan.inner;
        if (!in || in->get_function_kind() != Function::FunctionKind::Plain || in->is_arrow() || !in->get_executable() ||
            !in->get_executable()->bytecode_chunk || in->get_executable()->owner_realm() != g_current_realm) return fail_plan(24);
        // `apply` must still be the real one: it is not called, and a change to it moves the descriptor epoch.
        const Value ap = in->get_property("apply");
        if (!ap.is_function() || !ap.as_function()->is_native() || ap.as_function()->get_name() != "apply") return fail_plan(25);
        plan.desc_epoch = Object::descriptor_epoch();
    }
    return true;
}

inline bool Builder::ctor_plan(Function* fn, Graph::CtorPlan& plan, uint32_t& insns, bool make_desc) {
    const FunctionExecutable* exe = fn->get_executable().get();
    const Value pv = fn->constructor_prototype();
    Object* proto = pv.is_function() ? static_cast<Object*>(pv.as_function()) : pv.is_object() ? pv.as_object() : nullptr;
    if (!proto) return fail_plan(2);
    plan.inner = nullptr;
    // `class B extends A {}` runs A's body; a body that derives runs its parent's at super().
    Function* const own = fn->is_class_constructor() ? fn->construct_body() : fn;
    plan.through = own != fn ? own : nullptr;
    if (own == fn && !resolve_forwarder(fn, proto, plan)) return false;      // (a class with no body of its own has nothing that could forward)
    const bool derived = own->is_class_constructor() && own->is_derived_ctor();
    if (derived ? !own->derived_frame_ok() || plan.inner : plan.through && (plan.inner || !own->super_frame_parent())) return fail_plan(1);
    if (plan.through && (!own->get_executable() || !own->get_executable()->bytecode_chunk || own->get_executable()->owner_realm() != g_current_realm)) return fail_plan(1);
    Shape* from = nullptr;
    Shape* cur = nullptr;
    insns = 0;
    plan.stores.clear();
    plan.supers.clear();
    plan.proto_epoch = Object::proto_epoch();
    // One body's stores, in the order they happen. `super_of`: the body is a derived constructor's, whose one super() runs its parent's here.
    auto walk = [&](auto& self, const BytecodeChunk& c, std::vector<std::pair<uint32_t, uint32_t>>& stores, Function* super_of) -> bool {
        if ((c.handlers && !c.handlers->empty()) || c.register_count > kInlineMaxRegs) return fail_plan(1);
        const uint8_t* code = c.code.data();
        const uint32_t size = static_cast<uint32_t>(c.code.size());
        bool returned = false, supered = false, branched = false;
        std::vector<std::pair<uint32_t, uint32_t>> skipped;
        for (uint32_t pc = 0; pc < size;) {
            if (returned || code[pc] >= static_cast<uint8_t>(Op::kCount)) return fail_plan(3);
            const Op op = static_cast<Op>(code[pc]);
            if (op_unsupported(op) || op == Op::Throw || op == Op::LdaNewTarget) return fail_plan(4);
            // A body that calls is not private to the new object (a call is a step, which an inlined constructor cannot make): the general kind inlines it.
            if (op == Op::Call || op == Op::CallResolved || op == Op::Construct || op == Op::CallViaFunctionCall || op == Op::CallViaFunctionCallWide || op == Op::CallViaFunctionApply || op == Op::CallSpread) { if (config().log) std::fprintf(stderr, "[opt] ctor body of a %zu-byte chunk has %s at pc %u\n", c.code.size(), op_name(op), pc); return fail_plan(11); }
            // `this` before super() throws, which the inlined copy would not.
            if (super_of && !supered && (op == Op::LdaThis || op == Op::LdaThisStar)) return fail_plan(4);
            if (op == Op::SuperCall) {
                if (!super_of || supered || branched) return fail_plan(4);
                supered = true;
                Function* up = super_of->class_slots().super_ctor->construct_body();
                const bool up_derived = up->is_class_constructor() && up->is_derived_ctor();
                if (up_derived ? !up->derived_frame_ok() : up->is_class_constructor() ? !up->plain_class_ctor() : !up->stackless_constructible()) return fail_plan(1);
                if (!up->get_executable() || !up->get_executable()->bytecode_chunk || up->get_executable()->owner_realm() != g_current_realm || plan.supers.size() >= 4) return fail_plan(1);
                std::vector<std::pair<uint32_t, uint32_t>> theirs;
                const BytecodeChunk& uc = *up->get_executable()->bytecode_chunk;
                if (!self(self, uc, theirs, up_derived ? up : nullptr)) return false;
                plan.supers.push_back({&uc, std::move(theirs)});
            }
            // Forward branches only (a conditional expression computing a value): the code between a branch and its target runs
            // on some paths and not on others, and a store there would add its property on some paths only.
            if (const int bp = branch_offset_pos(op); bp >= 0) {
                const int32_t off = read_i16(code, pc + bp);
                if (off <= 0) return fail_plan(4);
                branched = true;
                skipped.push_back({pc + 1 + static_cast<uint32_t>(op_operand_bytes(op)), pc + 1 + static_cast<uint32_t>(op_operand_bytes(op)) + static_cast<uint32_t>(off)});
            }
            if (op == Op::Return) returned = true;
            if (op == Op::SetNamed) {
                for (auto& [lo, hi] : skipped) if (pc >= lo && pc < hi) return fail_plan(10);
                const uint32_t fbi = read_u16(code, pc + 4);
                if (fbi >= c.feedback.size()) return fail_plan(5);
                const FeedbackBody& fb = c.feedback[fbi].read();
                if (fb.transition_mega || fb.transition_count == 0) return fail_plan(6);
                // (A parent's site has met the objects of each class below it: the transition that fits this one.)
                const FeedbackBody::TransitionEntry* found = nullptr;
                for (uint32_t i = 0; i < fb.transition_count && !found; i++) {
                    const FeedbackBody::TransitionEntry& te = fb.transitions[i];
                    if (te.from_shape && te.to_shape && te.prototype == proto && te.proto_epoch == Object::proto_epoch() && (!cur || te.from_shape == cur)) found = &te;
                }
                if (!found) return fail_plan(7);
                if (!cur) from = found->from_shape;
                cur = found->to_shape;
                stores.push_back({pc, found->slot_index});
            }
            pc += 1 + static_cast<uint32_t>(op_operand_bytes(op));
            insns++;
        }
        return returned && (!super_of || supered) ? true : fail_plan(9);
    };
    Function* const run = plan.inner ? plan.inner : own;
    if (!walk(walk, *run->get_executable()->bytecode_chunk, plan.stores, derived ? own : nullptr)) return false;
    if (!cur) return fail_plan(9);
    if (make_desc) {
        auto d = std::make_unique<JitCode::OptUnit::NewDesc>();
        d->from = from;
        d->to = cur;
        d->proto = proto;
        d->nslots = cur->slot_count();
        plan.desc = d.get();
        g_.descs.push_back(std::move(d));
    }
    return true;
}

inline bool Builder::inline_scan(const Function* scan_fn, const BytecodeChunk& c, uint32_t& insns) {
    if (c.handlers && !c.handlers->empty()) { if (config().log) std::fprintf(stderr, "[scan] try-handlers\n"); return false; }
    if (c.register_count > kInlineMaxRegs) { if (config().log) std::fprintf(stderr, "[scan] too-many-regs %u\n", unsigned(c.register_count)); return false; }
    const uint8_t* code = c.code.data();
    const uint32_t size = static_cast<uint32_t>(c.code.size());
    insns = 0;
    for (uint32_t pc = 0; pc < size;) {
        if (code[pc] >= static_cast<uint8_t>(Op::kCount)) return false;
        const Op op = static_cast<Op>(code[pc]);
        if (op_unsupported(op)) { if (config().log) std::fprintf(stderr, "[scan] op %s in %s\n", op_name(op), scan_fn ? scan_fn->get_name().c_str() : "?"); return false; }      // (a throw is allowed: the block that ends in one is a cold block, see make_instance)
        if (op == Op::CreateArguments) return false;      // (it reads the frame's own arguments: an inlined copy has no frame)
        const uint32_t len = 1 + static_cast<uint32_t>(op_operand_bytes(op));
        const int pos = branch_offset_pos(op);
        if (pos >= 0 && read_i16(code, pc + pos) < 0 && !config().inline_loops) { if (config().log) std::fprintf(stderr, "[scan] loop\n"); return false; }      // no loops
        pc += len;
        insns++;
    }
    return true;
}

// Makes one inlined instance of `target` for the call `call` of function `fi`: its variables, its blocks (appended to the
// graph, the reachable ones listed in `added`), its returns wired to the block after the call. Returns its function
// number, or -1 (with nothing wired) when the callee does not fit the budgets.
// The value of a getter `getter` called on `obj` (whose shape word is `receiver_word`, already checked), made in the unit when the getter's body is plain: it reads own
// data properties of `this` that its own feedback found under that shape, builds object literals from templates and puts values in them, moves values between its
// registers and returns one. Such a body runs no script, cannot throw and leaves nothing another piece of code could see before it returns: the guards it needs (the
// literals' shapes) are made at the read that called it, which is where a failing one resumes the interpreter. -1 when the body is anything else.
inline int32_t Builder::inline_plain_getter(Function* getter, uint64_t receiver_word, int32_t obj, int32_t thisv) {
    if (!getter || getter->is_native() || getter->get_function_kind() != Function::FunctionKind::Plain || getter->is_arrow()) return -1;
    const FunctionExecutable* exe = getter->get_executable().get();
    if (!exe || !exe->bytecode_chunk || exe->owner_realm() != g_current_realm) return -1;
    const BytecodeChunk& c = *exe->bytecode_chunk;
    const auto* ic = c.ic_feedback.get();
    const uint8_t* code = c.code.data();
    const uint32_t size = static_cast<uint32_t>(c.code.size());
    const uint32_t nregs = std::max<uint32_t>(c.register_count, c.parameter_count);
    if (size == 0 || size > 160 || nregs > 16 || c.handlers) return -1;
    auto u16at = [&](uint32_t at) -> uint32_t { return static_cast<uint32_t>(code[at]) | (static_cast<uint32_t>(code[at + 1]) << 8); };
    // Two passes over the same instructions: the first only decides (and emits nothing), the second makes the nodes.
    for (int pass = 0; pass < 2; pass++) {
        const bool make = pass == 1;
        // What each register and the accumulator hold: -2 nothing known, -3 `this`, -4 a literal made here (lit[] says which), else a node.
        int32_t regs[16];
        int32_t lit_of_reg[16];
        for (uint32_t k = 0; k < 16; k++) { regs[k] = -2; lit_of_reg[k] = -1; }
        int32_t acc = -2, acc_lit = -1;
        // The literals made so far: node, the shape they have now (a template's, then what each DefineOwn's feedback says).
        struct Lit { int32_t node; const Shape* shape; };
        Lit lits[4];
        int32_t nlits = 0;
        auto node_of = [&](int32_t v, int32_t litk) -> int32_t {
            if (v == -3) return thisv;
            if (v == -4) return litk >= 0 && litk < nlits ? lits[litk].node : -1;
            return v;
        };
        uint32_t steps = 0;
        for (uint32_t at = 0; at < size;) {
            const uint8_t raw = code[at];
            if (raw >= static_cast<uint8_t>(Op::kCount)) return -1;
            const Op o = static_cast<Op>(raw);
            const uint32_t len = 1 + static_cast<uint32_t>(op_operand_bytes(o));
            if (at + len > size || ++steps > 48) return -1;
            auto R = [&](uint32_t off) -> int32_t { const uint32_t r = code[at + off]; return r < nregs && r < 16 ? static_cast<int32_t>(r) : -1; };
            switch (o) {
            case Op::LdaThis: acc = -3; acc_lit = -1; break;
            case Op::LdaThisStar: { const int32_t r = R(1); if (r < 0) return -1; acc = regs[r] = -3; acc_lit = lit_of_reg[r] = -1; break; }
            case Op::Star: { const int32_t r = R(1); if (r < 0 || acc == -2) return -1; regs[r] = acc; lit_of_reg[r] = acc_lit; break; }
            case Op::Ldar: { const int32_t r = R(1); if (r < 0 || regs[r] == -2) return -1; acc = regs[r]; acc_lit = lit_of_reg[r]; break; }
            case Op::LdaUndefined: acc = make ? const_of(Value()) : 0; acc_lit = -1; break;
            case Op::LdaNull: acc = make ? const_of(Value::null()) : 0; acc_lit = -1; break;
            case Op::LdaZero: acc = make ? const_of(Value(0.0)) : 0; acc_lit = -1; break;
            case Op::LdaTrue: acc = make ? const_of(Value(true)) : 0; acc_lit = -1; break;
            case Op::LdaFalse: acc = make ? const_of(Value(false)) : 0; acc_lit = -1; break;
            case Op::LdaSmi: acc = make ? const_of(Value(static_cast<double>(static_cast<int8_t>(code[at + 1])))) : 0; acc_lit = -1; break;
            case Op::LdaConst: {
                const uint32_t k = u16at(at + 1);
                if (k >= c.constants.size()) return -1;
                const Value cv = c.constants[k];
                if (!cv.is_number() && !cv.is_string() && !cv.is_boolean() && !cv.is_undefined() && !cv.is_null()) return -1;
                acc = make ? const_of(cv) : 0; acc_lit = -1;
                break;
            }
            case Op::CreateObjectT: {
                const uint32_t ti = u16at(at + 1);
                if (!ic || ti >= ic->literal_templates.size() || !ic->literal_templates[ti].shape || nlits >= 4) return -1;
                const int32_t nd = make ? guarded(K::NewLiteral, Rep::Tagged, -1, -1, 0, reinterpret_cast<uint64_t>(&ic->literal_templates[ti])) : 0;
                lits[nlits] = {nd, ic->literal_templates[ti].shape};
                acc = -4; acc_lit = nlits++;
                break;
            }
            case Op::GetNamed: case Op::GetNamedStar: {
                // A read of an own data property of `this` under the receiver's shape, as the getter's own feedback learned it.
                const int32_t r = R(1);
                const uint32_t fbi = u16at(at + 4);
                if (r < 0 || regs[r] != -3 || fbi >= c.feedback.size()) return -1;
                const FeedbackBody* fb = c.feedback[fbi].peek();
                if (!fb || fb->mega) return -1;
                int32_t hit = -1;
                for (uint8_t k = 0; k < fb->count; k++)
                    if (fb->entries[k].word == receiver_word && !fb->entries[k].is_accessor && !(fb->entries[k].word & FeedbackBody::Entry::kSlow)) hit = k;
                if (hit < 0) return -1;
                int32_t v = 0;
                if (make) v = emit(K::LoadSlot, Rep::Tagged, obj, -1, fb->entries[hit].slot_index);
                acc = v; acc_lit = -1;
                if (o == Op::GetNamedStar) { const int32_t d = R(6); if (d < 0) return -1; regs[d] = v; lit_of_reg[d] = -1; }
                break;
            }
            case Op::DefineOwn: {
                // A property of a literal made above, at the slot the site's feedback learned for the shape the literal has (the template's, a property at a time).
                const int32_t r = R(1);
                const uint32_t fbi = u16at(at + 4);
                if (r < 0 || regs[r] != -4 || lit_of_reg[r] < 0 || fbi >= c.feedback.size() || acc == -2 || acc == -4) return -1;
                const FeedbackBody* fb = c.feedback[fbi].peek();
                if (!fb || !fb->lit_shape() || fb->lit_shape() != lits[lit_of_reg[r]].shape) return -1;
                if (make) {
                    const int32_t lo = guarded(K::CheckObj, Rep::Ptr, lits[lit_of_reg[r]].node);
                    guarded(K::CheckShape, Rep::None, lo, -1, 0, reinterpret_cast<uint64_t>(fb->lit_shape()) | JitObjectLayout::kOrdinaryType);
                    emit(K::StoreSlot, Rep::None, lo, tagged(node_of(acc, acc_lit)), fb->lit_slot());
                }
                break;
            }
            case Op::Return: {
                if (acc == -2) return -1;
                if (!make) goto next_pass;
                if (std::find(g_.keep_fns.begin(), g_.keep_fns.end(), getter) == g_.keep_fns.end()) g_.keep_fns.push_back(getter);
                return node_of(acc, acc_lit);
            }
            default:
                return -1;
            }
            at += len;
        }
        return -1;       // (fell off the end without a return)
    next_pass:;
    }
    return -1;
}

inline int32_t Builder::make_instance(int32_t fi, const Insn& call, Function* target, std::vector<int32_t>& added) {
    const bool is_super = static_cast<Op>(call.op) == Op::SuperCall;
    const bool is_ctor = is_super || static_cast<Op>(call.op) == Op::Construct;
    uint32_t n = 0;
    Graph::CtorPlan plan;
    bool generic = false;
    if (is_ctor && !is_super && (target->is_class_constructor() && target->field_initializers() ? true : !ctor_plan(target, plan, n, true))) {
        plan = Graph::CtorPlan();
        if (!ctor_generic_ok(target, n, &plan)) return -1;
        generic = true;
    }
    // The function whose body is inlined: the callee, or the method a forwarding constructor calls.
    Function* body = plan.inner ? plan.inner : plan.through ? plan.through : target;
    const FunctionExecutable* exe = body->get_executable().get();
    const BytecodeChunk& c = *exe->bytecode_chunk;
    if (!is_ctor || generic || is_super) inline_scan(target, c, n);
    const uint32_t nregs = std::max<uint32_t>(c.register_count, c.parameter_count);
    const bool env_callee = !is_ctor && (c.inline_state & kInlineEnv) != 0;
    if (env_callee && c.needs_arguments) return -1;      // (its frame makes the object; an inlined copy has none)
    // A body that opens block scopes but has no call environment of its own (its bindings are all in blocks): it runs in the scope its function captured, and its blocks are made inside it.
    const bool block_callee = !g_.native_thunk && !env_callee && !is_ctor && c.env_mode && c.env && !c.env->loop_envs.empty() && config().callee_envmode;
    const uint32_t nextra = (env_callee || block_callee) ? 5 : 3;      // (registers, the accumulator, `this`, the function, and for an environment-mode callee its environment)
    // The arguments the call passes, kept in variables of their own when the body passes them on (`f.apply(this, arguments)`): the inlined call of f takes them,
    // and a deoptimization rebuilds the frame with them.
    uint32_t call_argc = 0;
    {
        const uint8_t* pcode = g_.funcs[fi].chunk->code.data();
        switch (static_cast<Op>(call.op)) {
        case Op::Call: case Op::Construct: call_argc = pcode[call.pc + 3]; break;
        case Op::CallResolved: call_argc = pcode[call.pc + 4]; break;
        case Op::CallViaFunctionCall: call_argc = pcode[call.pc + 3] ? pcode[call.pc + 3] - 1u : 0u; break;
        case Op::SuperCall: call_argc = pcode[call.pc + 2]; break;
        case Op::CallViaFunctionApply: call_argc = g_.funcs[fi].argc; break;
        default: break;
        }
    }
    // A body that reads its arguments at all (passes them on, or asks `arguments.length`) keeps them: a deoptimization inside it rebuilds its frame, and the
    // interpreter answers both from the frame's arguments. One that cannot keep them is not inlined (rebuilt without them, it would see none).
    bool keep_args = false, argat_body = false;
    {
        bool marker = false, arglen = false, argat = false;
        static const bool argat_off = std::getenv("QUANTA_OPT_NO_ARGAT") != nullptr;
        for (uint32_t at = 0; at < c.code.size(); at += 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(c.code[at])))) {
            const Op o = static_cast<Op>(c.code[at]);
            if (o == Op::LdaFrameArgsMarker) marker = true;
            else if (o == Op::LdaArgLength) arglen = true;
            else if (o == Op::LdaArgAt && !argat_off) argat = true;
        }
        argat_body = argat;
        if (marker || arglen || argat) {
            const bool can_keep = call_argc <= 8 && (!is_ctor || generic) && (!marker || (config().inline_apply && !g_.native_thunk));
            if (!can_keep) return -1;
            keep_args = true;
        }
    }
    const uint32_t nargs = keep_args ? call_argc : 0;
    if (g_.native_thunk && fi == 0 && g_.thunk_big) {
        // (A large thunk's callee is the unit's body: its own unit would not count it against what it inlines.)
    } else {
        const uint32_t k = n <= config().tiny_insns ? 2 : 1;
        if (inline_insns_ + n > k * config().inline_total || inline_vars_ + nregs + nextra + nargs > k * config().inline_vars) return -1;
        inline_insns_ += n;
    }
    inline_vars_ += nregs + nextra + nargs;
    const bool leaf = (is_ctor && !generic) || (c.inline_state & kInlineLeaf) != 0;
    const bool strict = (is_ctor && !generic) || (leaf ? (target->is_strict() || exe->fast_strict) : (c.inline_state & kInlineStrict) != 0);

    Func f;
    f.chunk = &c;
    f.parent = fi;
    f.var_base = g_.nvars;
    f.nregs = nregs;
    f.acc_var = f.var_base + nregs;
    f.this_var = static_cast<int32_t>(f.acc_var + 1);
    f.fn_var = static_cast<int32_t>(f.acc_var + 2);
    if (env_callee) f.env_var = static_cast<int32_t>(f.acc_var + 3);
    if (env_callee || block_callee) f.cur_env_var = static_cast<int32_t>(f.acc_var + 4);
    if (keep_args) f.args_var = static_cast<int32_t>(f.var_base + nregs + nextra);
    f.needs_argarr = keep_args && argat_body;
    f.argc = call_argc;
    f.call_pc = call.pc;
    f.call_len = call.len;
    f.cont_block = g_.funcs[fi].block_at[call.pc + call.len];
    f.leaf = leaf;
    f.exe = exe;
    f.fnp = target;          // what the call site is checked against: the forwarder itself, not the method it forwards to
    f.by_identity = c.uses_lookup_cache || plan.inner || plan.through || c.uses_super;
    f.lookup = c.lookup_cache.data();
    if (c.uses_lookup_cache) {
        PrivateFeedback* unused = nullptr;
        inline_instance_caches(c, body, f.lookup, unused);
    }
    f.sloppy_this = !strict && c.uses_this && !is_ctor;
    f.mixed_strict = !leaf && strict != g_.frame->ctx->is_strict_mode();
    f.gctor = generic;
    f.gbody = generic && plan.inner ? body : nullptr;
    if (generic) {
        f.plan = static_cast<int32_t>(g_.ctors.size());
        g_.ctors.push_back(plan);
    }
    if (is_ctor && !generic) {
        f.ctor = true;
        f.ctor_body = body;
        f.derived = body->is_class_constructor() && body->is_derived_ctor();
        if (is_super) {
            f.plan = g_.funcs[fi].plan;      // (one object, one plan: each parent's stores are a list of it)
        } else {
            f.plan = static_cast<int32_t>(g_.ctors.size());
            g_.ctors.push_back(plan);
        }
    }
    g_.nvars += nregs + nextra + nargs;
    g_.funcs.push_back(std::move(f));
    const int32_t ci = static_cast<int32_t>(g_.funcs.size() - 1);
    const size_t first = g_.b.size();
    if (!setup_func(ci, config().max_insns)) return -1;
    if (g_.funcs[ci].cont_block < 0) { fail("a call with nothing after it"); return -1; }
    g_.funcs[ci].entry_block = g_.funcs[ci].block_at[0];
    if (env_callee || block_callee) {
        // Which block scope each instruction runs in, by walking the code in order (the scopes nest as the code does; a name looked up in the wrong one is told by the key check at run time).
        map_scopes(g_.funcs[ci]);
    }
    // Returns continue after the call.
    for (size_t bi = first; bi < g_.b.size(); bi++) {
        Block& B = g_.b[bi];
        if (B.first_insn >= 0 && static_cast<Op>(g_.funcs[ci].insns[B.last_insn].op) == Op::Return) B.succs.push_back(g_.funcs[ci].cont_block);
    }
    // The blocks the callee's first block reaches.
    std::vector<uint8_t> seen(g_.b.size(), 0);
    std::vector<int32_t> work{g_.funcs[ci].entry_block};
    const size_t added_before = added.size();
    while (!work.empty()) {
        const int32_t x = work.back();
        work.pop_back();
        if (x < static_cast<int32_t>(first) || seen[x]) continue;
        seen[x] = 1;
        added.push_back(x);
        for (int32_t s2 : g_.b[x].succs) work.push_back(s2);
    }
    // A block that ends in a `throw` is where a guard (`if (!x) throw ...`) leaves the function: it is compiled as a deoptimization into the interpreter, which runs the
    // throw with the callee's frames rebuilt. A callee that throws at its first block is not inlined.
    auto ends_in_throw = [&](int32_t b) { return g_.b[b].last_insn >= 0 && static_cast<Op>(g_.funcs[ci].insns[g_.b[b].last_insn].op) == Op::Throw; };
    if (ends_in_throw(g_.funcs[ci].entry_block)) return -1;
    for (size_t k = added_before; k < added.size(); k++)
        if (added[k] != g_.funcs[ci].entry_block && (block_is_cold(ci, added[k]) || ends_in_throw(added[k]))) g_.b[added[k]].cold = true;
    if (!leaf) {
        uint32_t words = 0, depth = 0;
        for (int32_t k = ci; k > 0; k = g_.funcs[k].parent) { words += inline_frame_words(g_.funcs[k].nregs); depth++; }
        g_.inl_words = std::max(g_.inl_words, words);
        g_.inl_depth = std::max(g_.inl_depth, depth);
        g_.inl_strict = g_.frame->ctx->is_strict_mode();     // (each rebuilt frame sets its own strictness, as a stackless call does)
    }
    g_.inl_count++;
    return ci;
}

// Replaces the call that ends `blk` by the callee's blocks: the call block jumps to the callee's first block, its
// returns go on to the block that follows the call. With several callees the call block starts a chain of identity
// checks, each leading to a block that sets up that callee's variables. Nothing is done when the callees do not fit the
// budgets.
inline bool Builder::expand_inline(int32_t blk, std::vector<int32_t>& added) {
    const int32_t fi = g_.b[blk].func;
    const Insn call = g_.funcs[fi].insns[g_.b[blk].last_insn];
    std::vector<Function*> targets;
    for (auto& cd : g_.funcs[fi].cand) if (cd.first == call.pc) targets.push_back(cd.second);
    if (targets.empty()) return false;
    // All or nothing: the budgets for every callee are checked before the first is made.
    {
        uint32_t insns = 0, vars = 0;
        for (Function* t : targets) {
            Function* const runs = static_cast<Op>(call.op) == Op::Construct && t->is_class_constructor() ? t->construct_body() : t;
            const BytecodeChunk& c = *runs->get_executable()->bytecode_chunk;
            uint32_t n = 0;
            if (static_cast<Op>(call.op) == Op::Construct) { Graph::CtorPlan plan; if (!ctor_plan(t, plan, n, false) && !ctor_generic_ok(t, n)) return false; }
            else inline_scan(t, c, n);
            insns += n;
            vars += std::max<uint32_t>(c.register_count, c.parameter_count) + 3;
        }
        const uint32_t k = insns <= config().tiny_insns ? 2 : 1;
        if (!(g_.native_thunk && fi == 0 && g_.thunk_big) && (inline_insns_ + insns > k * config().inline_total || inline_vars_ + vars > k * config().inline_vars)) return false;
    }
    // A call that can also be made through the runtime is inlined behind its identity checks and calls what none of them matched, where a call the profile
    // knew too few callees of would leave the unit (and be built again, again and again as more turned up).
    const bool failed_before = avoid_ && avoid_->fallback.count({g_.funcs[fi].chunk, call.pc});
    if (failed_before && !call_fn_ok(fi, call)) return false;      // (it cannot be called through the runtime either: not inlined)
    // A site is inlined with a plain check on its last callee (a miss leaves the unit) until a miss is seen, and then built with the call through the runtime
    // for what matches none. (A call in the loop, even one never made, is what runs script as far as the loop is concerned: nothing in it is moved out, every
    // guard of the loop's objects is made again on every turn, as DeltaBlue's plan loop did around its four constraint kinds.)
    const bool fallback = static_cast<Op>(call.op) != Op::SuperCall && config().fallback && (failed_before || config().fallback_every || (targets.size() >= 2 && config().poly_fallback) || (avoid_ && avoid_->fallback_all)) && call_fn_ok(fi, call);
    if (targets.size() == 1 && !fallback) {
        const int32_t ci = make_instance(fi, call, targets[0], added);
        if (ci < 0) return false;
        g_.funcs[fi].sites.push_back({call.pc, ci});
        g_.b[blk].succs.assign(1, g_.funcs[ci].entry_block);
        return true;
    }
    std::vector<int32_t> cis, got;
    for (Function* t : targets) {
        const int32_t ci = make_instance(fi, call, t, got);
        if (ci < 0) return false;
        cis.push_back(ci);
    }
    const int32_t k = static_cast<int32_t>(cis.size());
    Func::PolySite ps;
    ps.pc = call.pc;
    ps.call = call;
    ps.callees = cis;
    ps.fallback = fallback;
    const int32_t site_index = static_cast<int32_t>(g_.funcs[fi].polys.size());
    auto make = [&](int32_t kind, int32_t t) {
        const int32_t b = new_block(call.pc, call.pc);
        g_.b[b].func = fi;
        g_.b[b].poly_kind = kind;
        g_.b[b].poly_site = site_index;
        g_.b[b].poly_t = t;
        got.push_back(b);
        return b;
    };
    std::vector<int32_t> prep(k), disp(k, -1);
    for (int32_t t = 0; t < k; t++) {
        prep[t] = make(2, t);
        g_.b[prep[t]].succs.assign(1, g_.funcs[cis[t]].entry_block);
    }
    // disp[j] decides between target j and the rest; the call block itself decides target 0, the last needs no check of its own
    // (unless the call can be made through the runtime: then it is checked, and what matches none goes there).
    int32_t gcall = -1;
    if (fallback) {
        gcall = make(3, -1);
        g_.b[gcall].succs = g_.b[blk].succs;        // where the call's block went on to
    }
    const int32_t checked = fallback ? k : k - 1;
    for (int32_t j = 1; j < checked; j++) disp[j] = make(1, j);
    auto next_of = [&](int32_t j) { return j + 1 < checked ? disp[j + 1] : fallback ? gcall : prep[k - 1]; };
    g_.b[blk].succs = {prep[0], checked > 1 ? disp[1] : fallback ? gcall : prep[1]};
    for (int32_t j = 1; j < checked; j++) g_.b[disp[j]].succs = {prep[j], next_of(j)};
    g_.funcs[fi].polys.push_back(std::move(ps));
    for (int32_t x : got) added.push_back(x);
    return true;
}

// The identity test of target `t` of a polymorphic call, as a branch on the block being built.
inline bool Builder::poly_dispatch(int32_t site, int32_t t, bool& ended) {
    Func::PolySite& ps = F().polys[site];
    const uint8_t* code = F().chunk->code.data();
    const bool resolved = static_cast<Op>(ps.call.op) == Op::CallResolved;
    const uint32_t callee_r = F().var_base + code[ps.call.pc + 1];
    if (callee_r >= F().acc_var) return false;
    // (The callee is read at the first test, which is normally built first; a later test built before it, or in a build whose first test was not made, reads it
    // itself: the register holds the same callee on every way through the tests. Left at -1, the test's node had no operand.)
    if (t == 0 || ps.fv < 0) ps.fv = tagged(value(callee_r));
    (void)resolved;
    const Func& C = g_.funcs[ps.callees[t]];
    const int32_t cond = emit(K::IsFn, Rep::Bool, ps.fv, -1, C.by_identity ? 1 : 0,
                              reinterpret_cast<uint64_t>(C.by_identity ? static_cast<const void*>(C.fnp) : C.exe));
    Block& B = g_.b[cb_];
    B.term.kind = T::Branch;
    B.term.cond = cond;
    B.term.t = B.succs[0];
    B.term.f = B.succs[1];
    ended = true;
    return true;
}

// The call itself: the callee's identity is checked (`guard`; a polymorphic call has told the callees apart already), the
// callee's variables are given their first values (its parameters from the arguments, the rest undefined).
inline bool Builder::inline_define(const Insn& in, int32_t ci, int32_t fv_in, bool guard) {
    const uint8_t* code = F().chunk->code.data();
    const Op op = static_cast<Op>(in.op);
    const bool apply = op == Op::CallViaFunctionApply;
    const bool via = op == Op::CallViaFunctionCall || apply;
    const bool resolved = op == Op::CallResolved || via;
    const bool construct = op == Op::Construct;
    const bool is_super = op == Op::SuperCall;
    const uint32_t callee_r = is_super ? 0 : F().var_base + code[in.pc + 1];
    // `fn.call(thisArg, a, b)`: the receiver is the first of the registers from `start`, the arguments the ones after it.
    if (op == Op::CallViaFunctionCall && code[in.pc + 3] == 0) return false;
    // `fn.apply(thisArg, arguments)`: the receiver is the register at `start`; the arguments are the ones this function was called with (see frame_apply).
    if (apply && (!frame_apply(cf_, in) || F().args_var < 0)) return false;
    const uint32_t this_r = resolved ? F().var_base + code[in.pc + 2] : 0;
    const uint32_t start = apply ? static_cast<uint32_t>(F().args_var) : is_super ? F().var_base + code[in.pc + 1] : via ? this_r + 1 : F().var_base + code[in.pc + (resolved ? 3 : 2)];
    const uint32_t argc = apply ? F().argc : is_super ? code[in.pc + 2] : via ? code[in.pc + 3] - 1u : code[in.pc + (resolved ? 4 : 3)];
    if ((!is_super && callee_r >= F().acc_var) || (resolved && this_r >= F().acc_var) || (!apply && start + argc > F().acc_var)) return false;
    const Func C = g_.funcs[ci];
    const int32_t fv = fv_in >= 0 ? fv_in : is_super ? const_of(Value(C.fnp)) : tagged(value(callee_r));
    int32_t entry_state;
    if (is_super) {
        entry_state = F().entry_state;      // (a guard in the parent's body leaves through the `new`, as one in this body does)
    } else if (guard && !(g_.native_thunk && cf_ == 0)) {
        const int32_t chk = guarded(K::CheckFn, Rep::None, fv, -1, C.by_identity ? 1 : 0, reinterpret_cast<uint64_t>(C.by_identity ? static_cast<const void*>(C.fnp) : C.exe));
        g_.n[chk].imm2 = reinterpret_cast<uint64_t>(C.fnp);
        entry_state = g_.n[chk].state;
    } else {
        entry_state = snapshot();
    }
    if (via) {
        // `call` (or `apply`) is still the real Function.prototype one for this function: nothing about it changed (the epochs), and the function's own shape is the one the
        // check was made for (an own property called `call` would be found first).
        epoch_guard(0, Object::proto_epoch());
        epoch_guard(1, Object::descriptor_epoch());
        const int32_t fobj = guarded(K::CheckObj, Rep::Ptr, fv, -1, 3);
        guarded(K::CheckShape, Rep::None, fobj, -1, 0, static_cast<Object*>(C.fnp)->raw_shape_word());
    }
    int32_t thisv;
    if (construct && C.gctor) {
        auto pd = std::make_unique<JitCode::OptUnit::NewDesc>();
        pd->plain = true;
        if (C.fnp) {
            // (the bare object new_construct_object makes: room for the hint rounded to even, in its cell, which is what the template the first `new` leaves is)
            const uint32_t hint = C.fnp->get_construct_slot_hint();
            const uint32_t room = C.fnp->construct_room(hint);
            if (hint <= 12 && room > 0) pd->guess_bytes = static_cast<uint32_t>(sizeof(Object) + sizeof(ButterflyCore) + room * sizeof(Value));
        }
        JitCode::OptUnit::NewDesc* plain_desc = pd.get();
        g_.descs.push_back(std::move(pd));
        thisv = guarded(K::NewObject, Rep::Tagged, fv, -1, 0, reinterpret_cast<uint64_t>(plain_desc));
        if (C.gbody) {
            // The forwarded-to method is still what the prototype holds, and `apply` is still the real one.
            const Graph::CtorPlan& plan = g_.ctors[C.plan];
            epoch_guard(1, plan.desc_epoch);
            const int32_t held = emit(K::LoadHolder, Rep::Tagged, -1, -1, plan.holder_slot, reinterpret_cast<uint64_t>(plan.holder));
            guarded(K::CheckBits, Rep::None, held, -1, 0, plan.inner_bits);
        }
    } else if (construct) {
        // The constructor's object: made with the shape the stores will give it, so they are plain slot writes.
        const Graph::CtorPlan& plan = g_.ctors[C.plan];
        epoch_guard(0, plan.proto_epoch);
        if (plan.desc && C.fnp) {
            // (new_construct_object makes the cell with room for the hint, rounded to even, and the template is that cell when the plan's slots fit in it)
            const uint32_t hint = C.fnp->get_construct_slot_hint();
            const uint32_t room = C.fnp->construct_room(hint);
            if (hint <= 12 && room >= plan.desc->nslots) plan.desc->guess_bytes = static_cast<uint32_t>(sizeof(Object) + sizeof(ButterflyCore) + room * sizeof(Value));
        }
        thisv = guarded(K::NewObject, Rep::Tagged, fv, -1, 0, reinterpret_cast<uint64_t>(plan.desc));
        if (plan.inner) {
            // The forwarded-to method is still what the prototype holds, and `apply` is still the real one.
            epoch_guard(1, plan.desc_epoch);
            const int32_t held = emit(K::LoadHolder, Rep::Tagged, -1, -1, plan.holder_slot, reinterpret_cast<uint64_t>(plan.holder));
            guarded(K::CheckBits, Rep::None, held, -1, 0, plan.inner_bits);
        }
    } else if (is_super) {
        thisv = tagged(value(static_cast<uint32_t>(F().this_var)));
    } else {
        thisv = resolved ? tagged(value(this_r)) : const_of(Value());
    }
    if (C.sloppy_this) guarded(K::CheckObj, Rep::Ptr, thisv, -1, 4);      // (an object or a function: a method of a constructor's own statics is called on it)
    const int32_t undef = const_of(Value());
    g_.funcs[ci].argc = argc;
    const uint32_t copy = std::min<uint32_t>(C.params, argc);
    for (uint32_t i = 0; i < C.nregs; i++) set(C.var_base + i, i < copy ? value(start + i) : undef);
    if (C.args_var >= 0) {
        if (C.argc != argc) return false;
        for (uint32_t i = 0; i < argc; i++) set(static_cast<uint32_t>(C.args_var) + i, value(start + i));
        if (C.needs_argarr) {
            // `arguments[i]` of the callee: its arguments in an array of their own, made here (Op::LdaArgAt reads it, and leaves the unit for an index it does not have).
            const int32_t arr = guarded(K::NewArray, Rep::Tagged, -1, -1, argc);
            for (uint32_t i = 0; i < argc; i++) guarded(K::DefineElem, Rep::None, arr, tagged(value(start + i)), i);
            g_.funcs[ci].argarr = arr;
        }
    }
    set(C.acc_var, undef);
    set(static_cast<uint32_t>(C.this_var), thisv);
    set(static_cast<uint32_t>(C.fn_var), fv);
    if (C.env_var >= 0) {
        // The environment the call makes, with the arguments stored in it (a call that sees one fewer than the chunk has parameters leaves the rest undefined, as seeded).
        const BytecodeChunk::EnvBundle& eb = *C.chunk->env;
        if (eb.env_image_state == 0 && eb.env_seed_ok && eb.env_keys_ready)
            eb.env_image_state = Environment::build_image(eb.env_slot_total, eb.env_seed_plan.size(), &seed_call_env, &eb, eb.env_image) ? 1 : 2;
        // (aux, imm2: the words and the address of the chunk's image of the environment, taken here: the emitter may run on the compile thread, and reads nothing of the chunk)
        const bool img = eb.env_image_state == 1 && eb.env_image.size() <= 128;
        // (aux bit 16: the callee's code is known here, a CheckFn on it or the thunk's own key having held, so the environment's tests of it can be left out)
        const bool fn_known = config().env_fn_known && !is_super && ((guard && !(g_.native_thunk && cf_ == 0)) || (g_.native_thunk && cf_ == 0)) && C.exe &&
                              static_cast<const FunctionExecutable*>(C.exe)->bytecode_chunk.get() == C.chunk;
        const int32_t e = guarded(K::NewEnv, Rep::Tagged, fv, -1, (img ? static_cast<uint32_t>(eb.env_image.size()) : 0) | (fn_known ? 0x10000u : 0u), reinterpret_cast<uint64_t>(C.chunk));      // (imm: the chunk whose seed plan lays it out)
        if (img) g_.n[e].imm2 = reinterpret_cast<uint64_t>(eb.env_image.data());
        if (fn_known) g_.env_exe[e] = C.exe;
        set(static_cast<uint32_t>(C.env_var), e);
        set(static_cast<uint32_t>(C.cur_env_var), e);
        for (size_t k = 0; k < eb.env_seed_plan.size(); k++) {
            const auto& se = eb.env_seed_plan[k];
            if (se.param_index < 0 || static_cast<uint32_t>(se.param_index) >= argc) continue;
            guarded(K::StoreEnv, Rep::None, tagged(value(start + static_cast<uint32_t>(se.param_index))), e, static_cast<uint32_t>(k) | 0x10000u, reinterpret_cast<uint64_t>(se.key));
        }
    }
    if (C.env_var < 0 && C.cur_env_var >= 0) set(static_cast<uint32_t>(C.cur_env_var), guarded(K::FnEnv, Rep::Tagged, fv, -1, 0, 0));
    if (C.leaf) g_.funcs[ci].entry_state = entry_state;
    return true;
}

inline bool Builder::inline_enter(const Insn& in, int32_t ci, bool& ended) {
    if (!inline_define(in, ci, -1, true)) return false;
    Block& B = g_.b[cb_];
    B.term.kind = T::Jump;
    B.term.t = B.succs[0];
    ended = true;
    return true;
}

// Decodes one function, finds its basic blocks and links them inside it. The blocks are appended to the graph.
inline bool Builder::setup_func(int32_t fi, size_t max_insns) {
    const int32_t saved = cf_;
    cf_ = fi;
    struct Restore { Builder* b; int32_t f; ~Restore() { b->cf_ = f; } } restore{this, saved};
    const BytecodeChunk& c = *F().chunk;
    const uint8_t* code = c.code.data();
    const uint32_t size = static_cast<uint32_t>(c.code.size());
    if (c.handlers && !c.handlers->empty()) {
        // The root may have them (a for-of loop has one, to close its iterator): whatever throws leaves the unit with every register written back, and the
        // interpreter finds the handler. An inlined callee may not: its frame would have to be rebuilt around the exception.
        if (fi != 0 || g_.native_thunk) return fail("has try regions");       // (a thunk would have to hand the exception to its caller instead)
        F().handlers = true;
        g_.root_handlers = true;
    }

    // ---- decode ----
    F().insn_at.assign(size + 1, -1);
    for (uint32_t pc = 0; pc < size;) {
        const uint8_t raw = code[pc];
        if (raw >= static_cast<uint8_t>(Op::kCount)) return fail("invalid opcode");
        const Op op = static_cast<Op>(raw);
        if (op_unsupported(op)) return fail("suspending opcode");
        const uint32_t len = 1 + static_cast<uint32_t>(op_operand_bytes(op));
        if (pc + len > size) return fail("truncated instruction");
        F().insn_at[pc] = static_cast<int32_t>(F().insns.size());
        F().insns.push_back({pc, raw, static_cast<uint8_t>(len)});
        pc += len;
        total_insns_++;
        if (total_insns_ > max_insns) return fail("too many instructions");
    }
    if (F().insns.empty()) return fail("empty");
    compute_liveness();
    F().params = c.parameter_count;
    for (const Insn& in : F().insns) if (static_cast<Op>(in.op) == Op::LdaFrameArgsMarker) F().no_light = true;
    if (config().inl && g_.frame) {
        for (const Insn& in : F().insns) {
            const Op op = static_cast<Op>(in.op);
            if (op != Op::Call && op != Op::CallResolved && op != Op::Construct && op != Op::CallViaFunctionCall && !(op == Op::CallViaFunctionApply && frame_apply(fi, in))) continue;
            if (F().ctor) continue;        // a constructor that is inlined stays free of calls
            std::vector<Function*> ts;
            if (inline_targets(fi, in, ts)) for (Function* t : ts) F().cand.push_back({in.pc, t});
        }
        // super() of an inlined derived constructor: the parent is the class's own, so nothing is checked at run time.
        if (F().derived) for (const Insn& in : F().insns)
            if (static_cast<Op>(in.op) == Op::SuperCall) F().cand.push_back({in.pc, F().ctor_body->class_slots().super_ctor->construct_body()});
    }

    // ---- leaders and loop headers ----
    std::vector<uint8_t> leader(size + 1, 0), header(size + 1, 0);
    leader[0] = 1;
    for (const Insn& in : F().insns) {
        const Op op = static_cast<Op>(in.op);
        const int pos = branch_offset_pos(op);
        const uint32_t next = in.pc + in.len;
        if (pos >= 0) {
            const int64_t t = static_cast<int64_t>(next) + i16(in.pc + pos);
            if (t < 0 || t >= size || F().insn_at[t] < 0) return fail("bad branch target");
            leader[t] = 1;
            if (t <= static_cast<int64_t>(in.pc)) header[t] = 1;
            if (next < size) leader[next] = 1;
        } else if (op == Op::Return || op == Op::Throw) {
            if (next < size) leader[next] = 1;
        }
    }
    if (c.handlers) for (const auto& h : *c.handlers) if (h.handler_pc < size && F().insn_at[h.handler_pc] >= 0) leader[h.handler_pc] = 1;
    for (auto& cd : F().cand) leader[F().insns[F().insn_at[cd.first]].pc + F().insns[F().insn_at[cd.first]].len] = 1;
    F().block_at.assign(size + 1, -1);
    const size_t first_block = g_.b.size();
    {
        uint32_t start = 0;
        for (uint32_t pc = 1; pc <= size; pc++) {
            if (pc == size || leader[pc]) {
                if (F().insn_at[start] < 0) return fail("leader inside an instruction");
                const int32_t id = new_block(start, pc);
                g_.b[id].func = fi;
                F().block_at[start] = id;
                g_.b[id].loop_header = header[start] != 0;
                g_.b[id].first_insn = F().insn_at[start];
                // Last instruction of the range: the one before `pc`.
                int32_t li = F().insn_at[start];
                while (li + 1 < static_cast<int32_t>(F().insns.size()) && F().insns[li + 1].pc < pc) li++;
                g_.b[id].last_insn = li;
                start = pc;
            }
        }
    }
    // ---- successors ----
    for (size_t bi = first_block; bi < g_.b.size(); bi++) {
        Block& B = g_.b[bi];
        const Insn& last = F().insns[B.last_insn];
        const Op op = static_cast<Op>(last.op);
        const int pos = branch_offset_pos(op);
        const uint32_t next = last.pc + last.len;
        auto blk_at = [&](int64_t pc) -> int32_t { return (pc >= 0 && pc < size) ? F().block_at[pc] : -1; };
        if (pos >= 0) {
            const int64_t t = static_cast<int64_t>(next) + i16(last.pc + pos);
            const int32_t tb = blk_at(t);
            if (tb < 0) return fail("branch into the middle of a block");
            B.succs.push_back(tb);
            if (op != Op::Jump) {
                const int32_t fb = blk_at(next);
                if (fb < 0) return fail("conditional branch falls off the end");
                B.succs.push_back(fb);
            }
        } else if (op == Op::Return || op == Op::Throw) {
            // no successors
        } else {
            const int32_t fb = blk_at(next);
            if (fb < 0) return fail("falls off the end");
            B.succs.push_back(fb);
        }
    }
    return true;
}

inline bool Builder::build(const std::vector<uint32_t>& entry_pcs, size_t max_insns) {
    const BytecodeChunk& c = *g_.chunk;
    const uint32_t size = static_cast<uint32_t>(c.code.size());
    // Room for about as many nodes as a unit of this much bytecode ends with (inlined callees add to it): growing the node vector a step at a time
    // moved every node (each holds a vector of its own) once per doubling.
    g_.n.reserve(std::min<size_t>(size_t{size} * 2 + 256, size_t{1} << 16));
    {
        Func root;
        root.chunk = &c;
        root.var_base = 0;
        root.nregs = c.register_count;
        root.acc_var = c.register_count;
        g_.funcs.push_back(std::move(root));
        g_.nvars = static_cast<uint32_t>(c.register_count) + 1;
        g_.acc_var = c.register_count;
        cf_ = 0;
    }
    if (!setup_func(0, max_insns)) return false;

    // ---- the region: the loops around each requested entry ----
    // Code outside the loop nest has not run (or is not what is hot), so it is not compiled: an edge
    // that leaves the region becomes an exit block that writes the variables back and resumes the
    // interpreter at the target.
    std::vector<uint8_t> reach(g_.b.size(), 0);
    const size_t nb0 = g_.b.size();
    std::vector<std::vector<int32_t>> bpreds(nb0);
    for (int32_t i = 0; i < static_cast<int32_t>(nb0); i++)
        for (int32_t s2 : g_.b[i].succs) bpreds[s2].push_back(i);
    std::vector<uint32_t> pcs = entry_pcs;
    if (g_.fn_entry) {
        // The whole function: everything the first block reaches.
        std::vector<int32_t> work{F().block_at[0]};
        while (!work.empty()) {
            const int32_t x = work.back();
            work.pop_back();
            if (reach[x]) continue;
            reach[x] = 1;
            for (int32_t s2 : g_.b[x].succs) work.push_back(s2);
        }
    }
    for (uint32_t pc : (g_.fn_entry ? std::vector<uint32_t>() : pcs)) {
        if (pc >= size || F().block_at[pc] < 0) return fail("entry is not a block start");
        const int32_t H = F().block_at[pc];
        std::vector<uint8_t> fwd(nb0, 0);
        {
            std::vector<int32_t> work{H};
            while (!work.empty()) {
                const int32_t x = work.back();
                work.pop_back();
                if (fwd[x]) continue;
                fwd[x] = 1;
                for (int32_t s2 : g_.b[x].succs) work.push_back(s2);
            }
        }
        for (int32_t T = 0; T < static_cast<int32_t>(nb0); T++) {
            if (!fwd[T] || !g_.b[T].loop_header) continue;
            // Natural loop of T: T and everything that reaches a back edge into it without passing through it.
            std::vector<uint8_t> in(nb0, 0);
            in[T] = 1;
            std::vector<int32_t> work;
            for (int32_t src : bpreds[T])
                if (fwd[src] && g_.b[src].start_pc >= g_.b[T].start_pc && !in[src]) { in[src] = 1; work.push_back(src); }
            while (!work.empty()) {
                const int32_t x = work.back();
                work.pop_back();
                for (int32_t p : bpreds[x])
                    if (fwd[p] && !in[p]) { in[p] = 1; work.push_back(p); }
            }
            if (!in[H]) continue;
            for (size_t i = 0; i < nb0; i++) if (in[i]) reach[i] = 1;
        }
        // What the function does after the loop, too: a frame that came into the unit at the loop goes on in compiled code to its return, instead of leaving
        // to the interpreter at the loop's exit (a function called once that loops and then does much more, or one whose entry unit was never made).
        if (config().osr_rest == 2 || (config().osr_rest == 1 && avoid_ && avoid_->osr_rest)) for (size_t i = 0; i < nb0; i++) if (fwd[i]) reach[i] = 1;
    }
    // (A function's entry unit has that one entry: a way into a loop from the side would keep everything the loop does not change in it. A frame the
    // interpreter has in a loop goes in through a unit compiled for that loop.)
    for (int32_t i = 0; i < static_cast<int32_t>(nb0) && !(g_.fn_entry && config().entry_only); i++) {
        if (reach[i] && g_.b[i].loop_header && std::find(pcs.begin(), pcs.end(), g_.b[i].start_pc) == pcs.end())
            pcs.push_back(g_.b[i].start_pc);
    }
    for (uint32_t pc : pcs) {
        if (!reach[F().block_at[pc]]) return fail("entry is not in a loop");
        const int32_t e = new_block(0, 0);
        g_.b[e].synthetic = true;
        g_.b[e].osr_pc = static_cast<int32_t>(pc);
        g_.b[e].succs.push_back(F().block_at[pc]);
        g_.b[e].sealed = true;
        g_.entries.push_back(e);
    }
    reach.resize(g_.b.size(), 0);
    // ---- cold code ----
    // Blocks whose property accesses have never seen a receiver have not run. They are left out of the region (an edge
    // into one becomes an exit to the interpreter), and so is everything only they lead to.
    if (config().cold) {
        std::vector<uint8_t> cold(nb0, 0), seen(g_.b.size(), 0);
        for (int32_t i = 0; i < static_cast<int32_t>(nb0); i++) cold[i] = reach[i] && block_is_cold(0, i);
        std::vector<int32_t> work;
        for (int32_t e : g_.entries) for (int32_t s2 : g_.b[e].succs) work.push_back(s2);
        while (!work.empty()) {
            const int32_t x = work.back();
            work.pop_back();
            if (x >= static_cast<int32_t>(nb0) || seen[x] || !reach[x]) continue;
            // An entry's own block stays whatever it looks like.
            bool is_entry_target = false;
            for (int32_t e : g_.entries) if (g_.b[e].succs[0] == x) is_entry_target = true;
            if (cold[x] && !is_entry_target) continue;
            seen[x] = 1;
            for (int32_t s2 : g_.b[x].succs) work.push_back(s2);
        }
        for (int32_t i = 0; i < static_cast<int32_t>(nb0); i++) reach[i] = seen[i];
    }
    // ---- inlining ----
    if (config().inl && g_.frame) {
        auto is_site = [&](int32_t b) {
            const Block& B = g_.b[b];
            if (B.last_insn < 0 || B.synthetic) return false;
            const Func& fn = g_.funcs[B.func];
            const uint32_t pc = fn.insns[B.last_insn].pc;
            // The block after the call has to be part of the region (it may have been left out as cold): the callee's
            // returns go there.
            const int32_t cont = fn.block_at[pc + fn.insns[B.last_insn].len];
            if (cont < 0 || cont >= static_cast<int32_t>(reach.size()) || !reach[cont]) return false;
            for (auto& cd : fn.cand) if (cd.first == pc) return true;
            return false;
        };
        std::vector<int32_t> work;
        for (int32_t i = 0; i < static_cast<int32_t>(nb0); i++) if (reach[i] && is_site(i)) work.push_back(i);
        while (!work.empty()) {
            const int32_t blk = work.back();
            work.pop_back();
            std::vector<int32_t> added;
            const bool ok = expand_inline(blk, added);
            if (g_.why) return false;
            if (!ok) continue;
            reach.resize(g_.b.size(), 0);
            for (int32_t x : added) reach[x] = 1;
            for (int32_t x : added) if (is_site(x)) work.push_back(x);
        }
        for (Block& B : g_.b) B.def.resize(g_.nvars, kUnset);
    }
    reach.resize(g_.b.size(), 0);
    // Exit blocks.
    for (int32_t i = 0; i < static_cast<int32_t>(nb0); i++) {
        if (!reach[i]) continue;
        for (size_t k = 0; k < g_.b[i].succs.size(); k++) {
            const int32_t t = g_.b[i].succs[k];
            if (t >= static_cast<int32_t>(nb0) || reach[t]) continue;
            const int32_t x = new_block(g_.b[t].start_pc, g_.b[t].start_pc);
            g_.b[x].synthetic = true;
            g_.b[x].exit_pc = static_cast<int32_t>(g_.b[t].start_pc);
            g_.b[i].succs[k] = x;
            reach.push_back(1);
        }
    }
    reach.resize(g_.b.size(), 1);

    // ---- split the edges that a conversion or a phi move may need to sit on ----
    {
        std::vector<int32_t> npred(g_.b.size(), 0);
        for (int32_t i = 0; i < static_cast<int32_t>(g_.b.size()); i++) {
            if (!g_.b[i].synthetic && !reach[i]) continue;
            for (int32_t s : g_.b[i].succs) npred[s]++;
        }
        const int32_t original = static_cast<int32_t>(g_.b.size());
        for (int32_t i = 0; i < original; i++) {
            if (!g_.b[i].synthetic && !reach[i]) continue;
            if (g_.b[i].succs.size() < 2) continue;
            for (size_t k = 0; k < g_.b[i].succs.size(); k++) {
                const int32_t s = g_.b[i].succs[k];
                if (npred[s] < 2) continue;
                const int32_t l = new_block(g_.b[s].start_pc, g_.b[s].start_pc);
                g_.b[l].func = g_.b[s].func;           // its pc is in that function's code
                g_.b[l].synthetic = true;
                g_.b[l].succs.push_back(s);
                g_.b[l].sealed = false;
                g_.b[i].succs[k] = l;
            }
        }
    }
    // Predecessor lists, from scratch, in block order.
    for (Block& B : g_.b) B.preds.clear();
    for (int32_t i = 0; i < static_cast<int32_t>(g_.b.size()); i++) {
        if (!g_.b[i].synthetic && !reach[i]) continue;  // (a block made since `reach` was sized has no entry in it)
        for (int32_t s : g_.b[i].succs) g_.b[s].preds.push_back(i);
    }
    // Blocks that are only successors of unreachable synthetic leftovers cannot exist; entries have no preds.

    g_.rpo = compute_rpo();
    if (g_.rpo.empty()) return fail("no blocks");

    // ---- SSA ----
    memver_.assign(g_.nvars, 0);
    for (int32_t blk : g_.rpo) {
        g_.b[blk].reachable = true;
        if (g_.b[blk].preds.empty()) g_.b[blk].sealed = true;
    }
    for (int32_t blk : g_.rpo) {
        Block& B = g_.b[blk];
        if (!B.sealed && B.filled_preds == static_cast<int32_t>(B.preds.size())) seal(blk);
        if (!translate_block(blk)) return false;
        g_.b[blk].built = true;
        for (int32_t s : g_.b[blk].succs) {
            Block& S = g_.b[s];
            S.filled_preds++;
            if (!S.sealed && S.filled_preds == static_cast<int32_t>(S.preds.size())) seal(s);
        }
    }
    for (int32_t blk : g_.rpo)
        if (!g_.b[blk].sealed) return fail("unsealed block");

    if (defer_finalize_) return g_.why == nullptr;
    finalize();
    return g_.why == nullptr;
}

// ===========================================================================
// After construction: phis, representations, lowering, dead code
// ===========================================================================

// Every variable the interpreter may read when control leaves a block for a successor has its
// definition at the end of that block looked up now, so that the deoptimization states the later
// passes take (a guard on an incoming edge resumes at the successor's first instruction) find them
// and never have to build a phi after the fact.
inline void Builder::complete_defs() {
    for (int32_t blk : g_.rpo) {
        const std::vector<int32_t> succs = g_.b[blk].succs;
        for (int32_t s : succs) {
            std::vector<uint32_t> vars;
            state_vars(g_.b[s].func, g_.b[s].start_pc, vars);
            for (uint32_t v : vars) read_var(v, blk);
        }
    }
    frozen_ = true;
}

inline void Builder::finalize() {
    complete_defs();
    remove_trivial_phis();
    remove_dead_phis();
    if (config().env_chains) resolve_env_chains();
    materialize_mem_operands();
    select_representations();
    lower();
    split_butterflies();
    optimize();
    // (Reads value numbering made of polymorphic ones, on a receiver whose shape it learned: their butterfly pointer shared too.)
    if (late_slots_ && config().share_bfly) { split_butterflies(); cse(); }
    narrow_integers();
    hoist_invariants();
    compute_ranges();
    eliminate_dead();
    if (config().thread_same_cond) thread_same_conds();
    if (config().thread_bools) thread_bool_phis();
    if (config().split_conds) split_branch_conds();
    // A region that spends its time in steps is slower than the interpreter (every step writes the whole
    // register file back and reads it again), so it is not worth having.
    size_t steps = 0, insns = 0;
    for (int32_t blk : g_.rpo) {
        const Block& B = g_.b[blk];
        if (B.first_insn >= 0 && !B.synthetic) insns += static_cast<size_t>(B.last_insn - B.first_insn + 1);
        for (int32_t id : B.nodes) if (g_.n[id].op == K::Step) steps++;
    }
    if (config().log) {
        for (int32_t blk : g_.rpo)
            for (int32_t id : g_.b[blk].nodes)
                if (g_.n[id].op == K::Step) std::fprintf(stderr, "[opt] step %s at pc %u\n", op_name(static_cast<Op>(F().chunk->code[g_.n[id].aux])), g_.n[id].aux);
    }
    if (insns && !soft() && steps * 100 > static_cast<size_t>(config().max_step_percent) * insns) fail("too many steps");
    {
        // A call the unit makes without inlining it goes through a helper that runs the callee in a nested interpreter loop,
        // where the interpreter alone would have entered it without one. A region with many of them (a large dispatcher)
        // spends more on those calls than its compiled code saves.
        size_t calls = 0;
        for (int32_t blk : g_.rpo) for (int32_t id : g_.b[blk].nodes) if (g_.n[id].op == K::CallFn) calls++;
        if (config().log) std::fprintf(stderr, "[opt] %zu calls left to helpers, %zu instructions\n", calls, insns);
        if (calls > g_.max_helper_calls) fail("too many calls left to helpers");
    }
    // Entering and leaving a unit costs a few dozen instructions; a body that is not much longer than that, with
    // nothing inlined into it, is cheaper to interpret.
    if (g_.fn_entry && !g_.why && g_.inl_count == 0 && insns < config().entry_min_insns && !g_.unit_callee) {
        bool loops = false;
        for (int32_t blk : g_.rpo) if (g_.b[blk].loop_header) loops = true;
        if (!loops) { g_.too_small = true; fail("too small to enter"); }
    }
    // A call the unit has to leave to a step runs on the native stack and through the slow call path, which costs
    // more than the interpreter's own stackless call. A loop pays for that with the iterations around it; a whole
    // function that is called often does not.
    // A large function with a few such calls is another matter: refused, the whole of it is interpreted at every call (a bytecode VM's dispatch function of
    // thousands of instructions with one call of sixteen arguments), which costs far more than its few slow calls do.
    if (g_.fn_entry && !g_.why && !config().allow_calls) {
        size_t step_calls = 0;
        for (int32_t blk : g_.rpo)
            for (int32_t id : g_.b[blk].nodes) {
                if (g_.n[id].op != K::Step) continue;
                const Op op = static_cast<Op>(F().chunk->code[g_.n[id].aux]);
                if (op == Op::Call || op == Op::CallResolved || op == Op::Construct || op == Op::CallViaFunctionCall || op == Op::CallViaFunctionApply) step_calls++;
            }
        if (step_calls && (!config().step_call_insns || step_calls * config().step_call_insns > insns)) { fail("calls remain"); return; }
    }
}

// A slot read or write names its object's butterfly pointer as an operand of its own (K::LoadBfly, right before it), which value numbering then shares among
// the reads and writes of one object between stores: one load of the pointer and one of each slot, where each read used to test whether the slots
// are in the object's own cell and each write loaded the pointer again. (Not the global object's split reads, which go by their own epoch.)
inline void Builder::split_butterflies() {
    if (!config().share_bfly) return;
    for (int32_t blk : g_.rpo) {
        std::vector<int32_t> out;
        bool changed = false;
        for (int32_t id : g_.b[blk].nodes) {
            const Node nd = g_.n[id];
            const bool load = nd.op == K::LoadSlot && nd.b < 0;
            const bool store = nd.op == K::StoreSlot && nd.c < 0;
            if (nd.dead || (!load && !store) || nd.imm2 == 1 || nd.a < 0) { out.push_back(id); continue; }
            const int32_t bf = add_node(blk, K::LoadBfly, Rep::Ptr, nd.a, -1, 0, 0);
            out.push_back(bf);
            out.push_back(id);
            if (load) g_.n[id].b = bf; else g_.n[id].c = bf;
            changed = true;
        }
        if (changed) g_.b[blk].nodes = std::move(out);
    }
}

inline void Builder::remove_trivial_phis() {
    bool changed = true;
    while (changed) {
        changed = false;
        for (int32_t blk : g_.rpo) {
            for (int32_t id : g_.b[blk].nodes) {
                if (g_.n[id].op != K::Phi || g_.n[id].dead) continue;
                const size_t before = g_.n.size();
                try_remove_trivial(id);
                if (g_.n[id].dead || g_.n.size() != before) changed = true;
                if (g_.n.size() != before) break;   // a load was inserted into this block's list: restart the block
            }
        }
    }
}

// A phi that nothing reads (the variable is dead where the paths meet, or only other dead phis read it) is dropped before the passes that type it: typing a phi as an integer puts a
// check on every input that is not known to be one, and a check is a guard the unit keeps even when the phi goes. Such a check on a register nobody reads (the argument window of a
// call, on the path that never made the call) failed for the stale value in the frame, and the unit deoptimized for nothing, again and again.
inline void Builder::remove_dead_phis() {
    static const bool off = std::getenv("QUANTA_OPT_DEADPHI") && std::getenv("QUANTA_OPT_DEADPHI")[0] == '0';
    if (off) return;
    std::vector<uint8_t> live(g_.n.size(), 0);
    std::vector<int32_t> work;
    auto use = [&](int32_t x) {
        if (x < 0) return;
        x = resolve(x);
        if (x >= 0 && !live[x]) { live[x] = 1; work.push_back(x); }
    };
    std::vector<uint8_t> state_used(g_.states.size(), 0);
    for (int32_t blk : g_.rpo) {
        Block& B = g_.b[blk];
        use(B.term.cond);
        for (int32_t id : B.nodes)
            if (!g_.n[id].dead && g_.n[id].op != K::Phi && !is_pure_removable(g_.n[id].op)) use(id);
    }
    while (!work.empty()) {
        const int32_t x = work.back();
        work.pop_back();
        const Node& nd = g_.n[x];
        use(nd.a);
        use(nd.b);
        use(nd.c);
        for (int32_t o : nd.ins) use(o);
        if (nd.state >= 0 && !state_used[nd.state]) {
            state_used[nd.state] = 1;
            for (auto& [v, d] : g_.states[nd.state].defs) use(d);
        }
    }
    for (int32_t blk : g_.rpo) {
        auto& nodes = g_.b[blk].nodes;
        std::vector<int32_t> out;
        out.reserve(nodes.size());
        for (int32_t id : nodes) {
            if (g_.n[id].op == K::Phi && !g_.n[id].dead && !live[id]) { g_.n[id].dead = true; continue; }
            out.push_back(id);
        }
        if (out.size() != nodes.size()) nodes = std::move(out);
    }
}

inline void Builder::materialize_mem_operands() {
    for (int32_t blk : g_.rpo) {
        const std::vector<int32_t> nodes = g_.b[blk].nodes;
        for (int32_t id : nodes) {
            if (g_.n[id].op != K::Phi || g_.n[id].dead) continue;
            // Indices only: emitting a load grows g_.n and would invalidate a reference to the phi.
            for (size_t i = 0; i < g_.n[id].ins.size(); i++) {
                int32_t d = resolve(g_.n[id].ins[i]);
                if (d == kMem) {
                    const int32_t p = g_.b[blk].preds[i];
                    const uint32_t v = g_.n[id].aux;
                    d = emit_in(p, v == g_.acc_var ? K::LoadAcc : K::LoadReg, Rep::Tagged, -1, -1, v, kAnyVersion);
                }
                g_.n[id].ins[i] = d;
            }
        }
    }
}

// The bits of a Value that CheckNum lets through: a double, or one of the tags NaN and the infinities are kept under.
inline bool const_is_number(uint64_t bits) {
    if ((bits >> 52) != 0x7FF) return true;
    const uint64_t hi = bits >> 48;
    return hi == 0x7FF8 || hi == 0x7FFA || hi == 0x7FFB;
}

inline void Builder::select_representations() {
    std::vector<int32_t> phis;
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes)
            if (g_.n[id].op == K::Phi && !g_.n[id].dead) phis.push_back(id);
    std::vector<uint8_t> cand(g_.n.size(), 0), disq(g_.n.size(), 0);
    // A phi is a number only when every way into it is one that is known to carry a number: a value the
    // code computed as one, or -- on the requested entry only -- a register that holds one right now.
    // A value reloaded from the register bank after a step could be anything; speculating on it makes a
    // guard that fails every other iteration, so such a phi stays tagged and its uses check for themselves.
    auto entry_is_number = [&](const Node& on) {
        const EntryType t = entry_type(on);
        if (t != EntryType::Unknown) return t == EntryType::Number || t == EntryType::Int32;
        // Another way into a function's unit (the loop's own entry, for a frame the interpreter is in): the check on that edge decides.
        return g_.fn_entry && on.op == K::LoadReg && g_.b[on.blk].synthetic;
    };
    for (int32_t p : phis) {
        const Block& PB = g_.b[g_.n[p].blk];
        if (PB.func == 0 ? (avoid_ && (avoid_->phis.count({PB.start_pc, g_.n[p].aux}) || avoid_->phis_all.count(PB.start_pc))) : (avoid_ && avoid_->phis_in.count({g_.funcs[PB.func].chunk, PB.start_pc}))) { disq[p] = 1; continue; }
        for (size_t ii = 0; ii < g_.n[p].ins.size(); ii++) {
            const int32_t o = resolve(g_.n[p].ins[ii]);
            const Node& on = g_.n[o];
            if (on.op == K::Phi) continue;
            // A constant that is not a number (undefined, null, a string) fails the check on its edge every time it comes in.
            if (on.op == K::ConstTagged && !const_is_number(on.imm)) { disq[p] = 1; continue; }
            // (A value that was a number as it was made, and boxed for the variable, is one.)
            if (on.rep == Rep::F64 || (on.op == K::ToTagged && g_.n[resolve(on.a)].rep == Rep::F64)) cand[p] = 1;
            else if (entry_is_number(on)) { /* neutral: a number at the entry */ }
            // A loop variable that is a number on every turn is one from the start: what comes in from before the loop is checked on its edge (a
            // frame state at the loop's header), and a loop that finds it is not one learns it (Avoid::phis).
            else if (PB.loop_header && ii < PB.preds.size() && on.rep == Rep::Tagged && !g_.b[PB.preds[ii]].loop_header && config().loop_phis) { /* neutral: checked on the edge */ }
            else disq[p] = 1;
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int32_t p : phis) {
            for (int32_t o : g_.n[p].ins) {
                o = resolve(o);
                if (g_.n[o].op != K::Phi) continue;
                if (cand[o] && !cand[p]) { cand[p] = 1; changed = true; }
                if (disq[o] && !disq[p]) { disq[p] = 1; changed = true; }
            }
        }
    }
    for (int32_t p : phis) g_.n[p].rep = (cand[p] && !disq[p]) ? Rep::F64 : Rep::Tagged;
    if (!config().bool_phis) return;
    // A phi of booleans (the results of the callees inlined at a call site whose answer is a test, a condition's two arms) is a boolean: what comes in is a
    // boolean that was boxed for the variable or a boolean constant, and what reads it only tests it, boxes it or merges it on. Kept as the raw bit, it needs no
    // box on each way in and no generic test of the box after.
    auto is_bool_const = [](const Node& on) {
        return on.op == K::ConstBool || (on.op == K::ConstTagged && (on.imm == kTrueBits || on.imm == kFalseBits));
    };
    std::vector<uint8_t> bcand(g_.n.size(), 0), bdisq(g_.n.size(), 0);
    std::vector<uint8_t> is_phi(g_.n.size(), 0);
    for (int32_t p : phis) if (g_.n[p].rep == Rep::Tagged) { bcand[p] = 1; is_phi[p] = 1; }
    for (int32_t p : phis) {
        if (!bcand[p]) continue;
        for (int32_t o : g_.n[p].ins) {
            o = resolve(o);
            const Node& on = g_.n[o];
            if (on.op == K::Phi) { if (!bcand[o]) bdisq[p] = 1; continue; }
            if (on.rep == Rep::Bool || is_bool_const(on) || (on.op == K::ToTagged && on.a >= 0 && g_.n[resolve(on.a)].rep == Rep::Bool)) continue;
            bdisq[p] = 1;
        }
    }
    // What reads each phi: only a test (ToBool), a box (ToTagged) or another phi. (A frame state takes a boolean as it is.)
    for (int32_t blk : g_.rpo) {
        const Block& B = g_.b[blk];
        if (B.term.cond >= 0) { const int32_t c = resolve(B.term.cond); if (c < static_cast<int32_t>(bdisq.size()) && is_phi[c]) bdisq[c] = 1; }
        for (int32_t id : B.nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead) continue;
            const bool ok_user = nd.op == K::ToBool || nd.op == K::ToTagged || nd.op == K::Phi;
            auto see = [&](int32_t x) { if (x < 0) return; x = resolve(x); if (is_phi[x] && !ok_user) bdisq[x] = 1; };
            see(nd.a); see(nd.b); see(nd.c);
            for (int32_t o : nd.ins) see(o);
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int32_t p : phis) {
            if (!bcand[p] || bdisq[p]) continue;
            for (int32_t o : g_.n[p].ins) {
                o = resolve(o);
                if (g_.n[o].op == K::Phi && bdisq[o]) { bdisq[p] = 1; changed = true; break; }
            }
        }
    }
    for (int32_t p : phis) if (bcand[p] && !bdisq[p]) g_.n[p].rep = Rep::Bool;
    // A phi that stays tagged (a callee that is none of those inlined is called, and its answer is whatever it returns) but is tested, and takes a boolean on
    // some way in: the tests read a phi of the booleans next to it, the inlined callees' raw bits and the truth of whatever else comes in, so that the generic
    // test of a box runs only on the way the box came by. (The tagged phi stays for whatever else reads it: a frame state, a store.)
    std::vector<int32_t> shadow(g_.n.size(), -1);
    for (int32_t p : phis) {
        if (g_.n[p].rep != Rep::Tagged || g_.n[p].dead) continue;
        const Block& PB = g_.b[g_.n[p].blk];
        if (PB.loop_header || g_.n[p].ins.size() != PB.preds.size()) continue;
        bool any_bool = false;
        for (int32_t o : g_.n[p].ins) {
            const Node& on = g_.n[resolve(o)];
            if (on.rep == Rep::Bool || is_bool_const(on) || (on.op == K::ToTagged && on.a >= 0 && g_.n[resolve(on.a)].rep == Rep::Bool)) any_bool = true;
        }
        if (any_bool) shadow[p] = -2;
    }
    for (int32_t blk : g_.rpo) {
        const std::vector<int32_t> ids = g_.b[blk].nodes;
        for (int32_t id : ids) {
            Node& nd = g_.n[id];
            if (nd.dead || nd.op != K::ToBool || nd.a < 0) continue;
            const int32_t p = resolve(nd.a);
            if (p >= static_cast<int32_t>(shadow.size()) || shadow[p] == -1) continue;
            if (shadow[p] == -2) {
                const int32_t pb = g_.n[p].blk;
                const int32_t q = add_node(pb, K::Phi, Rep::Bool);
                g_.n[q].aux = 0xFFFFFFFFu;
                std::vector<int32_t> ins;
                for (size_t i = 0; i < g_.n[p].ins.size(); i++) {
                    const int32_t o = resolve(g_.n[p].ins[i]);
                    const Node& on = g_.n[o];
                    const int32_t pr = g_.b[pb].preds[i];
                    if (on.rep == Rep::Bool) ins.push_back(o);
                    else if (on.op == K::ToTagged && on.a >= 0 && g_.n[resolve(on.a)].rep == Rep::Bool) ins.push_back(resolve(on.a));
                    else if (is_bool_const(on)) ins.push_back(emit_in(pr, K::ConstBool, Rep::Bool, -1, -1, 0, on.op == K::ConstBool ? on.imm : on.imm == kTrueBits ? 1 : 0));
                    else ins.push_back(emit_in(pr, K::ToBool, Rep::Bool, o));
                }
                g_.n[q].ins = std::move(ins);
                auto& nodes = g_.b[pb].nodes;
                nodes.insert(nodes.begin(), q);
                shadow[p] = q;
            }
            g_.repl[id] = shadow[p];
            g_.n[id].dead = true;
        }
    }
}

// Every reference goes through the replacement map (the way lower() ends).
inline void Builder::apply_replacements() {
    auto fix = [&](int32_t& x) { if (x >= 0) x = resolve(x); };
    for (int32_t blk : g_.rpo) {
        Block& B = g_.b[blk];
        fix(B.term.cond);
        for (int32_t id : B.nodes) { Node& nd = g_.n[id]; fix(nd.a); fix(nd.b); fix(nd.c); for (int32_t& o : nd.ins) fix(o); }
    }
    for (State& st : g_.states) {
        std::vector<std::pair<uint32_t, int32_t>> keep;
        for (auto& [v, d] : st.defs) {
            const int32_t r = resolve(d);
            if (r >= 0) keep.push_back({v, r});
        }
        st.defs = std::move(keep);
    }
}

// What a loop checks and loads again on every turn though nothing in it can change -- that a value is an object, that the object is a dense array, a closure's
// variable and the number check of it -- is done once, before the loop: on each edge that enters it (a block of its own), with the frame state the loop's first
// instruction has, so a check that fails there leaves to the interpreter at the loop's header with nothing done. A guard is taken out only when its block is passed by
// every turn of the loop and by every way out but the header's, and only from a loop in which nothing runs script (no step, call or generic helper) and no variable is
// stored; its value, if it has one, comes into the loop as a phi of the values the edges make (nothing if there is one edge). A loop whose hoisted checks fail is
// learned (Avoid::nohoist) and built again without them: they can fail for a loop that would have run no turn at all.
inline void Builder::hoist_invariants() {
    if (!config().hoist) return;
    const size_t nb0 = g_.b.size();
    std::vector<int32_t> rpo_num(nb0, -1);
    for (size_t i = 0; i < g_.rpo.size(); i++) rpo_num[g_.rpo[i]] = static_cast<int32_t>(i);
    const int32_t kRoot = -2;
    std::vector<int32_t> idom(nb0, -1);
    for (int32_t e : g_.entries) idom[e] = kRoot;
    auto num = [&](int32_t b) { return b == kRoot ? -1 : rpo_num[b]; };
    auto intersect = [&](int32_t a, int32_t b) {
        while (a != b) {
            while (num(a) > num(b)) a = idom[a];
            while (num(b) > num(a)) b = idom[b];
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (int32_t blk : g_.rpo) {
            if (g_.b[blk].preds.empty()) continue;
            int32_t nd = -1;
            for (int32_t p : g_.b[blk].preds) {
                if (idom[p] == -1) continue;
                nd = nd == -1 ? p : intersect(p, nd);
            }
            if (nd != -1 && idom[blk] != nd) { idom[blk] = nd; changed = true; }
        }
    }
    auto dominates = [&](int32_t a, int32_t b) {
        while (b >= 0 && b != a) b = idom[b];
        return b == a;
    };
    // The loops: a header, the blocks that reach a back edge without passing it.
    struct Loop { int32_t header; std::vector<int32_t> latches; std::set<int32_t> body; };
    std::vector<Loop> loops;
    for (int32_t h : g_.rpo) {
        Loop L{h, {}, {}};
        for (int32_t p : g_.b[h].preds) if (p >= 0 && rpo_num[p] >= 0 && dominates(h, p)) L.latches.push_back(p);
        if (L.latches.empty()) continue;
        L.body.insert(h);
        std::vector<int32_t> work(L.latches.begin(), L.latches.end());
        while (!work.empty()) {
            const int32_t x = work.back();
            work.pop_back();
            if (!L.body.insert(x).second) continue;
            for (int32_t p : g_.b[x].preds) if (!L.body.count(p)) work.push_back(p);
        }
        loops.push_back(std::move(L));
    }
    uint32_t hoisted_total = 0;
    std::sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) { return a.body.size() < b.body.size(); });
    // A loop is worth it when it has been seen to run long: the unit has an entry for it (its back edge got hot), or it lies in another loop. What is moved is
    // done once however few turns there are, and once for a loop that turns none.
    std::vector<uint8_t> hot(loops.size(), 0);
    for (size_t li = 0; li < loops.size(); li++)
        for (int32_t p : g_.b[loops[li].header].preds)
            if (g_.b[p].synthetic && g_.b[p].osr_pc == static_cast<int32_t>(g_.b[loops[li].header].start_pc)) hot[li] = 1;
    // (A function's entry unit has no way into its loops but the top: a loop in it has run, the function having been called until it was hot. A guard that fails
    // where the loop would not have turned is learned from, and the next unit keeps that loop's.)
    if (g_.fn_entry && config().entry_only)
        for (size_t li = 0; li < loops.size(); li++) if (!hot[li]) hot[li] = 1;
    for (size_t li = 0; li < loops.size(); li++)
        for (size_t lj = 0; lj < loops.size(); lj++)
            if (lj != li && loops[lj].body.count(loops[li].header)) { hot[li] = hot[li] ? hot[li] : 2; break; }      // (a loop inside another repeats what it holds)
    for (size_t li = 0; li < loops.size(); li++) {
        Loop& L = loops[li];
        const int32_t H = L.header;
        if (!hot[li] && !config().hoist_every) continue;
        if (g_.b[H].synthetic) continue;
        if (avoid_ && avoid_->nohoist.count(g_.b[H].start_pc)) continue;
        // Nothing may run script, and nothing may store a variable, in the loop.
        bool opaque = false, stepping = false, env_store = false, reg_store = false, slot_store = false, elem_store = false;
        // For a named slot's read (and its butterfly): what moves a butterfly or changes a shape (bfly_move), what writes a property other than through a slot of a
        // shape the unit checked (other_named), and the slot stores, by index.
        bool bfly_move = false, other_named = false;
        std::vector<int32_t> field_stores;
        // For a global on an object (forms 1 and 2): the names the loop assigns, and whether anything else in it can write a named property (a store to an object's
        // slot, a store or a load through a name the unit resolves at run time) -- with none of that, a global the loop does not assign is the same every turn.
        std::vector<uint64_t> lookup_names;
        bool named_store = false;
        // What can move the prototype or descriptor epoch, or a shape's facts (cse's breaks_epochs): with none of it, their checks hold on every turn.
        bool epoch_break = false;
        for (int32_t b : L.body) {
            if (g_.b[b].term.kind == T::StepBranch) opaque = stepping = epoch_break = true;
            for (int32_t id : g_.b[b].nodes) {
                const Node& nd = g_.n[id];
                if (nd.dead) continue;
                switch (effect_op(nd)) {
                case K::Step: case K::StepExit: case K::FrameOp: case K::CallNative: case K::CallFn: case K::Rt: case K::LoadElemPlain: case K::StoreElemPlain:
                case K::StorePoly: case K::StoreElem: case K::StoreTrans: case K::DefineElem: case K::StoreLookup: case K::StoreEnvName: case K::InitEnvName:
                case K::NewObject: case K::NewLiteral: case K::NewArray: case K::NewArrayConst: case K::Trap: case K::IterElem: case K::LoadEnvName:
                    epoch_break = true; break;
                default: break;
                }
                switch (effect_op(nd)) {
                case K::Step: case K::StepExit: case K::FrameOp: opaque = stepping = true; break;
                case K::CallNative: case K::CallFn: case K::Rt: case K::LoadElemPlain: case K::StoreElemPlain: case K::NewLiteral: case K::NewObject: case K::NewArray: case K::NewArrayConst: opaque = true; break;
                case K::StoreEnv: case K::NewBlockEnv: case K::AdvanceEnv: env_store = true; break;      // (a new block environment answers the next read with other bindings)
                case K::StoreLookup: env_store = true; slot_store = true; if ((nd.aux & 3) != 0) other_named = true; if (nd.imm2) lookup_names.push_back(nd.imm2); else named_store = true; break;
                case K::StoreSlot: case K::StoreTrans: slot_store = true; named_store = true; field_stores.push_back(id); if (nd.op == K::StoreTrans) bfly_move = true; break;
                case K::StorePoly: slot_store = true; named_store = true; opaque = true; break;      // (it can change the shape of an object the loop checks)
                case K::StoreEnvName: case K::InitEnvName: env_store = true; named_store = true; other_named = true; break;
                case K::LoadEnvName: case K::IterElem: case K::Trap: named_store = true; break;
                case K::StoreElem: case K::StoreTyped: case K::DefineElem: elem_store = true; if (nd.op != K::StoreTyped) bfly_move = true; break;
                case K::StoreReg: case K::StoreAcc: reg_store = true; break;
                default: break;
                }
            }
        }
        // A loop that can run script keeps everything that reads memory; what only looks at a value's own bits (its type, its range) is the same on every turn
        // whatever runs, and so is the running function's `this` when no step of the interpreter (a super() among them) is in the loop.
        if (config().log && opaque) {
            for (int32_t b : L.body) for (int32_t id : g_.b[b].nodes) {
                const Node& nd = g_.n[id];
                if (nd.dead) continue;
                const K eo = effect_op(nd);
                if (eo == K::Step || eo == K::StepExit || eo == K::FrameOp || eo == K::CallNative || eo == K::CallFn || eo == K::Rt || eo == K::LoadElemPlain || eo == K::StoreElemPlain ||
                    eo == K::NewLiteral || eo == K::NewObject || eo == K::NewArray || eo == K::NewArrayConst || eo == K::StorePoly)
                    std::fprintf(stderr, "[hoist] loop at pc %u opaque: node %d op %d in block %d (cold %d)\n", g_.b[H].start_pc, id, static_cast<int>(eo), b, g_.b[b].cold ? 1 : 0);
            }
        }
        if (opaque && !config().hoist_pure) continue;
        // The ways into the loop, and the edge blocks that will hold what is moved.
        std::vector<size_t> fwd;                       // indices into the header's preds
        for (size_t i = 0; i < g_.b[H].preds.size(); i++) if (!L.body.count(g_.b[H].preds[i])) fwd.push_back(i);
        if (fwd.empty()) continue;
        // The exits other than the header's own: every one of them must be passed by the block a guard is taken from.
        std::vector<int32_t> exits;
        for (int32_t b : L.body) {
            if (b == H) continue;
            bool leaves = g_.b[b].term.kind == T::Bail || g_.b[b].term.kind == T::Return || g_.b[b].term.kind == T::Exit;
            for (int32_t sct : g_.b[b].succs) if (!L.body.count(sct)) leaves = true;
            if (leaves) exits.push_back(b);
        }
        auto always_run = [&](int32_t b) {
            for (int32_t lt : L.latches) if (!dominates(b, lt)) return false;
            for (int32_t ex : exits) if (!dominates(b, ex)) return false;
            return true;
        };
        std::vector<int32_t> edge_blk(fwd.size(), -1);
        std::vector<int32_t> edge_state(fwd.size(), -1);
        auto make_edges = [&]() {
            for (size_t k = 0; k < fwd.size(); k++) {
                const int32_t p = g_.b[H].preds[fwd[k]];
                const int32_t E = new_block(0, 0);
                Block& EB = g_.b[E];
                EB.func = g_.b[H].func;
                EB.preds = {p};
                EB.succs = {H};
                EB.term.kind = T::Jump;
                EB.term.t = H;
                EB.def = g_.b[p].def;                  // what the edge's frame state is read from
                EB.sealed = EB.built = EB.reachable = true;
                Block& PB = g_.b[p];
                for (int32_t& sc : PB.succs) if (sc == H) sc = E;
                if (PB.term.t == H) PB.term.t = E;
                if (PB.term.f == H) PB.term.f = E;
                g_.b[H].preds[fwd[k]] = E;
                idom.push_back(p);
                rpo_num.push_back(rpo_num[H]);
                g_.rpo.insert(std::find(g_.rpo.begin(), g_.rpo.end(), H), E);
                for (Loop& O : loops) if (O.body.count(H) && &O != &L) O.body.insert(E);
                edge_blk[k] = E;
            }
            if (fwd.size() == 1) idom[H] = edge_blk[0];
        };
        // Is the value (in the loop's terms) the same on every turn: defined outside it, or a phi of the header that comes back to itself.
        auto outside = [&](int32_t x) { return x < 0 || !L.body.count(g_.n[x].blk); };
        auto self_phi = [&](int32_t x) {
            const Node& ph = g_.n[x];
            if (ph.op != K::Phi || ph.blk != H || ph.dead) return false;
            for (size_t i = 0; i < ph.ins.size(); i++) {
                if (std::find(fwd.begin(), fwd.end(), i) != fwd.end()) continue;
                if (resolve(ph.ins[i]) != x) return false;
            }
            return true;
        };
        // (A constant is the same on every turn wherever it is made: it is made again on the edge when something that moves needs it.)
        auto is_const = [&](int32_t x) { const K o = g_.n[x].op; return o == K::ConstI32 || o == K::ConstF64 || o == K::ConstTagged || o == K::ConstBool; };
        auto invariant = [&](int32_t x) { x = resolve(x); return x < 0 || outside(x) || self_phi(x) || is_const(x); };
        auto on_edge = [&](int32_t x, size_t k) {       // the operand's value as it enters the loop by edge k
            x = resolve(x);
            if (x >= 0 && is_const(x) && !outside(x)) {
                const Node c0 = g_.n[x];
                return emit_in(edge_blk[k], c0.op, c0.rep, -1, -1, c0.aux, c0.imm);
            }
            if (x >= 0 && g_.n[x].op == K::Phi && g_.n[x].blk == H && self_phi(x)) return resolve(g_.n[x].ins[fwd[k]]);
            return x;
        };
        bool edges_made = false;
        // The shapes the unit's guards give each object, and where: a guard outside the loop vouches for the whole of it, one inside for what it dominates.
        std::unordered_map<int32_t, std::vector<std::pair<uint64_t, int32_t>>> shape_guards;
        auto collect_shapes = [&]() {
            shape_guards.clear();
            for (int32_t b : g_.rpo)
                for (int32_t id : g_.b[b].nodes) {
                    const Node& g2 = g_.n[id];
                    if (!g2.dead && g2.op == K::CheckShape && g2.aux == 0) shape_guards[resolve(g2.a)].push_back({g2.imm, b});
                }
        };
        const bool field_hoist = config().hoist_fields && !opaque && !other_named;
        if (field_hoist) collect_shapes();
        // The one shape a guard that dominates `at` gives obj (0: none, or two that disagree); `outside`: only a guard outside the loop counts.
        auto shape_at = [&](int32_t obj, int32_t at, bool outside_only) -> uint64_t {
            auto it = shape_guards.find(resolve(obj));
            if (it == shape_guards.end()) return 0;
            uint64_t sh = 0;
            for (const auto& [w, gb] : it->second) {
                if (outside_only && L.body.count(gb)) continue;
                if (!dominates(gb, at)) continue;
                if (sh && sh != w) return 0;
                sh = w;
            }
            return sh;
        };
        // Whether no slot store of the loop can write the slot `idx` of obj (read in block `at`): each such store is into an object of another shape.
        auto no_field_alias = [&](int32_t obj, uint32_t idx, int32_t at) {
            const uint64_t mine = shape_at(obj, at, true);
            if (!mine) return false;
            for (int32_t sid : field_stores) {
                const Node& st = g_.n[sid];
                if (st.dead || st.aux != idx) continue;
                const uint64_t theirs = shape_at(st.a, st.blk, false);
                if (!theirs || theirs == mine) return false;
            }
            return true;
        };
        // Candidates, in the order the blocks come, so that what one takes from another has been moved already.
        std::vector<int32_t> order(g_.rpo.begin(), g_.rpo.end());
        for (int32_t b : order) {
            if (!L.body.count(b) || (b != H && !always_run(b))) continue;
            const std::vector<int32_t> nodes = g_.b[b].nodes;
            for (int32_t id : nodes) {
                const Node nd = g_.n[id];             // (a copy: the clones below grow the node list)
                if (nd.dead) continue;
                bool movable;
                bool guard = false;
                uint32_t cls = 0;
                switch (nd.op) {
                case K::CheckObj: case K::CheckDense: case K::CheckDenseSt: case K::CheckShape: case K::CheckProto: case K::CheckNotNullish: case K::CheckBits: case K::CheckKey: case K::CheckFn:
                case K::CheckTyped:
                    movable = true; guard = true; cls = 1; break;
                case K::CheckEpoch: {
                    // (the prototype and descriptor epochs, and a shape's facts; not the others, which other stores move)
                    const uint32_t ek = nd.aux & 0xF;
                    movable = config().hoist_epochs && !epoch_break && nd.aux < 0x10 && (ek == 0 || ek == 1 || ek == 5);
                    guard = true; cls = 1; break;
                }
                case K::TypedData:
                    // Only with the check that vouches for the view leaving the loop with it (it comes first, in the same block, and its operand is the same).
                    movable = true;
                    for (int32_t b2 : L.body)
                        for (int32_t id2 : g_.b[b2].nodes) {
                            const Node& g2 = g_.n[id2];
                            if (!g2.dead && g2.op == K::CheckTyped && resolve(g2.a) == resolve(nd.a)) movable = false;
                        }
                    cls = 1; break;
                case K::LoadElem: {
                    // An element of an array nothing in the loop writes to: only with the array's own guards leaving the loop with it (the load reads the storage they vouch for).
                    movable = !slot_store && !elem_store && (config().hoist_mask & 1);
                    for (int32_t b2 : L.body)
                        for (int32_t id2 : g_.b[b2].nodes) {
                            const Node& g2 = g_.n[id2];
                            if (!g2.dead && (g2.op == K::CheckDense || g2.op == K::CheckDenseSt) && resolve(g2.a) == resolve(nd.a) && !invariant(g2.a)) movable = false;
                        }
                    guard = true; cls = 4; break;
                }
                case K::CheckNum: case K::CheckI32: case K::NonNegI32: case K::ToIndex: case K::ToI32: case K::EnvHop: case K::CheckEnvLayout: case K::RootEnv:
                    movable = true; guard = true; cls = 2; break;
                case K::FnEnv:
                    // (The scope a function closed over: only with the checks that the value is that function leaving the loop with it, as for a load through it.)
                    movable = true; guard = true; cls = 2;
                    for (int32_t b2 : L.body)
                        for (int32_t id2 : g_.b[b2].nodes) {
                            const Node& g2 = g_.n[id2];
                            if (!g2.dead && g2.op == K::CheckFn && resolve(g2.a) == resolve(nd.a) && !invariant(g2.a)) movable = false;
                        }
                    break;
                case K::LoadEnv:
                    movable = !env_store;
                    // A load through a function's own scope chain: only with the checks that the value is that function leaving the loop with it.
                    if (nd.a >= 0)
                        for (int32_t b2 : L.body)
                            for (int32_t id2 : g_.b[b2].nodes) {
                                const Node& g2 = g_.n[id2];
                                if (!g2.dead && g2.op == K::CheckFn && resolve(g2.a) == resolve(nd.a) && !invariant(g2.a)) movable = false;
                            }
                    cls = 4; break;
                case K::LoadReg: movable = !reg_store; cls = 4; break;
                case K::LoadThis: movable = true; guard = true; cls = 4; break;
                // An object's butterfly, where nothing in the loop moves one; a named slot of it, where every store to that slot in the loop is into an object of
                // another shape than the one a guard before the loop gives this one (a plan's list of constraints, read while the constraints' values are written).
                case K::LoadBfly: movable = field_hoist && !bfly_move; cls = 4; break;
                case K::LoadSlot:
                    movable = field_hoist && !bfly_move && !(nd.imm2 == 1) && no_field_alias(nd.a, nd.aux, b);
                    cls = 4; break;
                case K::LoadLookup:
                    // (a global or a module variable: nothing in the loop writes an object's property or an environment's slot)
                    movable = !env_store && !slot_store;
                    if (!movable && ((nd.aux & 3) == 1 || (nd.aux & 3) == 2) && nd.imm2 && !named_store &&
                        std::find(lookup_names.begin(), lookup_names.end(), nd.imm2) == lookup_names.end()) movable = true;
                    cls = 4; break;
                case K::I32ToF64: case K::U32ToF64: case K::AddF: case K::SubF: case K::MulF: case K::DivF: case K::NegF: case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI:
                case K::ShrI: case K::NotI: movable = true; cls = 8; break;
                default: movable = false; break;
                }
                if (movable && !(config().hoist_mask & cls)) movable = false;
                if (nd.op == K::RootEnv && (nd.aux & 1)) movable = false;      // (the frame's scope where it is read: the chunk changes it)
                if (opaque) {
                    switch (nd.op) {
                    case K::CheckObj: case K::CheckNum: case K::CheckI32: case K::NonNegI32: case K::ToIndex: case K::ToI32:
                    case K::I32ToF64: case K::U32ToF64: case K::AddF: case K::SubF: case K::MulF: case K::DivF: case K::NegF: case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI:
                    case K::ShrI: case K::NotI: break;
                    case K::LoadThis: if (stepping) movable = false; break;
                    default: movable = false; break;
                    }
                }
                if (nd.op == K::CheckShape && nd.imm2 == 1 && named_store) movable = false;   // (the global object's shape: a loop that can add a global keeps it)
                if (!movable) continue;
                guard = guard || nd.state >= 0;       // (a load of an environment variable leaves when there is no such slot)
                if (guard && nd.state < 0) continue;
                if (!invariant(nd.a) || !invariant(nd.b) || !invariant(nd.c)) continue;
                // A frame state is the loop's own: nothing the loop wrote is in it.
                if (!edges_made) { make_edges(); edges_made = true; }
                if (guard) {
                    for (size_t k = 0; k < fwd.size(); k++)
                        if (edge_state[k] < 0) {
                            edge_state[k] = snapshot_at(edge_blk[k], g_.b[H].func, g_.b[H].start_pc, -3);
                        }
                }
                std::vector<int32_t> clones(fwd.size(), -1);
                for (size_t k = 0; k < fwd.size(); k++) {
                    const int32_t E = edge_blk[k];
                    const int32_t a = nd.a >= 0 ? on_edge(nd.a, k) : -1, bb = nd.b >= 0 ? on_edge(nd.b, k) : -1, c = nd.c >= 0 ? on_edge(nd.c, k) : -1;
                    const int32_t cl = emit_in(E, nd.op, nd.rep, a, bb, nd.aux, nd.imm, c);
                    g_.n[cl].imm2 = nd.imm2;
                    g_.n[cl].state = guard ? edge_state[k] : -1;
                    clones[k] = cl;
                    if (nd.op == K::CheckEpoch) {
                        auto ex = g_.epoch_extra.find(id);
                        if (ex != g_.epoch_extra.end()) { auto copy = ex->second; g_.epoch_extra[cl] = std::move(copy); }
                    }
                }
                int32_t result = -1;
                if (nd.rep != Rep::None) {
                    if (fwd.size() == 1) result = clones[0];
                    else {
                        // A phi of the header: the clone of each edge, itself on the way round.
                        result = add_node(H, K::Phi, nd.rep);
                        Node& ph = g_.n[result];
                        ph.aux = 0xFFFFFFFFu;
                        ph.ins.assign(g_.b[H].preds.size(), result);
                        for (size_t k = 0; k < fwd.size(); k++) ph.ins[fwd[k]] = clones[k];
                        g_.b[H].nodes.insert(g_.b[H].nodes.begin(), result);
                    }
                    g_.repl[id] = result;
                }
                g_.n[id].dead = true;
                hoisted_total++;
                if (field_hoist && nd.op == K::CheckShape) collect_shapes();
            }
        }
    }
    if (config().log && hoisted_total) std::fprintf(stderr, "[opt] hoisted %u nodes out of loops\n", hoisted_total);
    apply_replacements();
    if (config().log) {
        std::set<int32_t> in_rpo(g_.rpo.begin(), g_.rpo.end());
        for (int32_t b : g_.rpo) {
            const Term& t = g_.b[b].term;
            if ((t.kind == T::Jump && !in_rpo.count(t.t)) || ((t.kind == T::Branch || t.kind == T::StepBranch) && (!in_rpo.count(t.t) || !in_rpo.count(t.f))))
                std::fprintf(stderr, "[opt] hoist: block b%d has a terminator target outside the graph (t=%d f=%d)\n", b, t.t, t.f);
            for (int32_t sc : g_.b[b].succs) if (!in_rpo.count(sc)) std::fprintf(stderr, "[opt] hoist: block b%d has succ b%d outside the graph\n", b, sc);
            for (int32_t pr : g_.b[b].preds) if (!in_rpo.count(pr)) std::fprintf(stderr, "[opt] hoist: block b%d has pred b%d outside the graph\n", b, pr);
        }
    }
}

// Numbers that are int32 for as long as the code has only ever seen them so are kept as int32 in general registers. The doubles the builder made of them cost a conversion
// to and from an integer at every bit operation and an array index, and a loop variable that goes through one of those every iteration waits on the conversions' latency
// (a loop of `s = (s + i * 3) & 0xffff` took 4 ns an iteration, 7 times what V8 takes). The speculation is the usual one: a sum, a difference or a product of two int32
// values is an int32 unless it overflows (or, for a product, is a negative zero), and when it does the unit leaves through the frame state the instruction was made with.
// A value is taken for an int32 when it is a constant that is one, the result of an integer operation, a phi all of whose inputs are, or -- on the entry of a loop -- a
// register that holds one right now; anything else (a division, a value loaded from an object or an array, a function's parameter) stays a double.
inline void Builder::narrow_integers() {
    if (soft()) return;   // (its overflow checks are speculation too)
    if (!config().int32) return;
    const size_t nn = g_.n.size();
    std::vector<uint8_t> isint(nn, 0), tentative(nn, 0), viaint(nn, 0);
    auto dbl = [](uint64_t bits) { double d; std::memcpy(&d, &bits, 8); return d; };
    auto int_const = [&](const Node& nd) {
        double d = dbl(nd.imm);
        return d >= -2147483648.0 && d <= 2147483647.0 && d == std::floor(d) && !(d == 0 && std::signbit(d));
    };
    // The entry of a loop: the value the register had is the one the first iteration starts with.
    auto entry_int = [&](const Node& nd) {
        if (nd.op != K::CheckNum) return false;
        if (avoid_ && avoid_->nonarrow.count(g_.entry_pc)) return false;
        const Node& src = g_.n[resolve(nd.a)];
        const EntryType t = entry_type(src);
        if (t == EntryType::Unknown && g_.fn_entry && src.op == K::LoadReg && g_.b[src.blk].synthetic && nd.state >= 0 && !(avoid_ && avoid_->nonarrow.count(g_.states[nd.state].pc))) return true;
        return t == EntryType::Int32;
    };
    // A number that is only ever used where an integer is wanted -- it reaches a bit operation through sums, differences and products (the digits of a big number,
    // the halves of a word) -- is read as an int32 where it comes from. A value that turns out not to be one leaves the unit, and the second time that
    // happens at a site the next build keeps it a double (Avoid::nonarrow, by the pc of the check).
    std::vector<std::vector<int32_t>> users(nn);
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead) continue;
            for (int32_t o : {nd.a, nd.b, nd.c}) if (o >= 0) users[resolve(o)].push_back(id);
            if (nd.op == K::Phi) for (int32_t o : nd.ins) if (o >= 0) users[resolve(o)].push_back(id);
        }
    std::vector<uint32_t> intish_seen(nn, 0u);
    uint32_t intish_mark = 0;
    std::vector<int32_t> intish_stack;
    auto intish = [&](int32_t id) {
        const Node& nd = g_.n[id];
        if (nd.op != K::CheckNum || nd.state < 0) return false;
        const State& st = g_.states[nd.state];
        if (st.func == 0 && avoid_ && avoid_->nonarrow.count(st.pc)) return false;
        if (st.func != 0 && avoid_ && avoid_->nonarrow_in.count({g_.funcs[st.func].chunk, st.pc})) return false;
        // (Only where an arithmetic operation sits between the number and the bit operation: a number that is only ever masked or shifted is converted as it is.)
        // (One stamp array for every question, not a cleared array each: a unit with tens of thousands of nodes asks it for every number check.)
        std::vector<int32_t>& stack = intish_stack;
        stack.clear();
        if (++intish_mark == 0) { std::fill(intish_seen.begin(), intish_seen.end(), 0u); intish_mark = 1; }
        auto seen_set = [&](int32_t x) { if (intish_seen[x] == intish_mark) return false; intish_seen[x] = intish_mark; return true; };
        seen_set(id);
        for (int32_t u : users[id]) {
            const K k = g_.n[u].op;
            if ((k == K::AddF || k == K::SubF || k == K::MulF || k == K::Phi) && seen_set(u)) stack.push_back(u);
        }
        while (!stack.empty()) {
            const int32_t x = stack.back();
            stack.pop_back();
            for (int32_t u : users[x]) {
                if (!seen_set(u)) continue;
                const K k = g_.n[u].op;
                if (k == K::ToI32 || k == K::ToIndex) return true;      // (an array index is wanted as an int32 too)
                if (k == K::AddF || k == K::SubF || k == K::MulF || k == K::Phi) stack.push_back(u);      // (a loop variable steps through sums too)
            }
        }
        return false;
    };
    std::vector<int32_t> work;
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead || nd.rep != Rep::F64) continue;
            switch (nd.op) {
            case K::ConstF64: isint[id] = int_const(nd); break;
            case K::I32ToF64: isint[id] = 1; break;
            case K::CheckNum: isint[id] = entry_int(nd) || intish(id); break;
            case K::AddF: case K::SubF: case K::MulF: if (nd.state >= 0) { tentative[id] = 1; isint[id] = 1; work.push_back(id); } break;
            case K::Phi: tentative[id] = 1; isint[id] = 1; work.push_back(id); break;
            default: break;
            }
        }
    auto operands_int = [&](int32_t id) {
        const Node& nd = g_.n[id];
        if (nd.op == K::Phi) {
            for (int32_t o : nd.ins) { o = resolve(o); if (!isint[o]) return false; }
            return true;
        }
        return isint[resolve(nd.a)] && isint[resolve(nd.b)];
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (int32_t id : work) {
            if (!isint[id] || operands_int(id)) continue;
            isint[id] = 0;
            changed = true;
        }
    }
    // Nothing to gain unless an integer operation or an integer loop variable comes out of it.
    bool any = false;
    for (int32_t id : work) if (isint[id]) any = true;
    if (!any) {
        for (int32_t id : work) if (g_.n[id].op != K::Phi) g_.n[id].state = -1;
        // No integer arithmetic to carry, but a comparison of a widened integer (a bit operation's result) with another one or with a whole constant is still an
        // integer comparison: (a & b) != 0 needs neither the int-to-double conversion nor the float compare.
        for (int32_t blk : g_.rpo) {
            std::vector<int32_t> out;
            bool changed = false;
            const std::vector<int32_t> nodes = g_.b[blk].nodes;
            for (int32_t id : nodes) {
                uint32_t code = 99;
                switch (g_.n[id].op) {
                case K::LtF: code = 0; break;
                case K::GtF: code = 1; break;
                case K::LeF: code = 2; break;
                case K::GeF: code = 3; break;
                case K::EqF: code = 4; break;
                case K::NeF: code = 5; break;
                default: break;
                }
                if (g_.n[id].dead || code == 99) { out.push_back(id); continue; }
                const int32_t xa = resolve(g_.n[id].a), xb = resolve(g_.n[id].b);
                auto widened = [&](int32_t x) { return g_.n[x].op == K::I32ToF64; };
                auto whole = [&](int32_t x) { return g_.n[x].op == K::ConstF64 && x < static_cast<int32_t>(isint.size()) && isint[x]; };
                if (!((widened(xa) || whole(xa)) && (widened(xb) || whole(xb))) || (!widened(xa) && !widened(xb))) { out.push_back(id); continue; }
                auto narrow = [&](int32_t x) {
                    if (widened(x)) return resolve(g_.n[x].a);
                    const int32_t c = add_node(blk, K::ConstI32, Rep::I32, -1, -1, 0, static_cast<uint32_t>(static_cast<int32_t>(dbl(g_.n[x].imm))));
                    out.push_back(c);
                    return c;
                };
                const int32_t ia = narrow(xa), ib = narrow(xb);
                Node& nd = g_.n[id];
                nd.op = K::CmpI; nd.rep = Rep::Bool; nd.aux = code; nd.a = ia; nd.b = ib;
                out.push_back(id);
                changed = true;
            }
            if (changed) g_.b[blk].nodes = std::move(out);
        }
        return;
    }
    // Rewrite.
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            if (nd.dead) continue;
            if (nd.op == K::ToI32 && isint[resolve(nd.a)]) { g_.repl[id] = resolve(nd.a); nd.dead = true; continue; }
            if (!isint[id]) {
                if (tentative[id] && nd.op != K::Phi) nd.state = -1;     // stays a double: no frame state to keep alive
                continue;
            }
            switch (nd.op) {
            case K::ConstF64: nd.op = K::ConstI32; nd.rep = Rep::I32; nd.imm = static_cast<uint32_t>(static_cast<int32_t>(dbl(nd.imm))); break;
            case K::I32ToF64: g_.repl[id] = nd.a; viaint[resolve(nd.a)] = 1; nd.dead = true; break;
            case K::AddF: nd.op = K::AddI; nd.rep = Rep::I32; break;
            case K::SubF: nd.op = K::SubI; nd.rep = Rep::I32; break;
            case K::MulF: nd.op = K::MulI; nd.rep = Rep::I32; break;
            case K::CheckNum: nd.op = K::CheckI32; nd.rep = Rep::I32; break;
            case K::Phi: nd.rep = Rep::I32; break;
            default: break;
            }
        }
    // A ToIndex of an integer is the sign check alone.
    auto is_int_node = [&](int32_t x) { x = resolve(x); return x >= 0 && static_cast<size_t>(x) < isint.size() && g_.n[x].rep == Rep::I32 && (isint[x] || viaint[x]); };
    apply_replacements();
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            if (nd.dead || nd.op != K::ToIndex) continue;
            if (is_int_node(nd.a)) { nd.op = K::NonNegI32; nd.rep = Rep::I32; }
        }
    // A comparison of two integers is an integer comparison.
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            if (nd.dead) continue;
            uint32_t code;
            switch (nd.op) {
            case K::LtF: code = 0; break;
            case K::GtF: code = 1; break;
            case K::LeF: code = 2; break;
            case K::GeF: code = 3; break;
            case K::EqF: code = 4; break;
            case K::NeF: code = 5; break;
            default: continue;
            }
            if (!is_int_node(nd.a) || !is_int_node(nd.b)) continue;
            nd.op = K::CmpI;
            nd.rep = Rep::Bool;
            nd.aux = code;
        }
    // What is left that wants a double gets one.
    auto takes_i32 = [](K k) {
        switch (k) {
        case K::CmpI: case K::AddI: case K::SubI: case K::MulI: case K::NonNegI32: case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI: case K::ShrI: case K::NotI:
        case K::I32ToF64: case K::U32ToF64: case K::Phi: return true;
        default: return false;
        }
    };
    for (int32_t blk : g_.rpo) {
        std::vector<int32_t> out;
        std::map<int32_t, int32_t> conv;      // value -> its double, in this block
        const std::vector<int32_t> nodes = g_.b[blk].nodes;
        for (int32_t id : nodes) {
            if (g_.n[id].dead) { out.push_back(id); continue; }
            if (g_.n[id].op == K::Step && !g_.n[id].light) conv.clear();     // nothing may be live across a step
            if (!takes_i32(g_.n[id].op)) {
                for (int slot = 0; slot < 3; slot++) {
                    if (slot == 2 && g_.n[id].op == K::StoreTyped && g_.n[id].imm == 1) continue;     // (an integer store takes its integer)
                    const int32_t x = slot == 0 ? g_.n[id].a : slot == 1 ? g_.n[id].b : g_.n[id].c;
                    if (x < 0 || !is_int_node(x)) continue;
                    auto it = conv.find(x);
                    if (it == conv.end()) {
                        const int32_t c = add_node(blk, K::I32ToF64, Rep::F64, x);     // (the node list may have moved: indexes from here on)
                        out.push_back(c);
                        it = conv.emplace(x, c).first;
                    }
                    (slot == 0 ? g_.n[id].a : slot == 1 ? g_.n[id].b : g_.n[id].c) = it->second;
                }
            }
            out.push_back(id);
        }
        g_.b[blk].nodes = std::move(out);
    }
    // A phi that stays a double takes the double of an integer coming in on its edge.
    for (int32_t blk : g_.rpo) {
        const std::vector<int32_t> ids = g_.b[blk].nodes;     // (a copy: the block may be its own predecessor)
        for (int32_t id : ids) {
            if (g_.n[id].op != K::Phi || g_.n[id].dead || g_.n[id].rep != Rep::F64) continue;
            for (size_t i = 0; i < g_.n[id].ins.size(); i++) {
                const int32_t o = resolve(g_.n[id].ins[i]);
                if (!is_int_node(o)) continue;
                const int32_t p = g_.b[blk].preds[i];
                cb_ = p;
                const int32_t c = emit_in(p, K::I32ToF64, Rep::F64, o);
                g_.n[id].ins[i] = c;
            }
        }
    }
}

// What an int32 value can be, as far as the code says: a constant, a mask, a shift, a sum of values that are themselves bounded (a loop counter that starts at
// zero and only goes up is never negative, whatever its upper end). Interval arithmetic on the int32 operations the tier makes (each of which leaves the unit when it
// overflows, so its result is always an int32), with the loops' phis widened to the end of the range that keeps moving. The emitter asks it three things: whether an
// index can be negative (it need not test), whether a sum, a difference or a product can leave the int32 range (no overflow test), and whether a product can be a
// negative zero (both factors are non-negative: no sign test).
inline void Builder::compute_ranges() {
    const size_t nn = g_.n.size();
    struct R { int64_t lo, hi; bool def; };
    std::vector<R> r(nn, R{0, 0, false});
    auto full = [](R& x) { x = R{INT32_MIN, INT32_MAX, true}; };
    auto get = [&](int32_t id) -> R { if (id < 0) return R{INT32_MIN, INT32_MAX, true}; id = resolve(id); R x = r[id]; if (!x.def) { x = R{INT32_MIN, INT32_MAX, true}; } return x; };
    auto clampr = [](int64_t lo, int64_t hi) { return R{std::max<int64_t>(lo, INT32_MIN), std::min<int64_t>(hi, INT32_MAX), true}; };
    std::vector<int32_t> widen_count(nn, 0);
    for (int round = 0; round < 8; round++) {
        bool changed = false;
        for (int32_t blk : g_.rpo) {
            for (int32_t id : g_.b[blk].nodes) {
                Node& nd = g_.n[id];
                if (nd.dead || nd.rep != Rep::I32) continue;
                R nr;
                switch (nd.op) {
                case K::ConstI32: { const int32_t v = static_cast<int32_t>(nd.imm); nr = R{v, v, true}; break; }
                case K::AddI: case K::SubI: {
                    const R a = get(nd.a), b = get(nd.b);
                    nr = nd.op == K::AddI ? clampr(a.lo + b.lo, a.hi + b.hi) : clampr(a.lo - b.hi, a.hi - b.lo);
                    if (nd.imm == kWrapI32) {
                        // (one that wraps lies anywhere unless the exact range fits)
                        const int64_t lo = nd.op == K::AddI ? a.lo + b.lo : a.lo - b.hi, hi = nd.op == K::AddI ? a.hi + b.hi : a.hi - b.lo;
                        if (lo < INT32_MIN || hi > INT32_MAX) nr = R{INT32_MIN, INT32_MAX, true};
                    }
                    break;
                }
                case K::MulI: {
                    const R a = get(nd.a), b = get(nd.b);
                    const int64_t c[4] = {a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
                    nr = clampr(*std::min_element(c, c + 4), *std::max_element(c, c + 4));
                    break;
                }
                case K::AndI: {
                    const R a = get(nd.a), b = get(nd.b);
                    if (a.lo >= 0 && b.lo >= 0) nr = R{0, std::min(a.hi, b.hi), true};
                    else if (a.lo >= 0) nr = R{0, a.hi, true};
                    else if (b.lo >= 0) nr = R{0, b.hi, true};
                    else full(nr);
                    break;
                }
                case K::OrI: case K::XorI: {
                    const R a = get(nd.a), b = get(nd.b);
                    if (a.lo >= 0 && b.lo >= 0) {
                        int64_t m = std::max(a.hi, b.hi), p = 1;
                        while (p <= m) p <<= 1;
                        nr = R{0, p - 1, true};
                    } else full(nr);
                    break;
                }
                case K::SarI: {
                    const R a = get(nd.a), k = get(nd.b);
                    if (k.lo == k.hi && k.lo >= 0 && k.lo <= 31) nr = R{a.lo >> k.lo, a.hi >> k.lo, true};
                    else full(nr);
                    break;
                }
                case K::NonNegI32: { const R a = get(nd.a); nr = R{std::max<int64_t>(a.lo, 0), std::max<int64_t>(a.hi, 0), true}; break; }
                case K::ArrayLen: nr = R{0, INT32_MAX, true}; break;
                case K::LoadTyped: {
                    using AT = TypedArrayBase::ArrayType;
                    switch (static_cast<AT>(nd.aux)) {
                    case AT::INT8: nr = R{-128, 127, true}; break;
                    case AT::UINT8: nr = R{0, 255, true}; break;
                    case AT::INT16: nr = R{-32768, 32767, true}; break;
                    case AT::UINT16: nr = R{0, 65535, true}; break;
                    default: full(nr); break;
                    }
                    break;
                }
                case K::NotI: { const R a = get(nd.a); nr = R{~a.hi, ~a.lo, true}; break; }
                case K::Phi: {
                    R u{0, 0, false};
                    for (int32_t o : nd.ins) {
                        const int32_t oo = resolve(o);
                        if (oo < 0 || !r[oo].def) continue;
                        if (!u.def) u = r[oo]; else { u.lo = std::min(u.lo, r[oo].lo); u.hi = std::max(u.hi, r[oo].hi); }
                    }
                    if (!u.def) continue;
                    // A bound that keeps moving is let go after a few rounds.
                    if (r[id].def) {
                        if (u.lo < r[id].lo && widen_count[id] >= 2) u.lo = INT32_MIN;
                        if (u.hi > r[id].hi && widen_count[id] >= 2) u.hi = INT32_MAX;
                        if (u.lo < r[id].lo || u.hi > r[id].hi) widen_count[id]++;
                        u.lo = std::min(u.lo, r[id].lo); u.hi = std::max(u.hi, r[id].hi);
                    }
                    nr = u;
                    break;
                }
                default: full(nr); break;
                }
                if (!r[id].def || nr.lo != r[id].lo || nr.hi != r[id].hi) { r[id] = nr; changed = true; }
            }
        }
        if (!changed) break;
        if (round == 7) {
            // Not settled: everything that is still moving is the whole range.
            for (size_t i = 0; i < nn; i++) if (r[i].def) { r[i] = R{INT32_MIN, INT32_MAX, true}; }
        }
    }
    for (size_t i = 0; i < nn; i++) {
        if (!r[i].def || g_.n[i].rep != Rep::I32) continue;
        g_.n[i].rlo = static_cast<int32_t>(r[i].lo);
        g_.n[i].rhi = static_cast<int32_t>(r[i].hi);
    }
}

inline void Builder::lower() {
    // Operands first: every reference goes through the replacement map.
    auto fix = [&](int32_t& x) { if (x >= 0) x = resolve(x); };
    // 1. pseudo-ops.
    for (int32_t blk : g_.rpo) {
        std::vector<int32_t> out;
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            fix(nd.a); fix(nd.b); fix(nd.c);
            if (nd.dead) continue;
            switch (nd.op) {
            case K::ToNum: {
                const Node& x = g_.n[nd.a];
                if (x.rep == Rep::F64) { g_.repl[id] = nd.a; nd.dead = true; continue; }
                nd.op = K::CheckNum;
                break;
            }
            case K::ToTagged: {
                const Node& x = g_.n[nd.a];
                if (x.rep == Rep::Tagged) { g_.repl[id] = nd.a; nd.dead = true; continue; }
                nd.op = x.rep == Rep::F64 ? K::BoxF64 : K::BoxBool;
                break;
            }
            case K::ToBool: {
                // (The test of a box made a moment ago: the test of what was boxed. A callee's boolean answer, boxed for its return, tested by the caller.)
                if ((g_.n[nd.a].op == K::BoxBool || g_.n[nd.a].op == K::ToTagged || g_.n[nd.a].op == K::BoxF64) && g_.n[nd.a].a >= 0 && config().bool_phis) {
                    const int32_t inner = resolve(g_.n[nd.a].a);
                    if (g_.n[inner].rep == Rep::Bool) { g_.repl[id] = inner; nd.dead = true; continue; }
                    if (g_.n[inner].rep == Rep::F64) { nd.a = inner; nd.op = K::TruthyF; break; }
                }
                const Node& x = g_.n[nd.a];
                if (x.rep == Rep::Bool) { g_.repl[id] = nd.a; nd.dead = true; continue; }
                if (x.op == K::ConstF64 || x.op == K::ConstI32) {     // (`while (1)`: a branch that goes one way)
                    bool truthy;
                    if (x.op == K::ConstI32) truthy = static_cast<int32_t>(x.imm) != 0;
                    else { const double d = std::bit_cast<double>(x.imm); truthy = d == d && d != 0; }
                    nd.op = K::ConstBool; nd.rep = Rep::Bool; nd.imm = truthy ? 1 : 0; nd.a = -1; nd.state = -1;
                    break;
                }
                nd.op = x.rep == Rep::F64 ? K::TruthyF : K::Truthy;
                break;
            }
            default: break;
            }
            out.push_back(id);
        }
        g_.b[blk].nodes = std::move(out);
    }
    // 2. phi operands: convert on the incoming edge.
    for (int32_t blk : g_.rpo) {
        const std::vector<int32_t> nodes = g_.b[blk].nodes;
        for (int32_t id : nodes) {
            if (g_.n[id].op != K::Phi || g_.n[id].dead) continue;
            for (size_t i = 0; i < g_.n[id].ins.size(); i++) {
                int32_t o = resolve(g_.n[id].ins[i]);
                const Rep want = g_.n[id].rep;
                const Rep have = g_.n[o].rep;
                const int32_t p = g_.b[blk].preds[i];
                if (have != want) {
                    cb_ = p;
                    const uint32_t pc = g_.b[blk].start_pc;
                    if (want == Rep::F64 && g_.n[o].op == K::BoxF64) {
                        o = resolve(g_.n[o].a);      // (boxed a moment ago from a number: that number)
                    } else if (want == Rep::Bool) {
                        // (select_representations took only booleans for such a phi: a boxed one, or a constant)
                        if ((g_.n[o].op == K::BoxBool || g_.n[o].op == K::ToTagged) && g_.n[resolve(g_.n[o].a)].rep == Rep::Bool) o = resolve(g_.n[o].a);
                        else if (g_.n[o].op == K::ConstTagged && (g_.n[o].imm == kTrueBits || g_.n[o].imm == kFalseBits)) o = emit_in(p, K::ConstBool, Rep::Bool, -1, -1, 0, g_.n[o].imm == kTrueBits ? 1 : 0);
                        else o = emit_in(p, K::Truthy, Rep::Bool, o);
                    } else if (want == Rep::F64) {
                        // The incoming value is a Tagged one: it has to be a number.
                        const int32_t st = snapshot_at(p, g_.b[blk].func, pc, static_cast<int32_t>(g_.n[id].aux));
                        o = emit_in(p, K::CheckNum, Rep::F64, o);
                        g_.n[o].state = st;
                    } else {
                        o = emit_in(p, have == Rep::F64 ? K::BoxF64 : K::BoxBool, Rep::Tagged, o);
                    }
                }
                g_.n[id].ins[i] = o;
            }
        }
    }
    // 3. final operand resolution (terminators, states).
    for (int32_t blk : g_.rpo) {
        Block& B = g_.b[blk];
        fix(B.term.cond);
        for (int32_t id : B.nodes) { fix(g_.n[id].a); fix(g_.n[id].b); fix(g_.n[id].c); for (int32_t& o : g_.n[id].ins) fix(o); }
    }
    for (State& s : g_.states) {
        std::vector<std::pair<uint32_t, int32_t>> keep;
        for (auto& [v, d] : s.defs) {
            const int32_t r = resolve(d);
            if (r < 0) continue;
            if (is_own_load(v, r)) continue;
            keep.push_back({v, r});
        }
        s.defs = std::move(keep);
    }
}

// `if (a || b)` and its kin: a block that has nothing but a boolean phi and branches on it, where each way in already knows the phi's value (the
// branch that came here when its own condition was true or false, a constant) or has the value to branch on itself (a jump that brought it): each
// way in goes straight to the side its value picks, so the condition is never made into a boolean, and the block and its phi are gone.
// A branch on a comparison that is not the last thing its block does, or that something else uses too (two inlined predicates testing one field, a value kept
// for a later test): the comparison made again at the end of the branch's block, for the branch alone, so that the emitter makes it the branch's own compare
// and jump (compute_fusion) instead of a boolean in a register that is then tested.
inline void Builder::split_branch_conds() {
    std::vector<int32_t> uses(g_.n.size(), 0);
    auto use = [&](int32_t x) { if (x >= 0) uses[x]++; };
    for (int32_t blk : g_.rpo) {
        const Block& B = g_.b[blk];
        use(B.term.cond);
        for (int32_t id : B.nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead) continue;
            use(nd.a); use(nd.b); use(nd.c);
            for (int32_t o : nd.ins) use(o);
        }
    }
    for (const State& st : g_.states) for (auto& [v, d] : st.defs) use(d);
    for (int32_t blk : g_.rpo) {
        Block& B = g_.b[blk];
        if (B.term.kind != T::Branch || B.term.cond < 0) continue;
        const int32_t c = B.term.cond;
        const Node cn = g_.n[c];
        if (cn.dead || cn.rep != Rep::Bool) continue;
#ifdef QUANTA_JIT_ARCH_A64
        const bool fusable = cn.op == K::CmpI || cn.op == K::LtF || cn.op == K::GtF || cn.op == K::LeF || cn.op == K::GeF || cn.op == K::EqF || cn.op == K::NeF;
#else
        const bool fusable = cn.op == K::CmpI || cn.op == K::LtF || cn.op == K::GtF || cn.op == K::LeF || cn.op == K::GeF || cn.op == K::EqF || cn.op == K::NeF ||
                             cn.op == K::IsNullish || cn.op == K::IsNum || cn.op == K::TruthyF;
#endif
        if (!fusable || cn.state >= 0) continue;
        int32_t last = -1;
        for (int32_t id : B.nodes) if (!g_.n[id].dead) last = id;
        if (last == c && uses[c] == 1) continue;       // (the emitter fuses it as it is)
        const int32_t cl = emit_in(blk, cn.op, cn.rep, cn.a, cn.b, cn.aux, cn.imm, cn.c);
        g_.n[cl].imm2 = cn.imm2;
        g_.n[cl].rlo = cn.rlo;
        g_.n[cl].rhi = cn.rhi;
        B.term.cond = cl;
        if (--uses[c] == 0) g_.n[c].dead = true;
    }
}

// Two inlined accessors that test one field each (`input()` and `output()`: `this.direction == FORWARD ? this.v1 : this.v2`, then the other way round):
// the first test's two ways meet in a block that holds only their phis and tests the same condition again, which each way in has already decided. Each way
// goes straight to the side its value picks; the phis move to where the two sides meet again, and the block and its test are gone.
inline void Builder::thread_same_conds() {
    bool changed = false;
    // The value of `c` on the way from P into J, when P is one side of a test of `c` (or that test's block itself, the other side being elsewhere): -1 unknown.
    auto decided = [&](int32_t P, int32_t J, int32_t c) -> int {
        const Block& BP = g_.b[P];
        if (BP.term.kind == T::Branch && resolve(BP.term.cond) == c && BP.term.t != BP.term.f) return BP.term.t == J ? 1 : 0;
        if (BP.preds.size() != 1 || BP.term.kind != T::Jump || BP.poly_kind || BP.synthetic || BP.loop_header) return -1;
        const int32_t H = BP.preds[0];
        const Block& BH = g_.b[H];
        if (H == P || BH.term.kind != T::Branch || resolve(BH.term.cond) != c || BH.term.t == BH.term.f) return -1;
        return BH.term.t == P ? 1 : 0;
    };
    // (A test in a block of its own that only a jump reaches -- the block of the phis, then the inlined accessor's own test -- is that jump's block's.)
    for (bool again = true; again;) {
    again = false;
    for (int32_t K2 : g_.rpo) {
        Block& BK = g_.b[K2];
        if (BK.term.kind != T::Branch || BK.preds.size() != 1 || BK.loop_header || BK.poly_kind || BK.synthetic) continue;
        bool empty = true;
        for (int32_t id : BK.nodes) if (!g_.n[id].dead) { empty = false; break; }
        if (!empty) continue;
        const int32_t X = BK.preds[0];
        Block& BX = g_.b[X];
        if (X == K2 || BX.term.kind != T::Jump || BX.term.t != K2 || BX.succs.size() != 1 || BX.poly_kind || BX.synthetic) continue;
        if (BK.term.t == K2 || BK.term.f == K2) continue;
        BX.term = BK.term;
        BX.succs = BK.succs;
        for (int32_t S : BK.succs) for (int32_t& q : g_.b[S].preds) if (q == K2) q = X;
        BK.preds.clear();
        BK.succs.clear();
        BK.nodes.clear();
        BK.term.kind = T::None;
        changed = true;
        again = true;
    }
    }
    for (int32_t J : g_.rpo) {
        Block& BJ = g_.b[J];
        if (BJ.term.kind != T::Branch || BJ.loop_header || BJ.poly_kind || BJ.synthetic || BJ.preds.size() != 2 || BJ.term.cond < 0) continue;
        bool phis_only = true;
        for (int32_t id : BJ.nodes) if (!g_.n[id].dead && g_.n[id].op != K::Phi) { phis_only = false; break; }
        if (!phis_only) continue;
        const int32_t c = resolve(BJ.term.cond);
        const int32_t T2 = BJ.term.t, F2 = BJ.term.f;
        if (T2 == F2 || T2 == J || F2 == J) continue;
        const Block& BT = g_.b[T2];
        const Block& BF = g_.b[F2];
        if (BT.preds.size() != 1 || BF.preds.size() != 1 || BT.term.kind != T::Jump || BF.term.kind != T::Jump || BT.term.t != BF.term.t) continue;
        if (BT.poly_kind || BF.poly_kind || BT.synthetic || BF.synthetic || BT.loop_header || BF.loop_header) continue;
        const int32_t M2 = BT.term.t;
        Block& BM = g_.b[M2];
        if (M2 == J || M2 == T2 || M2 == F2 || BM.loop_header || BM.poly_kind || BM.synthetic || BM.preds.size() != 2) continue;
        const int32_t P0 = BJ.preds[0], P1 = BJ.preds[1];
        if (P0 == P1) continue;
        const int v0 = decided(P0, J, c), v1 = decided(P1, J, c);
        if (v0 < 0 || v1 < 0 || v0 == v1) continue;
        // (Nothing on the two sides reads the phis: what does is past where they meet again.)
        std::unordered_set<int32_t> mine;
        for (int32_t id : BJ.nodes) if (!g_.n[id].dead) mine.insert(id);
        bool reads = false;
        for (int32_t X : {T2, F2})
            for (int32_t id : g_.b[X].nodes) {
                const Node& nd = g_.n[id];
                if (nd.dead) continue;
                for (int32_t o : {nd.a, nd.b, nd.c}) if (o >= 0 && mine.count(resolve(o))) reads = true;
                for (int32_t o : nd.ins) if (o >= 0 && mine.count(resolve(o))) reads = true;
                if (nd.state >= 0) for (const auto& [v, d] : g_.states[nd.state].defs) if (mine.count(resolve(d))) reads = true;
            }
        if (reads) continue;
        const int32_t Ptrue = v0 ? P0 : P1, Pfalse = v0 ? P1 : P0;
        const size_t it = v0 ? 0 : 1, iff = v0 ? 1 : 0;
        // The phis, where the sides meet again (in the order of that block's ways in).
        std::vector<int32_t> moved;
        for (int32_t id : BJ.nodes) {
            if (g_.n[id].dead) continue;
            const Node old = g_.n[id];
            const int32_t ph = add_node(M2, K::Phi, old.rep);
            Node& pn = g_.n[ph];
            pn.aux = 0xFFFFFFFFu;
            pn.ins.assign(BM.preds.size(), -1);
            for (size_t k = 0; k < BM.preds.size(); k++) pn.ins[k] = BM.preds[k] == T2 ? old.ins[it] : old.ins[iff];
            g_.repl[id] = ph;
            g_.n[id].dead = true;
            moved.push_back(ph);
        }
        BM.nodes.insert(BM.nodes.begin(), moved.begin(), moved.end());
        auto retarget = [&](int32_t P, int32_t to) {
            Block& BP = g_.b[P];
            if (BP.term.t == J) BP.term.t = to;
            if (BP.term.kind == T::Branch && BP.term.f == J) BP.term.f = to;
            for (int32_t& sx : BP.succs) if (sx == J) sx = to;
            g_.b[to].preds.assign(1, P);
        };
        retarget(Ptrue, T2);
        retarget(Pfalse, F2);
        BJ.preds.clear();
        BJ.succs.clear();
        BJ.nodes.clear();
        BJ.term.kind = T::None;
        changed = true;
        thread_same_hits_++;
    }
    if (changed) {
        std::erase_if(g_.rpo, [&](int32_t b) { return g_.b[b].term.kind == T::None && g_.b[b].preds.empty() && g_.b[b].nodes.empty(); });
        apply_replacements();
    }
}

inline void Builder::thread_bool_phis() {
    std::vector<int32_t> uses(g_.n.size(), 0);
    auto use = [&](int32_t x) { if (x >= 0) uses[x]++; };
    for (int32_t blk : g_.rpo) {
        const Block& B = g_.b[blk];
        use(B.term.cond);
        for (int32_t id : B.nodes) {
            const Node& nd = g_.n[id];
            use(nd.a); use(nd.b); use(nd.c);
            for (int32_t o : nd.ins) use(o);
        }
    }
    for (const State& st : g_.states) for (auto& [v, d] : st.defs) use(d);
    bool changed = false;
    // A branch in a block of its own, that only the jump at the end of one block reaches (an inlined predicate's result, tested after its return): the branch is
    // that block's, so that where the boolean is made and where it is tested are one block, which the threading below wants.
    for (int32_t J : g_.rpo) {
        Block& BJ = g_.b[J];
        if (BJ.term.kind != T::Branch || !BJ.nodes.empty() || BJ.preds.size() != 1 || BJ.loop_header || BJ.poly_kind || BJ.synthetic) continue;
        const int32_t X = BJ.preds[0];
        Block& BX = g_.b[X];
        if (X == J || BX.term.kind != T::Jump || BX.term.t != J || BX.succs.size() != 1 || BX.poly_kind || BX.synthetic) continue;
        if (BJ.term.t == J || BJ.term.f == J) continue;
        BX.term = BJ.term;
        BX.succs = BJ.succs;
        for (int32_t S : BJ.succs) for (int32_t& q : g_.b[S].preds) if (q == J) q = X;
        BJ.preds.clear();
        BJ.succs.clear();
        BJ.term.kind = T::None;
        changed = true;
    }
    for (int32_t J : g_.rpo) {
        Block& BJ = g_.b[J];
        if (BJ.term.kind != T::Branch || BJ.loop_header || BJ.preds.size() < 2 || BJ.poly_kind || BJ.synthetic) continue;
        const int32_t p = BJ.term.cond;
        if (p < 0 || g_.n[p].op != K::Phi || g_.n[p].rep != Rep::Bool || uses[p] != 1) continue;
        if (BJ.nodes.size() != 1 || BJ.nodes[0] != p) continue;
        const int32_t Tb = BJ.term.t, Fb = BJ.term.f;
        if (Tb == Fb || Tb == J || Fb == J) continue;
        auto plain_target = [&](int32_t x) {
            const Block& X = g_.b[x];
            if (X.loop_header || X.poly_kind) return false;
            for (int32_t id : X.nodes) if (g_.n[id].op == K::Phi) return false;
            return true;
        };
        if (!plain_target(Tb) || !plain_target(Fb)) continue;
        const Node& pn = g_.n[p];
        if (pn.ins.size() != BJ.preds.size()) continue;
        // What each way in becomes: 0 the side picked (to `to`), 1 a branch of its own on the value.
        struct Way { int32_t pred; int kind; int32_t to; int32_t cond; };
        std::vector<Way> ways;
        bool ok = true;
        for (size_t i = 0; i < BJ.preds.size() && ok; i++) {
            const int32_t P = BJ.preds[i];
            const int32_t x = pn.ins[i];
            const Block& BP = g_.b[P];
            if (P == J || x < 0 || g_.n[x].rep != Rep::Bool) { ok = false; break; }
            const bool to_t_already = std::find(BP.succs.begin(), BP.succs.end(), Tb) != BP.succs.end();
            const bool to_f_already = std::find(BP.succs.begin(), BP.succs.end(), Fb) != BP.succs.end();
            if (g_.n[x].op == K::ConstBool) {
                const int32_t to = g_.n[x].imm ? Tb : Fb;
                if ((to == Tb ? to_t_already : to_f_already) || (BP.term.kind != T::Jump && BP.term.kind != T::Branch)) { ok = false; break; }
                if (BP.term.kind == T::Branch && BP.term.t == BP.term.f) { ok = false; break; }
                ways.push_back({P, 0, to, -1});
            } else if (BP.term.kind == T::Branch && BP.term.cond == x && BP.term.t != BP.term.f) {
                const int32_t to = BP.term.t == J ? Tb : Fb;
                if (to == Tb ? to_t_already : to_f_already) { ok = false; break; }
                ways.push_back({P, 0, to, -1});
            } else if (BP.term.kind == T::Jump && BP.term.t == J) {
                if (to_t_already || to_f_already) { ok = false; break; }
                ways.push_back({P, 1, -1, x});
            } else ok = false;
        }
        if (!ok) continue;
        for (const Way& w : ways) {
            Block& BP = g_.b[w.pred];
            if (w.kind == 0) {
                if (BP.term.kind == T::Jump) BP.term.t = w.to;
                else if (BP.term.t == J) BP.term.t = w.to;
                else BP.term.f = w.to;
                for (int32_t& sx : BP.succs) if (sx == J) sx = w.to;
                g_.b[w.to].preds.push_back(w.pred);
            } else {
                BP.term.kind = T::Branch;
                BP.term.cond = w.cond;
                BP.term.t = Tb;
                BP.term.f = Fb;
                BP.succs.clear();
                BP.succs.push_back(Tb);
                BP.succs.push_back(Fb);
                g_.b[Tb].preds.push_back(w.pred);
                g_.b[Fb].preds.push_back(w.pred);
            }
        }
        for (int32_t X : {Tb, Fb}) std::erase(g_.b[X].preds, J);
        BJ.preds.clear();
        BJ.succs.clear();
        BJ.nodes.clear();
        BJ.term.kind = T::None;
        g_.n[p].dead = true;
        changed = true;
    }
    if (changed) std::erase_if(g_.rpo, [&](int32_t b) { return g_.b[b].term.kind == T::None && g_.b[b].preds.empty() && g_.b[b].nodes.empty(); });
}

// An inlined callee's variable of an enclosing scope, where that scope is one this unit made: the callee is a closure the unit made (K::NewClosure) in an
// environment the unit holds, so the scope its own environment hangs from is that node, and so on outward. The read or the write then names that environment
// directly with no hops, which the emitter makes without walking the chain (and, for a scope K::NewEnv laid out from a plan, without testing the entry).
inline void Builder::resolve_env_chains() {
    auto strip = [&](int32_t x) {      // (before lowering, a value is reached through its ToTagged)
        for (int k = 0; k < 4 && x >= 0 && g_.n[x].op == K::ToTagged; k++) x = g_.n[x].a;
        return x;
    };
    // The environment node a value is, seen through what changes nothing: a ToTagged, an EnvOuter of a scope whose outer is known, and a phi whose every way
    // in is that same environment (the scope variable of a loop that enters and leaves a block scope each time round). -1 when it is not known here.
    std::function<int32_t(int32_t, int)> canon;
    std::function<int32_t(int32_t, int)> outer_of;
    outer_of = [&](int32_t e, int depth) -> int32_t {
        e = canon(e, depth);
        if (e < 0 || depth > 24) return -1;
        const Node& E = g_.n[e];
        if (E.op == K::NewBlockEnv) return canon(E.a, depth + 1);
        if (E.op == K::AdvanceEnv) return outer_of(E.a, depth + 1);      // (the next iteration's copy of a loop's scope: the same outer one)
        if (E.op == K::NewEnv) {
            const int32_t fv = strip(E.a);
            if (fv < 0) return -1;
            const Node& C = g_.n[fv];
            if (C.dead || C.op != K::NewClosure || !C.imm) return -1;
            const auto* tpl = reinterpret_cast<const ClosureTemplate*>(C.imm);
            // (a closure that keeps only the outermost scope, or that puts its own name in a scope of its own, hangs from something else)
            if (tpl->capture_free || tpl->needs_self_binding) return -1;
            return canon(C.a, depth + 1);
        }
        return -1;
    };
    canon = [&](int32_t e, int depth) -> int32_t {
        e = strip(e);
        if (e < 0 || depth > 24 || g_.n[e].dead) return -1;
        const Node& E = g_.n[e];
        if (E.op == K::EnvOuter || E.op == K::EnvHop) return outer_of(E.a, depth + 1);
        if (E.op == K::CheckEnvLayout) {
            const int32_t c = canon(E.a, depth + 1);
            return c >= 0 && c != strip(E.a) ? c : e;      // (the test stays where nothing better is known)
        }
        if (E.op == K::FnEnv) {
            // The scope a closure this unit made closed over: the environment it was made in (make_plain_closure and instantiate_closure keep it as given, but for
            // a closure that keeps only the outermost scope, or puts its own name in a scope of its own).
            const int32_t fv = strip(E.a);
            if (fv >= 0 && !g_.n[fv].dead && g_.n[fv].op == K::NewClosure && g_.n[fv].imm) {
                const auto* tpl = reinterpret_cast<const ClosureTemplate*>(g_.n[fv].imm);
                if (!tpl->capture_free && !tpl->needs_self_binding) {
                    const int32_t c = canon(g_.n[fv].a, depth + 1);
                    if (c >= 0) return c;
                }
            }
            return e;
        }
        if (E.op == K::Phi) {
            // Every value the phi stands for, through the phis it takes (a cycle of them is one variable round a loop): one leaf, and the phi is it.
            std::vector<int32_t> work{e}, seen;
            int32_t same = -1;
            while (!work.empty()) {
                const int32_t p = work.back();
                work.pop_back();
                if (std::find(seen.begin(), seen.end(), p) != seen.end()) continue;
                seen.push_back(p);
                if (seen.size() > 32) return -1;
                for (int32_t in : g_.n[p].ins) {
                    const int32_t si = strip(in);
                    if (si < 0) return -1;
                    if (g_.n[si].op == K::Phi && !g_.n[si].dead) { work.push_back(si); continue; }
                    // (a way in that leaves a block scope of the loop: EnvOuter of a block scope made from one of these phis)
                    if (g_.n[si].op == K::EnvOuter) {
                        int32_t inner = strip(g_.n[si].a);
                        while (inner >= 0 && g_.n[inner].op == K::AdvanceEnv) inner = strip(g_.n[inner].a);
                        if (inner >= 0 && g_.n[inner].op == K::NewBlockEnv) {
                            const int32_t base = strip(g_.n[inner].a);
                            if (base >= 0 && g_.n[base].op == K::Phi) { work.push_back(base); continue; }
                        }
                    }
                    const int32_t c = canon(si, depth + 1);
                    if (c < 0 || (same >= 0 && c != same)) return -1;
                    same = c;
                }
            }
            return same;
        }
        return e;
    };
    for (int32_t blk : g_.rpo) {
        for (int32_t id : g_.b[blk].nodes) {
            Node& n = g_.n[id];
            if (n.dead || (n.op != K::LoadEnv && n.op != K::StoreEnv)) continue;
            if (!(n.aux & 0x10000)) continue;
            uint32_t hops = (n.aux >> 8) & 0xFF;
            const int32_t start = n.op == K::StoreEnv ? n.b : n.a;
            int32_t e = canon(start, 0);
            while (hops > 0 && e >= 0) {
                e = outer_of(e, 0);
                hops--;
            }
            if (hops != 0 || e < 0 || e == strip(start)) continue;
            if (n.op == K::StoreEnv) n.b = e;
            else n.a = e;
            n.aux &= ~0xFF00u;
            n.aux &= ~0x1C0000u;       // (the layout the test vouched for is not this environment's: the emitter goes by what it knows of the new one)
        }
    }
}

inline void Builder::eliminate_dead() {
    std::vector<uint8_t> live(g_.n.size(), 0);
    std::vector<int32_t> work;
    auto use = [&](int32_t x) {
        if (x >= 0 && !live[x]) { live[x] = 1; work.push_back(x); }
    };
    std::vector<uint8_t> state_used(g_.states.size(), 0);
    for (int32_t blk : g_.rpo) {
        Block& B = g_.b[blk];
        use(B.term.cond);
        for (int32_t id : B.nodes)
            if (!is_pure_removable(g_.n[id].op)) use(id);
    }
    while (!work.empty()) {
        const int32_t x = work.back();
        work.pop_back();
        const Node& nd = g_.n[x];
        use(nd.a);
        use(nd.b);
        use(nd.c);
        for (int32_t o : nd.ins) use(o);
        if (nd.state >= 0 && !state_used[nd.state]) {
            state_used[nd.state] = 1;
            for (auto& [v, d] : g_.states[nd.state].defs) use(d);
        }
    }
    for (int32_t blk : g_.rpo) {
        std::vector<int32_t> out;
        for (int32_t id : g_.b[blk].nodes)
            if (live[id]) out.push_back(id);
        g_.b[blk].nodes = std::move(out);
    }
}


// ===========================================================================
// Optimization passes
// ===========================================================================

inline uint32_t js_to_int32(double d) {
    if (!std::isfinite(d)) return 0;
    d = std::trunc(d);
    d = std::fmod(d, 4294967296.0);
    if (d < 0) d += 4294967296.0;
    return static_cast<uint32_t>(d);
}
inline uint64_t bits_of_double(double d) { uint64_t b; std::memcpy(&b, &d, 8); return b; }
inline double double_of_bits(uint64_t b) { double d; std::memcpy(&d, &b, 8); return d; }
// The boxed form of a double, as Value stores it.
inline uint64_t boxed_bits(double d) {
    const uint64_t b = bits_of_double(d);
    if (((b << 1) >> 53) != 0x7FF) return b;
    if (b == 0x7FF0000000000000ull) return 0x7FFB000000000000ull;
    if (b == 0xFFF0000000000000ull) return 0x7FFA000000000000ull;
    return 0x7FF8000000000000ull;
}

inline void Builder::fold() {
    auto cf = [&](int32_t id, double& out) {
        const Node& nd = g_.n[id];
        if (nd.op != K::ConstF64) return false;
        out = double_of_bits(nd.imm);
        return true;
    };
    auto ci = [&](int32_t id, uint32_t& out) {
        const Node& nd = g_.n[id];
        if (nd.op != K::ConstI32) return false;
        out = static_cast<uint32_t>(nd.imm);
        return true;
    };
    auto make_f = [&](Node& nd, double d) { nd.op = K::ConstF64; nd.rep = Rep::F64; nd.a = nd.b = nd.c = -1; nd.imm = bits_of_double(d); nd.state = -1; };
    auto make_i = [&](Node& nd, uint32_t v) { nd.op = K::ConstI32; nd.rep = Rep::I32; nd.a = nd.b = nd.c = -1; nd.imm = v; nd.state = -1; };
    for (int32_t blk : g_.rpo) {
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            if (nd.dead) continue;
            nd.a = resolve(nd.a); nd.b = resolve(nd.b); nd.c = resolve(nd.c);
            double x, y;
            uint32_t u, v;
            switch (nd.op) {
            case K::ToI32:
                if (cf(nd.a, x)) { make_i(nd, js_to_int32(x)); break; }
                if (g_.n[nd.a].op == K::I32ToF64 || g_.n[nd.a].op == K::U32ToF64) { g_.repl[id] = g_.n[nd.a].a; nd.dead = true; break; }
                // ToInt32 of the sum or difference of two int32 values: the double is exact (well inside 2^53), and its ToInt32 is the 32-bit sum that wraps, so it
                // is an int32 addition with no overflow check (kWrapI32) -- what a cautious unit, which makes no int32 speculation, computes `(a + b) | 0` with.
                if (config().wrap_add && (g_.n[nd.a].op == K::AddF || g_.n[nd.a].op == K::SubF) && !g_.n[nd.a].dead) {
                    const Node& sum = g_.n[nd.a];
                    const int32_t l = resolve(sum.a), r = resolve(sum.b);
                    if (l >= 0 && r >= 0 && g_.n[l].op == K::I32ToF64 && g_.n[r].op == K::I32ToF64) {
                        nd.op = sum.op == K::AddF ? K::AddI : K::SubI;
                        nd.a = resolve(g_.n[l].a);
                        nd.b = resolve(g_.n[r].a);
                        nd.c = -1;
                        nd.aux = 0;
                        nd.imm = kWrapI32;
                        nd.rep = Rep::I32;
                        nd.state = -1;
                    }
                }
                break;
            case K::I32ToF64: if (ci(nd.a, u)) make_f(nd, static_cast<double>(static_cast<int32_t>(u))); break;
            case K::U32ToF64: if (ci(nd.a, u)) make_f(nd, static_cast<double>(u)); break;
            case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI: case K::ShrI:
                if (ci(nd.a, u) && ci(nd.b, v)) {
                    uint32_t r = 0;
                    switch (nd.op) {
                    case K::AndI: r = u & v; break;
                    case K::OrI: r = u | v; break;
                    case K::XorI: r = u ^ v; break;
                    case K::ShlI: r = u << (v & 31); break;
                    case K::SarI: r = static_cast<uint32_t>(static_cast<int32_t>(u) >> (v & 31)); break;
                    default: r = u >> (v & 31); break;
                    }
                    make_i(nd, r);
                }
                break;
            case K::NotI: if (ci(nd.a, u)) make_i(nd, ~u); break;
            case K::AddF: case K::SubF: case K::MulF: case K::DivF:
                if (cf(nd.a, x) && cf(nd.b, y)) {
                    make_f(nd, nd.op == K::AddF ? x + y : nd.op == K::SubF ? x - y : nd.op == K::MulF ? x * y : x / y);
                }
                break;
            case K::NegF: if (cf(nd.a, x)) make_f(nd, -x); break;
            case K::CheckNum:
                if (g_.n[nd.a].op == K::ConstF64) { g_.repl[id] = nd.a; nd.dead = true; }
                // The number that was just boxed (a callee's return value read by its caller): the double itself.
                else if (g_.n[nd.a].op == K::BoxF64) { g_.repl[id] = g_.n[nd.a].a; nd.dead = true; }
                break;
            case K::ToIndex:
                if (cf(nd.a, x)) {
                    if (x >= 0 && x <= 2147483647.0 && x == std::floor(x)) make_i(nd, static_cast<uint32_t>(x));
                } else if (g_.n[nd.a].op == K::I32ToF64) {
                    nd.op = K::NonNegI32;
                    nd.a = g_.n[nd.a].a;
                }
                break;
            case K::BoxF64:
                if (cf(nd.a, x)) { nd.op = K::ConstTagged; nd.rep = Rep::Tagged; nd.imm = boxed_bits(x); nd.a = -1; }
                break;
            case K::EqTag: case K::NeTag:
                // Two values that turned out to be doubles (loop variables the translation met as tagged, made numbers later): `===` (and `==`) of two
                // numbers is the double comparison, which needs neither the boxes nor the tagged comparison's checks.
                if (config().eq_boxed && nd.a >= 0 && nd.b >= 0 && g_.n[nd.a].op == K::BoxF64 && g_.n[nd.b].op == K::BoxF64 && g_.n[nd.a].a >= 0 && g_.n[nd.b].a >= 0 &&
                    (nd.aux == 0 || nd.aux == 1 || nd.aux == 2)) {
                    nd.op = nd.op == K::EqTag ? K::EqF : K::NeF;
                    nd.a = resolve(g_.n[nd.a].a);
                    nd.b = resolve(g_.n[nd.b].a);
                    nd.aux = 0;
                    nd.state = -1;
                }
                break;
            case K::BoxBool:
                if (g_.n[nd.a].op == K::ConstBool) {
                    nd.op = K::ConstTagged; nd.rep = Rep::Tagged;
                    nd.imm = 0x7FF2000000000000ull + (g_.n[nd.a].imm << 48);
                    nd.a = -1;
                }
                break;
            case K::NotBool:
                if (g_.n[nd.a].op == K::ConstBool) { nd.op = K::ConstBool; nd.rep = Rep::Bool; nd.imm = g_.n[nd.a].imm ^ 1; nd.a = -1; }
                break;
            default: break;
            }
        }
        g_.b[blk].term.cond = resolve(g_.b[blk].term.cond);
    }
    // A deoptimization writes a double to the interpreter's register boxed (emit_deopt_stub does it, on the cold side): a state that names the box instead keeps the boxing in the
    // hot code for nothing.
    for (State& st : g_.states)
        for (auto& [var, d] : st.defs) {
            const int32_t r = resolve(d);
            if (r >= 0 && g_.n[r].op == K::BoxF64 && g_.n[r].a >= 0) d = g_.n[r].a;
        }
}

// Common subexpressions, over the dominator tree. Pure values are shared wherever one dominates the
// other. Guards and loads depend on memory, so they are shared only inside one "epoch": a run of
// code with no step and no store between the two (a step can change anything; a store can change
// what a load would read). A block with several predecessors starts a new epoch.
inline void Builder::cse() {
    const size_t nb = g_.b.size();
    std::vector<int32_t> rpo_num(nb, -1);
    for (size_t i = 0; i < g_.rpo.size(); i++) rpo_num[g_.rpo[i]] = static_cast<int32_t>(i);
    const int32_t kRoot = static_cast<int32_t>(nb);
    std::vector<int32_t> idom(nb + 1, -1);
    // Entries hang off a virtual root.
    for (int32_t e : g_.entries) idom[e] = kRoot;
    auto num = [&](int32_t b) { return b == kRoot ? -1 : rpo_num[b]; };
    auto intersect = [&](int32_t a, int32_t b) {
        while (a != b) {
            while (num(a) > num(b)) a = idom[a];
            while (num(b) > num(a)) b = idom[b];
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (int32_t blk : g_.rpo) {
            if (g_.b[blk].preds.empty()) continue;
            int32_t nd = -1;
            for (int32_t p : g_.b[blk].preds) {
                if (idom[p] == -1 && p != kRoot) continue;      // not processed yet
                nd = nd == -1 ? p : intersect(p, nd);
            }
            if (nd != -1 && idom[blk] != nd) { idom[blk] = nd; changed = true; }
        }
    }
    std::vector<std::vector<int32_t>> kids(nb + 1);
    for (int32_t blk : g_.rpo) if (idom[blk] >= 0) kids[idom[blk]].push_back(blk);

    struct Key {
        K op; int32_t a, b, c; uint32_t aux; uint64_t imm; uint64_t epoch;
        bool operator==(const Key& o) const { return op == o.op && a == o.a && b == o.b && c == o.c && aux == o.aux && imm == o.imm && epoch == o.epoch; }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = static_cast<uint64_t>(k.op) * 0x9E3779B97F4A7C15ull;
            h ^= (static_cast<uint64_t>(static_cast<uint32_t>(k.a)) << 32 | static_cast<uint32_t>(k.b)) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            h ^= (static_cast<uint64_t>(static_cast<uint32_t>(k.c)) << 32 | k.aux) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            h ^= (k.imm ^ (k.epoch * 0xC2B2AE3D27D4EB4Full)) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            return static_cast<size_t>(h);
        }
    };
    std::unordered_map<Key, int32_t, KeyHash> table;
    // The slot reads in the table, by field epoch and index: what a store to that index forgets.
    std::map<std::pair<uint64_t, uint32_t>, std::vector<Key>> slot_reads;
    // The reads of environment slots by the binding's name (the key a LoadEnv is checked against, imm): a store to an environment changes the bindings of its
    // name only, whichever slot it finds them in (a store that misses its slot stores by that name), so it forgets those reads and no others.
    const bool env_alias = config().env_alias;
    std::map<std::pair<uint64_t, uint64_t>, std::vector<Key>> env_reads;
    uint64_t next_epoch = 1;
    std::vector<uint64_t> end_epoch(nb, 0), end_bepoch(nb, 0), end_gepoch(nb, 0), end_oepoch(nb, 0), end_pepoch(nb, 0), end_fepoch(nb, 0), end_yepoch(nb, 0);
    const bool slot_alias = config().slot_alias;
    auto kind_of = [slot_alias](const Node& nd) {   // 0 not shared, 1 pure, 2 memory-dependent, 3 binding-dependent, 4 guard (shape, density, prototype), 5 global on an object
        const K op = nd.op;
        // A variable held in an environment slot (form 0) changes only by an assignment to it, which is a store to the
        // environment or something that runs script; a global that lives on an object (forms 1 and 2) can be written like any
        // property -- by a store to a named slot, by an assignment to a name, by what runs script -- so it has an epoch of its own (5) that those move, and not the
        // stores to elements (of an array or a typed array) a loop over globals is full of, which never reach a named property.
        if (op == K::LoadLookup) return (nd.aux & 3) == 0 ? 3 : 5;
        if (op == K::RootEnv && (nd.aux & 1)) return 0;      // (read where it stands: the chunk changes the frame's scope)
        // The prototype and descriptor epochs move only when a property is added to, removed from or redefined on an object used as a prototype, when a
        // prototype is set, or when a descriptor appears anywhere: what runs script, or a store of this tier that adds -- not one that writes a slot or an
        // element that is there.
        // (The constant epoch moves with a store into a slot of the global object: what can write a global.)
        if (op == K::CheckEpoch && (nd.aux & 0xF) == 4) return 5;
        if (op == K::CheckEpoch && config().epoch_gvn) return 6;
        // The guard on the global object's shape and the read of its slot a global was split into go with what can write a global, not only with memory.
        if ((op == K::LoadSlot || op == K::CheckShape) && nd.imm2 == 1) return 5;
        // A named slot is written only by a store to a slot of the same index (or by what can write any property: a polymorphic or keyed store, what runs
        // script), and a butterfly moves only when an object grows (a transition, an element store): see the field and butterfly epochs below.
        if (slot_alias && op == K::LoadSlot) return 7;
        if (slot_alias && op == K::LoadBfly) return 8;
        switch (op) {
        case K::ConstTagged: case K::ConstF64: case K::ConstBool: case K::ConstI32:
        case K::CheckNum: case K::BoxF64: case K::BoxBool: case K::ToI32: case K::I32ToF64: case K::U32ToF64:
        case K::AddF: case K::SubF: case K::MulF: case K::DivF: case K::NegF: case K::ModF:
        case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI: case K::ShrI: case K::NotI:
        case K::LtF: case K::GtF: case K::LeF: case K::GeF: case K::EqF: case K::NeF: case K::EqTag: case K::NeTag:
        case K::NotBool: case K::TruthyF: case K::Truthy: case K::NotTdz: case K::CheckObj: case K::ToIndex: case K::NonNegI32: case K::CheckFn: case K::IsNullish: case K::CheckNotNullish: case K::CheckBits: case K::CheckKey: case K::IsFn: case K::IsNum:
        case K::RawF64: case K::TruncKey: case K::EnvHop: case K::FnEnv: case K::CheckEnvLayout: case K::RootEnv:
            return 1;
        // A variable of an environment is changed only by a store to the environment or by something that runs script, which is what the binding epoch counts: a
        // store to an array's element or an object's slot cannot touch it.
        case K::LoadEnv:
            return 3;
        // What a guard says about an object -- its shape, that it is a dense array, its prototype -- stays true across the stores of this tier (an element or a slot
        // that exists is written, an append keeps the array dense) and goes only with what runs script or builds an object another way.
        case K::CheckShape: case K::CheckDense: case K::CheckDenseSt: case K::CheckProto:
        // (A view's type, its buffer and that buffer's storage change only by what detaches or resizes a buffer, and that runs script.)
        case K::CheckTyped: case K::TypedData:
            return 4;
        case K::LoadReg: case K::LoadAcc: case K::LoadSlot: case K::LoadElem: case K::ArrayLen:
        case K::LoadThis: case K::CheckEpoch: case K::LoadHolder: case K::LoadPoly: case K::LoadTyped: case K::LoadProtoPoly: case K::LoadBfly:
            return 2;
        default: return 0;
        }
    };
    auto breaks_bindings = [](K op) {   // what can assign to an environment slot, change which environment a slot is read from, or run script that can
        return op == K::Step || op == K::StoreEnv || op == K::StoreEnvName || op == K::InitEnvName || op == K::NewBlockEnv || op == K::AdvanceEnv || op == K::StoreLookup || op == K::CallNative || op == K::CallFn || op == K::Rt || op == K::FrameOp || op == K::LoadElemPlain || op == K::StoreElemPlain;
    };
    auto breaks_guards = [](K op) {   // what can change an object's shape, density or prototype
        return op == K::Step || op == K::StorePoly || op == K::CallNative || op == K::CallFn || op == K::Rt || op == K::FrameOp || op == K::LoadElemPlain || op == K::StoreElemPlain;
    };
    auto breaks_globals = [](K op) {   // what can write a named property of the global object or its descriptor
        return op == K::Step || op == K::StoreSlot || op == K::StoreTrans || op == K::StorePoly || op == K::StoreElemPlain || op == K::StoreEnv || op == K::StoreLookup ||
               op == K::CallNative || op == K::CallFn || op == K::Rt || op == K::FrameOp || op == K::LoadElemPlain ||
               op == K::StoreEnvName || op == K::InitEnvName || op == K::LoadEnvName || op == K::IterElem || op == K::Trap;
    };
    auto breaks_epochs = [&](K op) {   // what can move the prototype or descriptor epoch
        return breaks_guards(op) || op == K::StoreElem || op == K::StoreTrans || op == K::StorePoly || op == K::DefineElem || op == K::StoreLookup || op == K::StoreEnvName || op == K::InitEnvName ||
               op == K::NewObject || op == K::NewLiteral || op == K::NewArray || op == K::NewArrayConst || op == K::Trap || op == K::IterElem || op == K::LoadEnvName;
    };
    auto breaks_memory = [](K op) {
        return op == K::Step || op == K::StoreSlot || op == K::StoreTrans || op == K::StorePoly || op == K::StoreElem || op == K::StoreElemPlain || op == K::StoreEnv || op == K::StoreLookup || op == K::StoreReg || op == K::StoreAcc ||
               op == K::CallNative || op == K::CallFn || op == K::Rt || op == K::FrameOp || op == K::LoadElemPlain || op == K::StoreTyped || op == K::DefineElem;
    };
    // What can write a named slot of any index (the field epoch: a store to one slot only forgets the reads of that index), and what can move a butterfly.
    auto breaks_fields = [](K op) {
        return op == K::Step || op == K::StorePoly || op == K::StoreElemPlain || op == K::StoreLookup || op == K::CallNative || op == K::CallFn || op == K::Rt || op == K::FrameOp ||
               op == K::LoadElemPlain;
    };
    auto breaks_bfly = [&](K op) { return breaks_fields(op) || op == K::StoreTrans || op == K::StoreElem || op == K::DefineElem; };
    // What each block can break (bit 0 memory, 1 bindings, 2 guards, 3 globals, 4 epochs, 5 fields (a slot store included), 6 butterflies): a block where paths meet
    // again keeps what its dominator knew of every kind that nothing on the way from the dominator breaks.
    std::vector<uint8_t> breaks(nb, 0);
    for (int32_t blk : g_.rpo)
        for (int32_t id : g_.b[blk].nodes) {
            const K op = effect_op(g_.n[id]);
            breaks[blk] |= (breaks_memory(op) ? 1 : 0) | (breaks_bindings(op) ? 2 : 0) | (breaks_guards(op) ? 4 : 0) | (breaks_globals(op) ? 8 : 0) | (breaks_epochs(op) ? 16 : 0) |
                           (breaks_fields(op) || op == K::StoreSlot || op == K::StoreTrans ? 32 : 0) | (breaks_bfly(op) ? 64 : 0);
        }
    std::vector<int32_t> seen_mark(nb, -1);
    auto merged_breaks = [&](int32_t blk, int32_t d) -> uint8_t {
        // The blocks on the paths from d to blk (d and blk excluded): those that reach blk going backwards without passing d. A path that does not go
        // through d at all, or a loop on the way, breaks everything.
        uint8_t acc = 0;
        std::vector<int32_t> work(g_.b[blk].preds.begin(), g_.b[blk].preds.end());
        while (!work.empty()) {
            const int32_t x = work.back();
            work.pop_back();
            if (x == d || seen_mark[x] == blk) continue;
            if (x == blk || g_.b[x].loop_header || g_.b[x].preds.empty() || rpo_num[x] < 0 || rpo_num[x] <= rpo_num[d]) return 0x7F;
            seen_mark[x] = blk;
            acc |= breaks[x];
            if (acc == 0x7F) return acc;
            for (int32_t p : g_.b[x].preds) work.push_back(p);
        }
        return acc;
    };
    // The shape a CheckShape has established for an object, and under which guard epoch: a polymorphic read of that object is then a plain slot read.
    std::unordered_map<int32_t, std::pair<uint64_t, uint64_t>> known_shape;
    // The guard epoch each prototype-polymorphic read was made under (what its shape test still says, while that epoch holds).
    std::unordered_map<int32_t, uint64_t> proto_poly_epoch;
    struct Frame2 { int32_t blk; size_t kid; std::vector<Key> added; std::vector<std::pair<int32_t, std::pair<uint64_t, uint64_t>>> shapes; };
    std::vector<Frame2> stack;
    auto enter = [&](int32_t blk) {
        // Epochs at the start of the block.
        uint64_t epoch = next_epoch++;
        uint64_t bepoch = next_epoch++;
        uint64_t gepoch = next_epoch++;
        uint64_t oepoch = next_epoch++;
        uint64_t pepoch = next_epoch++;
        uint64_t fepoch = next_epoch++;
        uint64_t yepoch = next_epoch++;
        const Block& B = g_.b[blk];
        if (B.preds.size() == 1 && idom[blk] == B.preds[0]) {
            epoch = end_epoch[B.preds[0]]; bepoch = end_bepoch[B.preds[0]]; gepoch = end_gepoch[B.preds[0]]; oepoch = end_oepoch[B.preds[0]]; pepoch = end_pepoch[B.preds[0]];
            fepoch = end_fepoch[B.preds[0]]; yepoch = end_yepoch[B.preds[0]];
        }
        else if (B.preds.size() > 1 && !B.loop_header && idom[blk] >= 0 && idom[blk] < kRoot && config().cse_merge) {
            const int32_t d = idom[blk];
            const uint8_t br = merged_breaks(blk, d);
            if (!(br & 1)) epoch = end_epoch[d];
            if (!(br & 2)) bepoch = end_bepoch[d];
            if (!(br & 4)) gepoch = end_gepoch[d];
            if (!(br & 8)) oepoch = end_oepoch[d];
            if (!(br & 16)) pepoch = end_pepoch[d];
            if (!(br & 32)) fepoch = end_fepoch[d];
            if (!(br & 64)) yepoch = end_yepoch[d];
        }
        stack.push_back({blk, 0, {}, {}});
        Frame2& fr = stack.back();
        auto note_shape = [&](int32_t obj, uint64_t word, uint64_t ep) {
            auto it = known_shape.find(obj);
            fr.shapes.push_back({obj, it == known_shape.end() ? std::pair<uint64_t, uint64_t>{0, 0} : it->second});
            known_shape[obj] = {word, ep};
        };
        // The callee a polymorphic call was told to be, when the function came from a prototype-polymorphic read and only one receiver shape gives it: on that
        // side of the test the receiver has that shape and that prototype (what LoadProtoPoly matched), so the inlined body's own guards on it are known to pass.
        if (config().poly_facts && B.preds.size() == 1 && idom[blk] == B.preds[0]) {
            const Block& P = g_.b[B.preds[0]];
            const int32_t c = P.term.kind == T::Branch && P.term.t == blk && P.term.f != blk ? resolve(P.term.cond) : -1;
            const int32_t fv = c >= 0 && g_.n[c].op == K::IsFn && !g_.n[c].dead ? resolve(g_.n[c].a) : -1;
            auto le = fv >= 0 ? proto_poly_epoch.find(fv) : proto_poly_epoch.end();
            if (le != proto_poly_epoch.end() && le->second == gepoch && g_.n[fv].op == K::LoadProtoPoly && !g_.n[fv].dead) {
                const Graph::ProtoPoly& pp = g_.proto_polys[g_.n[fv].aux];
                // (The test is of the function itself, or of its executable: every closure of one literal.)
                const bool by_identity = g_.n[c].aux == 1;
                const uint64_t want = g_.n[c].imm;
                // (Nothing here reads the functions themselves: this can run on the compile thread, beside a program that is ending.)
                auto gives = [&](uint8_t k) {
                    if ((pp.value[k] >> 48) != kTopFunction) return false;
                    return by_identity ? (pp.value[k] & 0x0000FFFFFFFFFFFFull) == want : pp.exe[k] != 0 && pp.exe[k] == want;
                };
                int hit = -1, hits = 0;
                for (uint8_t k = 0; k < pp.n; k++) {
                    if ((pp.kind[k] == 1 || pp.kind[k] == 3) && !gives(k)) continue;
                    if (pp.kind[k] == 2) continue;
                    hit = k;
                    hits++;      // (a slot read at run time may hold the function too: then the case is not alone)
                }
                if (hits == 1 && (pp.kind[hit] == 1 || pp.kind[hit] == 3)) {
                    const int32_t obj = g_.n[fv].a;
                    auto know = [&](const Key& k) { if (!table.count(k)) { table.emplace(k, fv); fr.added.push_back(k); } };
                    if (!pp.same_shape) {
                        know(Key{K::CheckShape, obj, -1, -1, 0, pp.word[hit], gepoch});
                        note_shape(obj, pp.word[hit], gepoch);
                    }
                    know(Key{K::CheckProto, obj, -1, -1, 0, pp.proto[hit], gepoch});
                }
            }
        }
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            if (nd.dead) continue;
            nd.a = resolve(nd.a); nd.b = resolve(nd.b); nd.c = resolve(nd.c);
            // A polymorphic read of an object whose shape a guard has already settled: the slot of that shape, with nothing to check.
            if (nd.op == K::LoadPoly && config().cse_merge) {
                auto it = known_shape.find(nd.a);
                if (it != known_shape.end() && it->second.second == gepoch && it->second.first) {
                    const Graph::Poly& p = g_.polys[nd.aux];
                    for (uint8_t k = 0; k < p.n; k++)
                        if (p.word[k] == it->second.first) { nd.op = K::LoadSlot; nd.aux = p.slot[k]; nd.state = -1; nd.imm = 0; late_slots_ = true; break; }
                }
            }
            // A function check of a constant the check passes for: nothing to check.
            if (nd.op == K::CheckFn && nd.a >= 0 && g_.n[nd.a].op == K::ConstTagged) {
                const Value cv = std::bit_cast<Value>(g_.n[nd.a].imm);
                if (cv.is_function()) {
                    const Function* cf = cv.as_function();
                    const bool pass = nd.aux == 1 ? reinterpret_cast<uint64_t>(cf) == nd.imm
                                                  : reinterpret_cast<uint64_t>(cf->get_executable().get()) == nd.imm;
                    if (pass) { nd.dead = true; continue; }
                }
            }
            // What the facts of a guarded shape say (Shape::facts, under its CheckEpoch kind 5 that nothing has broken since): its objects' prototype, so
            // that a prototype guard of one is settled; that none of them is somebody's prototype, so that a store into one needs no test for that.
            if ((nd.op == K::CheckProto || nd.op == K::StoreSlot) && config().shape_facts && !g_.shape_facts.empty()) {
                auto ks = known_shape.find(nd.a);
                if (ks != known_shape.end() && ks->second.second == gepoch && ks->second.first) {
                    const uint64_t sw = ks->second.first & ~uint64_t(31);
                    auto fi = g_.shape_facts.find(sw);
                    if (fi != g_.shape_facts.end() && fi->second.first) {
                        const uint8_t deps = fi->second.first;
                        auto ek = table.find(Key{K::CheckEpoch, -1, -1, -1, 5, sw | deps, pepoch});
                        if (ek != table.end() && !g_.n[ek->second].dead) {
                            if (nd.op == K::CheckProto && (deps & Shape::kFactMixed) && fi->second.second == nd.imm) { nd.dead = true; continue; }
                            if (nd.op == K::StoreSlot && (deps & Shape::kFactProto)) {
                                if (g_.store_noproto.size() < g_.n.size()) g_.store_noproto.resize(g_.n.size(), 0);
                                g_.store_noproto[id] = 1;
                            }
                        }
                    }
                }
            }
            const int kind = kind_of(nd);
            if (kind) {
                Key k{nd.op, nd.a, nd.b, nd.c, nd.aux, nd.imm, kind == 2 ? epoch : kind == 3 ? bepoch : kind == 4 ? gepoch : kind == 5 ? oepoch : kind == 6 ? pepoch : kind == 7 ? fepoch : kind == 8 ? yepoch : 0};
                auto it = table.find(k);
                // A dense array is also dense enough for a store.
                if (nd.op == K::CheckDenseSt && it == table.end()) it = table.find(Key{K::CheckDense, nd.a, nd.b, nd.c, nd.aux, nd.imm, gepoch});
                // An object, or a function, is an object or a function.
                if (nd.op == K::CheckObj && nd.aux == 4 && it == table.end()) {
                    it = table.find(Key{K::CheckObj, nd.a, nd.b, nd.c, 0, nd.imm, 0});
                    if (it == table.end()) it = table.find(Key{K::CheckObj, nd.a, nd.b, nd.c, 3, nd.imm, 0});
                }
                if (it != table.end() && !g_.n[it->second].dead) {
                    g_.repl[id] = it->second;
                    nd.dead = true;
                    continue;
                }
                if (it == table.end() && nd.op == K::CheckEpoch && kind == 6 && kPatchable && config().epoch_patch && config().merge_epochs && nd.aux < 0x10 &&
                    ((nd.aux & 0xF) == 0 || (nd.aux & 0xF) == 1 || (nd.aux & 0xF) == 5) && nd.state >= 0) {
                    // Another patched check of the same kind of state that nothing since can have moved: this one is made by its site.
                    const Key mk{K::CheckEpoch, -2, -2, -2, 0xFFFFu, static_cast<uint64_t>(static_cast<int64_t>(g_.states[nd.state].edge_var)), pepoch};
                    auto mi = table.find(mk);
                    if (mi != table.end() && !g_.n[mi->second].dead) {
                        g_.epoch_extra[mi->second].push_back({nd.aux, nd.imm});
                        table.emplace(k, mi->second);
                        fr.added.push_back(k);
                        nd.dead = true;
                        continue;
                    }
                    table.emplace(mk, id);
                    fr.added.push_back(mk);
                }
                if (it == table.end()) {
                    table.emplace(k, id);
                    fr.added.push_back(k);
                    if (kind == 7) slot_reads[{fepoch, nd.aux}].push_back(k);
                    if (kind == 3 && env_alias && nd.op == K::LoadEnv) env_reads[{bepoch, nd.imm}].push_back(k);
                }
                if (nd.op == K::CheckShape && nd.aux == 0) note_shape(nd.a, nd.imm, gepoch);
            }
            if (nd.op == K::LoadProtoPoly && !nd.dead) proto_poly_epoch[id] = gepoch;
            if (nd.op == K::StoreTrans || nd.op == K::StorePoly) note_shape(nd.a, 0, 0);
            if (slot_alias && (nd.op == K::StoreSlot || nd.op == K::StoreTrans)) {
                // The reads of this index are forgotten (of any object: two may be the same one); the other indexes are not touched. (A key a dominating block
                // made is forgotten for its other children as well: what they miss is a read made again, not a wrong one.)
                auto sit = slot_reads.find({fepoch, nd.aux});
                if (sit != slot_reads.end()) {
                    for (const Key& rk : sit->second) table.erase(rk);
                    slot_reads.erase(sit);
                }
                // What was stored is what a read of the same object's same slot through the same butterfly finds next.
                if (nd.op == K::StoreSlot && nd.b >= 0 && g_.n[nd.b].rep == Rep::Tagged && config().store_forward) {
                    const Key fk{K::LoadSlot, nd.a, nd.c, -1, nd.aux, 0, fepoch};
                    table[fk] = nd.b;
                    fr.added.push_back(fk);
                    slot_reads[{fepoch, nd.aux}].push_back(fk);
                }
            }
            const K eop = effect_op(nd);
            if (slot_alias) {
                if (breaks_fields(eop)) fepoch = next_epoch++;
                if (breaks_bfly(eop)) yepoch = next_epoch++;
            }
            if (breaks_memory(eop)) epoch = next_epoch++;
            if (env_alias && eop == K::StoreEnv && nd.op == K::StoreEnv) {
                auto eit = env_reads.find({bepoch, nd.imm});
                if (eit != env_reads.end()) {
                    for (const Key& rk : eit->second) table.erase(rk);
                    env_reads.erase(eit);
                }
            } else if (breaks_bindings(eop)) bepoch = next_epoch++;
            if (breaks_guards(eop)) gepoch = next_epoch++;
            if (breaks_globals(eop)) oepoch = next_epoch++;
            if (breaks_epochs(eop)) pepoch = next_epoch++;
        }
        end_epoch[blk] = epoch;
        end_oepoch[blk] = oepoch;
        end_bepoch[blk] = bepoch;
        end_gepoch[blk] = gepoch;
        end_pepoch[blk] = pepoch;
        end_fepoch[blk] = fepoch;
        end_yepoch[blk] = yepoch;
    };
    for (int32_t e : kids[kRoot]) {
        enter(e);
        while (!stack.empty()) {
            Frame2& fr = stack.back();
            if (fr.kid < kids[fr.blk].size()) {
                const int32_t child = kids[fr.blk][fr.kid++];
                enter(child);
            } else {
                for (const Key& k : fr.added) table.erase(k);
                for (auto it = fr.shapes.rbegin(); it != fr.shapes.rend(); ++it) {
                    if (it->second.first || it->second.second) known_shape[it->first] = it->second;
                    else known_shape.erase(it->first);
                }
                stack.pop_back();
            }
        }
    }
    // Keep the lists free of the nodes that were folded away.
    for (int32_t blk : g_.rpo) {
        std::vector<int32_t> out;
        for (int32_t id : g_.b[blk].nodes) if (!g_.n[id].dead) out.push_back(id);
        g_.b[blk].nodes = std::move(out);
    }
    for (int32_t blk : g_.rpo) {
        g_.b[blk].term.cond = resolve(g_.b[blk].term.cond);
        for (int32_t id : g_.b[blk].nodes) {
            Node& nd = g_.n[id];
            nd.a = resolve(nd.a); nd.b = resolve(nd.b); nd.c = resolve(nd.c);
            for (int32_t& o : nd.ins) o = resolve(o);
        }
    }
    for (State& st : g_.states)
        for (auto& [v, d] : st.defs) d = resolve(d);
}

// ===========================================================================
// Dump
// ===========================================================================

inline void dump(const Graph& g, FILE* out) {
    std::fprintf(out, "[opt] graph: %zu blocks, %zu nodes, %zu states, %u vars\n", g.rpo.size(), g.n.size(), g.states.size(), g.nvars);
    for (int32_t blk : g.rpo) {
        const Block& B = g.b[blk];
        std::fprintf(out, "  b%d [%u,%u)%s%s preds:", blk, B.start_pc, B.end_pc, B.loop_header ? " loop" : "", B.synthetic ? " syn" : "");
        for (int32_t p : B.preds) std::fprintf(out, " b%d", p);
        if (B.osr_pc >= 0) std::fprintf(out, " (entry pc %d)", B.osr_pc);
        std::fprintf(out, "\n");
        for (int32_t id : B.nodes) {
            const Node& nd = g.n[id];
            std::fprintf(out, "    v%d:%s = %s", id, rname(nd.rep), kname(nd.op));
            if (nd.op == K::Phi) {
                std::fprintf(out, "[r%u](", nd.aux);
                for (size_t i = 0; i < nd.ins.size(); i++) std::fprintf(out, "%sv%d", i ? ", " : "", nd.ins[i]);
                std::fprintf(out, ")");
            } else {
                if (nd.a >= 0) std::fprintf(out, " v%d", nd.a);
                if (nd.b >= 0) std::fprintf(out, ", v%d", nd.b);
                if (nd.c >= 0) std::fprintf(out, ", v%d", nd.c);
                if (nd.op == K::LoadSlot || nd.op == K::StoreSlot) std::fprintf(out, " slot %u", nd.aux);
                if (nd.op == K::CheckShape) std::fprintf(out, " 0x%llx", static_cast<unsigned long long>(nd.imm));
                if (nd.op == K::LoadReg || nd.op == K::StoreReg) std::fprintf(out, " [%u]", nd.aux);
                if (nd.op == K::Step) std::fprintf(out, " [%u] %s", nd.aux, op_name(static_cast<Op>(g.chunk->code[nd.aux])));
                if (nd.op == K::Rt) std::fprintf(out, " [rt %u imm %llx]", nd.aux, static_cast<unsigned long long>(nd.imm));
                if (nd.op == K::ConstF64) { double d; std::memcpy(&d, &nd.imm, 8); std::fprintf(out, " %g", d); }
                if (nd.op == K::ConstTagged || nd.op == K::ConstBool) std::fprintf(out, " 0x%llx", static_cast<unsigned long long>(nd.imm));
                if (nd.state >= 0) std::fprintf(out, "  ;state%d@%u(%zu)", nd.state, g.states[nd.state].pc, g.states[nd.state].defs.size());
            }
            std::fprintf(out, "\n");
        }
        const Term& t = B.term;
        switch (t.kind) {
        case T::Jump: std::fprintf(out, "    -> b%d\n", t.t); break;
        case T::Branch: std::fprintf(out, "    if v%d -> b%d else b%d\n", t.cond, t.t, t.f); break;
        case T::Return: std::fprintf(out, "    return v%d\n", t.cond); break;
        case T::StepBranch: std::fprintf(out, "    stepbranch v%d -> b%d (pc %u) / b%d (pc %u)\n", t.cond, t.t, t.tpc, t.f, t.fpc); break;
        case T::Exit: std::fprintf(out, "    exit\n"); break;
        case T::Bail: std::fprintf(out, "    bail to pc %u\n", t.tpc); break;
        default: std::fprintf(out, "    <no terminator>\n"); break;
        }
    }
}


// ===========================================================================
// Register allocation and code generation (x86-64, System V)
// ===========================================================================

#if defined(QUANTA_JIT_ARCH_X64) || defined(QUANTA_JIT_ARCH_A64)
#define QUANTA_OPT_BACKEND 1
#ifdef QUANTA_JIT_ARCH_A64
constexpr int kPushBytes = 16;     // push/pop keep sp 16-aligned: a slot is two words
#else
constexpr int kPushBytes = 8;
#endif

// Helpers the generated code calls from its cold paths. noexcept: no C++ exception unwinds through
// generated code.
inline QUANTA_JIT_ABI uint64_t helper_truthy(uint64_t bits) noexcept {
    Value v;
    std::memcpy(&v, &bits, 8);
    return v.to_boolean() ? 1 : 0;
}
inline QUANTA_JIT_ABI double math_floor(double x) noexcept { return std::floor(x); }
inline QUANTA_JIT_ABI double math_ceil(double x) noexcept { return std::ceil(x); }
inline QUANTA_JIT_ABI double math_trunc(double x) noexcept { return std::trunc(x); }
inline QUANTA_JIT_ABI double math_sqrt(double x) noexcept { return std::sqrt(x); }
inline QUANTA_JIT_ABI double math_abs(double x) noexcept { return std::fabs(x); }
inline QUANTA_JIT_ABI double math_round(double x) noexcept {
    if (x >= -0.5 && x < 0) return -0.0;
    const double r = std::floor(x);
    return x - r >= 0.5 ? r + 1 : r;
}
inline QUANTA_JIT_ABI double math_min(double a, double b) noexcept {
    if (a != a || b != b) return std::numeric_limits<double>::quiet_NaN();
    if (a == b) { uint64_t x, y; std::memcpy(&x, &a, 8); std::memcpy(&y, &b, 8); x |= y; std::memcpy(&a, &x, 8); return a; }   // -0 beats +0
    return a < b ? a : b;
}
inline QUANTA_JIT_ABI double math_max(double a, double b) noexcept {
    if (a != a || b != b) return std::numeric_limits<double>::quiet_NaN();
    if (a == b) { uint64_t x, y; std::memcpy(&x, &a, 8); std::memcpy(&y, &b, 8); x &= y; std::memcpy(&a, &x, 8); return a; }   // +0 beats -0
    return a > b ? a : b;
}
inline QUANTA_JIT_ABI double math_pow(double x, double y) noexcept {
    if (y != y) return std::numeric_limits<double>::quiet_NaN();
    if (y == 0) return 1;
    if ((x == 1 || x == -1) && std::isinf(y)) return std::numeric_limits<double>::quiet_NaN();
    return std::pow(x, y);
}
// ToInt32 of each side (a double is taken modulo 2^32), and the low half of the product read as signed.
inline QUANTA_JIT_ABI double math_imul(double x, double y) noexcept {
    auto bits = [](double d) -> uint32_t {
        if (std::fabs(d) < 9223372036854775808.0) return static_cast<uint32_t>(static_cast<int64_t>(d));
        if (!std::isfinite(d)) return 0;
        return static_cast<uint32_t>(static_cast<int64_t>(std::fmod(d, 4294967296.0)));
    };
    return static_cast<double>(static_cast<int32_t>(bits(x) * bits(y)));
}
// The rest of the Math functions the tier calls directly: each the same libm function the native calls.
inline QUANTA_JIT_ABI double math_sin(double x) noexcept { return std::sin(x); }
inline QUANTA_JIT_ABI double math_cos(double x) noexcept { return std::cos(x); }
inline QUANTA_JIT_ABI double math_tan(double x) noexcept { return std::tan(x); }
inline QUANTA_JIT_ABI double math_atan(double x) noexcept { return std::atan(x); }
inline QUANTA_JIT_ABI double math_atan2(double y, double x) noexcept { return std::atan2(y, x); }
inline QUANTA_JIT_ABI double math_exp(double x) noexcept { return std::exp(x); }
inline QUANTA_JIT_ABI double math_log(double x) noexcept { return std::log(x); }
inline QUANTA_JIT_ABI double math_asin(double x) noexcept { return std::asin(x); }
inline QUANTA_JIT_ABI double math_acos(double x) noexcept { return std::acos(x); }
// parseInt(x) of a number with no radix: the integer at the start of ToString(x). Between 1e-6 and 1e21 that is x truncated (a sign kept, -0 for -0.5),
// 0 for either zero; anything else (NaN, an infinity, the exponent forms) reads the text.
inline QUANTA_JIT_ABI double math_parseint(double x) noexcept {
    if (x == 0) return 0.0;
    const double a = std::fabs(x);
    if (a >= 1e-6 && a < 1e21) return std::trunc(x);
    if (x != x || std::isinf(x)) return std::numeric_limits<double>::quiet_NaN();
    const std::string t = Value(x).to_string();
    size_t i = t[0] == '-' ? 1 : 0;
    double v = 0;
    bool any = false;
    for (; i < t.size() && t[i] >= '0' && t[i] <= '9'; i++) { v = v * 10 + (t[i] - '0'); any = true; }
    if (!any) return std::numeric_limits<double>::quiet_NaN();
    return t[0] == '-' ? -v : v;
}
inline const void* const kMathFns[] = {
    reinterpret_cast<const void*>(&math_floor), reinterpret_cast<const void*>(&math_ceil), reinterpret_cast<const void*>(&math_trunc),
    reinterpret_cast<const void*>(&math_round), reinterpret_cast<const void*>(&math_sqrt), reinterpret_cast<const void*>(&math_abs),
    reinterpret_cast<const void*>(&math_min), reinterpret_cast<const void*>(&math_max), reinterpret_cast<const void*>(&math_pow),
    reinterpret_cast<const void*>(&math_imul), reinterpret_cast<const void*>(&math_sin), reinterpret_cast<const void*>(&math_cos),
    reinterpret_cast<const void*>(&math_tan), reinterpret_cast<const void*>(&math_atan), reinterpret_cast<const void*>(&math_atan2),
    reinterpret_cast<const void*>(&math_exp), reinterpret_cast<const void*>(&math_log), reinterpret_cast<const void*>(&math_asin),
    reinterpret_cast<const void*>(&math_acos), reinterpret_cast<const void*>(&math_parseint)};
static_assert(sizeof(kMathFns) / sizeof(kMathFns[0]) == kMathCount + 1);

// A whitelisted native called with its arguments in a small array (see kNativeRules). All ones is "no": the receiver or
// an argument is not one it may be given, or the call threw; the exception is dropped and the unit deoptimizes to the
// call, which the interpreter then makes (and throws again, if it throws).
inline QUANTA_JIT_ABI uint64_t helper_call_native(VM::Frame* f, const JitCode::OptUnit::NativeDesc* d, uint64_t this_bits, const uint64_t* argv) noexcept {
    constexpr uint64_t kNo = ~0ull;
    Value th;
    std::memcpy(&th, &this_bits, 8);
    Value args[2];
    for (uint32_t i = 0; i < d->argc; i++) std::memcpy(&args[i], &argv[i], 8);
    const bool recv_ok = (d->recv & 8) || ((d->recv & 1) && th.is_string()) ||
                         ((d->recv & 2) && th.is_object() && th.as_object()->is_array()) ||
                         ((d->recv & 4) && th.is_object() && th.as_object()->get_type() == Object::ObjectType::Ordinary);
    if (!recv_ok) return kNo;
    if (d->special == 1 && d->argc == 1 && args[0].is_number()) {
        // s.charCodeAt(i) for a string and a number: the code unit, or NaN past either end.
        const Value r(th.as_string()->char_code_at_number(args[0].as_number()));
        uint64_t bits;
        std::memcpy(&bits, &r, 8);
        return bits;
    }
    if (!d->any_arg)
        for (uint32_t i = 0; i < d->argc; i++) {
            const Value& v = args[i];
            if (!(v.is_number() || v.is_string() || v.is_boolean() || v.is_undefined() || v.is_null())) return kNo;
        }
    if (d->special == 2 && d->argc == 1) {
        // a.push(x) on a dense array: what the native does in that case and nothing else (the same questions Array.prototype.push asks before it
        // appends to the elements), without the call through the function object, the span and the generic length. Anything else goes the long way.
        Object* arr = th.as_object();
        if (arr->has_only_dense_elements() && arr->is_extensible() && arr->proto_chain_has_no_indices()) {
            const uint32_t len = static_cast<uint32_t>(arr->element_count());
            if (static_cast<double>(arr->get_length()) == static_cast<double>(len) && arr->store_dense_element(len, args[0])) {
                const Value r(static_cast<double>(len) + 1.0);
                uint64_t bits;
                std::memcpy(&bits, &r, 8);
                return bits;
            }
        }
    }
    if (d->special == 6) {
        // a.pop() on a dense array with an ordinary length: the last element and the length one less, as the native's own dense case does.
        Object* arr = th.as_object();
        if (arr->has_only_dense_elements() && arr->has_plain_array_length()) {
            const uint32_t len = static_cast<uint32_t>(arr->element_count());
            if (len > 0 && static_cast<double>(arr->get_length()) == static_cast<double>(len)) {
                const Value last = arr->get_element_unchecked(len - 1);
                if (arr->set_array_length_coerced(len - 1)) return std::bit_cast<uint64_t>(last);
            }
        }
    }
    if (d->special == 7 && args[0].is_number() && config().native_specials) {
        const double c = args[0].as_number();
        if (c >= 0 && c < 65536.0 && c == static_cast<double>(static_cast<int>(c)))
            if (String* one = String::single_unit(static_cast<uint32_t>(c))) return std::bit_cast<uint64_t>(Value(one));
    }
    if (d->special == 8 && th.is_string() && args[0].is_string() && (d->argc == 1 || args[1].is_number() || args[1].is_undefined()) &&
        config().native_specials) {
        // The same answer String.prototype.indexOf gives when both strings are single-byte: a byte offset is then a code-unit offset.
        String* self = th.as_string();
        String* needle = args[0].as_string();
        if (d->argc == 1 && config().indexof_table && self->is_ascii() && !self->is_link() && self->byte_size() < 0xFFFF && needle->byte_size() == 1 &&
            (d->idx_hay != this_bits || d->idx_gen != Collector::sweep_generation())) {
            // (One byte looked for in the same string over and over, an alphabet's decoder: the answer for each byte, kept for the unit's own code to read.)
            const std::string& hay = self->str();
            auto* md = const_cast<JitCode::OptUnit::NativeDesc*>(d);
            std::memset(md->idx_table, 0, sizeof md->idx_table);
            for (size_t i = hay.size(); i-- > 0;) {
                const unsigned char ch = static_cast<unsigned char>(hay[i]);
                if (ch < 128) md->idx_table[ch] = static_cast<uint16_t>(i + 1);
            }
            md->idx_hay = this_bits;
            md->idx_gen = Collector::sweep_generation();
        }
        if (self->is_ascii() && needle->is_ascii()) {
            const std::string& hay = self->str();
            const double len = static_cast<double>(hay.size());
            double from = 0;
            if (d->argc == 2 && args[1].is_number()) {
                const double p = args[1].as_number();
                from = std::isnan(p) ? 0 : std::trunc(p);
                from = from < 0 ? 0 : from > len ? len : from;
            }
            const size_t at = hay.find(needle->str(), static_cast<size_t>(from));
            return std::bit_cast<uint64_t>(Value(at == std::string::npos ? -1.0 : static_cast<double>(at)));
        }
    }
    if (d->special == 9 && args[0].is_number() && config().native_specials) return std::bit_cast<uint64_t>(Value(std::isnan(args[0].as_number())));
    if (d->special == 3 && args[0].is_object() && args[1].is_string()) {
        // Object.hasOwn(o, "key") for an object that is not a proxy: [[GetOwnProperty]] with the key as it stands (a string is its own property key).
        Object* o = args[0].as_object();
        if (o->get_type() != Object::ObjectType::Proxy) return std::bit_cast<uint64_t>(Value(o->has_own_property(args[1].as_string()->str())));
    }
    if (d->special == 4 && th.is_string() && args[0].is_number() && (d->argc == 1 || args[1].is_number() || args[1].is_undefined())) {
        // str.slice(a[, b]) on a single-byte string: the same bounds the native computes, and the same result (a view of the string
        // for a long range, a fresh flat string otherwise), without the call through the function object.
        String* self = th.as_string();
        if (self->is_ascii()) {
            const int len = static_cast<int>(self->utf16_length());
            auto to_int = [len](double v) -> int {
                if (std::isnan(v)) return 0;
                if (v == std::numeric_limits<double>::infinity()) return len;
                if (v == -std::numeric_limits<double>::infinity()) return 0;
                return static_cast<int>(std::min(std::max(v, static_cast<double>(INT_MIN)), static_cast<double>(INT_MAX)));
            };
            int start = to_int(args[0].as_number());
            int end = (d->argc == 2 && !args[1].is_undefined()) ? to_int(args[1].as_number()) : len;
            start = start < 0 ? std::max(len + start, 0) : std::min(start, len);
            end = end < 0 ? std::max(len + end, 0) : std::min(end, len);
            String* out;
            if (start >= end) {
                out = String::make_flat("", 0);
            } else if (static_cast<size_t>(end - start) >= String::kMinSliceBytes) {
                out = String::make_slice(self, static_cast<size_t>(start), static_cast<size_t>(end - start));
            } else if (end - start == 1) {
                out = String::single_char(static_cast<unsigned char>(self->str()[static_cast<size_t>(start)]));
            } else {
                const std::string& bytes = self->str();
                out = String::make_flat(bytes.data() + start, static_cast<size_t>(end - start));
            }
            if (out) return std::bit_cast<uint64_t>(Value(out));
        }
    }
    // (A push or a pop that the dense case did not take is the interpreter's: its argument may be anything, a pop of an array with an accessor on an index runs
    // script, and the call is not made twice. So neither of these calls ever runs script: see native_effect.)
    if (d->special == 2 || d->special == 6) return kNo;
    Context& ctx = *f->ctx;
    const Value r = d->fn->call_register_args(ctx, std::span<const Value>(args, d->argc), th);
    if (ctx.has_exception()) { ctx.clear_exception(); return kNo; }
    uint64_t bits;
    std::memcpy(&bits, &r, 8);
    return bits == kNo ? kNo - 1 : bits;
}

// A JS call a unit makes without a step (K::CallFn): the same call path the interpreter's Call handler takes. The result
// bits, or: all ones, the callee threw (the unit leaves as a step that threw does); all ones minus one, a C++ exception is
// pending in the code's slot (rethrown on the way out); minus two, the callee is not a function (nothing has happened: the
// unit deoptimizes to the call, and the interpreter says what is wrong with it).
// Whether `target.call` at the CallViaFunctionCall of `pc` is still Function.prototype.call, answered as the interpreter's handler answers it
// (h_gen_CallViaFunctionCall): from what the site has cached, the receiver's shape and prototype and the two epochs. False leaves the instruction to the
// interpreter, which reads the property for real.
inline bool via_call_pristine(const VM::Frame& f, uint32_t pc, const Value& target) {
    if (!target.is_function() || !f.feedback_rooted) return false;
    const BytecodeChunk& chunk = *f.chunk;
    const uint8_t* code = chunk.code.data();
    const uint32_t fb_idx = static_cast<Op>(code[pc]) == Op::CallViaFunctionCallWide ? read_u32(code, pc + 4) : read_u16(code, pc + 4);
    const FeedbackBody& fb = chunk.feedback[fb_idx].read();
    Object* obj = target.as_object();
    if (fb.proto_mega || obj->has_any_descriptor_override()) return false;
    Shape* rs = obj->get_shape();
    Object* p0 = obj->get_prototype();
    const uint64_t pep = Object::proto_epoch();
    for (uint8_t k = 0; k < fb.proto_count; k++) {
        const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
        if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep)
            return pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() && pe.cached_value.is_function() &&
                   pe.cached_value.as_function() == ObjectFactory::get_pristine_function_call();
    }
    return false;
}

// The same answer for a call site of `chunk` that no frame is running (the compile reads the caches the interpreter filled).
inline bool via_call_pristine_in(const BytecodeChunk& chunk, uint32_t pc, const Value& target) {
    if (!target.is_function()) return false;
    const uint8_t* code = chunk.code.data();
    const uint32_t fb_idx = static_cast<Op>(code[pc]) == Op::CallViaFunctionCallWide ? read_u32(code, pc + 4) : read_u16(code, pc + 4);
    const FeedbackBody& fb = chunk.feedback[fb_idx].read();
    Object* obj = target.as_object();
    if (fb.proto_mega || obj->has_any_descriptor_override()) return false;
    Shape* rs = obj->get_shape();
    Object* p0 = obj->get_prototype();
    const uint64_t pep = Object::proto_epoch();
    for (uint8_t k = 0; k < fb.proto_count; k++) {
        const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
        if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep)
            return pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() && pe.cached_value.is_function() &&
                   pe.cached_value.as_function() == ObjectFactory::get_pristine_function_call();
    }
    return false;
}

// Whether `target.apply` at the CallViaFunctionApply of `pc` is still Function.prototype.apply, from what the site has cached (h_gen_CallViaFunctionApply's test).
inline bool via_apply_pristine_in(const BytecodeChunk& chunk, uint32_t pc, const Value& target) {
    if (!target.is_function()) return false;
    const uint8_t* code = chunk.code.data();
    const uint32_t fb_idx = read_u16(code, pc + 3);
    if (fb_idx >= chunk.feedback.size()) return false;
    const FeedbackBody& fb = chunk.feedback[fb_idx].read();
    Object* obj = target.as_object();
    if (fb.proto_mega || obj->has_any_descriptor_override()) return false;
    Shape* rs = obj->get_shape();
    Object* p0 = obj->get_prototype();
    const uint64_t pep = Object::proto_epoch();
    for (uint8_t k = 0; k < fb.proto_count; k++) {
        const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
        if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep)
            return pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() && pe.cached_value.is_function() &&
                   pe.cached_value.as_function() == ObjectFactory::get_pristine_function_apply();
    }
    return false;
}

// A call from a unit of a chunk with try regions left an exception pending: the handler of the region the call is in (its pc, with the exception in the
// accumulator and cleared on the context), or -1 when there is none and the activation finishes with the exception pending, as before.
inline QUANTA_JIT_ABI int32_t helper_throw_resume(VM::Frame* f, uint32_t pc) noexcept {
    f->instr_pc = pc;
    const int32_t handler_pc = find_handler(*f->chunk, pc);
    if (handler_pc < 0) { f->acc = Value(); return kStepFinished; }
    f->acc = f->ctx->get_exception();
    f->ctx->clear_exception();
    return handler_pc;
}

static const uint32_t g_stale_calls_limit = std::getenv("QUANTA_STALE_CALLS") ? static_cast<uint32_t>(std::atoi(std::getenv("QUANTA_STALE_CALLS"))) : 200000;
// QUANTA_OPT_ENVDIRECT_LIMIT=n: only the first n environment-mode direct calls are made directly (bisecting a wrong result); QUANTA_OPT_ENVDIRECT_LOG prints the one that was n-th.
inline bool env_direct_allowed(Function* fn) {
    static const long limit = [] { const char* e = std::getenv("QUANTA_OPT_ENVDIRECT_LIMIT"); return e ? std::atol(e) : -1l; }();
    static long n = 0;
    static const long only = [] { const char* e = std::getenv("QUANTA_OPT_ENVDIRECT_ONLY"); return e ? std::atol(e) : -1l; }();
    if (__builtin_expect(limit < 0 && only < 0, 1)) return true;
    if (only >= 0) { n++; if (n == only && std::getenv("QUANTA_OPT_ENVDIRECT_LOG")) std::fprintf(stderr, "[envdirect] only call #%ld of \"%s\"\n", n, fn->get_name().c_str()); return n == only; }
    if (limit < 0) return true;
    if (n >= limit) return false;
    n++;
    if (n == limit && std::getenv("QUANTA_OPT_ENVDIRECT_LOG")) std::fprintf(stderr, "[envdirect] call #%ld is of \"%s\"\n", n, fn->get_name().c_str());
    return true;
}
inline QUANTA_JIT_ABI uint64_t helper_call_fn(VM::Frame* f, uint64_t fn_bits, uint64_t this_bits, const uint64_t* argv) noexcept {
    constexpr uint64_t kThrew = ~0ull, kRethrow = ~0ull - 1, kNotFn = ~0ull - 2;
    // The unit wrote the receiver and the arguments as Values into its frame; they are read where they lie.
    const Value fv = std::bit_cast<Value>(fn_bits);
    if (!fv.is_function()) return kNotFn;
    uint64_t meta = argv[kCallFnMetaSlot];
    // `Function.prototype.call.bind(native)(t, ...)` and `call.call(native, t, ...)` (an obfuscator's ways to call a method) of the two natives that answer
    // without a call (s.charCodeAt(i), String.fromCharCode(c)) for a string and a number: the answer, before any of the call's own work.
    // (The usual case first, from what the bound function was found to be the first time: one layer, the native's receiver and one argument.)
    if (__builtin_expect(!(meta & 0x30), 1) && config().bound_natives && config().bound_shortcut && (meta & 0x0F) == 2) {
        if (const BoundInfo* b = fv.as_function()->bound()) {
            if (b->call_shortcut == 0xFF) {
                uint8_t k = 0;
                if (b->args.empty() && b->target && b->target->is_native() && b->this_value.is_function() && !b->this_value.as_function()->bound()) {
                    const Context* home = b->target->get_closure_context();
                    const Realm* realm = home ? home->realm() : nullptr;
                    const uint8_t ik = b->this_value.as_function()->intrinsic();
                    if (realm && realm->pristine_call == b->target && (ik == 1 || ik == 4)) k = ik;
                }
                b->call_shortcut = k;
            }
            const Value recv = std::bit_cast<Value>(argv[0]), a = std::bit_cast<Value>(argv[1]);
            if (b->call_shortcut == 1 && recv.is_string() && a.is_number()) return std::bit_cast<uint64_t>(Value(recv.as_string()->char_code_at_number(a.as_number())));
            if (b->call_shortcut == 4 && a.is_number()) {
                const double c = a.as_number();
                if (c >= 0 && c < 65536.0 && c == static_cast<double>(static_cast<int>(c)))
                    if (String* one = String::single_unit(static_cast<uint32_t>(c))) return std::bit_cast<uint64_t>(Value(one));
            }
        }
    }
    if (__builtin_expect(!(meta & 0x30), 1) && config().bound_natives && (meta & 0x0F) >= 2) {
        Function* target = fv.as_function();
        Value recv = std::bit_cast<Value>(this_bits);
        const uint64_t* rest = argv;
        uint32_t left = static_cast<uint32_t>(meta & 0x0F);
        Function* const pristine = ObjectFactory::get_pristine_function_call();
        for (int layer = 0; layer < 4 && left >= 1; layer++) {
            if (const BoundInfo* b = target->bound()) {
                if (!b->args.empty() || !b->target || !b->target->is_native() || !b->this_value.is_function()) break;
                const Context* home = b->target->get_closure_context();
                const Realm* realm = home ? home->realm() : nullptr;
                if (!realm || realm->pristine_call != b->target) break;
                target = b->this_value.as_function();
            } else if (target == pristine && recv.is_function()) {
                target = recv.as_function();
            } else {
                break;
            }
            recv = std::bit_cast<Value>(rest[0]);
            rest++;
            left--;
        }
        if (left == 1 && target != fv.as_function()) {
            const Value a = std::bit_cast<Value>(rest[0]);
            const uint8_t ik = target->intrinsic();
            if (ik == 1 && recv.is_string() && a.is_number()) return std::bit_cast<uint64_t>(Value(recv.as_string()->char_code_at_number(a.as_number())));
            if (ik == 4 && a.is_number()) {
                const double c = a.as_number();
                if (c >= 0 && c < 65536.0 && c == static_cast<double>(static_cast<int>(c)))
                    if (String* one = String::single_unit(static_cast<uint32_t>(c))) return std::bit_cast<uint64_t>(Value(one));
            }
        }
    }
    // `f.call(t, ...)` called as a value (`(0, f.call)(...)`, `Function.prototype.call.call(f, t, ...)`): the realm's own Function.prototype.call does
    // nothing but call its receiver with the first argument as the receiver and the rest as the arguments, so the call is made to its receiver directly
    // (several such layers at once), with the arguments one place along. Not a receiver that cannot be called: the native throws for that.
    uint64_t shifted[kCallFnAreaSlots];
    if (__builtin_expect(!(meta & 0x30), 1) && fv.as_function() == ObjectFactory::get_pristine_function_call() && std::bit_cast<Value>(this_bits).is_function()) {
        uint32_t n = static_cast<uint32_t>(meta & 0x0F);
        for (uint32_t i = 0; i < n; i++) shifted[i] = argv[i];
        Function* const call_fn = fv.as_function();
        do {
            fn_bits = this_bits;
            this_bits = n ? shifted[0] : std::bit_cast<uint64_t>(Value());
            if (n) { for (uint32_t i = 1; i < n; i++) shifted[i - 1] = shifted[i]; n--; }
        } while (std::bit_cast<Value>(fn_bits).as_function() == call_fn && std::bit_cast<Value>(this_bits).is_function());
        meta = (meta & ~0x0Full) | n;
        shifted[kCallFnRecvSlot] = this_bits;
        shifted[kCallFnMetaSlot] = meta;
        shifted[kCallFnIcSlot] = 0;          // (the site's cache is for the calls it makes to Function.prototype.call)
        for (uint32_t i = kCallFnIcSlot + 1; i < kCallFnAreaSlots; i++) shifted[i] = argv[i];
        argv = shifted;
        return helper_call_fn(f, fn_bits, this_bits, argv);
    }
    const Value th = std::bit_cast<Value>(this_bits);
    const uint32_t argc = static_cast<uint32_t>(meta & 0x0F);
    const Value* args = reinterpret_cast<const Value*>(argv);
    Function* fn = fv.as_function();
    Context& ctx = *f->ctx;
    f->instr_pc = static_cast<uint32_t>(meta >> 8);
    if (__builtin_expect(meta & 0x20, 0) && !via_call_pristine(*f, f->instr_pc, fv)) return kNotFn;      // `fn.call(this, ...)`: the interpreter takes it from here
    const bool is_new = (meta & 0x10) != 0;
    const FunctionExecutable* ex = fn->get_executable().get();
    const BytecodeChunk* nc0 = ex ? ex->bytecode_chunk.get() : nullptr;
    if (__builtin_expect(g_native_test, 1) && !(meta & 0x20) && !(nc0 && (nc0->native_off >> (is_new ? 1 : 0) & 1))) {
        auto* nch = nc0 ? &const_cast<BytecodeChunk*>(nc0)->ensure_ic_feedback() : nullptr;
        if (nch && (is_new ? nch->native_new_state : nch->native_state) != 2) {
            uint8_t& nstate = is_new ? nch->native_new_state : nch->native_state;
            uint16_t& ncalls = is_new ? nch->native_new_calls : nch->native_calls;
            uint8_t& nmade = is_new ? nch->native_new_made : nch->native_made;
            const void* id = nc0->uses_lookup_cache ? static_cast<const void*>(fn) : static_cast<const void*>(ex);
            const uint64_t key = ((reinterpret_cast<uint64_t>(id) << 3) ^ argc) ^ (is_new ? 0x8000000000000000ull : 0);
            NativeThunkFront& front = native_thunk_front_slot(key);
            auto it = g_native_thunks.end();
            NativeThunk* fnt = nullptr;
            if (nstate == 1) {
                if (front.key == key && front.nt) fnt = front.nt;
                else if ((it = g_native_thunks.find(key)) != g_native_thunks.end()) { fnt = it->second.get(); if (fnt) front = {key, fnt}; }
            }
            if (fnt && fnt->building) native_thunk_poll(*f, *fnt, th, args, argc);
            if (!fnt && it == g_native_thunks.end()) {
                // (A thunk of a closure is no use to the next closure of the same code: a program that makes closures all the time gets a few thunks per function.)
                if (nstate == 0 && ++ncalls >= g_native_at) {
                    ncalls = 0;
                    if (nmade >= 3) { nstate = 2; const_cast<BytecodeChunk*>(nc0)->native_off |= is_new ? 2 : 1; }
                    else {
                        nmade++;
                        nstate = 1;
                        if (!g_native_thunks.count(key)) {
                            g_native_thunks[key].reset(native_thunk_make(*f, fn, th, args, argc, is_new));
                            native_thunk_front_clear();
                            if (!g_native_thunks[key] || (!g_native_thunks[key]->ok && !g_native_thunks[key]->building)) { nstate = 2; const_cast<BytecodeChunk*>(nc0)->native_off |= is_new ? 2 : 1; }       // (nothing to look for any more)
                        }
                    }
                } else if (nstate == 1 && nmade < 3 && ++ncalls >= g_native_at) {
                    // another closure of the code, hot as well
                    ncalls = 0;
                    nmade++;
                    if (!g_native_thunks.count(key)) { g_native_thunks[key].reset(native_thunk_make(*f, fn, th, args, argc, is_new)); native_thunk_front_clear(); }
                }
                else if (nstate == 1 && nmade >= 3 && !is_new && nc0->direct) {
                    // Every thunk this code will have is made: a closure without one is called the stub's way from now on, not the helper's (its thunk is
                    // looked for here no more; one that has a thunk still gets it from the call sites that cached it).
                    const_cast<BytecodeChunk::DirectCall*>(nc0->direct)->no_thunk = true;
                }
            } else if (fnt && fnt->building) {
                // Its unit is being made on the compile thread: the helper's way until it is taken.
            } else if (fnt && fnt->closed) {
                // No more rebuilds: the callee is the helper's from now on, and the thunk table is not asked again.
                { nstate = 2; const_cast<BytecodeChunk*>(nc0)->native_off |= is_new ? 2 : 1; }
            } else if (fnt && fnt->stale && g_thunk_rebuilt_total >= g_thunk_rebuild_total && fnt->runs_before_stale < 1000 &&
                       ++fnt->stale_calls < g_stale_calls_limit) {
                // (The rebuild budget is spent and the unit had not run much: this callee goes the helper's way until it has shown it is hot.)
            } else if (fnt && fnt->stale) {
                // The unit was found wrong and learned from: build it again (a few times at most), for this call's callee.
                if (!native_thunk_rebuild(*f, *fnt, fn, th, args, argc)) { fnt->closed = true; { nstate = 2; const_cast<BytecodeChunk*>(nc0)->native_off |= is_new ? 2 : 1; } }
            } else if (fnt && fnt->ok) {
                if (JitCallIC* ic = reinterpret_cast<JitCallIC*>(argv[kCallFnIcSlot])) {
                    // Only an empty way is filled (a retired thunk empties the ones that named it). A site with more callees than ways keeps the first ones: replacing
                    // in turn missed at every call of a site that goes round its callees, and each replacement left a record behind in the thunk, without end.
                    bool have = false;
                    for (int k = 0; k < JitCallIC::kWays; k++) if (ic->fn_bits[k] == fn_bits) have = true;
                    int w = 0;
                    while (w < JitCallIC::kWays && ic->fn_bits[w] != 0) w++;
                    // A cache way names its function by its bits, so the thunk keeps that function alive (the bits of a function that was freed must not become another function's: its next owner would be
                    // run by this unit). The thunk of a code shared by closures holds up to 64 of them; more go through the helper.
                    // A callee whose entry stands on its code alone (the thunk's key is its executable), at a site that has bound one way already: a code way, so that
                    // the closures the same code makes at every call (each a new identity) find the entry without this helper.
                    if (!have && w > 0 && !nc0->uses_lookup_cache && config().code_ways) {
                        for (int k = 0; k < JitCallIC::kCodeWays; k++) if (ic->fn_bits[JitCallIC::kWays + k] == reinterpret_cast<uint64_t>(ex)) have = true;
                        int cw = 0;
                        while (cw < JitCallIC::kCodeWays && ic->fn_bits[JitCallIC::kWays + cw] != 0) cw++;
                        bool alive = false;       // (a function of this code that the thunk holds keeps the executable alive, so its address names no other code)
                        for (const Value& h : fnt->held) if (h.is_function() && h.as_function()->get_executable().get() == ex) { alive = true; break; }
                        if (!alive && fnt->held.size() < 64) { fnt->held.push_back(fv); alive = true; }
                        if (!have && alive && cw < JitCallIC::kCodeWays) {
                            const int way = JitCallIC::kWays + cw;
                            ic->entry[way] = reinterpret_cast<void*>(fnt->slim);
                            ic->code_chunk[cw] = nc0;
                            ic->fn_bits[way] = reinterpret_cast<uint64_t>(ex);
                            fnt->ics.push_back({ic, way});
                            ic->code_any = 1;
                        }
                        have = true;
                    }
                    if (!have && w < JitCallIC::kWays) {
                        bool held = false;
                        for (const Value& h : fnt->held) if (std::bit_cast<uint64_t>(h) == fn_bits) { held = true; break; }
                        if (!held && fnt->held.size() < 64) { fnt->held.push_back(fv); held = true; }
                        have = !held;
                    }
                    if (!have && w < JitCallIC::kWays) {
                        ic->entry[w] = reinterpret_cast<void*>(fnt->slim);
                        ic->fn_bits[w] = fn_bits;
                        fnt->ics.push_back({ic, w});
                        ic->any = 1;
                    }
                }
                return fnt->entry(f, fn_bits, this_bits, argv);
            }
        }
    }
    if (nc0 && nc0->direct && (!g_native_test || !config().native_calls || (nc0->native_off & 1))) const_cast<BytecodeChunk::DirectCall*>(nc0->direct)->no_thunk = true;
    Value r;
    if (__builtin_expect(meta & 0x10, 0)) {
        // `new Array()` and `new Array(length)` of the one realm there is: the array the Array constructor makes, without the construct's own object and the lookups behind it.
        if (fn->intrinsic() == 3 && (!Engine::multi_engine() || !fn->runs_in_foreign_realm()) && (argc == 0 || (argc == 1 && args[0].is_number()))) {
            const double n = argc ? args[0].as_number() : 0.0;
            if (n >= 0 && n < 4294967296.0 && n == std::floor(n)) {
                std::unique_ptr<Object> arr = ObjectFactory::create_array();
                if (argc && !arr->set_array_length_coerced(static_cast<uint32_t>(n))) { /* (cannot fail on a fresh array) */ }
                // A short one is given its room now, as V8 gives `new Array(n)` its n holes: the program fills it front to back, and each element then lands
                // in place (the unit's append) instead of growing the storage. It is dense up to its (empty) element count, which the bit says.
                if (argc && n > 0 && n <= config().new_array_room && config().dense_prefix) {
                    arr->reserve_elements(static_cast<uint32_t>(n));
                    arr->note_dense_prefix();
                }
                return std::bit_cast<uint64_t>(Value(arr.release()));
            }
        }
        // A constructor of nothing but `this.name = parameter` stores is made in place (see ctor_leaf_construct), with no activation.
        {
            const Value pv = fn->constructor_prototype();
            Object* proto = pv.is_function() ? static_cast<Object*>(pv.as_function()) : pv.is_object() ? pv.as_object() : nullptr;
            Value made;
            if (proto && fn->fast_callable() && ctor_leaf_construct(fn, proto, args, argc, made)) return std::bit_cast<uint64_t>(made);
            // A constructor that is exactly `function () { this.<name>.apply(this, arguments); }` (Prototype's Class.create, RayTrace's every class): the object is made
            // here and the method is called with it as `this`, through this helper, where a method that is hot has a compiled body of its own. The forwarder's own frame,
            // its arguments object and the apply in between are nothing anyone can see, while the method is a plain data property of the prototype chain and `apply` is
            // the realm's own.
            if (nc0 && nc0->fwd_state == 0) {
                uint32_t ni = 0;
                nc0->fwd_state = apply_forwarder(*nc0, ni) && ni < nc0->names.size() ? 1 : 2;
            }
            if (proto && config().forwarder_new && nc0 && nc0->fwd_state == 1 && fn->fast_callable() && fn->get_function_kind() == Function::FunctionKind::Plain &&
                !fn->is_class_constructor() && argc <= kCallFnMaxArgs) {
                // (the forwarder's instructions are in a fixed order: the name is the GetNamedStar's operand, the apply the sixth instruction)
                const uint32_t fwd_name = read_u16(nc0->code.data(), kFwdNamePc + 2);
                const uint32_t fwd_apply_pc = kFwdApplyPc;
                const std::string& name = *nc0->names[fwd_name];
                Function* method = nullptr;
                bool plain_chain = true;
                for (Object* o = proto; o && plain_chain && !method; o = o->get_prototype_raw()) {
                    Shape* sh = o->get_shape();
                    if (!sh || o->has_descriptor_override(name)) { plain_chain = false; break; }
                    const int32_t slot = sh->find_slot(name);
                    if (slot < 0) continue;
                    if (sh->is_accessor_slot(name)) { plain_chain = false; break; }
                    const Value* sv = o->get_shape_slot_unchecked(static_cast<uint32_t>(slot));
                    if (!sv || !sv->is_function()) { plain_chain = false; break; }
                    method = sv->as_function();
                }
                // (`apply` the realm's own: what the forwarder's own `.apply` read has learned, as the tier asks it -- via_apply_pristine_in)
                bool apply_ok = false;
                if (plain_chain && method && !method->is_native() && !method->bound()) {
                    apply_ok = via_apply_pristine_in(*nc0, fwd_apply_pc, Value(method));
                }
                if (apply_ok) {
                    const uint32_t hint = fn->get_construct_slot_hint();
                    std::unique_ptr<Object> made_obj;
                    if (hint <= 12) made_obj = ObjectFactory::create_object_with_slots(fn->construct_room(hint));
                    else { made_obj = ObjectFactory::create_object(); made_obj->reserve_property_slots(hint); }
                    made_obj->initialize_prototype_of_new(proto);
                    Object* const obj = made_obj.release();          // (the collector's from here: a method that throws may have kept it somewhere)
                    fn->initialize_base_instance(ctx, obj);
                    if (__builtin_expect(ctx.has_exception(), 0)) { f->acc = Value(); return kThrew; }
                    uint64_t area[kCallFnAreaSlots];
                    for (uint32_t i = 0; i < kCallFnAreaSlots; i++) area[i] = argv[i];
                    area[kCallFnRecvSlot] = std::bit_cast<uint64_t>(Value(obj));
                    area[kCallFnMetaSlot] = (meta & ~0x70ull);
                    area[kCallFnIcSlot] = 0;          // (the site's cache is for the constructor)
                    const uint64_t got = helper_call_fn(f, std::bit_cast<uint64_t>(Value(method)), std::bit_cast<uint64_t>(Value(obj)), area);
                    if (got == kThrew || got == kRethrow) return got;
                    if (got == kNotFn) return kNotFn;
                    fn->learn_construct_slot_hint(obj);
                    return std::bit_cast<uint64_t>(Value(obj));
                }
            }
        }
        try {
            if (compiled_construct(*f, fn, args, argc, r)) {
                if (__builtin_expect(ctx.has_exception(), 0)) { f->acc = Value(); return kThrew; }
                Collector::safepoint();
                const uint64_t cbits = std::bit_cast<uint64_t>(r);
                return cbits >= kNotFn ? kNotFn - 1 : cbits;
            }
        } catch (...) {
            g_pending_exc = std::current_exception();
            return kRethrow;
        }
        // `new`: h_ConstructPlain's call, new.target set for its duration.
        const Value old_new_target = ctx.get_new_target();
        ctx.set_new_target(fv);
        try {
            r = fn->construct(ctx, std::span<const Value>(args, argc));
        } catch (...) {
            ctx.set_new_target(old_new_target);
            g_pending_exc = std::current_exception();
            return kRethrow;
        }
        ctx.set_new_target(old_new_target);
        if (__builtin_expect(ctx.has_exception(), 0)) { f->acc = Value(); return kThrew; }
        Collector::safepoint();
        const uint64_t cbits = std::bit_cast<uint64_t>(r);
        return cbits >= kNotFn ? kNotFn - 1 : cbits;
    }
    // A bound function: the target is called, with the bound receiver and arguments ahead of the call's.
    Value opened[kBoundCallMax];
    uint32_t n_args = argc;
    Value receiver = th;
    if (const BoundInfo* b = fn->bound(); UNLIKELY(b != nullptr) && !(meta & 0x20) && b->args.size() + argc <= kBoundCallMax && !b->target->bound()) {
        const uint32_t more = static_cast<uint32_t>(b->args.size());
        for (uint32_t i = 0; i < more; i++) opened[i] = b->args[i];
        for (uint32_t i = 0; i < argc; i++) opened[more + i] = args[i];
        args = opened;
        n_args = more + argc;
        receiver = b->this_value;
        fn = b->target;
    }
    // `Function.prototype.call.bind(g)(t, ...)` (an obfuscator's way to call a method): the bound target is a realm's own Function.prototype.call, which does
    // nothing but call its receiver with the first argument as the receiver, so g is called so, directly (several such layers at once).
    while (fn->is_native() && receiver.is_function() && receiver.as_function()->get_type() == Object::ObjectType::Function && !(meta & 0x20) &&
           config().unwrap_bound_call) {
        const Context* home = fn->get_closure_context();
        const Realm* realm = home ? home->realm() : nullptr;
        if (!realm || realm->pristine_call != fn) break;
        fn = receiver.as_function();
        receiver = n_args ? args[0] : Value();
        if (n_args) { args++; n_args--; }
    }
    try {
        const bool direct_ok = g_config_storage.direct && (fn->fast_callable() || (g_config_storage.env_direct && fn->fast_env_callable() && env_direct_allowed(fn))) && unit_call_direct(*f, fn, receiver, args, n_args, r);
        if (!direct_ok) {
            if (const FunctionExecutable* e = fn->get_executable().get(); e && e->bytecode_chunk && !e->bytecode_chunk->unit_callee) note_unit_callee(*e->bytecode_chunk);
            if (!VM::native_call_stackless(ctx, fn, receiver, args, n_args, r)) {
                const std::span<const Value> call_args(args, n_args);
                r = fn->fast_callable() ? fn->call_fast_gate(ctx, call_args, receiver) : fn->call_register_args(ctx, call_args, receiver);
            }
        }
    } catch (...) {
        g_pending_exc = std::current_exception();
        return kRethrow;
    }
    if (__builtin_expect(ctx.has_exception(), 0)) { f->acc = Value(); return kThrew; }
    Collector::safepoint();
    const uint64_t bits = std::bit_cast<uint64_t>(r);
    return bits >= kNotFn ? kNotFn - 1 : bits;
}

// The interpreter's generic operations as functions of values (K::Rt). Same results as the handlers: all ones means
// the operation threw (the unit leaves the way a step that threw does), all ones minus one that a C++ exception is
// pending in the code's slot. A result that happens to be one of those two is never a Value.
template <typename Fn>
[[gnu::always_inline]] inline uint64_t rt_run(VM::Frame* f, uint32_t pc, Fn&& fn) noexcept {
    constexpr uint64_t kThrew = ~0ull, kRethrow = ~0ull - 1;
    Context& ctx = *f->ctx;
    f->instr_pc = pc;
    Value r;
    try {
        r = fn(ctx);
    } catch (...) {
        g_pending_exc = std::current_exception();
        return kRethrow;
    }
    if (__builtin_expect(ctx.has_exception(), 0)) { f->acc = Value(); return kThrew; }
    const uint64_t bits = std::bit_cast<uint64_t>(r);
    return bits >= kRethrow ? kRethrow - 1 : bits;
}
// [[HasProperty]] for an ordinary object with no descriptors and a chain of ordinary objects or arrays, cached by (shape, prototype, key): what it
// answered holds while no prototype has changed (Object::proto_epoch; shapes are immortal, and a prototype that dies moves the epoch). False when
// the object or the key is not of that kind (an index, a private name); `r` is the answer otherwise. None of it can run script.
inline bool has_property_cached(Object* obj, const String* ks, bool& r) {
    const std::string& name = ks->str();
    if (obj->get_type() != Object::ObjectType::Ordinary || obj->has_any_descriptor_override() || name.empty() || name[0] == '#' || (name[0] >= '0' && name[0] <= '9'))
        return false;
    struct InEntry { Shape* shape; Object* proto; uint64_t epoch; size_t hash; std::string key; bool result; };
    static thread_local InEntry in_cache[256];
    Shape* sh = obj->get_shape();
    if (!sh) return false;
    const size_t h = ks->hash();
    InEntry& e = in_cache[(h ^ (reinterpret_cast<uintptr_t>(sh) >> 4)) & 255];
    if (e.shape == sh && e.proto == obj->get_prototype_raw() && e.epoch == Object::proto_epoch() && e.hash == h && e.key == name) { r = e.result; return true; }
    for (Object* p = obj->get_prototype_raw(); p; p = p->get_prototype_raw())
        if (p->get_type() != Object::ObjectType::Ordinary && p->get_type() != Object::ObjectType::Array) return false;
    const uint64_t ep = Object::proto_epoch();
    r = obj->has_property(name);
    if (Object::proto_epoch() == ep) { e.shape = sh; e.proto = obj->get_prototype_raw(); e.epoch = ep; e.hash = h; e.key = name; e.result = r; }
    return true;
}
inline QUANTA_JIT_ABI uint64_t helper_rt_binary(VM::Frame* f, uint64_t l, uint64_t r, uint64_t meta) noexcept {
    static const bool check = std::getenv("QX_RT_CHECK") != nullptr;
    if (check) {
        Context& ctx = *f->ctx;
        const Value lv = std::bit_cast<Value>(l), rv = std::bit_cast<Value>(r);
        const Value res = VM::binary_slow(ctx, static_cast<BinaryExpression::Operator>(meta & 0xFF), lv, rv);
        std::fprintf(stderr, "[rt] op=%u l=%016llx r=%016llx -> %016llx\n", unsigned(meta & 0xFF), (unsigned long long)l, (unsigned long long)r, (unsigned long long)std::bit_cast<uint64_t>(res));
    }
    // Strict (in)equality of two objects cannot throw or run script: answered here, without the runtime wrapper.
    const auto bop = static_cast<BinaryExpression::Operator>(meta & 0xFF);
    if (bop == BinaryExpression::Operator::STRICT_EQUAL || bop == BinaryExpression::Operator::STRICT_NOT_EQUAL) {
        const Value lv = std::bit_cast<Value>(l), rv = std::bit_cast<Value>(r);
        // Two objects (or functions) are equal when they are the same one; no number or string content is looked at.
        if (lv.is_object_like() && rv.is_object_like()) {
            const bool eq = l == r;
            return std::bit_cast<uint64_t>(Value(bop == BinaryExpression::Operator::STRICT_EQUAL ? eq : !eq));
        }
    }
    if (bop == BinaryExpression::Operator::EQUAL || bop == BinaryExpression::Operator::NOT_EQUAL) {
        // Loose (in)equality where no conversion happens: two objects are equal when they are the same one, and an object is never equal to null
        // or undefined (IsLooselyEqual steps 1 and 2; nothing here is an [[IsHTMLDDA]] object).
        const Value lv = std::bit_cast<Value>(l), rv = std::bit_cast<Value>(r);
        const bool lo = lv.is_object_like(), ro = rv.is_object_like();
        if ((lo && ro) || (lo && rv.is_nullish()) || (ro && lv.is_nullish())) {
            const bool eq = l == r;
            return std::bit_cast<uint64_t>(Value(bop == BinaryExpression::Operator::EQUAL ? eq : !eq));
        }
    }
    if (Value quick; VM::binary_primitive_quick(bop, std::bit_cast<Value>(l), std::bit_cast<Value>(r), quick)) return std::bit_cast<uint64_t>(quick);
    if (bop == BinaryExpression::Operator::INSTANCEOF) {
        // The common `instanceof` (an object, an unbound function, no Proxy, no Symbol.hasInstance anywhere): a walk up the prototype chain, as the interpreter's handler does it.
        bool res;
        if (instanceof_quick(std::bit_cast<Value>(l), std::bit_cast<Value>(r), res)) return std::bit_cast<uint64_t>(Value(res));
    }
    {
        using BO = BinaryExpression::Operator;
        const Value lv = std::bit_cast<Value>(l), rv = std::bit_cast<Value>(r);
        // `key in object` for a string key and an object that is no proxy: [[HasProperty]] with the key as it stands (what the generic path computes, without
        // turning the key into a primitive and a copy first). A proxy further up the chain can still run script: inside the wrapper.
        if (bop == BO::IN && lv.is_string() && (rv.is_object() || rv.is_function())) {
            Object* obj = rv.is_function() ? static_cast<Object*>(rv.as_function()) : rv.as_object();
            if (obj->get_type() != Object::ObjectType::Proxy) {
                const String* ks = lv.as_string();
                const std::string& name = ks->str();
                if (bool r; has_property_cached(obj, ks, r)) return std::bit_cast<uint64_t>(Value(r));
                return rt_run(f, static_cast<uint32_t>(meta >> 8), [&](Context&) { return Value(obj->has_property(name)); });
            }
        }
        // Bitwise operators on numbers, booleans, null and undefined (ToInt32 cannot run script for those).
        if (bop == BO::BITWISE_AND || bop == BO::BITWISE_OR || bop == BO::BITWISE_XOR || bop == BO::LEFT_SHIFT || bop == BO::RIGHT_SHIFT || bop == BO::UNSIGNED_RIGHT_SHIFT) {
            auto number = [](const Value& v, double& n) {
                if (v.is_number()) n = v.as_number();
                else if (v.is_boolean()) n = v.as_boolean() ? 1.0 : 0.0;
                else if (v.is_null()) n = 0.0;
                else if (v.is_undefined()) n = std::numeric_limits<double>::quiet_NaN();
                else return false;
                return true;
            };
            double a, b;
            if (number(lv, a) && number(rv, b)) {
                const int32_t x = js_to_int32(a);
                const uint32_t sh = js_to_uint32(b) & 31;
                double res;
                switch (bop) {
                case BO::BITWISE_AND: res = static_cast<double>(x & static_cast<int32_t>(js_to_int32(b))); break;
                case BO::BITWISE_OR: res = static_cast<double>(x | static_cast<int32_t>(js_to_int32(b))); break;
                case BO::BITWISE_XOR: res = static_cast<double>(x ^ static_cast<int32_t>(js_to_int32(b))); break;
                case BO::LEFT_SHIFT: res = static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(x) << sh)); break;
                case BO::RIGHT_SHIFT: res = static_cast<double>(x >> sh); break;
                default: res = static_cast<double>(static_cast<uint32_t>(x) >> sh); break;
                }
                return std::bit_cast<uint64_t>(Value(res));
            }
        }
    }
    return rt_run(f, static_cast<uint32_t>(meta >> 8), [&](Context& ctx) {
        return VM::binary_slow(ctx, bop, std::bit_cast<Value>(l), std::bit_cast<Value>(r));
    });
}
// Two strings compared for (strict) equality, asked straight from the unit once it has seen both tags: no conversion can run script or throw.
inline QUANTA_JIT_ABI uint64_t helper_str_equal(uint64_t l, uint64_t r, uint64_t want) noexcept {
    const String* a = std::bit_cast<Value>(l).as_string();
    const String* b = std::bit_cast<Value>(r).as_string();
    // (Two atoms are the same text only as the same cell: string literals are atoms.)
    const bool eq = a == b || (!(a->interned() && b->interned() && !Engine::multi_heap()) && a->str() == b->str());
    return std::bit_cast<uint64_t>(Value(eq == (want != 0)));
}
// Two strings joined, asked straight from the unit: 0 when the result would be too long (the generic path throws the RangeError).
inline QUANTA_JIT_ABI uint64_t helper_str_concat(uint64_t l, uint64_t r) noexcept {
    String* a = std::bit_cast<Value>(l).as_string();
    String* b = std::bit_cast<Value>(r).as_string();
    if (a->byte_size() + b->byte_size() > String::kMaxBytes) return 0;
    return std::bit_cast<uint64_t>(Value(String::make_concat(a, b)));
}
// The unary operators the unit has no numbers for (kRtUnary; imm is the root pc above the kind): -x, +x, the numeric conversion, a template literal's piece.
// As the interpreter's handlers do them.
inline QUANTA_JIT_ABI uint64_t helper_rt_unary(VM::Frame* f, uint64_t v, uint64_t, uint64_t meta) noexcept {
    const Value x = std::bit_cast<Value>(v);
    const uint32_t kind = static_cast<uint32_t>(meta & 0xFF);
    if (kind == 0 && x.is_number()) return std::bit_cast<uint64_t>(x.unary_minus());
    if (kind == 3 && x.is_string()) return v;
    return rt_run(f, static_cast<uint32_t>(meta >> 8), [&](Context& ctx) -> Value {
        switch (kind) {
        case 0: {
            Value a = x;
            if (a.is_object() || a.is_function()) { a = UnaryExpression::to_numeric(ctx, a); if (ctx.has_exception()) return Value(); }
            return a.unary_minus();
        }
        case 1: {
            if (x.is_object() || x.is_function()) {
                Value a = UnaryExpression::to_numeric(ctx, x);
                if (ctx.has_exception()) return Value();
                if (a.is_bigint()) { ctx.throw_type_error("Cannot convert a BigInt value to a number"); return Value(); }
                return a;
            }
            return x.unary_plus();
        }
        case 2: return UnaryExpression::to_numeric(ctx, x);
        default: return Value(TemplateLiteral::stringify_element(ctx, x));
        }
    });
}
// Op::SetFunctionNameIfUnnamed, as h_gen_SetFunctionNameIfUnnamed does it: the value back, named when it is a function with no name.
// SetFunctionNameIfUnnamed folded into the closure before it (K::NewClosure with a desc), for one the helper made: the name taken as helper_rt_setfnname
// takes it from a closure with no descriptor map. 0 (the unit leaves, and the instruction runs again) for anything else.
inline QUANTA_JIT_ABI uint64_t helper_closure_take_name(uint64_t v, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value fv = std::bit_cast<Value>(v);
    if (!fv.is_function()) return 0;
    Function* fn = fv.as_function();
    const std::string& cur = fn->get_name();
    if (!cur.empty() && cur != "<arrow>") return v;
    return fn->set_name_plain(*d->name) ? v : 0;
}
inline QUANTA_JIT_ABI uint64_t helper_rt_setfnname(VM::Frame* f, uint64_t v, uint64_t, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value fv = std::bit_cast<Value>(v);
    if (!fv.is_function()) return v;
    Function* fn = fv.as_function();
    // (A closure of the executable this site has named before: its declaration site holds the name already.)
    if (d->named_exe && fn->get_name().empty() && fn->take_decl_site_name(d->named_exe)) return v;
    const std::string& cur = fn->get_name();
    if (!cur.empty() && cur != "<arrow>") return v;
    if (fn->set_name_plain(*d->name)) {
        if (const auto* exe = fn->get_executable().get(); exe && exe->name == *d->name) const_cast<JitCode::OptUnit::RtDesc*>(d)->named_exe = exe;
        return v;
    }
    return rt_run(f, d->pc, [&](Context&) -> Value {
        fn->set_name(*d->name);
        return fv;
    });
}
// Op::DefineOwn of a literal the unit has no final shape for, as h_gen_DefineOwn does it.
inline QUANTA_JIT_ABI uint64_t helper_rt_defineown(VM::Frame* f, uint64_t obj_bits, uint64_t v, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    return rt_run(f, d->pc, [&](Context&) -> Value {
        VM::define_own_cached(VM::as_object_like(std::bit_cast<Value>(obj_bits)), *d->name, std::bit_cast<Value>(v), d->slot);
        return Value();
    });
}
// A string a unit walks by byte (K::StrLen, K::StrElem) that is made of pieces, or whose bytes have not been looked at: flattened and looked at. 1 when
// it is now flat and all single bytes. (Flattening writes the string's own buffer: nothing on the heap moves or is collected.)
// The tagged one-character string of byte `c` (below 128), made if it has not been: 0 when it cannot be had.
inline QUANTA_JIT_ABI uint64_t helper_single_char(uint64_t c) noexcept {
    const String* s = String::single_char(static_cast<unsigned char>(c));
    return s ? std::bit_cast<uint64_t>(Value(const_cast<String*>(s))) : 0;
}
inline QUANTA_JIT_ABI uint64_t helper_str_prepare(const String* s) noexcept {
    (void)s->str();         // (flattens a string made of pieces, and only such a one)
    return s->is_ascii() ? 1 : 0;
}
inline QUANTA_JIT_ABI uint64_t helper_rt_typeof(VM::Frame* f, uint64_t v, uint64_t, uint64_t) noexcept {
    (void)f;   // typeof cannot throw or run script
    return std::bit_cast<uint64_t>(std::bit_cast<Value>(v).typeof_op());
}
// (Out of line, like helper_rt_getkeyed_slow: the runtime wrapper would lengthen every call's prologue.)
[[gnu::noinline]] inline uint64_t helper_rt_getnamed_slow(VM::Frame* f, uint64_t recv, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value rv = std::bit_cast<Value>(recv);
    const bool rooted = d->owner && (d->owner != f->owner || f->feedback_rooted);
    return rt_run(f, d->pc, [&](Context& ctx) {
        Value r = VM::get_named(ctx, rv, *d->name, d->slot, d->owner, rooted);
        // The shared cache is filled from here too (as the interpreter's read does): a site only units run would miss it for good.
        if (const FeedbackBody* fb = d->slot->peek(); fb && (fb->mega || fb->proto_mega) && rv.is_object_like() && !ctx.has_exception())
            VM::mega_learn(rv.is_function() ? static_cast<Object*>(rv.as_function()) : rv.as_object(), d->name);
        return r;
    });
}
inline QUANTA_JIT_ABI uint64_t helper_rt_getnamed(VM::Frame* f, uint64_t recv, uint64_t, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    // What the interpreter's read handler answers from the site's cache before it asks the general path.
    const Value rv = std::bit_cast<Value>(recv);
    if (d->is_length && rv.is_string()) return std::bit_cast<uint64_t>(Value(static_cast<double>(rv.as_string()->utf16_length())));
    // An array's length (what get_named answers first, and what the site learns there: a unit built before it had learned it reads it here).
    if (d->is_length && rv.is_object()) {
        Object* o = rv.as_object();
        if (o->get_type() == Object::ObjectType::Array && o->has_only_dense_elements()) {
            if (const FeedbackBody* fb = d->slot->peek(); !fb || !fb->array_length) d->slot->ensure().array_length = true;
            return std::bit_cast<uint64_t>(Value(static_cast<double>(o->element_count())));
        }
        // Any other array (one with holes, `new Array(n)`): the length in its header, unless defineProperty gave it a descriptor (Object::get_length).
        if (o->get_type() == Object::ObjectType::Array && !o->has_any_descriptor_override())
            return std::bit_cast<uint64_t>(Value(static_cast<double>(o->get_length())));
    }
    // A method read from String.prototype, from what the site has learned (the interpreter's read handler asks this first too).
    if (rv.is_string()) {
        if (const FeedbackBody* fb = d->slot->peek(); fb && fb->prim_valid() && !fb->prim_is_getter() && fb->prim_desc_epoch() == Object::descriptor_epoch() &&
            fb->prim_proto() == Context::primitive_prototype(Context::PrimitiveKind::String))
            return std::bit_cast<uint64_t>(fb->prim_value());
    }
    // `F.prototype` of a function whose prototype is the field (what the interpreter's read handler answers first): no name checks, no descriptor walk.
    if (d->is_prototype && rv.is_function() && rv.as_function()->has_plain_prototype()) return std::bit_cast<uint64_t>(rv.as_function()->constructor_prototype());
    if (rv.is_object_like()) {
        Object* obj = rv.is_function() ? static_cast<Object*>(rv.as_function()) : rv.as_object();
        if (const FeedbackBody* fb = d->slot->peek()) {
            // A site that has seen too many shapes is answered from the shared cache first: its own entries are a handful of the shapes it meets, and walking
            // them (and its prototype entries) before the probe was most of what such a read cost.
            if (fb->mega) {
                Value shared;
                if (VM::mega_probe(obj, d->name, shared)) return std::bit_cast<uint64_t>(shared);
            }
            const uint64_t word = obj->raw_shape_word();
            // (An object with descriptors of its own, none of them for this name, reads it as one without: the map's summary answers a miss from the name's ends.)
            if (!obj->has_any_descriptor_override() || (config().desc_miss_read && !obj->find_descriptor_override(*d->name))) {
                for (uint8_t k = 0; k < fb->count; k++) {
                    const FeedbackSlot::Entry& e = fb->entries[k];
                    if (e.word == word && !e.is_accessor) return std::bit_cast<uint64_t>(*obj->shape_slot_for_cached_index(e.slot_index));
                }
                Value out;
                if (VM::inherited_data_entry(*fb, obj, out)) return std::bit_cast<uint64_t>(out);
                // A property the site has found nowhere on the chain (an optional field): undefined while the chain stands.
                if (fb->proto_count && !fb->proto_mega) {
                    const Object* proto0 = obj->get_prototype_raw();
                    for (uint8_t k = 0; k < fb->proto_count; k++) {
                        const FeedbackSlot::ProtoEntry& pe = fb->proto_entries[k];
                        if (pe.absent && pe.receiver_word == word && pe.prototype == proto0 && pe.proto_epoch == Object::proto_epoch())
                            return std::bit_cast<uint64_t>(Value());
                    }
                }
            }
        }
        // An arguments object keeps its length as an ordinary own data property in its descriptor map: read it there.
        if (d->is_length && obj->get_type() == Object::ObjectType::Arguments) {
            static const std::string kLength("length");
            if (const PropertyDescriptor* p = obj->find_descriptor_override(kLength); p && p->is_data_descriptor() && p->has_value())
                return std::bit_cast<uint64_t>(p->get_value());
        }
        if (d->is_length && obj->get_type() == Object::ObjectType::TypedArray && VM::typed_length_ok(obj))
            return std::bit_cast<uint64_t>(Value(static_cast<double>(static_cast<TypedArrayBase*>(obj)->length())));
        // A site that has seen too many shapes: the cache all such sites share.
        Value shared;
        if (d->slot->peek() && d->slot->peek()->mega && VM::mega_probe(obj, d->name, shared)) return std::bit_cast<uint64_t>(shared);
    }
    // A site the optimized code reaches before the interpreter ever did still learns here. The owner is the running frame's own, or an inlined callee's, which the unit keeps
    // alive (jit_trace marks it, and with it the executable whose feedback this site is in), so what the site learns is traced.
    return helper_rt_getnamed_slow(f, recv, desc);
}
[[gnu::noinline]] inline uint64_t helper_rt_setnamed_slow(VM::Frame* f, uint64_t recv, uint64_t val, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const bool rooted = d->owner && (d->owner != f->owner || f->feedback_rooted);
    return rt_run(f, d->pc, [&](Context& ctx) { VM::set_named(ctx, std::bit_cast<Value>(recv), *d->name, std::bit_cast<Value>(val), d->slot, d->owner, rooted); return Value(); });
}
inline QUANTA_JIT_ABI uint64_t helper_rt_setnamed(VM::Frame* f, uint64_t recv, uint64_t val, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    // What VM::set_named answers from the site's cache before it asks anything else (an own data slot, or the property-adding transition the site has seen), for an
    // ordinary object: no frame bookkeeping, no exception wrapper.
    if (const Value rv = std::bit_cast<Value>(recv); rv.is_object()) {
        Object* obj = rv.as_object();
        // The store this site made last time: the same shape, prototype and epoch, an object with nothing special about it.
        if (obj->get_shape() == d->t_from && d->t_from && static_cast<uint8_t>(obj->get_type()) == d->t_type && !obj->has_any_descriptor_override() && obj->is_extensible() &&
            obj->get_prototype_raw() == d->t_proto && Object::proto_epoch() == d->t_epoch) {
            const Value v = std::bit_cast<Value>(val);
            VM::write_barrier_for(obj, v);
            obj->add_shape_property_cached(*d->name, v, d->t_to);
            return std::bit_cast<uint64_t>(Value());
        }
        const FeedbackBody* fb = d->slot->peek();
        if (fb && !fb->mega && obj->get_type() != Object::ObjectType::Custom && VM::shape_fast_path_ok(obj->get_type())) {
            const Value v = std::bit_cast<Value>(val);
            Shape* shape = obj->get_shape();
            if (!obj->has_any_descriptor_override()) {
                for (uint8_t i = 0; i < fb->count; i++) {
                    if (fb->entries[i].shape() != shape) continue;
                    if (!fb->entries[i].is_accessor) {
                        if (Value* slot = obj->get_shape_slot_unchecked(fb->entries[i].slot_index)) {
                            VM::write_barrier_for(obj, v);
                            obj->note_slot_store(slot, v);
                            *slot = v;
                            return std::bit_cast<uint64_t>(Value());
                        }
                    }
                    break;
                }
            }
            if (!fb->transition_mega && !obj->has_descriptor_override(*d->name) && obj->is_extensible()) {
                Object* proto0 = obj->get_prototype_raw();
                const uint64_t epoch = Object::proto_epoch();
                for (uint8_t i = 0; i < fb->transition_count; i++) {
                    const auto& te = fb->transitions[i];
                    if (te.from_shape == shape && te.prototype == proto0 && te.proto_epoch == epoch) {
                        VM::write_barrier_for(obj, v);
                        obj->add_shape_property_cached(*d->name, v, te.to_shape);
                        auto* wd = const_cast<JitCode::OptUnit::RtDesc*>(d);
                        wd->t_from = shape; wd->t_to = te.to_shape; wd->t_proto = proto0; wd->t_epoch = epoch; wd->t_type = static_cast<uint8_t>(obj->get_type());
                        return std::bit_cast<uint64_t>(Value());
                    }
                }
            }
        }
        // A site that has seen more shapes than it holds: the caches every site shares. An own data slot the read cache knows (a
        // receiver with no descriptor map has the shape's default attributes, writable among them), or the property-adding
        // transition some spent site learned for this shape, name and prototype in this epoch (VM::set_named learns both).
        if (obj->get_type() == Object::ObjectType::Ordinary && !obj->has_any_descriptor_override()) {
            if (Shape* shape = obj->get_shape()) {
                const Value v = std::bit_cast<Value>(val);
                const VM::MegaEntry& e = VM::mega_entry(shape, d->name, obj->get_prototype_raw());
                if (e.kind == VM::MegaEntry::Own && e.shape == shape && e.name == d->name && e.generation == Collector::sweep_generation()) {
                    if (Value* slot = obj->get_shape_slot_unchecked(e.slot)) {
                        VM::write_barrier_for(obj, v);
                        obj->note_slot_store(slot, v);
                        *slot = v;
                        return std::bit_cast<uint64_t>(Value());
                    }
                }
                if (fb && fb->transition_mega) {
                    if (Shape* to = VM::mega_transition_probe(obj, d->name)) {
                        VM::write_barrier_for(obj, v);
                        obj->add_shape_property_cached(*d->name, v, to);
                        return std::bit_cast<uint64_t>(Value());
                    }
                }
            }
        }
    }
    return helper_rt_setnamed_slow(f, recv, val, desc);
}
// super.name in an inlined method (its frame would have run Op::GetSuper with the method's home object and `this`).
inline QUANTA_JIT_ABI uint64_t helper_rt_getsuper(VM::Frame* f, uint64_t thisv, uint64_t fnv, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value tv = std::bit_cast<Value>(thisv);
    const Value fv = std::bit_cast<Value>(fnv);
    return rt_run(f, d->pc, [&](Context& ctx) {
        Object* home = fv.is_function() ? fv.as_function()->class_slots().home_object : nullptr;
        return super_get_on(ctx, home ? home->get_prototype() : nullptr, *d->name, &tv);
    });
}
// h_gen_GetKeyed as a function of values, in its order.
// Where a key's entry sits in a site's table; the generated code computes the same.
inline uint32_t keyed_way_index(uint64_t q1, uint64_t q2, uint32_t len) noexcept {
    uint64_t h = ((q2 >> 3) ^ q1) + len;
    h ^= h >> 32; h ^= h >> 16; h ^= h >> 8;
    return static_cast<uint32_t>(h) & (JitCode::OptUnit::RtDesc::kKeyWays - 1);
}
// An entry of the site's machine-code cache for this (ordinary object's shape, key) pair. A site that keeps meeting new pairs stops learning.
[[gnu::noinline]] inline void keyed_way_learn(const JitCode::OptUnit::RtDesc* cd, Object* obj, const std::string& key, uint32_t slot_index) noexcept {
    auto* d = const_cast<JitCode::OptUnit::RtDesc*>(cd);
    if (key.empty() || key.size() > 16 || !keyic_layout().on) return;
    const uint64_t word = obj->raw_shape_word();
    uint64_t q1, q2;
    keyed_key_words(key.data(), key.size(), q1, q2);
    const uint32_t len = static_cast<uint32_t>(key.size());
    const bool first = !d->kh;
    if (first) d->kh = new JitCode::OptUnit::RtDesc::KeyWay[d->kKeyWays + 1]();
    auto& w = d->kh[first ? d->kKeyWays : keyed_way_index(q1, q2, len)];
    if (w.shape == word && w.len == len && w.q1 == q1 && w.q2 == q2) return;
    d->kh_fills++;
    w.shape = 0;
    w.len = len;
    w.q1 = q1;
    w.q2 = q2;
    w.slot = slot_index;
    w.shape = word;
}
// (Kept out of line: its runtime wrapper and string work would give the fast paths above a long prologue at every call.)
[[gnu::noinline]] inline uint64_t helper_rt_getkeyed_slow(VM::Frame* f, uint64_t recv_bits, uint64_t key_bits, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value recv = std::bit_cast<Value>(recv_bits), key = std::bit_cast<Value>(key_bits);
    return rt_run(f, d->pc, [&](Context& ctx) -> Value {
        if (recv.is_null() || recv.is_undefined()) {
            std::string message = std::string("Cannot read properties of ") + (recv.is_null() ? "null" : "undefined");
            if (key.is_string() || key.is_number()) message += " (reading '" + key.to_string() + "')";
            ctx.throw_type_error(message);
            return Value();
        }
        uint32_t i;
        if (array_index_key(key, i)) {
            if (Object* host = as_object_like(recv); host && is_host_object(host)) return host->get_element(i);
        }
        const bool rooted = d->owner && (d->owner != f->owner || f->feedback_rooted);
        if (key.is_string()) return get_keyed(ctx, recv, key.as_string()->str(), d->kf, d->owner, rooted);
        if (key.is_symbol()) return get_keyed(ctx, recv, key.as_symbol()->property_key(), d->kf, d->owner, rooted);
        std::string name = key.to_property_key();
        if (ctx.has_exception()) return Value();
        return get_keyed(ctx, recv, name, d->kf, d->owner, rooted);
    });
}
inline QUANTA_JIT_ABI uint64_t helper_rt_getkeyed(VM::Frame* f, uint64_t recv_bits, uint64_t key_bits, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value recv = std::bit_cast<Value>(recv_bits), key = std::bit_cast<Value>(key_bits);
    uint32_t index;
    Object* dense;
    TypedArrayBase* typed;
    // (The plain element reads cannot throw or run script: answered without the runtime wrapper.)
    if (array_index_key(key, index)) {
        if (dense_element_slot(recv, index, dense) || plain_element_slot(recv, index, dense)) return std::bit_cast<uint64_t>(dense->get_element_unchecked(index));
        // An index at or past the end of a dense array with a plain length, nothing of any index on its prototypes: undefined.
        if (config().keyed_own && recv.is_object()) {
            Object* arr = recv.as_object();
            if (arr->get_type() == Object::ObjectType::Array && arr->has_only_dense_elements() && arr->has_plain_array_length() &&
                index >= arr->element_count() && static_cast<double>(arr->get_length()) == static_cast<double>(arr->element_count()) && arr->proto_chain_has_no_indices())
                return std::bit_cast<uint64_t>(Value());
        }
        if (typed_element_slot(recv, index, typed)) return std::bit_cast<uint64_t>(typed->get_element_unchecked(index));
        if (recv.is_string() && recv.as_string()->is_ascii() && index < recv.as_string()->str().size())
            return std::bit_cast<uint64_t>(Value(String::single_char(static_cast<unsigned char>(recv.as_string()->str()[index]))));
    } else if (key.is_string() && (recv.is_object() || recv.is_function())) {
        // An own data property the site's cache knows (get_keyed's first answer): read without the runtime wrapper, which a read that cannot throw does not need.
        Object* obj = recv.is_function() ? static_cast<Object*>(recv.as_function()) : recv.as_object();
        const String* ks = key.as_string();
        const std::string& name = ks->str();
        uint64_t fq1 = 0, fq2 = 0;
        const bool fn_memo = config().fn_key_memo && recv.is_function() && !name.empty() && name.size() <= 16;
        if (fn_memo) {
            keyed_key_words(name.data(), name.size(), fq1, fq2);
            const auto& m = d->fm;
            if (m.obj == obj && m.q1 == fq1 && m.q2 == fq2 && m.len == name.size() && m.word == obj->raw_shape_word() && m.desc_epoch == Object::descriptor_epoch() &&
                (!m.holder || (m.proto_epoch == Object::proto_epoch() && m.proto == obj->get_prototype())))
                if (const Value* slot = static_cast<const Object*>(m.holder ? m.holder : m.obj)->get_shape_slot_unchecked(m.slot)) return std::bit_cast<uint64_t>(*slot);
        }
        auto fn_memo_fill = [&](const Object* holder, uint32_t slot, uint64_t pepoch) {
            if (!fn_memo) return;
            const_cast<JitCode::OptUnit::RtDesc*>(d)->fm = {obj, holder, holder ? obj->get_prototype() : nullptr, obj->raw_shape_word(), Object::descriptor_epoch(), pepoch, fq1, fq2, static_cast<uint32_t>(name.size()), slot};
        };
        // A typed array's `length` while the prototype's getter is the original (get_named's own case), and a function's own data property that the
        // site's GetNamed cache for the key has learned (`String["fromCharCode"]`): what get_keyed would answer, without the runtime wrapper.
        if (config().keyed_more) {
            if (obj->get_type() == Object::ObjectType::TypedArray && name.size() == 6 && name == "length" && typed_length_ok(obj))
                return std::bit_cast<uint64_t>(Value(static_cast<double>(static_cast<TypedArrayBase*>(obj)->length())));
            // An array's `length` (its own, always a plain data property), and a function's own data property kept in its shape.
            if (config().keyed_own && obj->get_type() == Object::ObjectType::Array && name.size() == 6 && name == "length" && obj->has_plain_array_length())
                return std::bit_cast<uint64_t>(Value(static_cast<double>(obj->get_length())));
            if (config().keyed_own && obj->get_type() == Object::ObjectType::Function) {
                Value v;
                if (obj->try_read_function_own_data_slot(name, v)) {
                    if (fn_memo) if (const int32_t idx = obj->get_shape()->find_data_slot(name); idx >= 0) fn_memo_fill(nullptr, static_cast<uint32_t>(idx), 0);
                    return std::bit_cast<uint64_t>(v);
                }
            }
            if (obj->get_type() == Object::ObjectType::Function && !obj->has_any_descriptor_override() && obj->get_shape() && d->kf &&
                !d->kf->named_reads.empty() && d->owner && (d->owner != f->owner || f->feedback_rooted) && function_proto_read_cacheable(name)) {
                for (const auto& r : d->kf->named_reads) {
                    if (r->key != name) continue;
                    const FeedbackBody* nb = r->slot.peek();
                    if (!nb || nb->mega) break;
                    for (uint8_t i = 0; i < nb->count; i++) {
                        if (nb->entries[i].shape() != obj->get_shape()) continue;
                        if (!nb->entries[i].is_accessor)
                            if (const Value* slot = obj->get_shape_slot_unchecked(nb->entries[i].slot_index)) return std::bit_cast<uint64_t>(*slot);
                        break;
                    }
                    break;
                }
            }
        }
        if (d->kf && !d->kf->mega && shape_fast_path_ok(obj->get_type()) && !obj->has_descriptor_override(name))
            if (KeyedFeedback::Entry* e = find_keyed_entry_hashed(d->kf, obj->get_shape(), name, ks->hash()))
                if (const Value* slot = obj->get_shape_slot_unchecked(e->slot_index)) {
                    if (d->kh_fills < 256 && recv.is_object() && obj->get_type() == Object::ObjectType::Ordinary && !obj->has_any_descriptor_override()) keyed_way_learn(d, obj, name, e->slot_index);
                    return std::bit_cast<uint64_t>(*slot);
                }
        // A site that has seen more (shape, key) pairs than it keeps (a table of handlers looked up by name): an own data property is read from the
        // shape, which cannot run script either.
        if (d->kf && d->kf->mega && obj->get_type() == Object::ObjectType::Ordinary && !obj->has_any_descriptor_override()) {
            if (d->kh_fills < 256 && recv.is_object())
                if (const Shape* sh = obj->get_shape(); sh && !name.empty() && name.size() <= 16)
                    if (const int32_t idx = sh->find_data_slot(name); idx >= 0 && obj->get_shape_slot_unchecked(static_cast<uint32_t>(idx)))
                        keyed_way_learn(d, obj, name, static_cast<uint32_t>(idx));
            Value v;
            if (obj->try_read_own_data_slot(name, v)) return std::bit_cast<uint64_t>(v);
        }
        // An inherited data property this site has read before under this key (the GetNamed cache get_keyed keeps for it): get_named's prototype entry, its
        // own checks (the receiver's shape and type in one word, its prototype, the chain's epoch, nothing of the receiver's own over the key).
        if (d->kf && !d->kf->named_reads.empty() && d->owner && (d->owner != f->owner || f->feedback_rooted)) {
            for (const auto& r : d->kf->named_reads) {
                if (r->key != name) continue;
                const FeedbackBody* nb = r->slot.peek();
                if (!nb || nb->proto_mega || obj->has_descriptor_override(name)) break;
                const uint64_t word = obj->raw_shape_word();
                Object* proto0 = obj->get_prototype();
                const uint64_t epoch = Object::proto_epoch();
                for (uint8_t i = 0; i < nb->proto_count; i++) {
                    const auto& pe = nb->proto_entries[i];
                    if (pe.receiver_word != word || pe.prototype != proto0 || pe.proto_epoch != epoch) continue;
                    if (pe.is_getter || pe.is_setter) break;
                    if (pe.absent) return std::bit_cast<uint64_t>(Value());
                    if (pe.from_descriptor) {
                        if (pe.desc_epoch == Object::descriptor_epoch()) return std::bit_cast<uint64_t>(pe.cached_value);
                        break;
                    }
                    if (const Value* slot = pe.holder->get_shape_slot_unchecked(pe.slot_index)) {
                        fn_memo_fill(pe.holder, pe.slot_index, epoch);
                        return std::bit_cast<uint64_t>(*slot);
                    }
                    break;
                }
                break;
            }
        }
    } else if (key.is_symbol() && recv.is_object() && config().keyed_own && recv.as_object()->get_type() == Object::ObjectType::Ordinary) {
        // An ordinary object's own data property under a symbol, kept in its shape as a string-keyed one is: read without the runtime wrapper.
        Value v;
        if (recv.as_object()->try_read_own_data_slot(key.as_symbol()->property_key(), v)) return std::bit_cast<uint64_t>(v);
    } else if (key.is_string() && recv.is_string() && config().keyed_more) {
        // A string's `length`, and a method of String.prototype the site's GetNamed cache for the key holds (get_primitive_named's own cache).
        const std::string& name = key.as_string()->str();
        if (name.size() == 6 && name == "length") return std::bit_cast<uint64_t>(Value(static_cast<double>(recv.as_string()->utf16_length())));
        if (d->kf && !d->kf->named_reads.empty() && d->owner && (d->owner != f->owner || f->feedback_rooted)) {
            for (const auto& r : d->kf->named_reads) {
                if (r->key != name) continue;
                const FeedbackBody* nb = r->slot.peek();
                if (nb && nb->prim_valid() && !nb->prim_is_getter() && nb->prim_proto() == Context::primitive_prototype(Context::PrimitiveKind::String) &&
                    nb->prim_desc_epoch() == Object::descriptor_epoch())
                    return std::bit_cast<uint64_t>(nb->prim_value());
                break;
            }
        }
    }
    return helper_rt_getkeyed_slow(f, recv_bits, key_bits, desc);
}
inline QUANTA_JIT_ABI uint64_t helper_rt_regexp(VM::Frame* f, uint64_t, uint64_t, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    return rt_run(f, d->pc, [&](Context& ctx) { return create_regexp_literal(ctx, *d->name, *d->flags); });
}

// Op::CreateObject, as the interpreter's handler does it.
inline QUANTA_JIT_ABI uint64_t helper_rt_newobject(VM::Frame* f, uint64_t, uint64_t, uint64_t slot_hint) noexcept {
    Object* obj;
    if (slot_hint <= 4) {
        obj = ObjectFactory::create_object_with_slots(static_cast<uint32_t>((slot_hint + 1) & ~1ull)).release();
    } else {
        obj = ObjectFactory::create_object().release();
        obj->reserve_property_slots(static_cast<uint32_t>(slot_hint));
    }
    Engine::fixup_new_object_realm(obj, f->ctx);
    return std::bit_cast<uint64_t>(Value(obj));
}

inline QUANTA_JIT_ABI uint64_t helper_rt_arglength(VM::Frame* f, uint64_t, uint64_t, uint64_t) noexcept {
    return std::bit_cast<uint64_t>(Value(static_cast<double>(f->args.size())));
}

// Op::IteratorClose (mode 0). An array walked by index has nothing to close while the protectors hold: answered here.
inline QUANTA_JIT_ABI uint64_t helper_rt_iterclose(VM::Frame* f, uint64_t it_bits, uint64_t, uint64_t pc) noexcept {
    const Value it = std::bit_cast<Value>(it_bits);
    if (!it.is_object() || Object::array_close_is_noop(it.as_object())) return std::bit_cast<uint64_t>(Value());
    return rt_run(f, static_cast<uint32_t>(pc), [&](Context& ctx) {
        ForOfStatement::iterator_close(ctx, it, /*validate_result=*/true, /*is_pending=*/false, Value());
        return Value();
    });
}

// Op::SetKeyed as h_gen_SetKeyed does it, the value in the frame's accumulator. An own data property or a property-adding transition the site's cache knows
// (set_keyed's first two answers) is written without the runtime wrapper, which a write that cannot throw or run script does not need.
[[gnu::noinline]] inline uint64_t helper_rt_setkeyed_slow(VM::Frame* f, uint64_t recv_bits, uint64_t key_bits, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value recv = std::bit_cast<Value>(recv_bits), key = std::bit_cast<Value>(key_bits);
    const Value v = f->acc;
    return rt_run(f, d->pc, [&](Context& ctx) -> Value {
        if (recv.is_null() || recv.is_undefined()) {
            ctx.throw_type_error(set_on_nullish_message(recv, key.is_object() || key.is_function() ? std::string("[object Object]") : key.to_string()));
            return Value();
        }
        if (key.is_string()) set_keyed(ctx, recv, key.as_string()->str(), v, d->kf, d->owner);
        else if (key.is_symbol()) set_keyed(ctx, recv, key.as_symbol()->property_key(), v, d->kf, d->owner);
        else {
            std::string name = key.to_property_key();
            if (ctx.has_exception()) return Value();
            set_keyed(ctx, recv, name, v, d->kf, d->owner);
        }
        return Value();
    });
}
inline QUANTA_JIT_ABI uint64_t helper_rt_setkeyed(VM::Frame* f, uint64_t recv_bits, uint64_t key_bits, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value recv = std::bit_cast<Value>(recv_bits), key = std::bit_cast<Value>(key_bits);
    const Value v = f->acc;
    uint32_t index;
    Object* dense;
    TypedArrayBase* typed;
    if (array_index_key(key, index)) {
        if (dense_element_store_slot(recv, index, dense) && dense->store_dense_element(index, v)) return std::bit_cast<uint64_t>(Value());
        if (typed_element_slot(recv, index, typed)) { typed->set_element_unchecked(index, v); return std::bit_cast<uint64_t>(Value()); }
    } else if (key.is_string() && (recv.is_object() || recv.is_function()) && d->kf) {
        Object* obj = recv.is_function() ? static_cast<Object*>(recv.as_function()) : recv.as_object();
        const String* ks = key.as_string();
        const std::string& name = ks->str();
        KeyedFeedback* fb = d->kf;
        if (shape_fast_path_ok(obj->get_type()) && !obj->has_descriptor_override(name)) {
            Shape* shape = obj->get_shape();
            if (!fb->mega)
                if (KeyedFeedback::Entry* e = find_keyed_entry_hashed(fb, shape, name, ks->hash()))
                    if (Value* slot = obj->get_shape_slot_unchecked(e->slot_index)) {
                        write_barrier_for(obj, v);
                        obj->note_slot_store(slot, v);
                        *slot = v;
                        return std::bit_cast<uint64_t>(Value());
                    }
            if (!fb->transition_mega && obj->is_extensible()) {
                Object* proto0 = obj->get_prototype_raw();
                const uint64_t epoch = Object::proto_epoch();
                for (uint8_t i = 0; i < fb->transition_count; i++) {
                    const auto& te = fb->transitions[i];
                    if (te.from_shape == shape && te.prototype == proto0 && te.proto_epoch == epoch && te.key == name) {
                        write_barrier_for(obj, v);
                        obj->add_shape_property_cached(name, v, te.to_shape);
                        return std::bit_cast<uint64_t>(Value());
                    }
                }
            }
        }
    }
    return helper_rt_setkeyed_slow(f, recv_bits, key_bits, desc);
}
// Op::FinalizeComputedProperty of an object literal (not a class member, not a method), as two runtime calls: the anonymous function's name (kind 1 only:
// the value, the key as written and, as the third operand in the frame's accumulator, the property key), then the property (the object, the property key, the value).
inline QUANTA_JIT_ABI uint64_t helper_rt_namecomputed(VM::Frame* f, uint64_t value_bits, uint64_t raw_bits, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value v = std::bit_cast<Value>(value_bits), raw = std::bit_cast<Value>(raw_bits);
    const Value key = f->acc;
    return rt_run(f, d->pc, [&](Context& ctx) -> Value {
        VM::name_computed_literal(ctx, v, raw, key);
        return Value();
    });
}
inline QUANTA_JIT_ABI uint64_t helper_rt_fincomputed(VM::Frame* f, uint64_t obj_bits, uint64_t key_bits, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value objv = std::bit_cast<Value>(obj_bits), key = std::bit_cast<Value>(key_bits);
    const Value v = f->acc;
    return rt_run(f, d->pc, [&](Context& ctx) -> Value {
        VM::define_computed_literal(ctx, objv, key, v);
        return Value();
    });
}
// Op::ToPropertyKey (desc t_type 0) and ToPropertyKeyStrict (1) of what is not already a key (the unit answers a string, and a number for the first, in line).
inline QUANTA_JIT_ABI uint64_t helper_rt_topropkey(VM::Frame* f, uint64_t v_bits, uint64_t, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value v = std::bit_cast<Value>(v_bits);
    return rt_run(f, d->pc, [&](Context& ctx) -> Value {
        if (d->t_type == 0) return v.is_string() || v.is_number() ? v : Value(v.to_property_key());
        return v.is_string() ? v : Value(v.to_property_key_strict(ctx));
    });
}
inline const void* const kRtHelpers[] = {reinterpret_cast<const void*>(&helper_rt_binary), reinterpret_cast<const void*>(&helper_rt_typeof),
                                         reinterpret_cast<const void*>(&helper_rt_getnamed), reinterpret_cast<const void*>(&helper_rt_setnamed),
                                         reinterpret_cast<const void*>(&helper_rt_getsuper), reinterpret_cast<const void*>(&helper_rt_getkeyed),
                                         reinterpret_cast<const void*>(&helper_rt_regexp), reinterpret_cast<const void*>(&helper_rt_newobject), reinterpret_cast<const void*>(&helper_rt_arglength),
                                         reinterpret_cast<const void*>(&helper_rt_iterclose), reinterpret_cast<const void*>(&helper_rt_setkeyed),
                                         reinterpret_cast<const void*>(&helper_rt_unary), reinterpret_cast<const void*>(&helper_rt_defineown),
                                         reinterpret_cast<const void*>(&helper_rt_setfnname), reinterpret_cast<const void*>(&helper_rt_fincomputed), reinterpret_cast<const void*>(&helper_rt_namecomputed), reinterpret_cast<const void*>(&helper_rt_topropkey)};

// An inlined `new`: the constructor's object, already of the shape its stores would give it. 0 when the constructor's
// prototype or the fresh object's shape is not what the unit was built for (the caller deoptimizes to run the `new`).
[[gnu::noinline]] inline uint64_t helper_new_object_slow(uint64_t fn_bits, const JitCode::OptUnit::NewDesc* d) noexcept {
    Value fv;
    std::memcpy(&fv, &fn_bits, 8);
    Function* fn = fv.as_function();
    const Value pv = fn->constructor_prototype();
    Object* proto = pv.is_function() ? static_cast<Object*>(pv.as_function()) : pv.is_object() ? pv.as_object() : nullptr;
    if (!d || d->plain) {
        // A constructor of no plan: the object the interpreter's `new` makes, to be given its properties by the body.
        if (!proto) return 0;
        Object* self = fn->new_construct_object(proto);
        bool cell_fields = false;
        if (fn->field_initializers()) {
            // A class's literal fields come on before its body (ctor_generic_ok takes no other kind of class with fields).
            if (!fn->const_fields_class() || !fn->init_const_fields_fast(self)) return 0;
            Object* fields = fn->field_initializers();
            for (uint32_t i = 1; i < static_cast<uint32_t>(fields->get_length()); i += 3)
                { const Value fv2 = fields->get_element_unchecked(i); if (!(fv2.is_number() || fv2.is_boolean() || fv2.is_nullish())) cell_fields = true; }
        }
        if (d && !cell_fields) {
            const size_t n = self->inline_cell_bytes(sizeof(d->tmpl));
            if (n && n % 8 == 0) {
                auto* wd = const_cast<JitCode::OptUnit::NewDesc*>(d);
                std::memcpy(wd->tmpl, static_cast<const void*>(self), n);
                wd->tmpl_bytes = static_cast<uint32_t>(n);
                wd->proto_bits = std::bit_cast<uint64_t>(pv);
                wd->hint = fn->get_construct_slot_hint();
            }
        }
        const Value r(self);
        uint64_t bits;
        std::memcpy(&bits, &r, 8);
        return bits;
    }
    if (proto != d->proto) return 0;
    Object* self = fn->new_construct_object(proto);
    if (self->get_shape() != d->from) return 0;
    self->reserve_property_slots(d->nslots);
    self->adopt_literal_shape(d->to, d->nslots);
    if (d->nslots <= 12) {
        const size_t n = self->inline_cell_bytes(sizeof(d->tmpl));
        if (n && n % 8 == 0) {
            auto* wd = const_cast<JitCode::OptUnit::NewDesc*>(d);
            std::memcpy(wd->tmpl, static_cast<const void*>(self), n);
            wd->tmpl_bytes = static_cast<uint32_t>(n);
            wd->proto_bits = std::bit_cast<uint64_t>(pv);
        }
    }
    const Value r(self);
    uint64_t bits;
    std::memcpy(&bits, &r, 8);
    return bits;
}
// The bindings a chunk's seed plan lays down in a fresh call environment (`bundle_p`: the chunk's EnvBundle), and the plan's layout stamped on it.
inline void seed_call_env(Environment* e, const void* bundle_p) {
    const auto& bundle = *static_cast<const BytecodeChunk::EnvBundle*>(bundle_p);
    const auto& plan = bundle.env_seed_plan;
    e->stamp_layout(bundle.layout_id);
    size_t at = 0;
    for (const auto& se : plan) {
        Environment::BindingSlot slot{Value(), true, true, false};
        if (se.param_index < 0) {
            slot.mutable_flag = (se.flags & 2) == 0;
            slot.initialized = (se.flags & 1) == 0;
            if (se.flags & 2) slot.const_binding = true;
        }
        e->seed_binding(at++, se.key, slot);
    }
}
// The call environment of an inlined environment-mode callee, made the way a call makes it: the scope its function captured is the outer one, the chunk's seed plan lays down the
// bindings (the parameters undefined: the unit stores the arguments after). 0 when anything is not as the compile found it, and the unit leaves for the interpreter.
inline QUANTA_JIT_ABI uint64_t helper_new_call_env(uint64_t fn_bits, VM::Frame* f) noexcept {
    const Value fv = std::bit_cast<Value>(fn_bits);
    if (!fv.is_function()) return 0;
    Function* fn = fv.as_function();
    const FunctionExecutable* exe = fn->get_executable().get();
    if (!exe || !exe->bytecode_chunk) return 0;
    const BytecodeChunk& chunk = *exe->bytecode_chunk;
    if (!chunk.env || !chunk.env->env_seed_ok || !chunk.env->env_keys_ready) return 0;
    Context& ctx = *f->ctx;
    // (What inline_call_enter_env asks: a closure made here takes the enclosing new.target and class-field state off the context.)
    if (!exe->fast_no_closures && (!ctx.get_new_target().is_undefined() || ctx.is_in_class_field_init())) return 0;
    Environment* outer = fn->get_closure_environment();
    if (!outer) return 0;
    if (!exe->fast_no_closures) outer->mark_escaped();
    const auto& plan = chunk.env->env_seed_plan;
    Environment* e = Environment::create(Environment::Type::Function, outer, chunk.env->env_slot_total, 4);
    if (!e->fresh_with_room(plan.size())) return 0;
    seed_call_env(e, chunk.env.get());
    return reinterpret_cast<uint64_t>(e);
}
// The closure an inlined callee's CreateClosure makes: instantiate_closure reads the environment and the `this` off the context, so they are put there for the call.
inline QUANTA_JIT_ABI uint64_t helper_new_closure(VM::Frame* f, uint64_t env_bits, uint64_t this_bits, const ClosureTemplate* tpl) noexcept {
    Context& ctx = *f->ctx;
    Environment* env = reinterpret_cast<Environment*>(env_bits);
    const Value inlined_this = std::bit_cast<Value>(this_bits);
    if (Function* fn = Function::make_plain_closure(ctx, *tpl, env, true, &inlined_this)) return std::bit_cast<uint64_t>(Value(fn));
    Environment* saved_lex = ctx.get_lexical_environment();
    Environment* saved_var = ctx.get_variable_environment();
    const Value saved_this = ctx.get_this_value();
    ctx.set_lexical_environment(env);
    ctx.set_variable_environment(env);
    ctx.set_this_value(std::bit_cast<Value>(this_bits));
    Value r;
    bool threw = false;
    try {
        // (For an inlined callee: a plain call, whose new.target is undefined whatever the unit's own is.)
        CallStateScope callee_state(ctx);
        ctx.set_new_target(Value());
        r = ::Quanta::instantiate_closure(ctx, *tpl, true);
    } catch (...) {
        threw = true;
    }
    ctx.set_lexical_environment(saved_lex);
    ctx.set_variable_environment(saved_var);
    ctx.set_this_value(saved_this);
    if (threw || ctx.has_exception()) return 0;
    return std::bit_cast<uint64_t>(r);
}
// A scope or closure instruction of the root frame (K::FrameOp), as its handler does it. 0 when it threw; a scope instruction answers 1.
inline QUANTA_JIT_ABI uint64_t helper_frame_op(VM::Frame* f, uint64_t op_bits, uint64_t idx) noexcept {
    const BytecodeChunk& chunk = *f->chunk;
    Context& ctx = *f->ctx;
    const Op op = static_cast<Op>(op_bits);
    if (op == Op::ExitLoopEnv) {
        frame_pop_block_scope(*f);
        return 1;
    }
    if (op == Op::EnterLoopEnv) {
        frame_push_block_scope(*f);
        Environment* env = frame_lexical_env(*f);
        const auto& vars = chunk.env->loop_envs[idx];
        const auto& keys = loop_env_keys_for(chunk, static_cast<uint16_t>(idx));
        if (seed_scope_bindings(env, vars, keys, nullptr)) return 1;
        for (size_t i = 0; i < vars.size(); i++) {
            const auto& v = vars[i];
            if (v.is_lexical) {
                env->create_uninitialized_binding_interned(keys[i], !v.is_const);
                if (v.is_const) env->mark_const_binding(v.name);
            } else env->create_binding_interned(keys[i], Value(), true);
        }
        return 1;
    }
    if (op == Op::CreateClosure) {
        Environment* env = f->call_info ? frame_lexical_env(*f) : ctx.get_lexical_environment();
        if (Function* fn = Function::make_plain_closure(ctx, (*chunk.closures)[idx], env, f->call_info != nullptr))
            return std::bit_cast<uint64_t>(Value(fn));
    }
    Value r;
    try {
        if (f->call_info) {
            Environment* saved_lex = ctx.get_lexical_environment();
            Environment* saved_var = ctx.get_variable_environment();
            EnvironmentRoot saved_lex_root(&saved_lex);
            EnvironmentRoot saved_var_root(&saved_var);
            ctx.set_lexical_environment(frame_lexical_env(*f));
            ctx.set_variable_environment(frame_variable_env(*f));
            r = ::Quanta::instantiate_closure(ctx, (*chunk.closures)[idx], true);
            ctx.set_lexical_environment(saved_lex);
            ctx.set_variable_environment(saved_var);
        } else {
            r = ::Quanta::instantiate_closure(ctx, (*chunk.closures)[idx]);
        }
    } catch (...) {
        return 0;
    }
    if (ctx.has_exception()) return 0;
    return std::bit_cast<uint64_t>(r);
}
// EnterLoopEnv for an inlined environment-mode callee: the block environment, seeded as the interpreter seeds it. 0 when the seed plan cannot be used (the unit leaves, and the interpreter
// creates the bindings one by one).
inline QUANTA_JIT_ABI uint64_t helper_new_block_env(uint64_t cur_bits, const BytecodeChunk* chunk, uint64_t idx) noexcept {
    Environment* outer = reinterpret_cast<Environment*>(cur_bits);
    const auto& vars = chunk->env->loop_envs[idx];
    const auto& keys = loop_env_keys_for(*chunk, static_cast<uint16_t>(idx));
    Environment* e = Environment::create(Environment::Type::Declarative, outer, 0, 3);
    if (!seed_scope_bindings(e, vars, keys, nullptr)) return 0;
    return reinterpret_cast<uint64_t>(e);
}
// AdvanceLoopEnv: what the interpreter's handler does, for the environment the unit holds.
inline QUANTA_JIT_ABI uint64_t helper_advance_env(uint64_t cur_bits, const BytecodeChunk* chunk, uint64_t idx, VM::Frame* f) noexcept {
    Environment* current = reinterpret_cast<Environment*>(cur_bits);
    const auto& vars = chunk->env->loop_envs[idx];
    const auto& keys = loop_env_keys_for(*chunk, static_cast<uint16_t>(idx));
    bool all_carried = true;
    for (const auto& v : vars) all_carried &= v.copy_forward;
    if (all_carried && current->provably_unreachable()) return cur_bits;
    if (vars.size() > 8) return 0;
    Value carried[8];
    for (size_t i = 0; i < vars.size(); i++)
        if (vars[i].copy_forward) carried[i] = current->get_binding_direct_interned(keys[i], f->ctx);
    Environment* e = Environment::create(Environment::Type::Declarative, current->get_outer(), 0, 3);
    if (!seed_scope_bindings(e, vars, keys, carried)) return 0;
    return reinterpret_cast<uint64_t>(e);
}
// One step of a for-of over an array in the index form (ForOfStatement::iterator_step): the element, kIterDone at the end, kIterFail (the unit leaves) for anything that is not a plain dense array
// or an index.
constexpr uint64_t kIterFail = ~0ull, kIterDone = ~0ull - 1;
inline QUANTA_JIT_ABI uint64_t helper_iter_elem(uint64_t arr_bits, uint64_t idx_bits) noexcept {
    Object* a = reinterpret_cast<Object*>(arr_bits);
    double di;
    std::memcpy(&di, &idx_bits, 8);
    const uint32_t i = static_cast<uint32_t>(di);
    if (!(di >= 0 && di < 4294967296.0 && static_cast<double>(i) == di) || !a->has_only_dense_elements()) return kIterFail;
    if (i >= a->element_count()) return kIterDone;
    return std::bit_cast<uint64_t>(a->get_element(i));
}
// The by-name environment operations (LdaEnv, StaEnvInit, StaEnv) for a unit: `env_bits` is the environment to start from, or 0 for the frame's own current one.
inline QUANTA_JIT_ABI uint64_t helper_env_load_by(VM::Frame* f, uint64_t env_bits, const std::string* key, uint64_t* out) noexcept {
    const Environment* e = env_bits ? reinterpret_cast<Environment*>(env_bits) : frame_lexical_env(*f);
    Value v;
    if (!e->try_read_declarative_chain(key, v)) return 0;
    std::memcpy(out, &v, 8);
    return 1;
}
inline QUANTA_JIT_ABI uint64_t helper_env_init_by(VM::Frame* f, uint64_t env_bits, const std::string* key, uint64_t value_bits) noexcept {
    Environment* e = env_bits ? reinterpret_cast<Environment*>(env_bits) : frame_lexical_env(*f);
    e->initialize_binding_interned(key, std::bit_cast<Value>(value_bits));
    return 1;
}
inline QUANTA_JIT_ABI uint64_t helper_env_store_by(VM::Frame* f, uint64_t env_bits, const std::string* key, uint64_t value_bits) noexcept {
    Environment* e = env_bits ? reinterpret_cast<Environment*>(env_bits) : frame_lexical_env(*f);
    if (*key == "this") return 0;
    return e->try_write_declarative_chain(key, std::bit_cast<Value>(value_bits)) ? 1 : 0;
}
inline QUANTA_JIT_ABI uint64_t helper_iter_array_ok(uint64_t arr_bits) noexcept {
    Object* a = reinterpret_cast<Object*>(arr_bits);
    return (Object::array_iterator_protector_intact() && a->get_type() == Object::ObjectType::Array && a->has_only_dense_elements()) ? 1 : 0;
}
inline QUANTA_JIT_ABI uint64_t helper_new_object(uint64_t fn_bits, const JitCode::OptUnit::NewDesc* d) noexcept {
    if (__builtin_expect(d && d->tmpl_bytes != 0, 1)) {
        Function* fn = std::bit_cast<Value>(fn_bits).as_function();
        if (__builtin_expect(std::bit_cast<uint64_t>(fn->constructor_prototype()) == d->proto_bits && (!d->plain || fn->get_construct_slot_hint() == d->hint), 1)) {
            // The object a `new` of this site made before, copied: header, core and slots as they were when it was finished, the butterfly pointer the cell's own.
            void* cell = Object::operator new(sizeof(Object), d->tmpl_bytes - sizeof(Object), Object::PureTag{});
            const uint64_t* src = d->tmpl;
            uint64_t* dst = static_cast<uint64_t*>(cell);
            for (uint32_t i = 0; i < d->tmpl_bytes / 8; i++) dst[i] = src[i];
            Object* copy = static_cast<Object*>(cell);
            copy->adopt_copied_inline_butterfly(sizeof(Object));
            return std::bit_cast<uint64_t>(Value(copy));
        }
    }
    return helper_new_object_slow(fn_bits, d);
}
// An object literal whose shape the interpreter has learned (Op::CreateObjectT): 0 when the template has lost it.
inline QUANTA_JIT_ABI uint64_t helper_new_literal(const BytecodeChunk::IcFeedback::LiteralTemplate* t, Context* ctx) noexcept {
    Object* obj = new_literal_object(*t, ctx);
    if (!obj) return 0;
    const Value r(obj);
    uint64_t bits;
    std::memcpy(&bits, &r, 8);
    return bits;
}
// A keyed store into the array at the end of its storage (or in it, when the flags said no): what the interpreter's SetKeyed does for a dense array, 0 with nothing
// done for anything else.
inline QUANTA_JIT_ABI uint64_t helper_store_elem(uint64_t obj_ptr, uint64_t index, uint64_t val_bits) noexcept {
    Object* obj = reinterpret_cast<Object*>(obj_ptr);
    Value v;
    std::memcpy(&v, &val_bits, 8);
    const uint32_t idx = static_cast<uint32_t>(index);
    if (obj->get_type() != Object::ObjectType::Array) return 0;
    if (!obj->has_only_dense_elements() && !obj->is_dense_with_trailing_holes()) return 0;
    const uint32_t count = obj->element_count();
    if (idx > count) return 0;
    if (idx == count && (!obj->is_extensible() || !obj->proto_chain_has_no_indices())) return 0;
    if (!obj->store_dense_element(idx, v)) return 0;
    if (config().dense_prefix && !obj->is_dense_verified() && obj->is_dense_with_trailing_holes()) obj->note_dense_prefix();
    return 1;
}
// An array literal's array, as Op::CreateArray makes it.
inline QUANTA_JIT_ABI uint64_t helper_new_array(uint64_t n, Context* ctx) noexcept {
    Object* arr = ObjectFactory::new_array_literal(static_cast<uint32_t>(n));
    Engine::fixup_new_array_realm(arr, ctx);
    const Value r(arr);
    uint64_t bits;
    std::memcpy(&bits, &r, 8);
    return bits;
}
// The closure's own lookup entry, empty because the closure has not run the instruction yet, filled from the chunk's shared one (what the interpreter does,
// h_LdaLookupFast): 1 when it is usable now.
inline QUANTA_JIT_ABI uint64_t helper_lookup_refresh(VM::Frame* f, uint64_t byte_off) noexcept {
    const size_t idx = static_cast<size_t>(byte_off / JitLookupLayout::kSize);
    const BytecodeChunk& chunk = *f->chunk;
    if (idx >= chunk.lookup_cache.size()) return 0;
    if (chunk.uses_lookup_cache && !chunk.dynamic_scope) {
        const auto& shared = chunk.lookup_cache.data()[idx];
        if (shared.shadow_epoch == Environment::binding_shadow_epoch() && (shared.dict_desc() || shared.obj_shape())) {
            f->lookup_cache_data[idx] = shared;
            return 1;
        }
    }
    return refill_binding_entry(*f, static_cast<uint32_t>(idx)) ? 1 : 0;
}
// What a unit's global or captured load reads when its guards do not hold: the name looked up again, with nothing that would have to run to answer. The TDZ
// marker (which no load answers with) leaves it to the interpreter.
inline QUANTA_JIT_ABI uint64_t helper_lookup_value(VM::Frame* f, uint64_t byte_off) noexcept {
    const uint32_t idx = static_cast<uint32_t>(byte_off / JitLookupLayout::kSize);
    const BytecodeChunk& chunk = *f->chunk;
    if (idx >= chunk.names.size() || frame_is_in_tdz_interned(*f, chunk.names[idx])) return kTdzBits;
    Value v;
    if (refill_binding_entry(*f, idx)) {
        const auto& e = f->lookup_cache_data[idx];
        if (e.slot()) v = *e.slot();
        else if (e.dict_desc()) v = e.dict_desc()->get_value();
        else {
            const Value* slot = e.env->get_binding_object()->get_shape_slot_unchecked(e.obj_slot_index);
            if (!slot) return kTdzBits;
            v = *slot;
        }
    } else if (!frame_lexical_env(*f)->try_read_declarative_chain(chunk.names[idx], v)) {
        return kTdzBits;
    }
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    return bits;
}
// A global's lookup entry whose descriptor epoch has moved (some descriptor was defined somewhere since it was learned): checked again the way the interpreter
// would look the name up -- the binding is still a plain data property in the same place -- and given the current epoch. 1 when the entry is good again.
inline QUANTA_JIT_ABI uint64_t helper_lookup_revalidate(VM::Frame* f, uint64_t byte_off) noexcept {
    return revalidate_global_entry(*f, static_cast<uint32_t>(byte_off / JitLookupLayout::kSize)) ? 1 : 0;
}
// The same for an inlined callee's entry (an address baked into the unit, with the name it is for).
inline QUANTA_JIT_ABI uint64_t helper_lookup_revalidate_entry(uint64_t entry, uint64_t name) noexcept {
    return revalidate_entry(*reinterpret_cast<const std::string*>(name), *reinterpret_cast<BytecodeChunk::LookupCacheEntry*>(entry)) ? 1 : 0;
}
// An array literal of constants, as Op::CreateArrayConst makes it.
inline QUANTA_JIT_ABI uint64_t helper_new_array_const(const Value* values, uint64_t count, Context* ctx) noexcept {
    Object* arr;
    if (count) {
        arr = ObjectFactory::new_array_literal(static_cast<uint32_t>(count));
    } else {
        arr = ObjectFactory::create_array_with_room(0).release();
        arr->set_length(0);
        arr->reserve_elements(0);
    }
    arr->fill_new_array(values, static_cast<uint32_t>(count));
    Engine::fixup_new_array_realm(arr, ctx);
    const Value r(arr);
    uint64_t bits;
    std::memcpy(&bits, &r, 8);
    return bits;
}
// Op::DefineElement's fast case: the next element of an array that is plain. 0, with nothing done, for anything else.
inline QUANTA_JIT_ABI uint64_t helper_define_elem(uint64_t obj_bits, uint64_t index, uint64_t val_bits) noexcept {
    Value ov, v;
    std::memcpy(&ov, &obj_bits, 8);
    std::memcpy(&v, &val_bits, 8);
    if (!ov.is_object()) return 0;
    Object* obj = ov.as_object();
    if (obj->get_type() != Object::ObjectType::Array || !obj->is_extensible() || obj->has_index_descriptor() || index != obj->element_count()) return 0;
    return obj->store_dense_element(static_cast<uint32_t>(index), v) ? 1 : 0;
}
inline QUANTA_JIT_ABI void helper_barrier(Object* obj) noexcept { Collector::write_barrier(obj); }
// An array the unit meets that nobody has asked about yet (a fresh one: its dense flag is set by the first indexed access of the interpreter, which a unit
// never makes): asked here, the flag is set, and the unit goes on instead of leaving at every new array.
inline QUANTA_JIT_ABI uint64_t helper_dense_check(Object* obj, uint64_t for_store) noexcept {
    // `new Array(n)` before it is filled: the elements there are all real, the rest holes. A store may go into it (the unit appends at the end of the storage
    // through the runtime); a read of its length may not (the length is not the storage's).
    if (!obj->has_only_dense_elements()) {
        if (!for_store || !obj->is_dense_with_trailing_holes()) return 0;
        if (config().dense_prefix) obj->note_dense_prefix();       // (the unit's next test of this array passes without the call)
        return 1;
    }
    // The test the unit makes (the flag and the extras the elements live beside), made again.
    const uint8_t* bf = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(obj) + JitObjectLayout::butterfly());
    if (!bf) return 0;
    uint32_t word;
    std::memcpy(&word, bf - sizeof(Value), sizeof(word));
    const uint32_t want = JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit;
    return (word & want) == want;
}

// A polymorphic read (K::LoadPoly) whose receiver has none of the shapes the unit was built for: the receiver's own data property of that name, read as the
// interpreter's cache would read it (an ordinary object with no descriptor map, a slot its shape has for the name), so nothing runs and nothing changes. A new shape
// on a site used to leave the unit and build it again, one shape at a time; a walker of trees with many kinds of node built the same function a dozen times.
// kPolyMissNone when it is not that (an accessor, an inherited property, an exotic object), or when the site has served enough of them that the unit is better built
// again with them: the unit leaves, and learns, as before.
constexpr uint64_t kPolyMissNone = ~0ull;      // (not a value: a NaN is kept in its one canonical form)
inline QUANTA_JIT_ABI uint64_t helper_poly_miss(Object* obj, JitCode::OptUnit::RtDesc* d) noexcept {
    if (++d->misses > config().poly_miss_max) return kPolyMissNone;
    if (!VM::shape_fast_path_ok(obj->get_type()) || obj->has_any_descriptor_override()) return kPolyMissNone;
    Shape* shape = obj->get_shape();
    if (!shape || shape->is_accessor_slot(*d->name)) return kPolyMissNone;
    const int32_t idx = shape->find_data_slot(*d->name);
    if (idx < 0) return kPolyMissNone;
    const Value* slot = obj->get_shape_slot_unchecked(static_cast<uint32_t>(idx));
    return slot ? std::bit_cast<uint64_t>(*slot) : kPolyMissNone;
}

// A store into a slot of an object somebody inherits from: a function replaced there moves the epoch the units that took it as a constant check
// (Object::note_slot_store), and the store and its barrier are done here.
inline QUANTA_JIT_ABI void helper_proto_slot_store(Object* obj, uint64_t bits, uint64_t index) noexcept {
    Value v;
    std::memcpy(&v, &bits, 8);
    Value* slot = obj->get_shape_slot_unchecked(static_cast<uint32_t>(index));
    if (!slot) return;
    obj->note_slot_store(slot, v);
    *slot = v;
    VM::write_barrier_for(obj, v);
}

inline QUANTA_JIT_ABI void helper_barrier_value(Object* obj, uint64_t bits) noexcept {
    Value v;
    std::memcpy(&v, &bits, 8);
    // The container nothing has marked, with no major cycle open and no large cell about (the usual store: into an object made a moment ago): there is nothing to
    // record or to shade, and the collector's own probe for the cell's block is not needed to say so.
    if (__builtin_expect(!Collector::major_in_progress() && !Heap::any_large_cell().load(std::memory_order_relaxed) && !HeapBlock::from_cell(obj)->test_mark(obj), 1)) return;
    Collector::write_barrier_value(obj, v);
    // (Remembered now: the next store into it, until the next cycle, has nothing to do. Only then: a store of a number, or of an old object, records
    // nothing, and the next one may be of a young object that has to be.)
    if (!Collector::major_in_progress() && Collector::majors_open_addr()->load(std::memory_order_relaxed) == 0 && !Heap::any_large_cell().load(std::memory_order_relaxed) &&
        HeapBlock::from_cell(obj)->test_remembered(obj)) Collector::note_barrier_seen(obj);
}
// The store half of an assignment to a name, through the name's cache entry (what the interpreter's fast handler does once it has checked the epoch and that the binding
// is writable): 1 when it stored, 0 with nothing done.
inline QUANTA_JIT_ABI uint64_t helper_lookup_store(const BytecodeChunk::LookupCacheEntry* entry, uint64_t bits) noexcept {
    Value acc;
    std::memcpy(&acc, &bits, 8);
    if (entry->slot() && !entry->obj_shape()) {
        if (!entry->writable) return 0;
        if (acc.is_object() || acc.is_function() || acc.is_string() || acc.is_symbol() || acc.is_bigint()) Collector::write_barrier_env(entry->env);
        *entry->slot() = acc;
        return 1;
    }
    if ((entry->obj_shape() || entry->dict_desc()) && entry->writable) return store_via_object_entry(*entry, acc) ? 1 : 0;
    return 0;
}
// The check half, for an entry of the object form (the slot form is told from its kind): 1 when the binding is still where the entry says.
inline QUANTA_JIT_ABI uint64_t helper_lookup_resolvable(const BytecodeChunk::LookupCacheEntry* entry) noexcept {
    if (!entry->obj_shape()) return 0;
    Object* bo = entry->env->get_binding_object();
    return (bo && bo->get_shape() == entry->obj_shape() && entry->descriptor_epoch == Object::descriptor_epoch() && bo->get_shape_slot_unchecked(entry->obj_slot_index)) ? 1 : 0;
}
// An element store of an ordinary object or an array with holes: plain_element_store as the interpreter's SetKeyed makes it, and what it declines (an index well past the
// end, a setter or a read-only value on the chain, a frozen object) is the generic store, run here with the value the unit parked in the frame's accumulator. Like the
// Rt helpers it answers all ones when that threw and all ones minus one when a C++ exception is pending.
inline QUANTA_JIT_ABI uint64_t helper_plain_store(VM::Frame* f, uint64_t obj_ptr, uint64_t index, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    const Value v = f->acc;
    Object* o = reinterpret_cast<Object*>(obj_ptr);
    const uint32_t idx = static_cast<uint32_t>(index);
    if (plain_element_store(Value(o), idx, v)) return std::bit_cast<uint64_t>(Value());
    return rt_run(f, f->instr_pc, [&](Context& ctx) { set_keyed(ctx, Value(o), std::to_string(idx), v, d->kf, d->owner); return Value(); });
}
// An element read that is out of the storage or reads as undefined (a hole, or an undefined the program stored): what is there when it is plain, else the generic read.
inline QUANTA_JIT_ABI uint64_t helper_plain_load(VM::Frame* f, uint64_t obj_ptr, uint64_t index, uint64_t desc) noexcept {
    const auto* d = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(desc);
    Object* o = reinterpret_cast<Object*>(obj_ptr);
    const uint32_t idx = static_cast<uint32_t>(index);
    Object* slot_owner;
    if (plain_element_slot(Value(o), idx, slot_owner)) return std::bit_cast<uint64_t>(slot_owner->get_element_unchecked(idx));
    return rt_run(f, f->instr_pc, [&](Context& ctx) { return get_keyed(ctx, Value(o), std::to_string(idx), d->kf); });
}
inline QUANTA_JIT_ABI void helper_barrier_env(Environment* env, uint64_t bits) noexcept {
    Value v;
    std::memcpy(&v, &bits, 8);
    // (As helper_barrier_value: an environment nothing has marked, with no major cycle open, has nothing to record.)
    if (__builtin_expect(!Collector::major_in_progress() && !Heap::any_large_cell().load(std::memory_order_relaxed) && !HeapBlock::from_cell(env)->test_mark(env), 1)) return;
    Collector::write_barrier_env_for(env, v);
    if (!Collector::major_in_progress() && Collector::majors_open_addr()->load(std::memory_order_relaxed) == 0 && !Heap::any_large_cell().load(std::memory_order_relaxed) &&
        HeapBlock::from_cell(env)->test_remembered(env)) Collector::note_barrier_seen(env);
}
inline QUANTA_JIT_ABI double helper_fmod(double a, double b) noexcept { return std::fmod(a, b); }
// A load from the current environment whose predicted slot was not there: the walk by name the
// interpreter's general handler makes, over declarative environments. 0 for anything else (a hole, an
// object environment, an unbound name): the interpreter will say what it is.
inline QUANTA_JIT_ABI uint64_t helper_env_load(Frame* f, const std::string* key, uint64_t* out) noexcept {
    Value v;
    if (!frame_lexical_env(*f)->try_read_declarative_chain(key, v)) return 0;
    std::memcpy(out, &v, 8);
    return 1;
}
inline QUANTA_JIT_ABI void helper_poll(JitRt* rt) noexcept {
    rt->sp_counter = g_cfg.safepoint_reload;
    Collector::safepoint();
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
// Where the fields of a Frame that a native entry sets up are.
struct FrameOff {
    static constexpr size_t chunk = offsetof(VM::Frame, chunk);
    static constexpr size_t owner = offsetof(VM::Frame, owner);
    static constexpr size_t feedback_rooted = offsetof(VM::Frame, feedback_rooted);
    static constexpr size_t args = offsetof(VM::Frame, args);
    static constexpr size_t env_saves = offsetof(VM::Frame, env_saves);
    static constexpr size_t resolved_envs = offsetof(VM::Frame, resolved_envs);
    static constexpr size_t entry_env = offsetof(VM::Frame, entry_env);
    static constexpr size_t current_variable_env = offsetof(VM::Frame, current_variable_env);
    static constexpr size_t caller = offsetof(VM::Frame, caller);
    static constexpr size_t base = offsetof(VM::Frame, base);
    static constexpr size_t active = offsetof(VM::Frame, active);
    static constexpr size_t native_entered = offsetof(VM::Frame, native_entered);
    static constexpr size_t instr_pc = offsetof(VM::Frame, instr_pc);
};
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// The registers a unit's deoptimization routine saves, in this order, below its frame: the allocator's general ones, then its xmm ones.
constexpr uint32_t kDeoptGprs = 9, kDeoptXmms = 12, kDeoptArea = (kDeoptGprs + kDeoptXmms + 1) / 2 * 2;

// A deoptimization: the values the interpreter's frame is to hold, read from where the unit had them and written back.
inline QUANTA_JIT_ABI uint64_t helper_deopt(VM::Frame* f, JitRt* rt, const uint64_t* saved, uint64_t state) noexcept {
    const DeoptTable& t = *rt->deopt;
    const DeoptTable::State& s = t.states[state];
    const uint64_t* stack = saved + kDeoptArea;
    for (const DeoptTable::Slot *d = t.slots.data() + s.first, *end = d + s.count; d != end; ++d) {
        const uint64_t raw = d->where == DeoptTable::Gpr ? saved[d->index] : d->where == DeoptTable::Xmm ? saved[kDeoptGprs + d->index]
                           : d->where == DeoptTable::Stack ? stack[d->index] : t.constants[d->index];
        Value v;
        switch (d->rep) {
        case DeoptTable::F64: v = Value(std::bit_cast<double>(raw)); break;
        case DeoptTable::I32: v = Value(static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(raw)))); break;
        case DeoptTable::Bool: v = Value((raw & 1) != 0); break;
        case DeoptTable::Tagged: v = std::bit_cast<Value>(raw); break;
        }
        if (d->var == t.acc_var) f->acc = v;
        else if (d->var > t.acc_var) rt->inl_scratch[d->var - t.acc_var - 1] = std::bit_cast<uint64_t>(v);      // (its frame does not exist yet)
        else f->regs[d->var] = v;
    }
    rt->last_deopt = static_cast<uint32_t>(state);
    f->pc = s.pc;
    return kStatusDeopt;
}

class Emitter {
public:
    explicit Emitter(Graph& g) : g_(g) {}
    bool emit(std::vector<uint8_t>& out, std::vector<std::pair<uint32_t, uint32_t>>& entries);
    const char* why() const { return why_; }
    // A unit with a native entry (F3): called by generated code of another unit through the C ABI of helper_call_fn (frame of the caller, callee, receiver, arguments),
    // with a frame of its own made on its native stack from a template, and handing its value back in rax.
    struct NativeInfo { const VM::Frame* tmpl = nullptr; JitRt* rt = nullptr; uint32_t argc = 0; uint32_t nregs = 0; };
    void set_native(const NativeInfo* n) { native_ = n; }
    uint32_t native_entry_off() const { return native_entry_off_; }
    uint32_t native_slim_off() const { return native_slim_off_; }
    // For each state a guard can deoptimize to: its pc and the kind of the first guard that uses it.
    std::vector<std::tuple<uint32_t, const char*, int32_t>> guard_kinds;

private:
    Graph& g_;
    Assembler a_;
    const char* why_ = nullptr;

    enum LK : uint8_t { kNone = 0, kGpr, kXmm, kStack };
    struct Loc { LK kind = kNone; uint8_t reg = 0; int32_t slot = -1; };
    std::vector<Loc> loc_;
    std::vector<int32_t> pos_, bstart_, bend_;
    std::vector<int32_t> order_;
    // Stores into an object this unit made a moment ago, with nothing between that can collect (no call, no allocation, no safepoint): see compute_fresh_stores.
    std::vector<uint8_t> fresh_store_;
    void compute_fresh_stores();
    bool fresh_store(int32_t id) const { return id >= 0 && static_cast<size_t>(id) < fresh_store_.size() && fresh_store_[id]; }
    int32_t nslots_ = 0;
    int32_t native_args_ = -1;     // first of the four frame slots a native call's receiver and arguments are laid out in
    uint32_t used_gpr_ = 0, used_xmm_ = 0;     // masks of registers the allocator handed out
    std::deque<Label> labels_;
    std::vector<Label*> blk_label_;
    int32_t cur_blk_ = -1;                // the block being emitted
    std::vector<Label*> state_label_;
    Label epilogue_, step_exit_;
    // The code a unit keeps out of line, each piece with the op whose emission asked for it (what the code map names it after).
    struct ColdList {
        std::vector<std::function<void()>> fns;
        std::vector<K> ops;
        const K* cur = nullptr;
        // The registers live at the node a piece is for (Emitter::node_cold_mask): what its calls into C++ keep. Bit 63 says the mask is known.
        std::vector<uint64_t> masks;
        const uint64_t* curmask = nullptr;
        template <typename F> void push_back(F&& f) { fns.emplace_back(std::forward<F>(f)); ops.push_back(cur ? *cur : K::Trap); masks.push_back(curmask ? *curmask : 0); }
        size_t size() const { return fns.size(); }
        std::function<void()>& operator[](size_t i) { return fns[i]; }
        bool empty() const { return fns.empty(); }
        void clear() { fns.clear(); ops.clear(); masks.clear(); }
    } cold_{ {}, {}, &cur_op_, {}, &cold_mask_ };
    uint64_t cold_mask_ = 0;           // (see ColdList::masks) the mask of the node being emitted, or of the piece being flushed
    bool in_cold_flush_ = false;
    mutable std::vector<uint32_t> la_act_;     // live_across's sweep, the same way
    mutable size_t la_next_ = 0;
    mutable int32_t la_pos_ = -1;
    std::vector<uint32_t> act_;        // node_cold_mask's sweep: the in_regs_ intervals open at act_pos_
    size_t act_next_ = 0;
    int32_t act_pos_ = -1;
    uint64_t node_cold_mask(int32_t id);
    int32_t frame_bytes_ = 0;
    const char* cur_kind_ = "?";
    K cur_op_ = K::Trap;
    std::map<std::tuple<int32_t, int, uint32_t>, Label*> guard_labels_;
    uint32_t cur_origin_ = 0;          // 1 + the index in guard_origins of the node being emitted's instruction (0: none)
    std::map<std::pair<int32_t, uint32_t>, uint32_t> origin_index_;
public:
    std::vector<std::pair<int32_t, uint32_t>> guard_origins;
private:
    // Where in the code each node's instructions are (offset, the node's kind): for the census of where the instructions of a unit go (QUANTA_OPT_BIN writes it, tools/jit/hotunit.py reads it).
    std::vector<std::pair<uint32_t, const char*>> code_map_;
public:
    // A check of the prototype or descriptor epoch compiled to nothing (a five-byte no-op at `off`): when the epoch moves away from `expect`, the
    // no-op becomes a jump to the check's deoptimization (jit::epoch_moved), so the code that follows never runs on a stale fact.
    struct EpochSite { uint32_t off; Label* target; uint8_t kind; uint64_t expect; };
    std::vector<EpochSiteOut> epoch_sites() const {
        std::vector<EpochSiteOut> out;
        for (const EpochSite& e : epoch_sites_) if (e.target->pos >= 0) out.push_back({e.off, static_cast<uint32_t>(e.target->pos), e.kind, e.expect});
        return out;
    }
    // A type check left to the memory access that follows it (implicit_obj): the access at `off` faults on a value of another type, and the fault handler
    // (jit::fault_sites) sends it to the check's deoptimization.
    std::vector<FaultSiteOut> fault_sites() const {
        std::vector<FaultSiteOut> out;
        for (const auto& [off, l] : fault_sites_) if (l->pos >= 0) out.push_back({off, static_cast<uint32_t>(l->pos)});
        return out;
    }
private:
    std::vector<EpochSite> epoch_sites_;
    size_t last_nop_end_ = SIZE_MAX;         // the last patched no-op's end, the binds then, its place and deoptimization (a next one right after shares it)
    uint32_t last_nop_binds_ = 0, last_nop_off_ = 0;
    Label* last_nop_label_ = nullptr;
    int32_t last_nop_evar_ = 0;
    std::vector<std::pair<uint32_t, Label*>> fault_sites_;
    std::vector<uint8_t> fault_ok_;          // per node: a CheckObj whose next code is a CheckShape of its result (see compute_fault_pairs)
    std::vector<uint8_t> proto_by_shape_;    // per node: 1 a CheckShape that also tests the prototype flag, for the slot stores after it; 2 such a store
    void compute_proto_by_shape();
    std::vector<uint8_t> desc_by_proto_;     // per node: 1 a CheckShape whose descriptor test the CheckProto right after it makes, 2 that CheckProto
    int32_t fault_obj_ = -1;                 // the CheckObj whose check the next CheckShape's access makes
    Label* fault_label_ = nullptr;
    void compute_fault_pairs();
    void mark(const char* kind) { code_map_.push_back({static_cast<uint32_t>(a_.size()), kind}); }
    // (only when the code is dumped with its map: QUANTA_OPT_BIN)
    const bool code_map_on_ = std::getenv("QUANTA_OPT_BIN") != nullptr || std::getenv("QUANTA_OPT_LOG") != nullptr;
    static const char* cold_kname(K k) {
        static const std::vector<std::string> names = [] {
            std::vector<std::string> v;
            for (int i = 0; i <= static_cast<int>(K::CheckEnvLayout); i++) v.push_back(std::string("cold:") + kname(static_cast<K>(i)));
            return v;
        }();
        const int i = static_cast<int>(k);
        return i < static_cast<int>(names.size()) ? names[i].c_str() : "cold:?";
    }
public:
    const std::vector<std::pair<uint32_t, const char*>>& code_map() const { return code_map_; }
    std::vector<std::pair<uint32_t, int32_t>> code_fmap_;     // (QUANTA_OPT_BIN: where each block starts, and the function it is of)
private:
    const NativeInfo* native_ = nullptr;
    Label* native_restore_ = nullptr;   // (a native unit that returns a value leaves through here, in rax)
    int32_t native_off_ = 0;            // where the frame of a native entry lives in the unit's native frame
    uint32_t native_entry_off_ = 0;
    uint32_t native_slim_off_ = 0;
    void emit_native_entry();
    void emit_native_tail(Label& restore);
    std::vector<int32_t> fused_cmp_;       // per block: the integer comparison its branch is made of (emitted by the branch, not as a value), or -1
    // An IsFn of a method read from a prototype by receiver shape, when every shape's method is a known function (LoadProtoPoly kinds 1 and 3, or absent): the
    // boxed functions among them that pass the test. Comparing the read value against those words is the test (the read gives nothing else, or leaves).
    bool isfn_consts(const Node& n, std::vector<uint64_t>& bits) const {
        if (!config().isfn_consts || n.a < 0 || g_.n[n.a].op != K::LoadProtoPoly) return false;
        const Graph::ProtoPoly& p = g_.proto_polys[g_.n[n.a].aux];
        bits.clear();
        for (uint8_t k = 0; k < p.n; k++) {
            if (p.kind[k] == 2) continue;
            if (p.kind[k] != 1 && p.kind[k] != 3) return false;
            const Value v = std::bit_cast<Value>(p.value[k]);
            if (!v.is_function()) continue;
            const Function* f = v.as_function();
            const bool pass = n.aux == 1 ? reinterpret_cast<uint64_t>(f) == n.imm : reinterpret_cast<uint64_t>(f->get_executable().get()) == n.imm;
            if (pass && std::find(bits.begin(), bits.end(), p.value[k]) == bits.end()) bits.push_back(p.value[k]);
        }
        return true;
    }
    std::vector<int32_t> fused_not_;       // per block: the NotBool between that comparison and the branch (the branch goes the other way; emitted by nothing), or -1
    void compute_fusion();

    bool fail(const char* w) { if (!why_) why_ = w; return false; }
    Label& new_label() { labels_.emplace_back(); return labels_.back(); }

    // ---- register allocation ----
    static constexpr Reg kGprPool[] = {RSI, RDI, R8, R9, R10, R12, R13, R15, RBP};     // R11 is a fourth scratch
    static constexpr int kXmmFirst = 2, kXmmLast = 13;
    bool needs_loc(int32_t id) const {
        const Node& n = g_.n[id];
        if (n.dead) return false;
        switch (n.op) {
        case K::ConstTagged: case K::ConstF64: case K::ConstBool: case K::ConstI32: return false;
        default: break;
        }
        return n.rep != Rep::None;
    }
    bool allocate();

    // ---- operand access ----
    Mem slot_mem(const Loc& l) const { return mem(RSP, l.slot * 8); }
    uint64_t const_bits(const Node& n) const { return n.imm; }
    Reg use_g(int32_t id, Reg scratch);
    Xmm use_x(int32_t id, Xmm scratch);
    Reg def_g(int32_t id, Reg scratch) { const Loc& l = loc_[id]; return l.kind == kGpr ? static_cast<Reg>(l.reg) : scratch; }
    Xmm def_x(int32_t id, Xmm scratch) { const Loc& l = loc_[id]; return l.kind == kXmm ? static_cast<Xmm>(l.reg) : scratch; }
    void commit_g(int32_t id, Reg r) {
        const Loc& l = loc_[id];
        if (l.kind != kStack) return;
        a_.mov_store(slot_mem(l), r);
        // (The value is still in r: a use right after, with nothing emitted or bound between, takes it from there and not from the stack.)
        spill_cache_id_ = id;
        spill_cache_reg_ = r;
        spill_cache_pos_ = a_.size();
        spill_cache_binds_ = a_.binds;
    }
    int32_t spill_cache_id_ = -1;
    Reg spill_cache_reg_ = RAX;
    size_t spill_cache_pos_ = 0;
    uint32_t spill_cache_binds_ = 0;
    void commit_x(int32_t id, Xmm x) { const Loc& l = loc_[id]; if (l.kind == kStack) a_.movsd_store(slot_mem(l), x); }

    // ---- what the ranges (Builder::compute_ranges) let a check leave out ----
    bool no_overflow(const Node& n) const {
        const Node& a = g_.n[n.a]; const Node& b = g_.n[n.b];
        const int64_t alo = a.rlo, ahi = a.rhi, blo = b.rlo, bhi = b.rhi;
        int64_t lo, hi;
        if (n.op == K::AddI) { lo = alo + blo; hi = ahi + bhi; }
        else if (n.op == K::SubI) { lo = alo - bhi; hi = ahi - blo; }
        else { const int64_t c[4] = {alo * blo, alo * bhi, ahi * blo, ahi * bhi}; lo = *std::min_element(c, c + 4); hi = *std::max_element(c, c + 4); }
        return lo >= INT32_MIN && hi <= INT32_MAX;
    }
    bool both_non_negative(const Node& n) const { return g_.n[n.a].rlo >= 0 && g_.n[n.b].rlo >= 0; }

    // ---- emission ----
    // `r` against the word `w`: an immediate when it fits a sign-extended 32 bits (a shape from the low region, an epoch), else through `scratch`.
    void cmp_word(Reg r, uint64_t w, Reg scratch) {
        if (w <= 0x7FFFFFFFull) a_.cmp_imm(r, static_cast<int32_t>(w));
        else { a_.mov_imm64(scratch, w); a_.cmp(r, scratch); }
    }
    Label& deopt_label(int32_t state);
    void stress_guard(int32_t state);
    // A cell of the lane `ja` names, taken from its allocation buffer (Heap::Lab): the buffer's top moved past it, when that stays within its limit. The block and the
    // budget learn of it when the buffer is closed. Anything else (the buffer used up, or none open) goes to `slow`. RAX: the cell. Uses RCX and RDX.
    void emit_alloc_cell(size_t size, const Heap::JitAlloc& ja, Label& slow, size_t acct = 0) {
        (void)size;
        (void)acct;
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(ja.active));
        a_.mov_load(RDX, mem(RDX, 0));
        a_.test(RDX, RDX);
        a_.jcc(CC_E, slow);
        a_.mov_load(RAX, mem(RDX, D(ja.lab_offset + Heap::jit_lab_top_offset())));
        a_.lea(RCX, mem(RAX, D(ja.cell_size)));
        a_.cmp_load(RCX, mem(RDX, D(ja.lab_offset + Heap::jit_lab_limit_offset())));
        a_.jcc(CC_A, slow);
        a_.mov_store(mem(RDX, D(ja.lab_offset + Heap::jit_lab_top_offset())), RCX);
#ifndef QUANTA_JIT_ARCH_A64
        // The cells after this one are the next ones handed out: their lines are asked for now, so the stores that fill them do not wait on memory.
        if (config().alloc_prefetch) a_.prefetcht0(mem(RAX, 256));
#endif
    }
#ifndef QUANTA_JIT_ARCH_A64
    // Whether the processor has AVX and the system saves its registers (CPUID leaf 1: AVX and OSXSAVE; XCR0: the SSE and AVX state). Asked with CPUID itself:
    // __builtin_cpu_supports needs the compiler's runtime library, which a Windows link with lld-link does not bring (__cpu_model).
    static bool cpu_has_avx() {
#if defined(_MSC_VER) && !defined(__clang__)
        return false;       // (no GNU inline assembly: the copy is made 8 bytes at a time)
#else
        unsigned a = 1, b = 0, c = 0, d = 0;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        if (!(c & (1u << 27)) || !(c & (1u << 28))) return false;
        unsigned lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        (void)hi;
        return (lo & 6) == 6;
#endif
    }
#endif
    // `words` words from the address in R11 to the cell in RAX. Uses RCX and RDX (XMM15 on x86-64).
    void emit_copy_words(size_t words) {
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        size_t i = 0;
#ifndef QUANTA_JIT_ARCH_A64
        // A large image (an environment's is hundreds of bytes) 32 bytes at a time, where the machine has AVX.
        static const bool avx = [] { const char* e = std::getenv("QUANTA_OPT_AVX_COPY"); return (!e || e[0] != '0') && cpu_has_avx(); }();
        if (avx && words >= 12) {
            for (; i + 4 <= words; i += 4) {
                a_.vmovdqu_load(XMM15, mem(R11, D(i * 8)));
                a_.vmovdqu_store(mem(RAX, D(i * 8)), XMM15);
            }
            a_.vzeroupper();
        }
#endif
        for (; i + 2 <= words; i += 2) {
#ifdef QUANTA_JIT_ARCH_A64
            a_.load_pair(RCX, RDX, mem(R11, D(i * 8)));
            a_.store_pair(mem(RAX, D(i * 8)), RCX, RDX);
#else
            a_.movups_load(XMM15, mem(R11, D(i * 8)));
            a_.movups_store(mem(RAX, D(i * 8)), XMM15);
#endif
        }
        if (i < words) {
            a_.mov_load(RCX, mem(R11, D(i * 8)));
            a_.mov_store(mem(RAX, D(i * 8)), RCX);
        }
    }
    // An array literal's array made in place: the image ObjectFactory::new_array_literal took of the first one with `n` elements, copied into a cell from the
    // lane's active block (emit_alloc_cell), when that image is there, its prototype is the running realm's array prototype and one engine runs. Anything else
    // goes to `slow` (the helper) before anything is written. RAX holds the boxed array at the end; false when nothing was emitted.
    bool emit_inline_array(uint32_t n, Label& slow) {
        using AI = ObjectFactory::ArrayLiteralImage;
        static const bool off = std::getenv("QUANTA_NO_INLINE_ALLOC") != nullptr;
        if (off || n > ObjectFactory::kInlineArrayMax) return false;
        const uint32_t cap = n ? n : 4;
        const size_t size = sizeof(Object) + Object::inline_array_bytes(cap);
        if (size % 8 != 0) return false;
        const size_t words = size / 8;
        Heap::JitAlloc ja;
        if (!Heap::jit_pure_alloc(size, CellKind::Object, ja, &g_.tv.alloc)) return false;
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        const AI* im = &ObjectFactory::g_array_literal_images[n];
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(im));
        a_.cmp_mem_imm(mem(R11, D(offsetof(AI, words))), D(words));
        a_.jcc(CC_NE, slow);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.realm));
        a_.mov_load(RAX, mem(RAX, 0));
        a_.test(RAX, RAX);
        a_.jcc(CC_E, slow);
        a_.mov_load(RAX, mem(RAX, D(offsetof(Realm, array_proto))));
        a_.cmp_load(RAX, mem(R11, D(offsetof(AI, proto))));
        a_.jcc(CC_NE, slow);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.live_engines));
        a_.cmp_mem_imm(mem(RAX, 0), 1);
        a_.jcc(CC_A, slow);
        emit_alloc_cell(size, ja, slow);
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(&im->image[0]));
        emit_copy_words(words);
        a_.lea(RCX, mem(RAX, D(sizeof(Object) + (cap + (sizeof(ButterflyCore) + sizeof(ButterflyExtras)) / sizeof(Value)) * sizeof(Value))));
        a_.mov_store(mem(RAX, D(JitObjectLayout::butterfly())), RCX);
        a_.mov_imm64(RCX, static_cast<uint64_t>(kTopObject) << 48);
        a_.or_(RAX, RCX);
        return true;
    }
    // `new F` made in place: the copy helper_new_object makes of the object the site's first `new` finished (its header, core and slots), when the site has one, F's
    // `prototype` is still the one it was made with and one engine runs; the function is the word on top of the stack. Every check comes before anything is written, and
    // each one goes to `slow` (the helper). RAX holds the boxed object at the end; false when nothing was emitted.
    bool emit_inline_new(uint64_t desc, Label& slow) {
        using ND = JitCode::OptUnit::NewDesc;
        static const bool off = std::getenv("QUANTA_NO_INLINE_ALLOC") != nullptr;
        const auto* d = reinterpret_cast<const ND*>(desc);
        if (off || !config().inline_new || !d || (d->plain && !config().inline_new_plain)) return false;
        // (the template's size, or before the first `new` made it, the one the unit expects)
        const size_t size = d->tmpl_bytes ? d->tmpl_bytes : d->guess_bytes, words = size / 8;
        if (size == 0 || (size & 7) || size > sizeof(d->tmpl) || size < sizeof(Object) + sizeof(ButterflyCore)) return false;
        if (d->tmpl_bytes && (d->proto_bits >> 48) != kTopObject) return false;
        Heap::JitAlloc ja;
        if (!Heap::jit_pure_alloc(size, CellKind::Object, ja, &g_.tv.alloc)) return false;
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        a_.mov_load(R11, mem(RSP, 0));
        a_.mov_imm64(RCX, 0x0000FFFFFFFFFFFFull);
        a_.and_(R11, RCX);
        a_.mov_load(RAX, mem(R11, D(JitObjectLayout::function_prototype())));
        a_.test(RAX, RAX);
        a_.jcc(CC_E, slow);
        a_.mov_imm64(RCX, static_cast<uint64_t>(kTopObject) << 48);
        a_.or_(RAX, RCX);
        a_.mov_imm64(RDX, desc);
        a_.cmp_load(RAX, mem(RDX, D(offsetof(ND, proto_bits))));
        a_.jcc(CC_NE, slow);
        a_.cmp32_mem_imm(mem(RDX, D(offsetof(ND, tmpl_bytes))), D(size));
        a_.jcc(CC_NE, slow);
        if (d->plain) {
            // A constructor of no plan: the template is the bare object made while the constructor's slot hint was the one the desc keeps (helper_new_object's test).
            a_.mov_load(RCX, mem(R11, D(JitObjectLayout::function_executable())));
            a_.test(RCX, RCX);
            a_.jcc(CC_E, slow);
            a_.mov_load32(RCX, mem(RCX, D(offsetof(FunctionExecutable, construct_slot_hint))));
            a_.cmp32_load(RCX, mem(RDX, D(offsetof(ND, hint))));
            a_.jcc(CC_NE, slow);
        } else {
            a_.cmp8_mem_imm(mem(RDX, D(offsetof(ND, plain))), 0);
            a_.jcc(CC_NE, slow);
        }
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.live_engines));
        a_.cmp_mem_imm(mem(RAX, 0), 1);
        a_.jcc(CC_A, slow);
        emit_alloc_cell(size, ja, slow);
        a_.mov_imm64(R11, desc + offsetof(ND, tmpl));
        emit_copy_words(words);
        a_.lea(RCX, mem(RAX, D(sizeof(Object) + sizeof(ButterflyCore))));
        a_.mov_store(mem(RAX, D(JitObjectLayout::butterfly())), RCX);
        a_.mov_imm64(RCX, static_cast<uint64_t>(kTopObject) << 48);
        a_.or_(RAX, RCX);
        return true;
    }
    // The call environment of an inlined callee made in place (helper_new_call_env's work): its tests, then a cell from the environment lane, the chunk's
    // image of a fresh seeded one copied in, the outer one patched in and told it has another inner one. The function is at [RSP+kPushBytes] (pushed first), [RSP] is a slot
    // of the caller's to use; every test that can fail comes before anything is written and goes to `slow` (the helper). RAX holds the environment.
    bool emit_inline_env(uint64_t chunk_bits, uint64_t image, size_t words, Label& slow, const void* known_exe = nullptr) {
        static const bool off = std::getenv("QUANTA_NO_INLINE_ALLOC") != nullptr;
        const size_t size = words * 8;
        if (off || !config().inline_env || !chunk_bits || !image || words == 0 || words > 128) return false;
        Heap::JitAlloc ja;
        if (!Heap::jit_pure_alloc(size, CellKind::Environment, ja, &g_.tv.alloc)) return false;
        static const auto cfi = [] { size_t b; uint8_t m; Context::jit_class_field_init_bit(b, m); return std::pair<size_t, uint8_t>(b, m); }();
        if (cfi.second == 0) return false;
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        Label checked;
        // The function, and that it still runs this chunk (known where a guard on its code dominates: the executable's chunk is set once).
        a_.mov_load(R11, mem(RSP, static_cast<int32_t>(kPushBytes)));
        if (known_exe) {
            a_.shl_imm(R11, 16);
            a_.shr_imm(R11, 16);
            a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(known_exe));
        } else {
            a_.mov(RAX, R11);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, static_cast<int32_t>(kTopFunction));
            a_.jcc(CC_NE, slow);
            a_.mov_imm64(RCX, 0x0000FFFFFFFFFFFFull);
            a_.and_(R11, RCX);
            a_.mov_load(RDX, mem(R11, D(JitObjectLayout::function_executable())));
            a_.test(RDX, RDX);
            a_.jcc(CC_E, slow);
            a_.mov_load(RAX, mem(RDX, D(offsetof(FunctionExecutable, bytecode_chunk))));
            a_.mov_imm64(RCX, chunk_bits);
            a_.cmp(RAX, RCX);
            a_.jcc(CC_NE, slow);
        }
        // The scope it captured is the outer one.
        a_.mov_load(R11, mem(R11, D(JitObjectLayout::function_closure_environment())));
        a_.test(R11, R11);
        a_.jcc(CC_E, slow);
        // A function with closures in it: no new.target, no class-field initializer on the context, and the outer scope already marked escaped (mark_escaped).
        a_.cmp8_mem_imm(mem(RDX, D(offsetof(FunctionExecutable, fast_no_closures))), 0);
        a_.jcc(CC_NE, checked);
        a_.mov_load(RAX, mem(RBX, D(offsetof(VM::Frame, ctx))));
        a_.test8_mem_imm(mem(RAX, D(cfi.first)), cfi.second);
        a_.jcc(CC_NE, slow);
        a_.mov_load(RAX, mem(RAX, D(Context::jit_call_offset())));
        a_.mov_load(RAX, mem(RAX, D(offsetof(CallState, new_target))));
        a_.mov_imm64(RCX, std::bit_cast<uint64_t>(Value()));
        a_.cmp(RAX, RCX);
        a_.jcc(CC_NE, slow);
        a_.cmp8_mem_imm(mem(R11, D(Environment::jit_escaped_offset())), 0);
        a_.jcc(CC_E, slow);
        a_.cmp8_mem_imm(mem(R11, D(Environment::jit_referenced_offset())), 0);
        a_.jcc(CC_E, slow);
        a_.bind(checked);
        a_.mov_store(mem(RSP, 0), R11);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.live_engines));
        a_.cmp_mem_imm(mem(RAX, 0), 1);
        a_.jcc(CC_A, slow);
        emit_alloc_cell(size, ja, slow, (size + 3) / 4);
        a_.mov_imm64(R11, image);
        emit_copy_words(words);
        a_.mov_load(R11, mem(RSP, 0));
        a_.mov_store(mem(RAX, D(Environment::jit_outer_offset())), R11);
        if (size > sizeof(Environment)) {
            a_.lea(RCX, mem(RAX, D(sizeof(Environment))));
            a_.mov_store(mem(RAX, D(Environment::jit_ext_offset())), RCX);
        }
        // outer->add_inner(): a count that stops at 255.
        Label sat;
        a_.movzx8_load(RCX, mem(R11, D(Environment::jit_inner_count_offset())));
        a_.cmp32_imm(RCX, 255);
        a_.jcc(CC_E, sat);
        a_.add32_imm(RCX, 1);
        a_.mov_store8(mem(R11, D(Environment::jit_inner_count_offset())), RCX);
        a_.bind(sat);
        // The new scope is young: the barrier filter's table is told so now (what the filter itself would put there at the first store into it, after
        // working out from the mark bits that the scope is unmarked), so the stores made into it from other units find it at the filter's first test.
        // Not while a major cycle is open: nothing goes into the table then. A minor collection empties the table, and a survivor is marked.
        if (config().env_seen) {
            Label& open = new_label();
            a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::majors_open_addr()));
            a_.cmp32_mem_imm(mem(R11), 0);
            a_.jcc(CC_NE, open);
            a_.mov(RCX, RAX);
            a_.shr_imm(RCX, 4);
            a_.and_imm(RCX, static_cast<int32_t>(Collector::kBarrierSeen - 1));
            a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::barrier_seen_addr()));
            a_.mov_store(mem_idx(R11, RCX, 8, 0), RAX);
            a_.bind(open);
        }
        return true;
    }
    // A closure made in place (V8's inline FastNewClosure): what Function::make_plain_closure makes, copied from the template's image of the first one it made
    // (ClosureTemplate::jit_image) with the captured scope written in, the strictness of the code that makes it, a reference taken on the executable, and the scope
    // marked as the plain path marks it. Every test make_plain_closure makes is made first, each going to `slow` (the helper), and so is any the marking would
    // have to walk further than one scope for. The scope is at [RSP + kPushBytes]. RAX holds the boxed function at the end; false when nothing was emitted.
    bool emit_inline_closure(const Node& n, Label& slow) {
        static const bool off = std::getenv("QUANTA_NO_INLINE_ALLOC") != nullptr;
        const auto* img = reinterpret_cast<const uint64_t*>(n.imm2 & ~uint64_t{3});
        const bool arrow = (n.imm2 & 2) != 0, root = (n.imm2 & 1) != 0;
        const auto* tpl = reinterpret_cast<const ClosureTemplate*>(n.imm);
        if (off || !img || !tpl || !config().inline_closure) return false;
        Heap::JitAlloc ja;
        if (!Heap::jit_impure_alloc(sizeof(Function), CellKind::Object, ja, &g_.tv.alloc) || ja.cell_size < sizeof(Function)) return false;
        static const auto bits = [] {
            struct B { size_t sb, eb, pb; uint8_t sm, em, pm; } b{};
            Function::jit_closure_bits(b.sb, b.sm, b.eb, b.em);
            Context::jit_param_eval_bit(b.pb, b.pm);
            return b;
        }();
        if (bits.sm == 0 || bits.pm == 0) return false;
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        const uint64_t exe = img[JitObjectLayout::function_executable() / 8];
        if (!exe || exe != reinterpret_cast<uint64_t>(tpl->executable.get())) return false;
        // No class has given out private names yet (make_plain_closure's any_private_brands_), and a function expression is not made in a parameter's default.
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Function::jit_private_brands_addr()));
        a_.cmp8_mem_imm(mem(R11), 0);
        if (root && config().root_brands) {
            // (Once one has: a root's closure is made by the frame's own function, which the copy can ask. Without private names of its own, it has none to
            // hand the closure, as the general path would find.)
            static const auto pb = [] { size_t d, s, b; Function::jit_private_brands_path(d, s, b); return std::array<size_t, 3>{d, s, b}; }();
            Label& none = new_label();
            a_.jcc(CC_E, none);
            a_.mov_load(RAX, mem(RBX, D(offsetof(VM::Frame, owner))));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, slow);
            a_.mov_load(RAX, mem(RAX, D(pb[0])));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, none);
            a_.mov_load(RAX, mem(RAX, D(pb[1])));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, none);
            a_.cmp_mem_imm(mem(RAX, D(pb[2])), 0);
            a_.jcc(CC_NE, slow);
            a_.bind(none);
        } else {
            a_.jcc(CC_NE, slow);
        }
        if (tpl->form == ClosureTemplate::Form::FunctionExpr) {
            a_.mov_load(RAX, mem(RBX, D(offsetof(VM::Frame, ctx))));
            a_.test8_mem_imm(mem(RAX, D(bits.pb)), bits.pm);
            a_.jcc(CC_NE, slow);
        }
        if (arrow) {
            // (make_plain_arrow's own refusals: not in a class field's initializer; the root's arrow, whose `this` is the frame's, not in a construction.)
            static const auto fb = [] { size_t b; uint8_t m; Context::jit_class_field_init_bit(b, m); return std::pair<size_t, uint8_t>(b, m); }();
            if (fb.second == 0) return false;
            a_.mov_load(RAX, mem(RBX, D(offsetof(VM::Frame, ctx))));
            a_.test8_mem_imm(mem(RAX, D(fb.first)), fb.second);
            a_.jcc(CC_NE, slow);
            if (root) {
                a_.mov_load(RAX, mem(RAX, D(Context::jit_call_offset())));
                a_.mov_imm64(RCX, std::bit_cast<uint64_t>(Value()));
                a_.cmp_load(RCX, mem(RAX, D(offsetof(CallState, new_target))));
                a_.jcc(CC_NE, slow);
            }
        }
        // The realm the image was taken in (its prototype and its context are in it), with one engine.
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.realm));
        a_.mov_load(RAX, mem(RAX, 0));
        a_.mov_imm64(RCX, img[Function::kClosureImageWords - 1]);
        a_.cmp(RAX, RCX);
        a_.jcc(CC_NE, slow);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.live_engines));
        a_.cmp_mem_imm(mem(RAX, 0), 1);
        a_.jcc(CC_A, slow);
        // The executable as the plain path leaves it: the template's scope chain, no self binding, the template's length (each written there by the first closure).
        a_.mov_imm64(RDX, exe);
        a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(tpl->outer_scope_chain.get()));
        static_assert(sizeof(std::shared_ptr<const ClosureScopeChain>) == 2 * sizeof(void*), "a shared pointer is the pointer, then its count");
        a_.cmp_load(RCX, mem(RDX, D(offsetof(FunctionExecutable, outer_scope_chain))));
        a_.jcc(CC_NE, slow);
        a_.cmp8_mem_imm(mem(RDX, D(offsetof(FunctionExecutable, needs_self_binding))), 0);
        a_.jcc(CC_NE, slow);
        a_.cmp32_mem_imm(mem(RDX, D(offsetof(FunctionExecutable, declared_length))), static_cast<int32_t>(tpl->declared_length));
        a_.jcc(CC_NE, slow);
        // The scope: there, and marked (referenced, and escaped when the closure needs it) or one step from a scope that is.
        a_.mov_load(R11, mem(RSP, D(kPushBytes)));
        a_.test(R11, R11);
        a_.jcc(CC_E, slow);
        if (tpl->capture_free) {
            // (A closure that captures nothing hangs from the outermost scope: walked to here, and kept where the scope operand was.)
            Label& walk = new_label();
            Label& top = new_label();
            a_.bind(walk);
            a_.mov_load(RAX, mem(R11, D(Environment::jit_outer_offset())));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, top);
            a_.mov(R11, RAX);
            a_.jmp(walk);
            a_.bind(top);
            a_.mov_store(mem(RSP, D(kPushBytes)), R11);
        }
        auto marked_or_next = [&](size_t flag_off) {
            Label& ok = new_label();
            a_.cmp8_mem_imm(mem(R11, D(flag_off)), 0);
            a_.jcc(CC_NE, ok);
            a_.mov_load(RAX, mem(R11, D(Environment::jit_outer_offset())));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, ok);
            a_.cmp8_mem_imm(mem(RAX, D(flag_off)), 0);
            a_.jcc(CC_E, slow);
            a_.bind(ok);
        };
        marked_or_next(Environment::jit_referenced_offset());
        if (tpl->needs_outer_env) marked_or_next(Environment::jit_escaped_offset());
        emit_alloc_cell(sizeof(Function), ja, slow);
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(img));
        emit_copy_words(sizeof(Function) / 8);
        a_.mov_load(R11, mem(RSP, D(kPushBytes)));
        a_.mov_store(mem(RAX, D(JitObjectLayout::function_closure_environment())), R11);
        if (arrow) {
            // Its `this`: the operand, or the root frame's own (its context's call state, as make_plain_arrow reads it).
            if (root) {
                a_.mov_load(RCX, mem(RBX, D(offsetof(VM::Frame, ctx))));
                a_.mov_load(RCX, mem(RCX, D(Context::jit_call_offset())));
                a_.mov_load(RCX, mem(RCX, D(offsetof(CallState, this_value))));
            } else {
                a_.mov_load(RCX, mem(RSP, 0));
            }
            a_.mov_store(mem(RAX, D(Function::jit_arrow_this_offset())), RCX);
        }
        if (!tpl->capture_free && (tpl->needs_own_context() || root)) {
            // A template that takes the context of the code that makes it (one of a script with no name), or the root's closure made by a frame with no call
            // info, whose context is its own and not borrowed: that context, marked as reached by a closure. (Otherwise the realm's, as the image has it.)
            static const auto xb = [] { size_t b; uint8_t m; Context::jit_exposed_bit(b, m); return std::pair<size_t, uint8_t>(b, m); }();
            Label& keep = new_label();
            if (!tpl->needs_own_context()) {
                a_.cmp_mem_imm(mem(RBX, static_cast<int32_t>(kOffCallInfo)), 0);
                a_.jcc(CC_NE, keep);
            }
            a_.mov_load(RCX, mem(RBX, D(offsetof(VM::Frame, ctx))));
            a_.mov_store(mem(RAX, D(JitCallLayout::function_closure_context())), RCX);
            a_.movzx8_load(RDX, mem(RCX, D(xb.first)));
            a_.or32_imm(RDX, xb.second);
            a_.mov_store8(mem(RCX, D(xb.first)), RDX);
            a_.bind(keep);
        }
        if (n.aux && !(n.imm2 & 1)) {
            // (The name SetFunctionNameIfUnnamed gives it, which its executable already holds: see the builder.)
            a_.movzx8_load(RCX, mem(RAX, D(bits.eb)));
            a_.and32_imm(RCX, static_cast<int32_t>(static_cast<uint8_t>(~bits.em)));
            a_.mov_store8(mem(RAX, D(bits.eb)), RCX);
        }
        if (tpl->body_is_strict) {
            a_.movzx8_load(RCX, mem(RAX, D(bits.sb)));
            a_.or32_imm(RCX, bits.sm);
            a_.mov_store8(mem(RAX, D(bits.sb)), RCX);
        } else {
            Label& lax = new_label();
            a_.mov_load(RCX, mem(RBX, D(offsetof(VM::Frame, ctx))));
            a_.mov_load(RCX, mem(RCX, D(Context::jit_call_offset())));
            a_.cmp8_mem_imm(mem(RCX, D(offsetof(CallState, strict))), 0);
            a_.jcc(CC_E, lax);
            a_.movzx8_load(RCX, mem(RAX, D(bits.sb)));
            a_.or32_imm(RCX, bits.sm);
            a_.mov_store8(mem(RAX, D(bits.sb)), RCX);
            a_.bind(lax);
        }
        // The function's reference on its executable (ExecutableRef's copy), which its destructor gives back.
        a_.mov_imm64(RCX, exe);
        a_.mov_load32(RDX, mem(RCX, D(FunctionExecutable::jit_ref_count_offset())));
        a_.add32_imm(RDX, 1);
        a_.mov_store32(mem(RCX, D(FunctionExecutable::jit_ref_count_offset())), RDX);
        a_.mov_store8_imm(mem(R11, D(Environment::jit_referenced_offset())), 1);
        if (tpl->needs_outer_env) a_.mov_store8_imm(mem(R11, D(Environment::jit_escaped_offset())), 1);
        a_.mov_imm64(RCX, 0x7FF9000000000000ull);
        a_.or_(RAX, RCX);
        return true;
    }
    // An object literal made in place (V8's inline allocation): the template's checks helper_new_literal makes, then a slot from the lane's active block the way
    // HeapBlock::try_allocate picks one, the bytes accounted the way allocate_in_lane does, and the template's image copied in. Every check that can fail comes before
    // anything is written, and each one goes to `slow` (the helper). RAX holds the boxed object at the end; false when nothing was emitted.
    bool emit_inline_literal(uint64_t tmpl, Label& slow) {
        using LT = BytecodeChunk::IcFeedback::LiteralTemplate;
        static const bool off = std::getenv("QUANTA_NO_INLINE_ALLOC") != nullptr;
        const auto* t = reinterpret_cast<const LT*>(tmpl);
        if (off || !t || !t->shape || t->image_shape != t->shape || t->image_count != t->count) return false;
        const size_t words = t->image.size();
        if (words * 8 < sizeof(Object) + sizeof(ButterflyCore) || words > 64) return false;
        const size_t size = words * 8;
        Heap::JitAlloc ja;
        if (!Heap::jit_pure_alloc(size, CellKind::Object, ja, &g_.tv.alloc)) return false;
        static_assert(sizeof(std::vector<uint64_t>) == 3 * sizeof(void*), "the image vector is begin, end, capacity");
        const int32_t img = static_cast<int32_t>(offsetof(LT, image));
        auto D = [](size_t v) { return static_cast<int32_t>(v); };
        // The template still describes this object (helper_new_literal's test), in this realm, with one engine.
        a_.mov_imm64(R11, tmpl);
        a_.mov_load(RAX, mem(R11, D(offsetof(LT, shape))));
        a_.test(RAX, RAX);
        a_.jcc(CC_E, slow);
        a_.cmp_load(RAX, mem(R11, D(offsetof(LT, image_shape))));
        a_.jcc(CC_NE, slow);
        a_.movzx16_load(RAX, mem(R11, D(offsetof(LT, count))));
        a_.movzx16_load(RCX, mem(R11, D(offsetof(LT, image_count))));
        a_.cmp32(RAX, RCX);
        a_.jcc(CC_NE, slow);
        a_.mov_load(RAX, mem(R11, img + 8));
        a_.mov_load(RCX, mem(R11, img));
        a_.sub(RAX, RCX);
        a_.cmp_imm(RAX, D(size));
        a_.jcc(CC_NE, slow);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.realm));
        a_.mov_load(RAX, mem(RAX, 0));
        a_.test(RAX, RAX);
        a_.jcc(CC_E, slow);
        a_.mov_load(RAX, mem(RAX, D(offsetof(Realm, object_proto))));
        a_.cmp_load(RAX, mem(R11, D(offsetof(LT, image_proto))));
        a_.jcc(CC_NE, slow);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.live_engines));
        a_.cmp_mem_imm(mem(RAX, 0), 1);
        a_.jcc(CC_A, slow);
        emit_alloc_cell(size, ja, slow);
        // The image, and the butterfly pointer the cell's own (adopt_copied_inline_butterfly).
        a_.mov_imm64(R11, tmpl);
        a_.mov_load(R11, mem(R11, img));
        emit_copy_words(words);
        a_.lea(RCX, mem(RAX, D(sizeof(Object) + sizeof(ButterflyCore))));
        a_.mov_store(mem(RAX, D(JitObjectLayout::butterfly())), RCX);
        a_.mov_imm64(RCX, static_cast<uint64_t>(kTopObject) << 48);
        a_.or_(RAX, RCX);
        return true;
    }
    void emit_node(int32_t id);
    void emit_term(int32_t blk, size_t layout_index);
    void emit_phi_moves(int32_t from, int32_t to);
    void emit_box_inline(Reg d, Xmm s);      // d = boxed(s), using RCX
    // After a store of `val` into the object `o`: tells the collector unless the value cannot hold a cell.
    // `container`: the collector is told of the container itself (remembered, and traced whole at the next minor), as Collector::write_barrier tells it, and not of
    // the value: for a big object a slot of which is written over and over (a global the program keeps assigning), where recording each value would root them all.
    void emit_barrier_check(int32_t val_node, Reg o, Reg v, bool container = false, bool fresh = false);
    // Whether `obj` is the array a K::NewArray of this unit made with room for an element at `index`.
    uint32_t literal_size(int32_t obj) const {
        for (int32_t x = obj; x >= 0;) {
            const Node& nd = g_.n[x];
            if (nd.op == K::NewArray) return nd.aux;
            if (nd.op != K::CheckObj && nd.op != K::ToTagged) return 0;
            x = nd.a;
        }
        return 0;
    }
    bool fresh_literal(int32_t obj, uint32_t index) const {
        for (int32_t x = obj; x >= 0;) {
            const Node& nd = g_.n[x];
            if (nd.op == K::NewArray) return index < nd.aux;
            if (nd.op != K::CheckObj && nd.op != K::ToTagged) return false;
            x = nd.a;
        }
        return false;
    }
    void emit_barrier_filter(Reg o, Reg v, Label& back);
    void emit_append_in_place(Reg o, Reg i, Reg v, int32_t val_node, Label& done);
    // The same for a store into the environment whose address is in RAX.
    void emit_env_barrier_check(int32_t val_node, Reg v, bool fresh = false);
    void emit_deopt_stub(int32_t state);
    void emit_deopt_routine();
    // CheckNum's slow side shared by the unit (x86): the tagged value in RCX; NaN or an infinity comes back as its double in XMM15 with ZF set, anything else with ZF clear.
    // A call that threw (the helper's -1: kStepFinished with the exception pending) or asks for a rethrow (-2) in a unit with nothing to put back
    // first: one exit of each for the unit, not one per call.
    Label* threw_exit_ = nullptr;
    Label* rethrow_exit_ = nullptr;
    bool shared_exits_done_ = false;
    Label& threw_exit() { if (!threw_exit_) { threw_exit_ = &new_label(); if (shared_exits_done_) why_ = "an exit asked for after the shared exits"; } return *threw_exit_; }
    Label& rethrow_exit() { if (!rethrow_exit_) { rethrow_exit_ = &new_label(); if (shared_exits_done_) why_ = "an exit asked for after the shared exits"; } return *rethrow_exit_; }
    void emit_shared_exits() {
        shared_exits_done_ = true;
        if (threw_exit_) { a_.bind(*threw_exit_); a_.mov_imm32(RAX, static_cast<uint32_t>(kStepFinished)); a_.jmp(step_exit_); }
        if (rethrow_exit_) { a_.bind(*rethrow_exit_); a_.mov_imm32(RAX, static_cast<uint32_t>(kStepRethrow)); a_.jmp(step_exit_); }
    }
    Label* num_stub_ = nullptr;
    // ToI32's slow side shared by the unit (x86): the double in XMM15. A number from 2^31 up to 2^63 wraps (its low 32 bits), NaN and the infinities are 0
    // (ECX, ZF set); a finite number past 2^63 comes back with ZF clear.
    Label* i32_stub_ = nullptr;
    void emit_i32_stub() {
#ifndef QUANTA_JIT_ARCH_A64
        Label& wide = new_label();
        Label& zero = new_label();
        a_.bind(*i32_stub_);
        a_.cvttsd2si64(RCX, XMM15);
        a_.mov_imm64(RDX, 0x8000000000000000ull);
        a_.cmp(RCX, RDX);
        a_.jcc(CC_E, wide);
        a_.cmp(RCX, RCX);
        a_.ret();
        a_.bind(wide);
        a_.movapd(XMM14, XMM15);
        a_.subsd(XMM14, XMM15);          // NaN for NaN and the infinities, 0 for the finite out-of-range
        a_.ucomisd(XMM14, XMM14);
        a_.jcc(CC_P, zero);
        a_.test(RDX, RDX);               // (RDX is not 0: ZF clear)
        a_.ret();
        a_.bind(zero);
        a_.xor32(RCX, RCX);              // (ZF set)
        a_.ret();
#endif
    }
    void emit_num_stub() {
#ifndef QUANTA_JIT_ARCH_A64
        Label& nan = new_label();
        Label& ninf = new_label();
        Label& pinf = new_label();
        a_.bind(*num_stub_);
        a_.mov(RDX, RCX);
        a_.shr_imm(RDX, 48);
        a_.cmp32_imm(RDX, 0x7FF8);
        a_.jcc(CC_E, nan);
        a_.cmp32_imm(RDX, 0x7FFA);
        a_.jcc(CC_E, ninf);
        a_.cmp32_imm(RDX, 0x7FFB);
        a_.jcc(CC_E, pinf);
        a_.ret();                                     // (ZF clear: the last compare was unequal)
        auto give = [&](Label& l, uint64_t bits) {
            a_.bind(l);
            a_.mov_imm64(RDX, bits);
            a_.movq_to_xmm(XMM15, RDX);
            a_.cmp(RDX, RDX);
            a_.ret();
        };
        give(nan, 0x7FF8000000000000ull);
        give(ninf, 0xFFF0000000000000ull);
        give(pinf, 0x7FF0000000000000ull);
#endif
    }
    std::unique_ptr<DeoptTable> deopt_table_ = std::make_unique<DeoptTable>();
    Label deopt_routine_;
public:
    std::unique_ptr<DeoptTable> take_deopt_table() { return std::move(deopt_table_); }
private:
    void emit_state_flush(const State& st);
    void emit_rt_exits(int32_t state);
    // The registers a call into C++ has to keep: all the caller-saved ones the unit uses (a cold path, or anything that does not say), or the ones whose values live across the
    // node being emitted (cur_ls_: not the operands the node ends, not its result, but what a deoptimization after it still reads).
    struct LiveSet { uint32_t gm = 0, xm = 0; bool valid = false; bool callee_saved = false; };
    LiveSet cur_ls_;
    LiveSet live_across(int32_t id) const;
    std::vector<int32_t> ivl_start_, ivl_end_;
    std::vector<int32_t> split_slot_;     // per value: a stack slot written when it is made, read past its register's end (frame states only), or -1
    int32_t cur_pos_ = 0;                 // the position (pos_) of what is being emitted; past the end, in the cold code
    bool split_read(int32_t id) const { return id < static_cast<int32_t>(split_slot_.size()) && split_slot_[id] >= 0 && cur_pos_ > ivl_end_[id]; }
    struct InReg { int32_t start, end, id; uint32_t gm, xm; };
    std::vector<InReg> in_regs_;      // the values that have a register, by where they start
    void save_live(int32_t& bytes, const LiveSet* ls = nullptr);
    void str_bytes_eq(Reg a, Reg b, Reg s1, Reg s2, Label& yes, Label& no, Label& slow);
    // The same with four registers to spare, so nothing is kept in memory on the way: the byte counts, then the words of two strings of 4 to 16 bytes
    // compared in place (shorter ones, and the rest, as str_bytes_eq does).
    void str_bytes_eq4(Reg a, Reg b, Reg s1, Reg s2, Reg s3, Reg s4, Label& yes, Label& no, Label& slow);
    // str_bytes_eq4 when two more of RAX, RCX, RDX and R11 than the two given are free of a and b, else str_bytes_eq.
    void str_bytes_eq_any(Reg a, Reg b, Label& yes, Label& no, Label& slow) {
        Reg sc[4]; int k = 0;
        for (Reg r : {R11, RCX, RDX, RAX}) if (r != a && r != b && k < 4) sc[k++] = r;
        if (k == 4 && config().str_eq4) str_bytes_eq4(a, b, sc[0], sc[1], sc[2], sc[3], yes, no, slow);
        else str_bytes_eq(a, b, sc[0], sc[1], yes, no, slow);
    }
    void restore_live(int32_t bytes, const LiveSet* ls = nullptr);
    void emit_prologue_epilogue();
    // A call into C++: the target in RAX, and the shadow space the Microsoft convention wants below the arguments.
    void call_c(const void* fn) {
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(fn));
        if (abi::kShadow) a_.sub_imm(RSP, abi::kShadow);
        a_.call_reg(RAX);
        if (abi::kShadow) a_.add_imm(RSP, abi::kShadow);
    }
    int32_t xmm_save_off_ = 0;     // Microsoft convention: where xmm6-xmm15 are kept while the code runs
};

constexpr Reg Emitter::kGprPool[];

inline bool Emitter::allocate() {
    const size_t nn = g_.n.size();
    pos_.assign(nn, -1);
    bstart_.assign(g_.b.size(), -1);
    bend_.assign(g_.b.size(), -1);
    order_ = g_.rpo;
    int32_t p = 0;
    for (int32_t blk : order_) {
        bstart_[blk] = p;
        for (int32_t id : g_.b[blk].nodes) { pos_[id] = g_.n[id].op == K::Phi ? bstart_[blk] : p; p += 2; }
        bend_[blk] = p;
        p += 2;
    }
    const size_t words = (nn + 63) / 64;
    std::vector<std::vector<uint64_t>> live_in(g_.b.size(), std::vector<uint64_t>(words, 0)),
                                       live_out(g_.b.size(), std::vector<uint64_t>(words, 0));
    auto setb = [&](std::vector<uint64_t>& v, int32_t i) { v[i >> 6] |= 1ull << (i & 63); };
    auto clrb = [&](std::vector<uint64_t>& v, int32_t i) { v[i >> 6] &= ~(1ull << (i & 63)); };
    auto getb = [&](const std::vector<uint64_t>& v, int32_t i) { return (v[i >> 6] >> (i & 63)) & 1; };

    // Operands of a node that matter for liveness (including the values a guard's frame state needs).
    auto for_uses = [&](int32_t id, auto&& fn) {
        const Node& n = g_.n[id];
        if (n.op == K::Phi) return;
        if (n.a >= 0 && needs_loc(n.a)) fn(n.a);
        if (n.b >= 0 && needs_loc(n.b)) fn(n.b);
        if (n.c >= 0 && needs_loc(n.c)) fn(n.c);
        for (int32_t o : n.ins) if (o >= 0 && needs_loc(o)) fn(o);
        if (n.state >= 0) for (auto& [v, d] : g_.states[n.state].defs) if (needs_loc(d)) fn(d);
    };
    auto phi_operand = [&](int32_t succ, int32_t pred) -> std::vector<int32_t> {
        std::vector<int32_t> r;
        const Block& S = g_.b[succ];
        size_t idx = 0;
        for (; idx < S.preds.size(); idx++) if (S.preds[idx] == pred) break;
        for (int32_t id : S.nodes) {
            if (g_.n[id].op != K::Phi) break;
            if (!g_.n[id].dead && idx < g_.n[id].ins.size() && needs_loc(g_.n[id].ins[idx])) r.push_back(g_.n[id].ins[idx]);
        }
        return r;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
            const int32_t blk = *it;
            std::vector<uint64_t> out(words, 0);
            for (int32_t s : g_.b[blk].succs) {
                for (size_t w = 0; w < words; w++) out[w] |= live_in[s][w];
                for (int32_t o : phi_operand(s, blk)) setb(out, o);
            }
            std::vector<uint64_t> live = out;
            const Term& t = g_.b[blk].term;
            if ((t.kind == T::Branch || t.kind == T::Return || t.kind == T::StepBranch) && t.cond >= 0 && needs_loc(t.cond)) setb(live, t.cond);
            const auto& nodes = g_.b[blk].nodes;
            for (auto nit = nodes.rbegin(); nit != nodes.rend(); ++nit) {
                const int32_t id = *nit;
                if (needs_loc(id)) clrb(live, id);
                for_uses(id, [&](int32_t u) { setb(live, u); });
            }
            if (live != live_in[blk]) { live_in[blk] = live; changed = true; }
            if (out != live_out[blk]) { live_out[blk] = out; changed = true; }
        }
    }

    // Intervals: one range per value, no holes.
    std::vector<int32_t> start(nn, INT32_MAX), end(nn, -1);
    std::vector<int32_t> ids;
    for (int32_t blk : order_) {
        for (int32_t id : g_.b[blk].nodes) {
            if (!needs_loc(id)) continue;
            start[id] = pos_[id];
            end[id] = pos_[id];
            ids.push_back(id);
        }
    }
    for (int32_t blk : order_) {
        // (Only the values live at the block's ends are visited, not every value of the unit for every block.)
        for (size_t w = 0; w < words; w++) {
            for (uint64_t bits = live_in[blk][w]; bits; bits &= bits - 1) {
                const size_t id = w * 64 + static_cast<size_t>(__builtin_ctzll(bits));
                start[id] = std::min(start[id], bstart_[blk]);
                end[id] = std::max(end[id], bstart_[blk]);
            }
            for (uint64_t bits = live_out[blk][w]; bits; bits &= bits - 1) {
                const size_t id = w * 64 + static_cast<size_t>(__builtin_ctzll(bits));
                end[id] = std::max(end[id], bend_[blk]);
            }
        }
        for (int32_t id : g_.b[blk].nodes) {
            for_uses(id, [&](int32_t u) { end[u] = std::max(end[u], pos_[id]); });
        }
        const Term& t = g_.b[blk].term;
        if ((t.kind == T::Branch || t.kind == T::Return || t.kind == T::StepBranch) && t.cond >= 0 && needs_loc(t.cond))
            end[t.cond] = std::max(end[t.cond], bend_[blk]);
    }
    // A step clobbers every register and the tier does not save them: a value that is live across one gets a stack slot for its whole life (QUANTA_OPT_SPILLSTEP=0: such a unit
    // is refused). Found on real liveness, not on the intervals, which have no holes and so overlap steps they are dead at.
    static const bool spill_step = !std::getenv("QUANTA_OPT_SPILLSTEP") || std::getenv("QUANTA_OPT_SPILLSTEP")[0] != '0';
    std::vector<uint8_t> crosses_step(nn, 0);
    for (int32_t blk : order_) {
        std::vector<uint64_t> live = live_out[blk];
        const Term& t = g_.b[blk].term;
        if ((t.kind == T::Branch || t.kind == T::Return || t.kind == T::StepBranch) && t.cond >= 0 && needs_loc(t.cond)) setb(live, t.cond);
        const auto& nodes = g_.b[blk].nodes;
        for (auto nit = nodes.rbegin(); nit != nodes.rend(); ++nit) {
            const int32_t id = *nit;
            if (g_.n[id].op == K::Step && !g_.n[id].light) {
                std::vector<uint64_t> after = live;
                clrb(after, id);
                for (size_t w = 0; w < words; w++) {
                    if (after[w] && !spill_step) return fail("value live across a step");
                    for (uint64_t bits = after[w]; bits; bits &= bits - 1) crosses_step[w * 64 + static_cast<size_t>(__builtin_ctzll(bits))] = 1;
                }
            }
            if (needs_loc(id)) clrb(live, id);
            for_uses(id, [&](int32_t u) { setb(live, u); });
        }
    }

    // The same liveness without what frame states keep (a value only a deoptimization reads after its last use): where each value's own uses end. A value
    // whose life goes on only for frame states can leave its register there and be read from a stack slot written when it is made (split_slot_).
    std::vector<int32_t> rend(nn, -1);
    if (config().split_ranges) {
        auto for_real = [&](int32_t id, auto&& fn) {
            const Node& n = g_.n[id];
            if (n.op == K::Phi) return;
            if (n.a >= 0 && needs_loc(n.a)) fn(n.a);
            if (n.b >= 0 && needs_loc(n.b)) fn(n.b);
            if (n.c >= 0 && needs_loc(n.c)) fn(n.c);
            for (int32_t o : n.ins) if (o >= 0 && needs_loc(o)) fn(o);
        };
        std::vector<std::vector<uint64_t>> rin(g_.b.size(), std::vector<uint64_t>(words, 0)), rout(g_.b.size(), std::vector<uint64_t>(words, 0));
        for (bool changed = true; changed;) {
            changed = false;
            for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
                const int32_t blk = *it;
                std::vector<uint64_t> out(words, 0);
                for (int32_t sc : g_.b[blk].succs) {
                    for (size_t w = 0; w < words; w++) out[w] |= rin[sc][w];
                    for (int32_t o : phi_operand(sc, blk)) setb(out, o);
                }
                std::vector<uint64_t> live = out;
                const Term& t = g_.b[blk].term;
                if ((t.kind == T::Branch || t.kind == T::Return || t.kind == T::StepBranch) && t.cond >= 0 && needs_loc(t.cond)) setb(live, t.cond);
                const auto& nodes = g_.b[blk].nodes;
                for (auto nit = nodes.rbegin(); nit != nodes.rend(); ++nit) {
                    const int32_t id = *nit;
                    if (needs_loc(id)) clrb(live, id);
                    for_real(id, [&](int32_t u) { setb(live, u); });
                }
                if (live != rin[blk]) { rin[blk] = live; changed = true; }
                if (out != rout[blk]) { rout[blk] = out; changed = true; }
            }
        }
        for (int32_t blk : order_) {
            for (int32_t id : g_.b[blk].nodes) if (needs_loc(id)) rend[id] = std::max(rend[id], pos_[id]);
            for (size_t w = 0; w < words; w++) {
                for (uint64_t bits = rin[blk][w]; bits; bits &= bits - 1) { const size_t id = w * 64 + static_cast<size_t>(__builtin_ctzll(bits)); rend[id] = std::max(rend[id], bstart_[blk]); }
                for (uint64_t bits = rout[blk][w]; bits; bits &= bits - 1) { const size_t id = w * 64 + static_cast<size_t>(__builtin_ctzll(bits)); rend[id] = std::max(rend[id], bend_[blk]); }
            }
            for (int32_t id : g_.b[blk].nodes) for_real(id, [&](int32_t u) { rend[u] = std::max(rend[u], pos_[id]); });
            const Term& t = g_.b[blk].term;
            if ((t.kind == T::Branch || t.kind == T::Return || t.kind == T::StepBranch) && t.cond >= 0 && needs_loc(t.cond)) rend[t.cond] = std::max(rend[t.cond], bend_[blk]);
        }
    }

    // How much each value is used, a use in a loop counting 8 times a use outside it for every level of nesting (the natural loops of the back edges).
    std::vector<int32_t> depth(g_.b.size(), 0), rpo_index(g_.b.size(), -1);
    for (size_t i = 0; i < order_.size(); i++) rpo_index[order_[i]] = static_cast<int32_t>(i);
    for (int32_t blk : order_)
        for (int32_t sc : g_.b[blk].succs) {
            if (rpo_index[sc] < 0 || rpo_index[sc] > rpo_index[blk]) continue;
            std::vector<uint8_t> in(g_.b.size(), 0);
            std::vector<int32_t> work{blk};
            in[sc] = 1;
            while (!work.empty()) {
                const int32_t x = work.back();
                work.pop_back();
                if (in[x] && x != blk) continue;
                in[x] = 1;
                for (int32_t pr : g_.b[x].preds) if (!in[pr] && rpo_index[pr] >= 0) work.push_back(pr);
            }
            for (size_t i = 0; i < in.size(); i++) if (in[i]) depth[i]++;
        }
    std::vector<double> weight(nn, 0.0);
    auto level = [&](int32_t blk) { double w = 1; for (int d = std::min(depth[blk], 5); d > 0; d--) w *= 8; return w; };
    for (int32_t blk : order_) {
        const double w = level(blk);
        for (int32_t id : g_.b[blk].nodes) {
            if (needs_loc(id)) weight[id] += w;
            // (What a guard's frame state keeps alive is only read when it fails, from wherever it is: it does not count.)
            const Node& nd = g_.n[id];
            if (nd.op == K::Phi) continue;
            for (int32_t o : {nd.a, nd.b, nd.c}) if (o >= 0 && needs_loc(o)) weight[o] += w;
            for (int32_t o : nd.ins) if (o >= 0 && needs_loc(o)) weight[o] += w;
        }
        const Term& t = g_.b[blk].term;
        if ((t.kind == T::Branch || t.kind == T::Return || t.kind == T::StepBranch) && t.cond >= 0 && needs_loc(t.cond)) weight[t.cond] += w;
        for (int32_t sc : g_.b[blk].succs) for (int32_t o : phi_operand(sc, blk)) weight[o] += w;
    }

    std::sort(ids.begin(), ids.end(), [&](int32_t x, int32_t y) { return start[x] != start[y] ? start[x] < start[y] : x < y; });
    // Where each value's block is, for the weight of the store a split value's definition makes.
    std::vector<double> def_w(nn, 1.0);
    for (int32_t blk : order_) { const double w = level(blk); for (int32_t id : g_.b[blk].nodes) def_w[id] = w; }
    // One allocation over the intervals [start, endv]; split: the values whose register ends at their own last use (rend). The cost: the weighted uses of the values
    // that got no register, and the weighted stores of the split ones.
    // The phis each value is an input of.
    std::vector<std::vector<int32_t>> phi_users(nn);
    for (int32_t blk : order_)
        for (int32_t id : g_.b[blk].nodes) {
            if (g_.n[id].op != K::Phi) break;
            if (g_.n[id].dead) continue;
            for (int32_t in : g_.n[id].ins) if (in >= 0 && needs_loc(in)) phi_users[in].push_back(id);
        }
    auto alloc_once = [&](const std::vector<int32_t>& endv, const std::vector<uint8_t>& split, std::vector<Loc>& locs, int32_t& slots, uint32_t& ugpr, uint32_t& uxmm) -> double {
    const std::vector<int32_t>& end = endv;
    std::vector<Loc>& loc_ = locs;
    int32_t& nslots_ = slots;
    uint32_t& used_gpr_ = ugpr;
    uint32_t& used_xmm_ = uxmm;
    loc_.assign(nn, Loc{});
    std::vector<int32_t> active_g, active_x;
    uint32_t free_g = 0, free_x = 0;
    for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if (!(native_ && kGprPool[i] == R12)) free_g |= 1u << i;
    for (int r = kXmmFirst; r <= kXmmLast; r++) free_x |= 1u << r;
    auto gpr_index = [&](uint8_t reg) { for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if (kGprPool[i] == reg) return static_cast<int>(i); return -1; };
    // A value on the stack shares the slot of a phi it is an input of (or a phi the slot of one of its inputs) when the two lives do not meet: the move
    // on the edge between them is then from the slot to itself, which is no move. Each slot remembers where the last value in it ends.
    std::vector<int32_t> slot_end;
    auto stack_slot = [&](int32_t v) -> int32_t {
        if (config().share_phi_slots) {
            auto try_slot = [&](int32_t other) -> int32_t {
                if (other < 0 || other == v || loc_[other].kind != kStack || g_.n[other].rep != g_.n[v].rep) return -1;
                const int32_t sl = loc_[other].slot;
                if (sl < 0 || static_cast<size_t>(sl) >= slot_end.size() || slot_end[sl] >= start[v]) return -1;
                return sl;
            };
            int32_t sl = -1;
            for (int32_t ph : phi_users[v]) if ((sl = try_slot(ph)) >= 0) break;
            if (sl < 0 && g_.n[v].op == K::Phi) for (int32_t in : g_.n[v].ins) if ((sl = try_slot(in)) >= 0) break;
            if (sl >= 0) { slot_end[sl] = end[v]; return sl; }
        }
        const int32_t sl = nslots_++;
        if (static_cast<size_t>(sl) >= slot_end.size()) slot_end.resize(sl + 1, -1);
        slot_end[sl] = end[v];
        return sl;
    };
    for (int32_t id : ids) {
        if (crosses_step[id]) { loc_[id] = {kStack, 0, stack_slot(id)}; continue; }
        const bool fp = g_.n[id].rep == Rep::F64;
        auto& active = fp ? active_x : active_g;
        uint32_t& freem = fp ? free_x : free_g;
        // Expire.
        for (size_t i = 0; i < active.size();) {
            const int32_t o = active[i];
            if (end[o] < start[id]) {
                if (loc_[o].kind == kGpr) freem |= 1u << gpr_index(loc_[o].reg);
                else if (loc_[o].kind == kXmm) freem |= 1u << loc_[o].reg;
                active[i] = active.back();
                active.pop_back();
            } else i++;
        }
        // A double operation whose first operand ends here takes that operand's register: the emitted code is then the one instruction and not a copy and the instruction.
        if (fp) {
            const Node& nd = g_.n[id];
            if ((nd.op == K::AddF || nd.op == K::SubF || nd.op == K::MulF || nd.op == K::DivF) && nd.a >= 0 && nd.a != nd.b && needs_loc(nd.a) && loc_[nd.a].kind == kXmm &&
                end[nd.a] == start[id]) {
                auto it = std::find(active.begin(), active.end(), nd.a);
                if (it != active.end()) {
                    loc_[id] = loc_[nd.a];
                    active.erase(it);
                    active.push_back(id);
                    continue;
                }
            }
        }
        // An integer add or subtract whose first operand ends here takes that operand's register too (`i + 1` at the end of a loop: the back edge's move from
        // the sum to the loop variable is then no move at all). The emitter undoes the operation on the way out when it overflows.
        if (!fp && config().coalesce_add) {
            const Node& nd = g_.n[id];
            const bool coalescing_op = nd.op == K::AddI || nd.op == K::SubI ||
                (config().coalesce_bits && (nd.op == K::AndI || nd.op == K::OrI || nd.op == K::XorI || nd.op == K::ShlI || nd.op == K::SarI || nd.op == K::ShrI || nd.op == K::NotI));
            if (coalescing_op && nd.a >= 0 && nd.a != nd.b && needs_loc(nd.a) && loc_[nd.a].kind == kGpr && end[nd.a] == start[id] &&
                (nd.b < 0 || g_.n[nd.b].op == K::ConstI32 || !needs_loc(nd.b) || loc_[nd.b].kind != kGpr || loc_[nd.b].reg != loc_[nd.a].reg)) {
                auto it = std::find(active.begin(), active.end(), nd.a);
                if (it != active.end()) {
                    loc_[id] = loc_[nd.a];
                    active.erase(it);
                    active.push_back(id);
                    continue;
                }
            }
        }
        if (freem) {
            const int bit = __builtin_ctz(freem);
            freem &= ~(1u << bit);
            if (fp) { loc_[id] = {kXmm, static_cast<uint8_t>(bit), -1}; used_xmm_ |= 1u << bit; }
            else { loc_[id] = {kGpr, static_cast<uint8_t>(kGprPool[bit]), -1}; used_gpr_ |= 1u << bit; }
            active.push_back(id);
            continue;
        }
        // Spill the interval that is worth the least (its uses weighted by how deep in loops they are, per unit of its length); of equals, the one that ends last.
        int32_t victim = id;
        auto worth = [&](int32_t x) { return weight[x] / static_cast<double>(std::max(1, end[x] - start[x] + 1)); };
        for (int32_t o : active) {
            const double wo = worth(o), wv = worth(victim);
            if (wo < wv || (wo == wv && end[o] > end[victim])) victim = o;
        }
        if (victim == id) {
            loc_[id] = {kStack, 0, stack_slot(id)};
        } else {
            loc_[id] = loc_[victim];
            loc_[victim] = {kStack, 0, stack_slot(victim)};
            active.erase(std::find(active.begin(), active.end(), victim));
            active.push_back(id);
        }
    }
    double cost = 0;
    for (int32_t id : ids) {
        if (loc_[id].kind == kStack && !crosses_step[id]) cost += weight[id];
        else if (split[id] && loc_[id].kind != kStack) cost += def_w[id];
    }
    return cost;
    };
    std::vector<uint8_t> nosplit(nn, 0), split(nn, 0);
    std::vector<int32_t> end2 = end;
    bool any_split = false;
    if (config().split_ranges) {
        for (int32_t id : ids) {
            const Node& nd = g_.n[id];
            if (nd.op == K::Phi || crosses_step[id] || rend[id] < start[id] || end[id] - rend[id] < 8) continue;
            split[id] = 1;
            end2[id] = rend[id];
            any_split = true;
        }
    }
    std::vector<Loc> locA;
    int32_t slotsA = nslots_;
    uint32_t ugA = used_gpr_, uxA = used_xmm_;
    const double costA = alloc_once(end, nosplit, locA, slotsA, ugA, uxA);
    bool take_split = false;
    std::vector<Loc> locB;
    int32_t slotsB = nslots_;
    uint32_t ugB = used_gpr_, uxB = used_xmm_;
    if (any_split && costA > 0) {
        const double costB = alloc_once(end2, split, locB, slotsB, ugB, uxB);
        take_split = costB < costA;
    }
    split_slot_.assign(nn, -1);
    if (take_split) {
        loc_ = std::move(locB); nslots_ = slotsB; used_gpr_ = ugB; used_xmm_ = uxB;
        ivl_start_ = start;
        ivl_end_ = end2;
        for (int32_t id : ids) if (split[id] && loc_[id].kind != kStack) split_slot_[id] = nslots_++;
        else if (split[id]) ivl_end_[id] = end[id];       // (no register: the slot the whole way, as before)
    } else {
        loc_ = std::move(locA); nslots_ = slotsA; used_gpr_ = ugA; used_xmm_ = uxA;
        ivl_start_ = start;
        ivl_end_ = end;
    }
    auto gpr_index = [&](uint8_t reg) { for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if (kGprPool[i] == reg) return static_cast<int>(i); return -1; };
    in_regs_.clear();
    la_act_.clear(); la_next_ = 0; la_pos_ = -1;
    for (int32_t id : ids) {   // (sorted by start)
        const Loc& l = loc_[id];
        if (l.kind == kXmm) in_regs_.push_back({ivl_start_[id], ivl_end_[id], id, 0, 1u << l.reg});
        else if (l.kind == kGpr) { const int k = gpr_index(l.reg); if (k >= 0) in_regs_.push_back({ivl_start_[id], ivl_end_[id], id, 1u << k, 0}); }
    }
    for (int32_t blk : order_)
        for (int32_t id : g_.b[blk].nodes)
            if (!g_.n[id].dead && (g_.n[id].op == K::CallNative || g_.n[id].op == K::CallFn || g_.n[id].op == K::Rt || (g_.n[id].op == K::StepExit && g_.n[id].state >= 0)) && native_args_ < 0) { native_args_ = nslots_; nslots_ += kCallFnAreaSlots; }
    if (native_) {
        // [Frame][CallInfo][env_saves 64][resolved_envs 8][bank]: the frame of a call made through the native entry.
        if (nslots_ & 1) nslots_++;
        native_off_ = nslots_ * 8;
        const size_t bytes = ((sizeof(VM::Frame) + 15) & ~size_t(15)) + 16 + 8 * (64 + 8) + ((8 * std::max<uint32_t>(native_->nregs, 1) + 15) & ~15u);
        nslots_ += static_cast<int32_t>(bytes / 8);
    }
#ifdef QUANTA_JIT_ARCH_A64
    frame_bytes_ = ((nslots_ * 8 + 15) / 16) * 16;
#else
    frame_bytes_ = 8 + ((nslots_ * 8 + 15) / 16) * 16;
#endif
#ifdef QUANTA_JIT_WIN64
    xmm_save_off_ = frame_bytes_ - 8;      // 16-aligned: frame_bytes_ is 8 more than a multiple of 16
    frame_bytes_ += 10 * 16;               // xmm6-xmm15 are the callee's to preserve
#endif
    return true;
}

inline Reg Emitter::use_g(int32_t id, Reg scratch) {
    // (A node with an operand that is missing: the unit is not made, rather than reading what lies before the node array.)
    if (__builtin_expect(id < 0 || static_cast<size_t>(id) >= g_.n.size(), 0)) {
        if (config().log) std::fprintf(stderr, "[opt] missing operand %d of a %s node\n", id, kname(cur_op_));
        if (!why_) why_ = "a node's operand is missing";
        return scratch;
    }
    const Node& n = g_.n[id];
    switch (n.op) {
    case K::ConstTagged: case K::ConstBool: case K::ConstI32:
        a_.mov_imm64(scratch, n.imm);
        return scratch;
    default: break;
    }
    if (split_read(id)) { a_.mov_load(scratch, mem(RSP, split_slot_[id] * 8)); return scratch; }
    const Loc& l = loc_[id];
    if (l.kind == kGpr) return static_cast<Reg>(l.reg);
    if (l.kind == kStack) {
        if (spill_cache_id_ == id && spill_cache_reg_ == scratch && spill_cache_pos_ == a_.size() && spill_cache_binds_ == a_.binds && config().spill_cache) return scratch;
        a_.mov_load(scratch, slot_mem(l));
        return scratch;
    }
    if (config().log) std::fprintf(stderr, "[opt] no general register for v%d %s %s (used by %s)\n", id, kname(n.op), rname(n.rep), cur_kind_ ? cur_kind_ : "?");
    why_ = "operand without a location";
    return scratch;
}

inline Xmm Emitter::use_x(int32_t id, Xmm scratch) {
    if (__builtin_expect(id < 0 || static_cast<size_t>(id) >= g_.n.size(), 0)) {
        if (config().log) std::fprintf(stderr, "[opt] missing operand %d of a %s node\n", id, kname(cur_op_));
        if (!why_) why_ = "a node's operand is missing";
        return scratch;
    }
    const Node& n = g_.n[id];
    if (n.op == K::ConstF64) {
        a_.mov_imm64(RDX, n.imm);
        a_.movq_to_xmm(scratch, RDX);
        return scratch;
    }
    if (split_read(id)) { a_.movsd_load(scratch, mem(RSP, split_slot_[id] * 8)); return scratch; }
    const Loc& l = loc_[id];
    if (l.kind == kXmm) return static_cast<Xmm>(l.reg);
    if (l.kind == kStack) { a_.movsd_load(scratch, slot_mem(l)); return scratch; }
    if (config().log) std::fprintf(stderr, "[opt] no xmm register for v%d %s %s (used by %s)\n", id, kname(n.op), rname(n.rep), cur_kind_ ? cur_kind_ : "?");
    why_ = "operand without a location";
    return scratch;
}

inline void Emitter::stress_guard(int32_t state) {
    if (!config().stress) return;
    Label& hit = new_label();
    a_.sub32_mem_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, stress))), 1);
    a_.jcc(CC_LE, hit);
    Label* dl = &deopt_label(state);
    cold_.push_back([this, &hit, dl]() {
        a_.bind(hit);
        a_.mov_store32_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, stress))), config().stress);
        a_.jmp(*dl);
    });
}

inline Label& Emitter::deopt_label(int32_t state) {
    if (!state_label_[state]) state_label_[state] = &new_label();
    if (guard_kinds.size() <= static_cast<size_t>(state)) guard_kinds.resize(state + 1, {0, nullptr, -1});
    if (!std::get<1>(guard_kinds[state])) guard_kinds[state] = {g_.states[state].pc, cur_kind_, g_.states[state].edge_var};
    // Each kind of guard gets a stub of its own that says which one it is, then joins the state's: what the runtime learns from a deoptimization is
    // about the guard that failed, not about whichever of the guards sharing the state was emitted first.
    const auto key = std::make_tuple(state, static_cast<int>(cur_op_), cur_origin_);
    auto it = guard_labels_.find(key);
    if (it != guard_labels_.end()) return *it->second;
    Label* g = &new_label();
    guard_labels_[key] = g;
    Label* shared = state_label_[state];
    const uint32_t op = static_cast<uint32_t>(cur_op_);
    const uint32_t origin = cur_origin_;
    cold_.push_back([this, g, shared, op, origin]() {
        a_.bind(*g);
        a_.mov_store32_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, last_guard))), op);
        a_.mov_store32_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, last_origin))), origin);
        a_.jmp(*shared);
    });
    return *g;
}

// d = the boxed form of the double in `s`. Clobbers RCX.
inline void Emitter::emit_box_inline(Reg d, Xmm s) {
    Label ok, pinf, ninf;
    a_.movq_from_xmm(d, s);
    a_.mov(RCX, d);
    a_.add(RCX, RCX);
    a_.shr_imm(RCX, 53);
    a_.cmp32_imm(RCX, 0x7FF);
    a_.jcc(CC_NE, ok);
    a_.mov_imm64(RCX, 0x7FF0000000000000ull);
    a_.cmp(d, RCX);
    a_.jcc(CC_E, pinf);
    a_.mov_imm64(RCX, 0xFFF0000000000000ull);
    a_.cmp(d, RCX);
    a_.jcc(CC_E, ninf);
    a_.mov_imm64(d, 0x7FF8000000000000ull);
    a_.jmp(ok);
    a_.bind(pinf);
    a_.mov_imm64(d, 0x7FFB000000000000ull);
    a_.jmp(ok);
    a_.bind(ninf);
    a_.mov_imm64(d, 0x7FFA000000000000ull);
    a_.bind(ok);
}

// A cell the collector has never marked records nothing when a value is stored into it while no major cycle is open (helper_barrier_value's filter: marks are
// sticky, and only a cycle sets one). An object a K::NewObject or K::NewLiteral of this unit has just made is such a cell until something can collect: a call, an
// allocation, a safepoint, anything that runs script. Walking each block in order (and into a block whose one predecessor jumps or branches to it), the stores into
// such an object before any of that are marked here; their barrier only asks whether a major is open.
inline void Emitter::compute_fresh_stores() {
    fresh_store_.assign(g_.n.size(), 0);
    if (!config().fresh_barrier) return;
    std::vector<std::vector<int32_t>> out(g_.b.size());
    std::vector<uint8_t> done(g_.b.size(), 0);
    auto root = [&](int32_t x) {
        while (x >= 0 && (g_.n[x].op == K::CheckObj || g_.n[x].op == K::ToTagged)) x = g_.n[x].a;
        return x;
    };
    for (int32_t blk : order_) {
        std::vector<int32_t> fresh;
        const Block& B = g_.b[blk];
        if (B.preds.size() == 1 && done[B.preds[0]]) {
            const T k = g_.b[B.preds[0]].term.kind;
            if (k == T::Jump || k == T::Branch) fresh = out[B.preds[0]];
        }
        for (int32_t id : B.nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead) continue;
            switch (nd.op) {
            case K::NewObject: case K::NewLiteral:
                fresh.clear();                                  // (its allocation may have collected: what was fresh before it is not any more)
                fresh.push_back(id);
                break;
            // An array literal the unit makes, and the elements it writes into it in place (DefineElem's fresh_literal case: no call, no allocation).
            case K::NewArray:
                fresh.clear();
                if (config().fresh_literal_barrier) fresh.push_back(id);
                break;
            case K::DefineElem: {
                const int32_t r = root(nd.a);
                if (r >= 0 && g_.n[r].op == K::NewArray && nd.aux < g_.n[r].aux && std::find(fresh.begin(), fresh.end(), r) != fresh.end()) fresh_store_[id] = 1;
                else fresh.clear();
                break;
            }
            case K::StoreSlot: case K::StoreTrans: case K::StorePoly: {
                const int32_t r = root(nd.a);
                if (r >= 0 && std::find(fresh.begin(), fresh.end(), r) != fresh.end()) fresh_store_[id] = 1;
                break;
            }
            // An environment the unit makes (inline, or by helper_new_call_env, which runs no script) is fresh the same way, and a closure made into it
            // (helper_new_closure: an allocation, no script, no safepoint) collects nothing: the stores of an inlined callee's closures into its scope ask no barrier.
            case K::NewEnv:
                if (config().fresh_env_barrier) fresh.push_back(id);
                break;
            case K::NewClosure:
                if (!config().fresh_env_barrier) fresh.clear();
                break;
            case K::StoreEnv:
                if (nd.b >= 0 && (nd.aux & 0x10000) && ((nd.aux >> 8) & 0xFF) == 0) {
                    const int32_t r = root(nd.b);
                    if (r >= 0 && g_.n[r].op == K::NewEnv && std::find(fresh.begin(), fresh.end(), r) != fresh.end()) fresh_store_[id] = 1;
                }
                break;
            case K::ConstTagged: case K::ConstF64: case K::ConstBool: case K::ConstI32: case K::LoadReg: case K::LoadAcc: case K::Phi:
            case K::CheckNum: case K::BoxF64: case K::BoxBool: case K::ToI32: case K::I32ToF64: case K::U32ToF64:
            case K::AddF: case K::SubF: case K::MulF: case K::DivF: case K::NegF: case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI: case K::ShrI: case K::NotI:
            case K::LtF: case K::GtF: case K::LeF: case K::GeF: case K::EqF: case K::NeF: case K::EqTag: case K::NeTag: case K::NotBool: case K::Truthy: case K::TruthyF:
            case K::NotTdz: case K::StoreReg: case K::StoreAcc: case K::CheckObj: case K::CheckShape: case K::LoadSlot: case K::ToIndex: case K::ArrayLen:
            case K::LoadThis: case K::NonNegI32: case K::CheckFn: case K::CheckProto: case K::CheckEpoch: case K::LoadHolder: case K::LoadPoly: case K::CheckNotNullish:
            case K::IsFn: case K::CheckBits: case K::IsNullish: case K::AddI: case K::SubI: case K::MulI: case K::CheckI32: case K::CmpI: case K::IsNum:
            case K::RawF64: case K::TruncKey: case K::LoadBfly: case K::EnvHop: case K::FnEnv: case K::CheckEnvLayout: case K::RootEnv: case K::StrLen: case K::StrElem:
                break;                                          // nothing that can collect
            default:
                fresh.clear();
                break;
            }
        }
        out[blk] = std::move(fresh);
        done[blk] = 1;
    }
}

// A slot store into an object whose shape a guard earlier in the same block tested, with nothing between them that runs script (which is what can make an
// object somebody's prototype): the guard tests the prototype flag beside the descriptor flag, one test for both, and the store none (V8's prototype maps
// keep such objects on maps of their own). A guard that finds the flag sets bit 2 of the root chunk's no_env_layout before it leaves, and the unit is built again
// with the test at each store.
inline void Emitter::compute_proto_by_shape() {
    proto_by_shape_.assign(g_.n.size(), 0);
    if (!config().proto_by_shape || !g_.chunk || (g_.chunk->no_env_layout & 2)) return;
    auto root = [&](int32_t x) {
        while (x >= 0 && (g_.n[x].op == K::CheckObj || g_.n[x].op == K::ToTagged)) x = g_.n[x].a;
        return x;
    };
    for (int32_t blk : order_) {
        std::vector<std::pair<int32_t, int32_t>> seen;      // (object, its CheckShape)
        for (int32_t id : g_.b[blk].nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead) continue;
            switch (nd.op) {
            case K::CheckShape:
                if (!(nd.aux & 1) && desc_by_proto_[id] != 1) seen.push_back({root(nd.a), id});
                break;
            case K::StoreSlot: {
                if (fresh_store(id)) break;
                if (id < static_cast<int32_t>(g_.store_noproto.size()) && g_.store_noproto[id]) break;
                const int32_t r = root(nd.a);
                for (auto& [obj, cs] : seen)
                    if (obj == r) { proto_by_shape_[cs] = 1; proto_by_shape_[id] = 2; break; }
                break;
            }
            case K::ConstTagged: case K::ConstF64: case K::ConstBool: case K::ConstI32: case K::LoadReg: case K::LoadAcc: case K::Phi:
            case K::CheckNum: case K::BoxF64: case K::BoxBool: case K::ToI32: case K::I32ToF64: case K::U32ToF64:
            case K::AddF: case K::SubF: case K::MulF: case K::DivF: case K::NegF: case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI: case K::ShrI: case K::NotI:
            case K::LtF: case K::GtF: case K::LeF: case K::GeF: case K::EqF: case K::NeF: case K::EqTag: case K::NeTag: case K::NotBool: case K::Truthy: case K::TruthyF:
            case K::NotTdz: case K::StoreReg: case K::StoreAcc: case K::CheckObj: case K::LoadSlot: case K::ToIndex: case K::ArrayLen:
            case K::LoadThis: case K::NonNegI32: case K::CheckFn: case K::CheckProto: case K::CheckEpoch: case K::LoadHolder: case K::LoadPoly: case K::CheckNotNullish:
            case K::IsFn: case K::CheckBits: case K::IsNullish: case K::AddI: case K::SubI: case K::MulI: case K::CheckI32: case K::CmpI: case K::IsNum:
            case K::RawF64: case K::TruncKey: case K::LoadBfly: case K::EnvHop: case K::FnEnv: case K::CheckEnvLayout: case K::RootEnv: case K::LoadEnv: case K::StrLen: case K::StrElem:
                break;                                          // nothing that runs script
            default:
                seen.clear();
                break;
            }
        }
    }
}

inline void Emitter::emit_barrier_check(int32_t val_node, Reg o, Reg v, bool container, bool fresh) {
    const Node& vn = g_.n[val_node];
    if (vn.op == K::BoxF64 || vn.op == K::BoxBool) return;      // a number or a boolean holds no cell
    if (vn.op == K::ConstTagged) {
        Value c;
        std::memcpy(&c, &vn.imm, 8);
        if (c.is_undefined() || c.is_null() || c.is_number() || c.is_boolean()) return;      // (a constant that holds no cell)
    }
    Label& cold = new_label();
    Label& back = new_label();
    if (fresh) {
        // An object this unit has just made (compute_fresh_stores): unmarked, so nothing to record unless a major cycle is open.
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::majors_open_addr()));
        a_.cmp32_mem_imm(mem(R11), 0);
        a_.jcc(CC_NE, cold);
        a_.bind(back);
        cold_.push_back([this, o, v, &cold, &back]() {
            a_.bind(cold);
            int32_t bytes;
            save_live(bytes);
            a_.push(o);
            a_.push(v);
            a_.pop(abi::A1);
            a_.pop(abi::A0);
            call_c(reinterpret_cast<const void*>(&helper_barrier_value));
            restore_live(bytes);
            a_.jmp(back);
        });
        return;
    }
    // Only a value that can hold a cell (string, symbol, bigint, object, function -- tags 4 to 9 under the quiet NaN) asks the collector: a double, undefined,
    // null, a boolean or an infinity holds nothing to record, and a store of one is most of what a constructor or a list update does.
    a_.mov(RCX, v);
    a_.shr_imm(RCX, 48);
    a_.sub32_imm(RCX, 0x7FF4);
    a_.cmp32_imm(RCX, 5);
    a_.jcc(CC_BE, cold);
    a_.bind(back);
    cold_.push_back([this, o, v, container, &cold, &back]() {
        a_.bind(cold);
        emit_barrier_filter(o, v, back);
        int32_t bytes;
        save_live(bytes);
        a_.push(o);
        a_.push(v);
        a_.pop(abi::A1);
        a_.pop(abi::A0);
        call_c(container ? reinterpret_cast<const void*>(&helper_barrier) : reinterpret_cast<const void*>(&helper_barrier_value));
        restore_live(bytes);
        a_.jmp(back);
    });
}

// helper_barrier_value's own filter, without the call: no major cycle open on any thread, no large cell about, and the container not marked (a cell no cycle has
// kept, the usual store into an object made a moment ago) means there is nothing to record, and the code goes back to `back`. Anything else falls through to the
// call, which looks again. RCX and R11 are free here; a third register (RAX or RDX, whichever holds neither operand) is kept on the stack around it.
inline void Emitter::emit_barrier_filter(Reg o, Reg v, Label& back) {
    // (Any register will do for the third, which is kept on the stack around it: one that holds neither operand. RCX and R11 are the filter's own.)
    Reg t = RAX;
    for (Reg c : {RAX, RDX, RSI, RDI}) if (c != o && c != v) { t = c; break; }
    Label& call = new_label();
    Label& skip = new_label();
    Label& seen = new_label();
    // A container the table knows (one this filter or the helper has settled since the last cycle): nothing to do. Asked first: the table is emptied when
    // a major cycle opens and nothing is put in it while one is open, and what it holds is a container of a block (remembered until the next cycle),
    // which a large cell somewhere does not change.
    a_.mov(RCX, o);
    a_.shr_imm(RCX, 4);
    a_.and_imm(RCX, static_cast<int32_t>(Collector::kBarrierSeen - 1));
    a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::barrier_seen_addr()));
    a_.cmp_load(o, mem_idx(R11, RCX, 8, 0));
    a_.jcc(CC_E, back);
    a_.mov_imm64(R11, reinterpret_cast<uint64_t>(&Heap::any_large_cell()));
    a_.cmp8_mem_imm(mem(R11), 0);
    a_.jcc(CC_NE, call);
    a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::majors_open_addr()));
    a_.cmp32_mem_imm(mem(R11), 0);
    a_.jcc(CC_NE, call);
    a_.push(t);
    a_.mov(R11, o);
    a_.and_imm(R11, static_cast<int32_t>(~static_cast<int64_t>(HeapBlock::kBlockSize - 1)));
    a_.mov(RCX, o);
    a_.sub(RCX, R11);
    a_.cmp_imm(RCX, static_cast<int32_t>(HeapBlock::kHeaderSize));
    a_.jcc(CC_B, skip);                                       // below the payload: not a cell test_mark knows
    a_.sub_imm(RCX, static_cast<int32_t>(HeapBlock::kHeaderSize));
    a_.mov_load32(t, mem(R11, static_cast<int32_t>(HeapBlock::jit_magic_offset())));
    a_.imul64(RCX, t);
    a_.mov(t, RCX);
    a_.shr_imm(t, 32);                                        // the slot index
    a_.cmp32_load(t, mem(R11, static_cast<int32_t>(HeapBlock::jit_capacity_offset())));
    a_.jcc(CC_AE, skip);
    a_.mov(RCX, t);
    a_.shr_imm(RCX, 6);
    static_assert(HeapBlock::jit_bits_stride() == 16, "the mark words are 16 bytes apart");
    a_.shl_imm(RCX, 4);
    a_.add(RCX, R11);
    a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(HeapBlock::jit_mark_word_offset())));
    a_.bt(RCX, t);                                            // bt masks the index to the word's 64 bits
    a_.jcc(CC_AE, skip);                                      // not marked: nothing to record
    // Marked, but already remembered (the next minor traces it whole, whatever it holds by then): nothing more either.
    a_.mov(RCX, t);
    a_.shr_imm(RCX, 6);
    a_.mov_load(RCX, mem_idx(R11, RCX, 8, static_cast<int32_t>(HeapBlock::jit_remembered_offset())));
    a_.bt(RCX, t);
    a_.pop(t);
    a_.jcc(CC_AE, call);                                      // marked and not remembered: the full barrier
    a_.bind(seen);
    a_.mov(RCX, o);
    a_.shr_imm(RCX, 4);
    a_.and_imm(RCX, static_cast<int32_t>(Collector::kBarrierSeen - 1));
    a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::barrier_seen_addr()));
    a_.mov_store(mem_idx(R11, RCX, 8, 0), o);
    a_.jmp(back);
    a_.bind(skip);
    a_.pop(t);
    a_.jmp(seen);
    a_.bind(call);
}

// The append store_dense_element makes, in place, for the store at an array's element count (R11 its butterfly, as StoreElem left it): an array dense up to
// that count (kDenseVerifiedBit or kDensePrefixBit, with the extras), room in the storage for one more, a prototype word with no flag (extensible, nobody's
// prototype, no descriptor at all: neither an index descriptor nor one on length) and the chain proto_chain_has_no_indices()'s memo vouches for (the index is a
// hole, and [[Set]] of a hole asks the chain). The element lands, the count moves up by one, the length with it when it was the count; the array is verified
// dense when the count reaches the length. Anything else falls through, to the runtime's store.
inline void Emitter::emit_append_in_place(Reg o, Reg i, Reg v, int32_t val_node, Label& done) {
    Reg t1 = RAX, t2 = RAX;
    {
        const Reg cand[] = {RAX, RCX, RDX, RSI, RDI, R8, R9};
        int k = 0;
        for (Reg c : cand) {
            if (c == o || c == i || c == v || c == R11) continue;
            if (k == 0) t1 = c; else { t2 = c; break; }
            k++;
        }
    }
    const int32_t len_off = static_cast<int32_t>(-JitObjectLayout::kExtrasBack + static_cast<int64_t>(JitObjectLayout::kElementsLengthOff));
    const int32_t alen_off = static_cast<int32_t>(-JitObjectLayout::kExtrasBack + static_cast<int64_t>(offsetof(ButterflyExtras, array_length)));
    const int32_t cap_off = -static_cast<int32_t>(sizeof(Value)) + static_cast<int32_t>(offsetof(ButterflyCore, elements_capacity));
    const int32_t flags_off = -static_cast<int32_t>(sizeof(Value));
    const int32_t elem0 = -static_cast<int32_t>(JitObjectLayout::kElementBase * 8);
    Label& out = new_label();
    Label& out_pop = new_label();
    Label& kept = new_label();
    Label& partial = new_label();
    a_.cmp32_load(i, mem(R11, len_off));
    a_.jcc(CC_NE, out);
    a_.cmp32_load(i, mem(R11, cap_off));
    a_.jcc(CC_AE, out);
    a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), 0xF);
    a_.jcc(CC_NE, out);
    a_.push(t1);
    a_.push(t2);
    a_.mov_load32(t1, mem(R11, flags_off));
    a_.mov32(t2, t1);
    a_.and32_imm(t2, static_cast<int32_t>(JitObjectLayout::kExtrasBit));
    a_.cmp32_imm(t2, 0);
    a_.jcc(CC_E, out_pop);
    a_.and32_imm(t1, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kDensePrefixBit));
    a_.cmp32_imm(t1, 0);
    a_.jcc(CC_E, out_pop);
    // (With no flag, the prototype word is the chain's head as the memo keeps it.)
    a_.mov_imm64(t1, reinterpret_cast<uint64_t>(g_.tv.chain_answer));
    a_.cmp8_mem_imm(mem(t1), 1);
    a_.jcc(CC_NE, out_pop);
    a_.mov_imm64(t1, reinterpret_cast<uint64_t>(g_.tv.chain_head));
    a_.mov_load(t1, mem(t1));
    a_.cmp_load(t1, mem(o, static_cast<int32_t>(JitObjectLayout::proto())));
    a_.jcc(CC_NE, out_pop);
    a_.mov_imm64(t1, reinterpret_cast<uint64_t>(g_.tv.chain_epoch));
    a_.mov_load(t1, mem(t1));
    a_.mov_imm64(t2, reinterpret_cast<uint64_t>(g_.tv.proto_epoch));
    a_.cmp_load(t1, mem(t2));
    a_.jcc(CC_NE, out_pop);
    a_.mov32(t1, i);
    a_.neg64(t1);
    a_.mov_store(mem_idx(R11, t1, 8, elem0), v);
    a_.mov32(t1, i);
    a_.add32_imm(t1, 1);
    a_.mov_store32(mem(R11, len_off), t1);
    a_.cmp32_load(t1, mem(R11, alen_off));
    a_.jcc(CC_BE, kept);
    a_.mov_store32(mem(R11, alen_off), t1);
    a_.bind(kept);
    a_.cmp32_load(t1, mem(R11, alen_off));
    a_.jcc(CC_NE, partial);
    a_.mov_load32(t1, mem(R11, flags_off));
    a_.or32_imm(t1, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit));
    a_.mov_store32(mem(R11, flags_off), t1);
    a_.bind(partial);
    a_.pop(t2);
    a_.pop(t1);
    emit_barrier_check(val_node, o, v);
    a_.jmp(done);
    a_.bind(out_pop);
    a_.pop(t2);
    a_.pop(t1);
    a_.bind(out);
}

inline void Emitter::emit_env_barrier_check(int32_t val_node, Reg v, bool fresh) {
    const Node& vn = g_.n[val_node];
    if (vn.op == K::BoxF64 || vn.op == K::BoxBool) return;
    if (vn.op == K::ConstTagged) {
        Value c;
        std::memcpy(&c, &vn.imm, 8);
        if (c.is_undefined() || c.is_null()) return;
    }
    Label& cold = new_label();
    Label& back = new_label();
    if (fresh) {
        // An environment this unit has just made (compute_fresh_stores): unmarked, so nothing to record unless a major cycle is open.
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Collector::majors_open_addr()));
        a_.cmp32_mem_imm(mem(R11), 0);
        a_.jcc(CC_NE, cold);
        a_.bind(back);
        cold_.push_back([this, v, &cold, &back]() {
            a_.bind(cold);
            a_.push(RAX);          // the environment
            a_.push(v);
            int32_t bytes;
            save_live(bytes);
            a_.mov_load(abi::A1, mem(RSP, bytes));
            a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
            call_c(reinterpret_cast<const void*>(&helper_barrier_env));
            restore_live(bytes);
            a_.pop(v);
            a_.pop(RAX);
            a_.jmp(back);
        });
        return;
    }
    a_.mov(RCX, v);
    a_.shr_imm(RCX, 48);
    a_.sub32_imm(RCX, 0x7FF4);
    a_.cmp32_imm(RCX, 5);
    a_.jcc(CC_BE, cold);
    a_.bind(back);
    cold_.push_back([this, v, &cold, &back]() {
        a_.bind(cold);
        static const bool no_filter = std::getenv("QUANTA_OPT_NO_ENV_FILTER") != nullptr;
        if (!no_filter) emit_barrier_filter(RAX, v, back);      // (the environment is a cell like an object: the same filter, inline)
        a_.push(RAX);          // the environment
        a_.push(v);
        int32_t bytes;
        save_live(bytes);
        a_.mov_load(abi::A1, mem(RSP, bytes));
        a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
        call_c(reinterpret_cast<const void*>(&helper_barrier_env));
        restore_live(bytes);
        a_.pop(v);
        a_.pop(RAX);
        a_.jmp(back);
    });
}

inline void Emitter::emit_state_flush(const State& st) {
    for (auto& [v, d] : st.defs) {
        const Node& nd = g_.n[d];
        Reg val = RAX;
        switch (nd.rep) {
        case Rep::F64: emit_box_inline(RAX, use_x(d, XMM0)); break;
        case Rep::I32: {
            // An int32 value is boxed as the double it stands for.
            const Reg r32 = use_g(d, RDX);
            a_.cvtsi2sd32(XMM0, r32);
            emit_box_inline(RAX, XMM0);
            break;
        }
        case Rep::Bool: {
            const Reg b = use_g(d, RDX);
            a_.mov(RCX, b);
            a_.shl_imm(RCX, 48);
            a_.mov_imm64(RAX, 0x7FF2000000000000ull);
            a_.add(RAX, RCX);
            break;
        }
        default: val = use_g(d, RAX); break;
        }
        if (v == g_.acc_var) a_.mov_store(mem(RBX, static_cast<int32_t>(kOffAcc)), val);
        else if (v > g_.acc_var) {
            // A variable of an inlined callee: the interpreter frame it belongs to does not exist yet.
            a_.mov_load(RCX, mem(R14, static_cast<int32_t>(offsetof(JitRt, inl_scratch))));
            a_.mov_store(mem(RCX, static_cast<int32_t>((v - g_.acc_var - 1) * sizeof(Value))), val);
        }
        else {
            Reg rb = R12;                                                      // (a native unit keeps its bank's address in R12)
            if (!native_) { a_.mov_load(R11, mem(RBX, static_cast<int32_t>(kOffRegs))); rb = R11; }       // (else R12 is the allocator's)
            a_.mov_store(mem(rb, static_cast<int32_t>(v * sizeof(Value))), val);
        }
    }
}

// The exits of a K::Rt call whose result says it threw (all ones) or that a C++ exception is pending (all ones minus one). With a state (a chunk with try
// regions) the registers go back to the frame first, and the handler of the region the call is in is found here.
inline void Emitter::emit_rt_exits(int32_t state) {
    if (!(g_.root_handlers && state >= 0) && config().shared_exits) {
        // (Nothing of the state to put back: the unit's own two exits, emit_shared_exits.)
        a_.cmp_imm(RAX, -1);
        a_.jcc(CC_E, threw_exit());
        a_.cmp_imm(RAX, -2);
        a_.jcc(CC_E, rethrow_exit());
        return;
    }
    Label& threw = new_label();
    Label& rethrow = new_label();
    a_.cmp_imm(RAX, -1);
    a_.jcc(CC_E, threw);
    a_.cmp_imm(RAX, -2);
    a_.jcc(CC_E, rethrow);
    cold_.push_back([this, state, &threw, &rethrow]() {
        const bool handled = g_.root_handlers && state >= 0;
        a_.bind(threw);
        if (handled) {
            const State& st = g_.states[state];
            uint32_t pc = st.pc;
            for (int32_t k = st.func; k > 0; k = g_.funcs[k].parent) pc = g_.funcs[k].call_pc;
            emit_state_flush(st);
            a_.mov(abi::A0, RBX);
            a_.mov_imm32(abi::A1, pc);
            call_c(reinterpret_cast<const void*>(&helper_throw_resume));
        } else a_.mov_imm32(RAX, static_cast<uint32_t>(kStepFinished));
        a_.jmp(step_exit_);
        a_.bind(rethrow);
        if (handled) emit_state_flush(g_.states[state]);
        a_.mov_imm32(RAX, static_cast<uint32_t>(kStepRethrow));
        a_.jmp(step_exit_);
    });
}

// A state's way out: its values are noted in the unit's table and the code only says which state it is.
inline void Emitter::emit_deopt_stub(int32_t state) {
    const State& st = g_.states[state];
    DeoptTable& t = *deopt_table_;
    if (t.states.size() <= static_cast<size_t>(state)) t.states.resize(state + 1);
    t.acc_var = g_.acc_var;
    t.states[state] = {st.pc, static_cast<uint32_t>(t.slots.size()), static_cast<uint32_t>(st.defs.size())};
    for (auto& [v, d] : st.defs) {
        const Node& nd = g_.n[d];
        DeoptTable::Slot slot{static_cast<uint16_t>(v), 0, DeoptTable::Const,
                              nd.rep == Rep::F64 ? DeoptTable::F64 : nd.rep == Rep::I32 ? DeoptTable::I32 : nd.rep == Rep::Bool ? DeoptTable::Bool : DeoptTable::Tagged};
        const bool constant = nd.rep == Rep::F64 ? nd.op == K::ConstF64 : nd.op == K::ConstTagged || nd.op == K::ConstBool || nd.op == K::ConstI32;
        size_t index = 0;
        if (constant) {
            index = t.constants.size();
            t.constants.push_back(nd.imm);
        } else if (d < static_cast<int32_t>(split_slot_.size()) && split_slot_[d] >= 0) {
            slot.where = DeoptTable::Stack;       // (a split value: its slot, written when it was made)
            index = static_cast<size_t>(split_slot_[d]);
        } else if (const Loc& l = loc_[d]; l.kind == kGpr) {
            slot.where = DeoptTable::Gpr;
            while (index < kDeoptGprs && kGprPool[index] != l.reg) index++;
            if (index == kDeoptGprs) why_ = "deoptimization value in a register it does not save";
        } else if (l.kind == kXmm) {
            slot.where = DeoptTable::Xmm;
            index = l.reg - kXmmFirst;
        } else if (l.kind == kStack) {
            slot.where = DeoptTable::Stack;
            index = static_cast<size_t>(l.slot);
        } else why_ = "deoptimization value without a location";
        if (index > 0xFFFF || v > 0xFFFF) why_ = "deoptimization state too large";
        slot.index = static_cast<uint16_t>(index);
        t.slots.push_back(slot);
    }
    a_.mov_imm32(RAX, static_cast<uint32_t>(state));
    a_.jmp(deopt_routine_);
}

// The unit's one deoptimization routine (the state's id in eax).
inline void Emitter::emit_deopt_routine() {
    static_assert(sizeof(kGprPool) / sizeof(kGprPool[0]) == kDeoptGprs && kXmmLast - kXmmFirst + 1 == kDeoptXmms);
    constexpr int32_t bytes = kDeoptArea * 8;
    a_.bind(deopt_routine_);
    a_.sub_imm(RSP, bytes);
    for (uint32_t i = 0; i < kDeoptGprs; i++) a_.mov_store(mem(RSP, static_cast<int32_t>(i * 8)), kGprPool[i]);
    for (uint32_t i = 0; i < kDeoptXmms; i++) a_.movsd_store(mem(RSP, static_cast<int32_t>((kDeoptGprs + i) * 8)), static_cast<Xmm>(kXmmFirst + i));
    a_.mov(abi::A3, RAX);
    a_.mov(abi::A0, RBX);
    a_.mov(abi::A1, R14);
    a_.lea(abi::A2, mem(RSP, 0));
    call_c(reinterpret_cast<const void*>(&helper_deopt));
    a_.add_imm(RSP, bytes);
    a_.jmp(epilogue_);
}

// Saves the registers the allocator uses that a C call would clobber, onto the stack, keeping it 16-aligned.
// The registers a slow path of node `id` keeps across its calls into C++: the values in registers that live on past the node (an interval open over it),
// the node's operands (a slow path may go back and run the node's code again), and what a deoptimization of the node reads. Found by a sweep over in_regs_
// (sorted by start) that follows the emission order, in which positions grow.
inline uint64_t Emitter::node_cold_mask(int32_t id) {
    const int32_t p = pos_[id];
    if (p < act_pos_) { act_.clear(); act_next_ = 0; }
    act_pos_ = p;
    while (act_next_ < in_regs_.size() && in_regs_[act_next_].start < p) act_.push_back(static_cast<uint32_t>(act_next_++));
    uint32_t gm = 0, xm = 0;
    size_t w = 0;
    for (uint32_t k : act_) {
        const InReg& r = in_regs_[k];
        if (r.end < p) continue;
        act_[w++] = k;
        if (r.id != id && r.end > p) { gm |= r.gm; xm |= r.xm; }
    }
    act_.resize(w);
    auto add = [&](int32_t v) {
        if (v < 0 || v >= static_cast<int32_t>(loc_.size())) return;
        const Loc& l = loc_[v];
        if (l.kind == kGpr) { for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if (kGprPool[i] == l.reg) { gm |= 1u << i; break; } }
        else if (l.kind == kXmm) xm |= 1u << l.reg;
    };
    const Node& n = g_.n[id];
    add(n.a); add(n.b); add(n.c);
    for (int32_t o : n.ins) add(o);
    if (n.state >= 0) for (auto& [var, d] : g_.states[n.state].defs) add(d);
    return (1ull << 63) | (static_cast<uint64_t>(xm & 0xFFFFu) << 32) | gm;
}

inline Emitter::LiveSet Emitter::live_across(int32_t id) const {
    LiveSet ls;
    ls.valid = true;
    const int32_t p = pos_[id];
    auto add = [&](int32_t v) {
        if (v < 0 || loc_[v].kind == kNone) return;
        if (v < static_cast<int32_t>(split_slot_.size()) && split_slot_[v] >= 0) return;     // (read from its slot)
        const Loc& l = loc_[v];
        if (l.kind == kGpr) {
            for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++)
                if (kGprPool[i] == l.reg) { ls.gm |= 1u << i; break; }
        } else if (l.kind == kXmm) ls.xm |= 1u << l.reg;
    };
    // (A sweep of in_regs_ as node_cold_mask's, with its own state: the calls are asked about in emission order, in which positions grow. Walking every
    // interval from the first for each call was quadratic in a large unit.)
    if (p < la_pos_) { la_act_.clear(); la_next_ = 0; }
    la_pos_ = p;
    while (la_next_ < in_regs_.size() && in_regs_[la_next_].start < p) la_act_.push_back(static_cast<uint32_t>(la_next_++));
    size_t w = 0;
    for (uint32_t k : la_act_) {
        const InReg& r = in_regs_[k];
        if (r.end <= p) continue;
        la_act_[w++] = k;
        if (r.id != id) { ls.gm |= r.gm; ls.xm |= r.xm; }
    }
    la_act_.resize(w);
    const Node& n = g_.n[id];
    if (n.state >= 0) for (auto& [var, d] : g_.states[n.state].defs) add(d);      // (read by the deoptimization that follows a call that did not take)
    return ls;
}

// Two strings (a and b, other cells) compared by their bytes, with no call: flat strings of other byte counts are not equal, and ones of up to 16 bytes are
// compared as two words each, the first and the last (they overlap below twice the word; one word when the count is the word), which read nothing past the
// text. Longer flat strings that are both atoms are not equal, with one engine. A rope, a slice or anything else goes to slow. a and b are kept; s1 and s2
// are scratch, and the cells and a word wait in JitRt while the other string's are read.
inline void Emitter::str_bytes_eq(Reg a, Reg b, Reg s1, Reg s2, Label& yes, Label& no, Label& slow) {
    const KeyIcLayout& kl = keyic_layout();
    if (!kl.on || !config().inline_str_bytes) { a_.jmp(slow); return; }
    const Mem scratch = mem(R14, static_cast<int32_t>(offsetof(JitRt, cmp_scratch)));
    const Mem ca = mem(R14, static_cast<int32_t>(offsetof(JitRt, cmp_cell_a)));
    const Mem cb = mem(R14, static_cast<int32_t>(offsetof(JitRt, cmp_cell_b)));
    auto cell = [&](Reg d, Reg v) { a_.mov(d, v); a_.shl_imm(d, 16); a_.shr_imm(d, 16); };
    cell(s1, a);
    a_.test8_mem_imm(mem(s1, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
    a_.jcc(CC_NE, slow);
    cell(s2, b);
    a_.test8_mem_imm(mem(s2, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
    a_.jcc(CC_NE, slow);
    a_.mov_store(ca, s1);
    a_.mov_store(cb, s2);
    a_.mov_load(s2, mem(s2, 8));
    a_.mov_load(s1, mem(s1, 8));
    a_.cmp(s1, s2);
    a_.jcc(CC_NE, no);                                     // other byte counts
    Label& w8 = new_label();
    Label& w4 = new_label();
    Label& w2 = new_label();
    Label& w1 = new_label();
    Label& longer = new_label();
    a_.cmp_imm(s1, 8);
    a_.jcc(CC_A, longer);
    a_.cmp_imm(s1, 4);
    a_.jcc(CC_A, w4);
    a_.jcc(CC_E, w4);
    a_.cmp_imm(s1, 2);
    a_.jcc(CC_A, w2);
    a_.jcc(CC_E, w2);
    a_.test(s1, s1);
    a_.jcc(CC_E, yes);                                     // two empty strings
    a_.jmp(w1);
    // One width (s1 the byte count): the first word of each, then, unless the count is the word, the last.
    auto words = [&](int w) {
        auto load = [&](Reg d, Mem m) {
            if (w == 8) a_.mov_load(d, m); else if (w == 4) a_.mov_load32(d, m); else if (w == 2) a_.movzx16_load(d, m); else a_.movzx8_load(d, m);
        };
        a_.mov_load(s2, ca);
        a_.mov_load(s2, mem(s2, 0));
        load(s2, mem(s2, 0));
        a_.mov_store(scratch, s2);
        a_.mov_load(s2, cb);
        a_.mov_load(s2, mem(s2, 0));
        load(s2, mem(s2, 0));
        a_.cmp_load(s2, scratch);
        a_.jcc(CC_NE, no);
        if (w == 1) { a_.jmp(yes); return; }
        a_.cmp_imm(s1, w);
        a_.jcc(CC_E, yes);
        a_.mov_load(s2, ca);
        a_.mov_load(s2, mem(s2, 0));
        a_.add(s2, s1);
        load(s2, mem(s2, -w));
        a_.mov_store(scratch, s2);
        a_.mov_load(s2, cb);
        a_.mov_load(s2, mem(s2, 0));
        a_.add(s2, s1);
        load(s2, mem(s2, -w));
        a_.cmp_load(s2, scratch);
        a_.jcc(CC_NE, no);
        a_.jmp(yes);
    };
    a_.bind(w4);
    words(4);
    a_.bind(w2);
    words(2);
    a_.bind(w1);
    words(1);
    a_.bind(longer);
    a_.cmp_imm(s1, 16);
    a_.jcc(CC_BE, w8);
    // (Longer: two atoms are other text, with one engine.)
    static const auto ib = [] { size_t bb; uint8_t m; String::jit_interned_bit(bb, m); return std::pair<size_t, uint8_t>(bb, m); }();
    if (config().inline_atom_eq && ib.second) {
        a_.mov_imm64(s2, reinterpret_cast<uint64_t>(g_.tv.live_engines));
        a_.cmp_mem_imm(mem(s2, 0), 1);
        a_.jcc(CC_A, slow);
        a_.mov_load(s2, ca);
        a_.test8_mem_imm(mem(s2, static_cast<int32_t>(ib.first)), ib.second);
        a_.jcc(CC_E, slow);
        a_.mov_load(s2, cb);
        a_.test8_mem_imm(mem(s2, static_cast<int32_t>(ib.first)), ib.second);
        a_.jcc(CC_E, slow);
        a_.jmp(no);
    } else {
        a_.jmp(slow);
    }
    a_.bind(w8);
    words(8);
}

inline void Emitter::str_bytes_eq4(Reg a, Reg b, Reg s1, Reg s2, Reg s3, Reg s4, Label& yes, Label& no, Label& slow) {
    const KeyIcLayout& kl = keyic_layout();
    if (!kl.on || !config().inline_str_bytes) { a_.jmp(slow); return; }
    Label& small = new_label();
    Label& w8 = new_label();
    auto cell = [&](Reg d, Reg v) { a_.mov(d, v); a_.shl_imm(d, 16); a_.shr_imm(d, 16); };
    cell(s1, a);
    a_.test8_mem_imm(mem(s1, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
    a_.jcc(CC_NE, slow);
    cell(s2, b);
    a_.test8_mem_imm(mem(s2, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
    a_.jcc(CC_NE, slow);
    a_.mov_load(s3, mem(s1, 8));
    a_.cmp_load(s3, mem(s2, 8));
    a_.jcc(CC_NE, no);                                     // other byte counts
    a_.cmp_imm(s3, 4);
    a_.jcc(CC_B, small);
    a_.cmp_imm(s3, 16);
    a_.jcc(CC_A, small);                                   // (longer: str_bytes_eq's answer for two atoms, or the slow road)
    a_.mov_load(s1, mem(s1, 0));                           // the bytes
    a_.mov_load(s2, mem(s2, 0));
    a_.cmp_imm(s3, 8);
    a_.jcc(CC_AE, w8);
    a_.mov_load32(s4, mem(s1, 0));
    a_.cmp32_load(s4, mem(s2, 0));
    a_.jcc(CC_NE, no);
    a_.add(s1, s3);
    a_.add(s2, s3);
    a_.mov_load32(s4, mem(s1, -4));
    a_.cmp32_load(s4, mem(s2, -4));
    a_.jcc(CC_NE, no);
    a_.jmp(yes);
    a_.bind(w8);
    a_.mov_load(s4, mem(s1, 0));
    a_.cmp_load(s4, mem(s2, 0));
    a_.jcc(CC_NE, no);
    a_.add(s1, s3);
    a_.add(s2, s3);
    a_.mov_load(s4, mem(s1, -8));
    a_.cmp_load(s4, mem(s2, -8));
    a_.jcc(CC_NE, no);
    a_.jmp(yes);
    a_.bind(small);
    str_bytes_eq(a, b, s1, s2, yes, no, slow);
}

inline void Emitter::save_live(int32_t& bytes, const LiveSet* ls) {
    LiveSet cold_ls;
    if (!ls && in_cold_flush_ && (cold_mask_ >> 63)) { cold_ls.valid = true; cold_ls.gm = static_cast<uint32_t>(cold_mask_); cold_ls.xm = static_cast<uint32_t>(cold_mask_ >> 32) & 0xFFFFu; ls = &cold_ls; }
    uint32_t gm = 0, xm = used_xmm_;
    for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) {
        const Reg r = kGprPool[i];
        if ((used_gpr_ >> i & 1) && (r == RSI || r == RDI || r == R8 || r == R9 || r == R10 || r == R11)) gm |= 1u << i;
    }
    if (ls && ls->valid) {
        gm &= ls->gm; xm &= ls->xm;
        if (ls->callee_saved) for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if ((used_gpr_ >> i & 1) && (ls->gm >> i & 1)) gm |= 1u << i;
    }
    const int n = __builtin_popcount(gm) + __builtin_popcount(xm);
    bytes = ((n * 8 + 15) / 16) * 16;
    if (bytes) a_.sub_imm(RSP, bytes);
    int k = 0;
    for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if (gm >> i & 1) a_.mov_store(mem(RSP, 8 * k++), kGprPool[i]);
    for (int r = 0; r < 16; r++) if (xm >> r & 1) a_.movsd_store(mem(RSP, 8 * k++), static_cast<Xmm>(r));
}

inline void Emitter::restore_live(int32_t bytes, const LiveSet* ls) {
    LiveSet cold_ls;
    if (!ls && in_cold_flush_ && (cold_mask_ >> 63)) { cold_ls.valid = true; cold_ls.gm = static_cast<uint32_t>(cold_mask_); cold_ls.xm = static_cast<uint32_t>(cold_mask_ >> 32) & 0xFFFFu; ls = &cold_ls; }
    uint32_t gm = 0, xm = used_xmm_;
    for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) {
        const Reg r = kGprPool[i];
        if ((used_gpr_ >> i & 1) && (r == RSI || r == RDI || r == R8 || r == R9 || r == R10 || r == R11)) gm |= 1u << i;
    }
    if (ls && ls->valid) {
        gm &= ls->gm; xm &= ls->xm;
        if (ls->callee_saved) for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if ((used_gpr_ >> i & 1) && (ls->gm >> i & 1)) gm |= 1u << i;
    }
    int k = 0;
    for (size_t i = 0; i < sizeof(kGprPool) / sizeof(kGprPool[0]); i++) if (gm >> i & 1) a_.mov_load(kGprPool[i], mem(RSP, 8 * k++));
    for (int r = 0; r < 16; r++) if (xm >> r & 1) a_.movsd_load(static_cast<Xmm>(r), mem(RSP, 8 * k++));
    if (bytes) a_.add_imm(RSP, bytes);
}

inline void Emitter::emit_phi_moves(int32_t from, int32_t to) {
    const Block& S = g_.b[to];
    size_t idx = 0;
    for (; idx < S.preds.size(); idx++) if (S.preds[idx] == from) break;
    struct Move { Loc dst; int32_t src; Loc src_loc; bool from_scratch = false; };
    std::vector<Move> moves;
    for (int32_t id : S.nodes) {
        if (g_.n[id].op != K::Phi) break;
        if (g_.n[id].dead || idx >= g_.n[id].ins.size()) continue;
        const int32_t src = g_.n[id].ins[idx];
        const Loc& d = loc_[id];
        if (d.kind == kNone) continue;
        const Loc& s = loc_[src];
        if (s.kind != kNone && s.kind == d.kind && s.reg == d.reg && s.slot == d.slot) continue;   // same place
        moves.push_back({d, src, s, false});
    }
    auto same = [](const Loc& x, const Loc& y) { return x.kind == y.kind && x.reg == y.reg && x.slot == y.slot; };
    auto emit_move = [&](const Move& m) {
        const Node& sn = g_.n[m.src];
        const bool fp = g_.n[m.src].rep == Rep::F64 || m.dst.kind == kXmm;
        if (m.from_scratch) {
            if (m.dst.kind == kGpr) a_.mov(static_cast<Reg>(m.dst.reg), RAX);
            else if (m.dst.kind == kXmm) a_.movapd(static_cast<Xmm>(m.dst.reg), XMM15);
            else a_.mov_store(slot_mem(m.dst), fp ? RAX : RAX);
            return;
        }
        if (m.dst.kind == kXmm) {
            if (sn.op == K::ConstF64) { a_.mov_imm64(RDX, sn.imm); a_.movq_to_xmm(static_cast<Xmm>(m.dst.reg), RDX); }
            else if (m.src_loc.kind == kXmm) a_.movapd(static_cast<Xmm>(m.dst.reg), static_cast<Xmm>(m.src_loc.reg));
            else a_.movsd_load(static_cast<Xmm>(m.dst.reg), slot_mem(m.src_loc));
        } else if (m.dst.kind == kGpr) {
            const Reg d = static_cast<Reg>(m.dst.reg);
            if (sn.op == K::ConstTagged || sn.op == K::ConstBool || sn.op == K::ConstI32) a_.mov_imm64(d, sn.imm);
            else if (m.src_loc.kind == kGpr) a_.mov(d, static_cast<Reg>(m.src_loc.reg));
            else a_.mov_load(d, slot_mem(m.src_loc));
        } else {   // stack destination
            Reg r;
            if (sn.op == K::ConstTagged || sn.op == K::ConstBool || sn.op == K::ConstI32) { a_.mov_imm64(RCX, sn.imm); r = RCX; }
            else if (sn.op == K::ConstF64) { a_.mov_imm64(RCX, sn.imm); r = RCX; }
            else if (m.src_loc.kind == kGpr) r = static_cast<Reg>(m.src_loc.reg);
            else if (m.src_loc.kind == kXmm) { a_.movq_from_xmm(RCX, static_cast<Xmm>(m.src_loc.reg)); r = RCX; }
            else { a_.mov_load(RCX, slot_mem(m.src_loc)); r = RCX; }
            a_.mov_store(slot_mem(m.dst), r);
        }
    };
    while (!moves.empty()) {
        bool progress = false;
        for (size_t i = 0; i < moves.size(); i++) {
            bool blocked = false;
            for (size_t j = 0; j < moves.size(); j++)
                if (j != i && !moves[j].from_scratch && moves[j].src_loc.kind != kNone && same(moves[j].src_loc, moves[i].dst)) { blocked = true; break; }
            if (blocked) continue;
            emit_move(moves[i]);
            moves.erase(moves.begin() + i);
            progress = true;
            break;
        }
        if (progress) continue;
        // Only cycles are left: park one destination in a scratch register and let its readers use that.
        const Loc parked = moves[0].dst;
        if (parked.kind == kGpr) a_.mov(RAX, static_cast<Reg>(parked.reg));
        else if (parked.kind == kXmm) a_.movapd(XMM15, static_cast<Xmm>(parked.reg));
        else a_.mov_load(RAX, slot_mem(parked));
        for (Move& m : moves)
            if (!m.from_scratch && m.src_loc.kind != kNone && same(m.src_loc, parked)) { m.from_scratch = true; m.src_loc = Loc{}; }
    }
}

// The CheckObj (of an object, a function or a string) whose next code is a CheckShape of its result: its tag is taken off with one xor, and the
// shape compare's own load is the check (a value of another tag leaves a pointer the hardware refuses, and the fault handler goes to the deoptimization).
inline void Emitter::compute_fault_pairs() {
    fault_ok_.assign(g_.n.size(), 0);
    desc_by_proto_.assign(g_.n.size(), 0);
    // A CheckShape and the CheckProto of the same object right after it, for the same state: the prototype compare keeps the descriptor flag in the word it
    // compares (a set flag fails it), so the shape check does not test the flag itself.
    if (config().desc_by_proto) {
        for (int32_t blk : order_) {
            const auto& ns = g_.b[blk].nodes;
            for (size_t k = 0; k < ns.size(); k++) {
                const Node& n = g_.n[ns[k]];
                if (n.dead || n.op != K::CheckShape || (n.aux & 1) || n.state < 0) continue;
                for (size_t j = k + 1; j < ns.size(); j++) {
                    const int32_t x = ns[j];
                    const Node& m = g_.n[x];
                    if (m.dead || x == fused_cmp_[blk] || x == fused_not_[blk]) continue;
                    if (m.op == K::ConstTagged || m.op == K::ConstF64 || m.op == K::ConstBool || m.op == K::ConstI32) continue;
                    if (m.op == K::CheckProto && m.a == n.a && m.state == n.state) { desc_by_proto_[ns[k]] = 1; desc_by_proto_[x] = 2; }
                    break;
                }
            }
        }
    }
#if defined(__linux__) && defined(__x86_64__)
    if (!config().implicit_obj) return;
    for (int32_t blk : order_) {
        const auto& ns = g_.b[blk].nodes;
        for (size_t k = 0; k < ns.size(); k++) {
            const Node& n = g_.n[ns[k]];
            if (n.dead || n.op != K::CheckObj || n.aux == 4 || n.state < 0) continue;
            if (g_.n[n.a].op == K::ConstTagged) continue;
            for (size_t j = k + 1; j < ns.size(); j++) {
                const int32_t x = ns[j];
                const Node& m = g_.n[x];
                if (m.dead || x == fused_cmp_[blk] || x == fused_not_[blk]) continue;
                if (m.op == K::ConstTagged || m.op == K::ConstF64 || m.op == K::ConstBool || m.op == K::ConstI32) continue;
                if (m.op == K::CheckEpoch) continue;     // (it does not use the value: a patched no-op, or a load of an epoch)
                if ((m.op == K::CheckShape || m.op == K::CheckProto || m.op == K::LoadBfly || m.op == K::CheckDense || m.op == K::CheckDenseSt || m.op == K::LoadPoly || m.op == K::LoadProtoPoly) && m.a == ns[k]) fault_ok_[ns[k]] = 1;
                break;
            }
        }
    }
#endif
}

inline void Emitter::emit_node(int32_t id) {
    const Node& n = g_.n[id];
    // (A CheckObj left to the access of the CheckShape after it: anything else in between would use an unchecked pointer.)
    if (fault_obj_ >= 0 && n.op != K::CheckEpoch && !((n.op == K::CheckShape || n.op == K::CheckProto || n.op == K::LoadBfly || n.op == K::CheckDense || n.op == K::CheckDenseSt || n.op == K::LoadPoly || n.op == K::LoadProtoPoly) && n.a == fault_obj_)) { why_ = "a type check left to an access that did not follow"; return; }
    cur_kind_ = kname(n.op);
    cur_op_ = n.op;
    cur_origin_ = 0;
    if (n.state >= 0 && n.ofn >= 0) {
        auto [it, fresh] = origin_index_.try_emplace({n.ofn, n.opc}, static_cast<uint32_t>(guard_origins.size()) + 1);
        if (fresh) guard_origins.push_back({n.ofn, n.opc});
        cur_origin_ = it->second;
    }
    if (n.state >= 0 && config().stress && n.op != K::StepExit) stress_guard(n.state);   // (a StepExit's state is for after its step: nothing to do over)
    switch (n.op) {
    case K::ConstTagged: case K::ConstF64: case K::ConstBool: case K::ConstI32: case K::Phi:
        return;
    case K::LoadReg: {
        const Reg d = def_g(id, RAX);
        Reg rb = R12;
        if (!native_) { a_.mov_load(R11, mem(RBX, static_cast<int32_t>(kOffRegs))); rb = R11; }
        a_.mov_load(d, mem(rb, static_cast<int32_t>(n.aux * sizeof(Value))));
        commit_g(id, d);
        return;
    }
    case K::LoadAcc: {
        const Reg d = def_g(id, RAX);
        a_.mov_load(d, mem(RBX, static_cast<int32_t>(kOffAcc)));
        commit_g(id, d);
        return;
    }
    case K::CheckNum: {
        const Reg s = use_g(n.a, RAX);
        const Xmm d = def_x(id, XMM0);
        Label& cold = new_label();
        Label& back = new_label();
        // A number is a double whose exponent is not all ones (NaN and the infinities have tags of their own): read as a signed integer, every tagged value
        // (undefined, whose bits are the double +Infinity's, included) is at or above the floor, and every double is below it (a negative one is negative).
        // The cold side tells the tags of NaN and the infinities from the rest.
        a_.cmp_load(s, mem(R14, static_cast<int32_t>(offsetof(JitRt, tag_floor))));
        a_.jcc(CC_GE, cold);
        a_.movq_to_xmm(d, s);
        a_.bind(back);
        commit_x(id, d);
        Label* dl = &deopt_label(n.state);
#ifndef QUANTA_JIT_ARCH_A64
        if (config().num_stub) {
            // (The tags of NaN and the infinities told apart by the unit's one routine for it, emit_num_stub: the double in XMM15 and ZF set, or ZF clear for
            // anything else.)
            if (!num_stub_) num_stub_ = &new_label();
            cold_.push_back([this, s, d, &cold, &back, dl]() {
                a_.bind(cold);
                if (s != RCX) a_.mov(RCX, s);
                a_.call(*num_stub_);
                a_.jcc(CC_NE, *dl);
                a_.movapd(d, XMM15);
                a_.jmp(back);
            });
            return;
        }
#endif
        cold_.push_back([this, s, d, &cold, &back, dl]() {
            Label& nan = new_label();
            Label& ninf = new_label();
            Label& pinf = new_label();
            a_.bind(cold);
            a_.mov(RCX, s);
            a_.shr_imm(RCX, 48);
            a_.cmp32_imm(RCX, 0x7FF8);
            a_.jcc(CC_E, nan);
            a_.cmp32_imm(RCX, 0x7FFA);
            a_.jcc(CC_E, ninf);
            a_.cmp32_imm(RCX, 0x7FFB);
            a_.jcc(CC_E, pinf);
            a_.jmp(*dl);
            a_.bind(nan);
            a_.mov_imm64(RDX, 0x7FF8000000000000ull);
            a_.movq_to_xmm(d, RDX);
            a_.jmp(back);
            a_.bind(ninf);
            a_.mov_imm64(RDX, 0xFFF0000000000000ull);
            a_.movq_to_xmm(d, RDX);
            a_.jmp(back);
            a_.bind(pinf);
            a_.mov_imm64(RDX, 0x7FF0000000000000ull);
            a_.movq_to_xmm(d, RDX);
            a_.jmp(back);
        });
        return;
    }
    case K::BoxF64: {
        const Xmm s = use_x(n.a, XMM0);
        const Reg d = def_g(id, RAX);
        // The double of an integer is never a NaN or an infinity: its bits are the box.
        if (const K src = g_.n[n.a].op; src == K::I32ToF64 || src == K::U32ToF64) a_.movq_from_xmm(d, s);
        else emit_box_inline(d, s);
        commit_g(id, d);
        return;
    }
    case K::BoxBool: {
        const Reg b = use_g(n.a, RDX);
        const Reg d = def_g(id, RAX);
        a_.mov(RCX, b);
        a_.shl_imm(RCX, 48);
        a_.mov_imm64(d, 0x7FF2000000000000ull);
        a_.add(d, RCX);
        commit_g(id, d);
        return;
    }
    case K::ToI32: {
        const Xmm s = use_x(n.a, XMM0);
        const Reg d = def_g(id, RAX);
        Label& cold = new_label();
        Label& back = new_label();
#ifdef QUANTA_JIT_ARCH_A64
        a_.cvttsd2si64(RCX, s);
        a_.mov_imm64(RDX, 0x8000000000000000ull);
        a_.cmp(RCX, RDX);
        a_.jcc(CC_E, cold);
        // fcvtzs saturates instead of answering one indefinite value: both ends go to the cold path.
        a_.mov_imm64(RDX, 0x7FFFFFFFFFFFFFFFull);
        a_.cmp(RCX, RDX);
        a_.jcc(CC_E, cold);
        a_.mov32(d, RCX);
#else
        // The 32-bit conversion answers 0x80000000 for anything outside int32 (INT_MIN itself too): "d - 1" overflows only for that one value, and the
        // slow side converts again at 64 bits (a number from 2^31 up to 2^63 wraps modulo 2^32 and stays in the unit).
        a_.cvttsd2si32(d, s);
        a_.cmp32_imm(d, 1);
        a_.jcc(CC_O, cold);
#endif
        a_.bind(back);
        commit_g(id, d);
        Label* dl = &deopt_label(n.state);
#ifndef QUANTA_JIT_ARCH_A64
        if (config().num_stub) {
            // (The unit's one routine for the rest, emit_i32_stub: the double in XMM15; its int32 in ECX with ZF set, or ZF clear where the unit must leave.)
            if (!i32_stub_) i32_stub_ = &new_label();
            cold_.push_back([this, s, d, &cold, &back, dl]() {
                a_.bind(cold);
                a_.movapd(XMM15, s);
                a_.call(*i32_stub_);
                a_.jcc(CC_NE, *dl);
                a_.mov32(d, RCX);
                a_.jmp(back);
            });
            return;
        }
#endif
        cold_.push_back([this, s, d, &cold, &back, dl]() {
            Label& zero = new_label();
            a_.bind(cold);
#ifndef QUANTA_JIT_ARCH_A64
            {
                Label& wide = new_label();
                a_.cvttsd2si64(RCX, s);
                a_.mov_imm64(RDX, 0x8000000000000000ull);
                a_.cmp(RCX, RDX);
                a_.jcc(CC_E, wide);
                a_.mov32(d, RCX);
                a_.jmp(back);
                a_.bind(wide);
            }
#endif
            a_.movapd(XMM1, s);
            a_.subsd(XMM1, s);          // NaN for NaN and the infinities, 0 for the finite out-of-range
            a_.ucomisd(XMM1, XMM1);
            a_.jcc(CC_P, zero);
            a_.jmp(*dl);
            a_.bind(zero);
            a_.xor32(d, d);
            a_.jmp(back);
        });
        return;
    }
    case K::I32ToF64: {
        if (g_.n[n.a].op == K::ConstI32) {
            // A constant's double is a constant: its bits in a register (or zero by itself), not a conversion at every pass.
            const Xmm d = def_x(id, XMM0);
            const double v = static_cast<double>(static_cast<int32_t>(g_.n[n.a].imm));
            const uint64_t bits = std::bit_cast<uint64_t>(v);
            if (bits == 0) a_.xorpd(d, d);
            else { a_.mov_imm64(RCX, bits); a_.movq_to_xmm(d, RCX); }
            commit_x(id, d);
            return;
        }
        const Reg s = use_g(n.a, RAX);
        const Xmm d = def_x(id, XMM0);
        a_.cvtsi2sd32(d, s);
        commit_x(id, d);
        return;
    }
    case K::AddI: case K::SubI: {
        if (g_.n[n.b].op == K::ConstI32) {
            // A constant operand is an immediate.
            const Reg a = use_g(n.a, RAX);
            Reg d = def_g(id, RAX);
            if (d != a) a_.mov32(d, a);
            const int32_t k = static_cast<int32_t>(g_.n[n.b].imm);
            if (n.op == K::AddI) a_.add32_imm_o(d, k); else a_.sub32_imm_o(d, k);
            if (n.imm != kWrapI32 && !no_overflow(n)) {
                if (d == a) {
                    // (The sum is in the operand's register, which the deoptimization may read: put the operand back first.)
                    Label& undo = new_label();
                    Label* dl = &deopt_label(n.state);
                    a_.jcc(CC_O, undo);
                    cold_.push_back([this, &undo, d, k, add = n.op == K::AddI, dl]() {
                        a_.bind(undo);
                        if (add) a_.sub32_imm_o(d, k); else a_.add32_imm_o(d, k);
                        a_.jmp(*dl);
                    });
                } else {
                    a_.jcc(CC_O, deopt_label(n.state));
                }
            }
            commit_g(id, d);
            return;
        }
        const Reg a = use_g(n.a, RAX);
        const Reg b = use_g(n.b, RCX);
        Reg d = def_g(id, RAX);
        if (d == b && d != a) d = RAX;
        if (d != a) a_.mov32(d, a);
        if (n.op == K::AddI) a_.add32(d, b); else a_.sub32(d, b);
        if (n.imm != kWrapI32 && !no_overflow(n)) {
            if (d == a && d != b) {
                Label& undo = new_label();
                Label* dl = &deopt_label(n.state);
                a_.jcc(CC_O, undo);
                cold_.push_back([this, &undo, d, b, add = n.op == K::AddI, dl]() {
                    a_.bind(undo);
                    if (add) a_.sub32(d, b); else a_.add32(d, b);
                    a_.jmp(*dl);
                });
            } else {
                a_.jcc(CC_O, deopt_label(n.state));
            }
        }
        if (loc_[id].kind == kGpr && static_cast<Reg>(loc_[id].reg) != d) a_.mov32(static_cast<Reg>(loc_[id].reg), d);
        else commit_g(id, d);
        return;
    }
    case K::MulI: {
        const Reg a = use_g(n.a, RAX);
        const Reg b = use_g(n.b, RCX);
        // A product of zero is a negative zero when either factor is negative: the sign of the two together, taken before the product overwrites a.
        const bool zero_ok = both_non_negative(n);       // (two factors that cannot be negative make no negative zero)
        if (!zero_ok) {
            a_.mov32(RDX, a);
            a_.or32(RDX, b);
        }
        Reg d = def_g(id, RAX);
        if (d == b && d != a) d = RAX;
        if (d != a) a_.mov32(d, a);
        Label& dl = deopt_label(n.state);
#ifdef QUANTA_JIT_ARCH_A64
        a_.imul32_o(d, b);
        if (!no_overflow(n)) a_.jcc(CC_NE, dl);
#else
        a_.imul32(d, b);
        if (!no_overflow(n)) a_.jcc(CC_O, dl);
#endif
        if (!zero_ok) {
            Label& nonzero = new_label();
            a_.test32(d, d);
            a_.jcc(CC_NE, nonzero);
            a_.test32(RDX, RDX);
            a_.jcc(CC_S, dl);
            a_.bind(nonzero);
        }
        if (loc_[id].kind == kGpr && static_cast<Reg>(loc_[id].reg) != d) a_.mov32(static_cast<Reg>(loc_[id].reg), d);
        else commit_g(id, d);
        return;
    }
    case K::CheckI32: {
        const Reg s = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        // An int32 is exactly what comes back with the same bits from an integer. A tag, an infinity and NaN are NaN patterns here and become INT_MIN, a fraction
        // or a number out of range comes back another number, and -0 comes back +0: one compare refuses them all.
        a_.movq_to_xmm(XMM1, s);
#ifdef QUANTA_JIT_ARCH_A64
        a_.cvt_f64_to_i32_sat(RCX, XMM1);      // (saturated or 0 for NaN: none of those survives the round trip unless it was that int32)
#else
        a_.cvttsd2si32(RCX, XMM1);
#endif
        a_.cvtsi2sd32(XMM0, RCX);
        a_.movq_from_xmm(RDX, XMM0);
        a_.cmp(RDX, s);
        a_.jcc(CC_NE, deopt_label(n.state));
        a_.mov32(d, RCX);
        commit_g(id, d);
        return;
    }
    case K::U32ToF64: {
        const Reg s = use_g(n.a, RAX);
        const Xmm d = def_x(id, XMM0);
        a_.mov32(RCX, s);
        a_.cvtsi2sd64(d, RCX);
        commit_x(id, d);
        return;
    }
    case K::AddF: case K::SubF: case K::MulF: case K::DivF: {
        const Xmm a = use_x(n.a, XMM0);
        const Xmm b = use_x(n.b, XMM1);
        Xmm d = def_x(id, XMM0);
        if (d == b && d != a) d = XMM0;     // the destination would be overwritten before b is read
        if (d != a) a_.movapd(d, a);
        switch (n.op) {
        case K::AddF: a_.addsd(d, b); break;
        case K::SubF: a_.subsd(d, b); break;
        case K::MulF: a_.mulsd(d, b); break;
        default: a_.divsd(d, b); break;
        }
        if (loc_[id].kind == kXmm && static_cast<Xmm>(loc_[id].reg) != d) a_.movapd(static_cast<Xmm>(loc_[id].reg), d);
        else commit_x(id, d);
        return;
    }
    case K::NegF: {
        const Xmm a = use_x(n.a, XMM0);
        const Xmm d = def_x(id, XMM0);
#ifdef QUANTA_JIT_ARCH_A64
        a_.fneg(d, a);
#else
        a_.mov_imm64(RDX, 0x8000000000000000ull);
        a_.movq_to_xmm(XMM1, RDX);
        if (d != a) a_.movapd(d, a);
        a_.xorpd(d, XMM1);
#endif
        commit_x(id, d);
        return;
    }
    case K::AndI: case K::OrI: case K::XorI: {
        if (const bool first = g_.n[n.a].op == K::ConstI32; first || g_.n[n.b].op == K::ConstI32) {
            // A constant operand is an immediate (and `x | 0`, the usual int coercion, is nothing but a move).
            const Reg a = use_g(first ? n.b : n.a, RAX);
            const Reg d = def_g(id, RAX);
            if (d != a) a_.mov32(d, a);
            const int32_t k = static_cast<int32_t>(g_.n[first ? n.a : n.b].imm);
            if (n.op == K::AndI) a_.and32_imm(d, k); else if (n.op == K::OrI) { if (k) a_.or32_imm(d, k); } else if (k) a_.xor32_imm(d, k);
            commit_g(id, d);
            return;
        }
        const Reg a = use_g(n.a, RAX);
        const Reg b = use_g(n.b, RCX);
        Reg d = def_g(id, RAX);
        if (d == b && d != a) d = RAX;
        if (d != a) a_.mov32(d, a);
        if (n.op == K::AndI) a_.and32(d, b); else if (n.op == K::OrI) a_.or32(d, b); else a_.xor32(d, b);
        if (loc_[id].kind == kGpr && static_cast<Reg>(loc_[id].reg) != d) a_.mov32(static_cast<Reg>(loc_[id].reg), d);
        else commit_g(id, d);
        return;
    }
    case K::ShlI: case K::SarI: case K::ShrI: {
        if (g_.n[n.b].op == K::ConstI32) {
            const Reg a = use_g(n.a, RAX);
            const Reg d = def_g(id, RAX);
            if (d != a) a_.mov32(d, a);
            const uint8_t k = static_cast<uint8_t>(g_.n[n.b].imm & 31);
            if (k) { if (n.op == K::ShlI) a_.shl32_imm(d, k); else if (n.op == K::SarI) a_.sar32_imm(d, k); else a_.shr32_imm(d, k); }
            commit_g(id, d);
            return;
        }
        const Reg a = use_g(n.a, RAX);
        const Reg b = use_g(n.b, RCX);
        if (b != RCX) a_.mov32(RCX, b);
        a_.mov32(RAX, a);
        if (n.op == K::ShlI) a_.shl32_cl(RAX); else if (n.op == K::SarI) a_.sar32_cl(RAX); else a_.shr32_cl(RAX);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NotI: {
        const Reg a = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        if (d != a) a_.mov32(d, a);
        a_.not32(d);
        commit_g(id, d);
        return;
    }
    case K::LtF: case K::GtF: case K::LeF: case K::GeF: case K::EqF: case K::NeF: {
        const Xmm a = use_x(n.a, XMM0);
        const Xmm b = use_x(n.b, XMM1);
        const Reg d = def_g(id, RAX);
        a_.xor32(RAX, RAX);
        switch (n.op) {
#ifdef QUANTA_JIT_ARCH_A64
        // fcmp leaves "unordered" as C=1, V=1: the conditions below are the ones that are false for NaN.
        case K::LtF: a_.ucomisd(a, b); a_.setcc(CC_S, RAX); break;      // MI
        case K::GtF: a_.ucomisd(a, b); a_.setcc(CC_G, RAX); break;      // GT
        case K::LeF: a_.ucomisd(a, b); a_.setcc(CC_BE, RAX); break;     // LS
        case K::GeF: a_.ucomisd(a, b); a_.setcc(CC_GE, RAX); break;     // GE
#else
        case K::LtF: a_.ucomisd(b, a); a_.setcc(CC_A, RAX); break;
        case K::GtF: a_.ucomisd(a, b); a_.setcc(CC_A, RAX); break;
        case K::LeF: a_.ucomisd(b, a); a_.setcc(CC_AE, RAX); break;
        case K::GeF: a_.ucomisd(a, b); a_.setcc(CC_AE, RAX); break;
#endif
        case K::EqF:
            a_.xor32(RCX, RCX);
            a_.ucomisd(a, b);
            a_.setcc(CC_E, RAX);
            a_.setcc(CC_NP, RCX);
            a_.and32(RAX, RCX);
            break;
        default:   // NeF: not equal, or unordered
            a_.xor32(RCX, RCX);
            a_.ucomisd(a, b);
            a_.setcc(CC_NE, RAX);
            a_.setcc(CC_P, RCX);
            a_.or32(RAX, RCX);
            break;
        }
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::CmpI: {
        const Reg a = use_g(n.a, RAX);
        const bool kb = g_.n[n.b].op == K::ConstI32;      // (a constant is the instruction's own operand, as in the fused branch)
        const Reg b = kb ? RCX : use_g(n.b, RCX);
        const Reg d = def_g(id, RDX);
        static const Cond cc[6] = {CC_L, CC_G, CC_LE, CC_GE, CC_E, CC_NE};
        if (kb) a_.cmp32_imm(a, static_cast<int32_t>(g_.n[n.b].imm)); else a_.cmp32(a, b);
        a_.mov_imm32(RAX, 0);
        a_.setcc(cc[n.aux], RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::EqTag: case K::NeTag: {
        const Reg a = use_g(n.a, RAX);
        const Reg b = use_g(n.b, RCX);
        const Reg d = def_g(id, RDX);
        if (n.aux & 2) {
            // `==` of objects, functions, null, undefined and booleans (see TestEq): the same bits, or null and undefined, are equal; an object and another object or a
            // nullish value are not, and neither are a boolean and the other boolean or a nullish value; anything else (which would convert) leaves.
            const uint32_t want = n.op == K::EqTag ? 1u : 0u;
            const bool bools = config().loose_bool_eq;
            Label& dl = deopt_label(n.state);
            Label& same = new_label();
            Label& a_nullish = new_label();
            Label& a_bool = new_label();
            Label& yes = new_label();
            Label& no = new_label();
            Label& done = new_label();
            auto kind = [&](Reg v) { a_.mov(R11, v); a_.shr_imm(R11, 48); a_.sub32_imm(R11, 0x7FF0); };     // 0 undefined, 1 null, 2 false, 3 true, 7 object, 9 function
            a_.cmp(a, b);
            a_.jcc(CC_E, same);
            kind(a);
            a_.cmp32_imm(R11, 1);
            a_.jcc(CC_BE, a_nullish);
            if (bools) {
                a_.cmp32_imm(R11, 3);
                a_.jcc(CC_BE, a_bool);
            }
            a_.cmp32_imm(R11, 7);
            Label& a_obj = new_label();
            a_.jcc(CC_E, a_obj);
            a_.cmp32_imm(R11, 9);
            a_.jcc(CC_NE, dl);
            a_.bind(a_obj);
            kind(b);                                   // an object and: a nullish value, an object or a function is not equal; anything else leaves
            a_.cmp32_imm(R11, 1);
            a_.jcc(CC_BE, no);
            a_.cmp32_imm(R11, 7);
            a_.jcc(CC_E, no);
            a_.cmp32_imm(R11, 9);
            a_.jcc(CC_E, no);
            a_.jmp(dl);
            a_.bind(a_nullish);
            kind(b);                                   // null and undefined: equal; a nullish value and an object (or a boolean): not
            a_.cmp32_imm(R11, 1);
            a_.jcc(CC_BE, yes);
            if (bools) {
                a_.cmp32_imm(R11, 3);
                a_.jcc(CC_BE, no);
            }
            a_.cmp32_imm(R11, 7);
            a_.jcc(CC_E, no);
            a_.cmp32_imm(R11, 9);
            a_.jcc(CC_E, no);
            a_.jmp(dl);
            if (bools) {
                a_.bind(a_bool);
                kind(b);                               // a boolean and the other boolean or a nullish value: not equal; anything else converts, and leaves
                a_.cmp32_imm(R11, 3);
                a_.jcc(CC_BE, no);
                a_.jmp(dl);
            }
            a_.bind(same);
            kind(a);                                   // the same object, nullish value or boolean: equal; the same bits of another kind (a number: NaN) leave
            a_.cmp32_imm(R11, bools ? 3 : 1);
            a_.jcc(CC_BE, yes);
            a_.cmp32_imm(R11, 7);
            a_.jcc(CC_E, yes);
            a_.cmp32_imm(R11, 9);
            a_.jcc(CC_NE, dl);
            a_.bind(yes);
            a_.mov_imm32(d, want);
            a_.jmp(done);
            a_.bind(no);
            a_.mov_imm32(d, 1u - want);
            a_.bind(done);
            commit_g(id, d);
            return;
        }
        if (n.aux & 4) {
            // `===` of anything and an atom (b, a string literal): the same cell is equal; anything but a string is not; another atom is not, with one engine;
            // another string is compared by its bytes when it has few, and leaves otherwise.
            const uint32_t want = n.op == K::EqTag ? 1u : 0u;
            static const auto ib = [] { size_t bb; uint8_t m; String::jit_interned_bit(bb, m); return std::pair<size_t, uint8_t>(bb, m); }();
            Label& yes = new_label();
            Label& no = new_label();
            Label& done = new_label();
            Label& bytes = new_label();
            a_.cmp(a, b);
            a_.jcc(CC_E, yes);
            a_.mov(R11, a);
            a_.shr_imm(R11, 48);
            a_.cmp32_imm(R11, kTopString);
            a_.jcc(CC_NE, no);
            if (config().inline_atom_eq && ib.second) {
                a_.mov_imm64(R11, reinterpret_cast<uint64_t>(g_.tv.live_engines));
                a_.cmp_mem_imm(mem(R11, 0), 1);
                a_.jcc(CC_A, bytes);
                a_.mov(R11, a);
                a_.shl_imm(R11, 16);
                a_.shr_imm(R11, 16);
                a_.test8_mem_imm(mem(R11, static_cast<int32_t>(ib.first)), ib.second);
                a_.jcc(CC_NE, no);
            }
            a_.bind(bytes);
            str_bytes_eq_any(a, b, yes, no, deopt_label(n.state));
            a_.bind(no);
            a_.mov_imm32(RAX, 1u - want);
            a_.jmp(done);
            a_.bind(yes);
            a_.mov_imm32(RAX, want);
            a_.bind(done);
            if (d != RAX) a_.mov32(d, RAX);
            commit_g(id, d);
            return;
        }
        if (n.aux & 1) {
            // `===` of two values of any kind: the same bits are equal (but NaN), +0 and -0 are, two strings (or BigInts) with other cells leave for the interpreter
            // (the speculation was that none come here), anything else is not.
            const uint32_t want = n.op == K::EqTag ? 1u : 0u;
            Label& diff = new_label();
            Label& yes = new_label();
            Label& no = new_label();
            Label& done = new_label();
            a_.cmp(a, b);
            a_.jcc(CC_NE, diff);
            a_.mov(R11, a);
            a_.shr_imm(R11, 48);
            a_.cmp32_imm(R11, kTopNaN);
            a_.jcc(CC_E, no);
            a_.cmp32_imm(R11, 0xFFF0);
            a_.jcc(CC_B, yes);
            a_.mov_imm64(R11, 0xFFF0000000000000ull);                                  // -Infinity; above it, a NaN that was not made canonical
            a_.cmp(a, R11);
            a_.jcc(CC_NE, no);
            a_.jmp(yes);
            a_.bind(diff);
            a_.mov(R11, a);
            a_.or_(R11, b);
            a_.shl_imm(R11, 1);
            a_.test(R11, R11);
            a_.jcc(CC_E, yes);                                                          // +0 and -0
            a_.mov(R11, a);
            a_.xor_(R11, b);
            a_.shr_imm(R11, 48);
            a_.test(R11, R11);
            a_.jcc(CC_NE, no);                                                          // of two kinds
            a_.mov(R11, a);
            a_.shr_imm(R11, 48);
            if (config().inline_atom_eq) {
                // Two atoms (literals, names, symbols of a Scheme program) are other text exactly as other cells, with one engine: not equal, and no need to leave.
                static const auto ib = [] { size_t bb; uint8_t m; String::jit_interned_bit(bb, m); return std::pair<size_t, uint8_t>(bb, m); }();
                Label& not_str = new_label();
                a_.cmp32_imm(R11, kTopString);
                a_.jcc(CC_NE, not_str);
                if (ib.second) {
                    // (Two strings: their bytes, when they are few, or two atoms; the unit leaves for the rest.)
                    str_bytes_eq_any(a, b, yes, no, deopt_label(n.state));
                } else {
                    a_.jmp(deopt_label(n.state));
                }
                a_.bind(not_str);
            } else {
                a_.cmp32_imm(R11, kTopString);
                a_.jcc(CC_E, deopt_label(n.state));
            }
            a_.cmp32_imm(R11, kTopBigInt);
            a_.jcc(CC_E, deopt_label(n.state));
            a_.bind(no);
            a_.mov_imm32(RAX, 1u - want);
            a_.jmp(done);
            a_.bind(yes);
            a_.mov_imm32(RAX, want);
            a_.bind(done);
            if (d != RAX) a_.mov32(d, RAX);
            commit_g(id, d);
            return;
        }
        a_.cmp(a, b);
        a_.mov_imm32(RAX, 0);
        a_.setcc(n.op == K::EqTag ? CC_E : CC_NE, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::Trap:
        a_.jmp(deopt_label(n.state));
        return;
    case K::IsFn: {
        const Reg s = use_g(n.a, RAX);
        if (std::vector<uint64_t> bits; isfn_consts(n, bits)) {
            // (s is RAX or an allocated register, never R11, RCX or RDX)
            a_.mov_imm32(R11, 0);
            for (uint64_t b : bits) {
                a_.mov_imm32(RCX, 0);
                a_.mov_imm64(RDX, b);
                a_.cmp(s, RDX);
                a_.setcc(CC_E, RCX);
                a_.or_(R11, RCX);
            }
            const Reg d = def_g(id, RAX);
            a_.mov32(d, R11);
            commit_g(id, d);
            return;
        }
        Label& no = new_label();
        Label& done = new_label();
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        a_.cmp32_imm(RCX, 0x7FF9);                 // QUIET_NAN | TAG_FUNCTION
        a_.jcc(CC_NE, no);
        a_.mov(RCX, s);
        a_.shl_imm(RCX, 16);
        a_.shr_imm(RCX, 16);
        if (n.aux == 0) a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::function_executable())));
        a_.mov_imm64(RDX, n.imm);
        a_.cmp(RCX, RDX);
        a_.mov_imm32(RAX, 0);
        a_.setcc(CC_E, RAX);
        a_.jmp(done);
        a_.bind(no);
        a_.mov_imm32(RAX, 0);
        a_.bind(done);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::RawF64: {
        const Reg s = use_g(n.a, RAX);
        const Xmm d = def_x(id, XMM0);
        a_.movq_to_xmm(d, s);
        commit_x(id, d);
        return;
    }
    case K::TruncKey: {
        const Xmm s = use_x(n.a, XMM0);
        const Reg d = def_g(id, RAX);
        a_.cvttsd2si32(d, s);
        commit_g(id, d);
        return;
    }
    case K::IsNum: {
        // A double has not all ones in its exponent; the boxed NaN, -Infinity and +Infinity (0x7FF8, 0x7FFA, 0x7FFB in the top 16 bits) are numbers as well.
        const Reg s = use_g(n.a, RAX);
        Label& yes = new_label();
        Label& done = new_label();
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 52);
        a_.cmp32_imm(RCX, 0x7FF);
        a_.jcc(CC_NE, yes);
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        a_.cmp32_imm(RCX, 0x7FF8);
        a_.jcc(CC_E, yes);
        a_.cmp32_imm(RCX, 0x7FFA);
        a_.jcc(CC_E, yes);
        a_.cmp32_imm(RCX, 0x7FFB);
        a_.jcc(CC_E, yes);
        a_.mov_imm32(RAX, 0);
        a_.jmp(done);
        a_.bind(yes);
        a_.mov_imm32(RAX, 1);
        a_.bind(done);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::CheckKey: {
        // A flat string of the key's length whose bytes are the key's, compared as keyed_key_words reads them (RCX, RDX, R11 are scratch).
        const auto& kb = g_.keys[n.aux];
        const KeyIcLayout& kl = keyic_layout();
        Label& dl = deopt_label(n.state);
        const Reg s = use_g(n.a, RAX);
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        a_.cmp32_imm(RCX, kTopString);
        a_.jcc(CC_NE, dl);
        a_.mov_imm64(RCX, 0x0000FFFFFFFFFFFFull);
        a_.and_(RCX, s);
        a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
        a_.jcc(CC_NE, dl);
        a_.mov_load(RDX, mem(RCX, 8));
        a_.cmp_imm(RDX, static_cast<int32_t>(kb.len));
        a_.jcc(CC_NE, dl);
        a_.mov_load(RCX, mem(RCX, 0));
        const int32_t len = static_cast<int32_t>(kb.len);
        if (len >= 8) {
            a_.mov_load(RDX, mem(RCX, 0));
            a_.mov_imm64(R11, kb.q1);
            a_.cmp(RDX, R11);
            a_.jcc(CC_NE, dl);
            a_.mov_load(RDX, mem(RCX, len - 8));
            a_.mov_imm64(R11, kb.q2);
            a_.cmp(RDX, R11);
            a_.jcc(CC_NE, dl);
        } else if (len >= 4) {
            a_.mov_load32(RDX, mem(RCX, 0));
            a_.cmp32_imm(RDX, static_cast<int32_t>(static_cast<uint32_t>(kb.q1)));
            a_.jcc(CC_NE, dl);
            a_.mov_load32(RDX, mem(RCX, len - 4));
            a_.cmp32_imm(RDX, static_cast<int32_t>(static_cast<uint32_t>(kb.q2)));
            a_.jcc(CC_NE, dl);
        } else {
            const uint32_t bytes_at[3] = {static_cast<uint32_t>(kb.q1 & 0xFF), static_cast<uint32_t>((kb.q2 >> 8) & 0xFF), static_cast<uint32_t>(kb.q2 & 0xFF)};
            const int32_t offs[3] = {0, len >> 1, len - 1};
            for (int k = 0; k < 3; k++) {
                a_.movzx8_load(RDX, mem(RCX, offs[k]));
                a_.cmp32_imm(RDX, static_cast<int32_t>(bytes_at[k]));
                a_.jcc(CC_NE, dl);
            }
        }
        return;
    }
    case K::CheckBits: {
        const Reg s = use_g(n.a, RAX);
        a_.mov_imm64(RCX, n.imm);
        a_.cmp(s, RCX);
        a_.jcc(CC_NE, deopt_label(n.state));
        return;
    }
    case K::MathF: {
        const Xmm a = use_x(n.a, XMM0);
        const Xmm b = n.b >= 0 ? use_x(n.b, XMM1) : XMM1;
        const Xmm d = def_x(id, XMM0);
        if (n.b >= 0 && b != XMM1) a_.movapd(XMM1, b);
        if (a != XMM0) a_.movapd(XMM0, a);
        int32_t bytes;
        save_live(bytes);
        call_c(kMathFns[n.aux]);
        restore_live(bytes);
        if (d != XMM0) a_.movapd(d, XMM0);
        commit_x(id, d);
        return;
    }
    case K::CallNative: {
        Label& dl = deopt_label(n.state);
        // s.charCodeAt(i) on a flat single-byte string with an index inside it: the byte, here; anything else is the helper's.
        static const String::JitLayout* const slay = [] { static String::JitLayout l; return String::jit_layout(l) ? &l : nullptr; }();
        const auto* ndesc = reinterpret_cast<const JitCode::OptUnit::NativeDesc*>(n.imm);
        Label* merge = nullptr;
        Label* slow = nullptr;
        if (slay && ndesc->special == 1 && ndesc->argc == 1 && n.a >= 0 && n.b >= 0 && config().inline_charcode) {
            merge = &new_label();
            slow = &new_label();
            const Reg r = use_g(n.a, RAX);
            a_.mov(RCX, r);
            a_.shr_imm(RCX, 48);
            a_.cmp32_imm(RCX, kTopString);
            a_.jcc(CC_NE, *slow);
            a_.mov(RDX, r);
            a_.shl_imm(RDX, 16);
            a_.shr_imm(RDX, 16);
            a_.movzx8_load(RCX, mem(RDX, static_cast<int32_t>(slay->cons_off)));
            a_.and32_imm(RCX, slay->cons_mask);
            a_.jcc(CC_NE, *slow);
            a_.movzx8_load(RCX, mem(RDX, static_cast<int32_t>(slay->ascii_off)));
            a_.and32_imm(RCX, slay->ascii_mask);
            a_.cmp32_imm(RCX, slay->ascii_one);
            a_.jcc(CC_NE, *slow);
            const Reg i = use_g(n.b, RAX);
            a_.mov(RCX, i);
            a_.shr_imm(RCX, 52);
            a_.cmp32_imm(RCX, 0x7FF);           // (NaN and the infinities are boxed: the helper's)
            a_.jcc(CC_E, *slow);
            a_.movq_to_xmm(XMM15, i);
            a_.cvttsd2si64(RCX, XMM15);          // ToIntegerOrInfinity truncates; a negative or huge one fails the unsigned bound below
            a_.cmp_load(RCX, mem(RDX, static_cast<int32_t>(slay->data_size_off)));
            a_.jcc(CC_AE, *slow);
            a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(slay->data_ptr_off)));
            a_.movzx8_load(RCX, mem_idx(RDX, RCX, 1));
            a_.cvtsi2sd32(XMM15, RCX);
            a_.movq_from_xmm(RAX, XMM15);
            a_.jmp(*merge);
            a_.bind(*slow);
        } else if (ndesc->special == 8 && ndesc->argc == 1 && n.a >= 0 && n.b >= 0 && config().indexof_table && keyic_layout().on && g_.tv.sweep_gen) {
            // s.indexOf(c) for the string the site learned (the same cell, no sweep since) and a flat one-byte c below 128: the answer the table keeps.
            using ND = JitCode::OptUnit::NativeDesc;
            const KeyIcLayout& kl = keyic_layout();
            merge = &new_label();
            slow = &new_label();
            a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(ndesc));
            const Reg h = use_g(n.a, RAX);
            a_.cmp_load(h, mem(RCX, static_cast<int32_t>(offsetof(ND, idx_hay))));
            a_.jcc(CC_NE, *slow);
            a_.mov_imm64(R11, reinterpret_cast<uint64_t>(g_.tv.sweep_gen));
            a_.mov_load(R11, mem(R11, 0));
            a_.cmp_load(R11, mem(RCX, static_cast<int32_t>(offsetof(ND, idx_gen))));
            a_.jcc(CC_NE, *slow);
            const Reg c = use_g(n.b, RDX);
            a_.mov(R11, c);
            a_.shr_imm(R11, 48);
            a_.cmp32_imm(R11, kTopString);
            a_.jcc(CC_NE, *slow);
            a_.mov(R11, c);
            a_.shl_imm(R11, 16);
            a_.shr_imm(R11, 16);
            a_.test8_mem_imm(mem(R11, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
            a_.jcc(CC_NE, *slow);
            a_.cmp_mem_imm(mem(R11, 8), 1);
            a_.jcc(CC_NE, *slow);
            a_.mov_load(R11, mem(R11, 0));
            a_.movzx8_load(R11, mem(R11, 0));
            a_.cmp32_imm(R11, 128);
            a_.jcc(CC_AE, *slow);
            a_.movzx16_load(RCX, mem_idx(RCX, R11, 2, static_cast<int32_t>(offsetof(ND, idx_table))));
            a_.sub32_imm(RCX, 1);
            a_.cvtsi2sd32(XMM15, RCX);
            a_.movq_from_xmm(RAX, XMM15);
            a_.jmp(*merge);
            a_.bind(*slow);
        } else if (ndesc->special == 7 && ndesc->argc == 1 && n.b >= 0 && config().inline_fromcharcode && g_.tv.char_cells && config().native_specials) {
            // String.fromCharCode(c) for an integer c in 0..65535 whose one-unit cell this thread's table has, for the heap that is active: that cell.
            merge = &new_label();
            slow = &new_label();
            Label& high = new_label();
            Label& have = new_label();
            const Reg x = use_g(n.b, RAX);
            a_.mov(RCX, x);
            a_.shr_imm(RCX, 52);
            a_.cmp32_imm(RCX, 0x7FF);
            a_.jcc(CC_E, *slow);
            a_.movq_to_xmm(XMM15, x);
            a_.cvttsd2si64(RCX, XMM15);
            a_.cmp_imm(RCX, 0xFFFF);
            a_.jcc(CC_A, *slow);                    // (negative too)
            a_.cvtsi2sd32(XMM14, RCX);
            a_.movq_from_xmm(R11, XMM14);
            a_.cmp(R11, x);
            a_.jcc(CC_NE, *slow);                   // not an integer (or -0)
            a_.mov_imm64(R11, reinterpret_cast<uint64_t>(g_.tv.heap_active));
            a_.mov_load(R11, mem(R11, 0));
            a_.cmp_imm(RCX, 128);
            a_.jcc(CC_AE, high);
            a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(g_.tv.char_owner));
            a_.cmp_load(R11, mem(RDX, 0));
            a_.jcc(CC_NE, *slow);
            a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(g_.tv.char_cells));
            a_.jmp(have);
            a_.bind(high);
            a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(g_.tv.unit_owner));
            a_.cmp_load(R11, mem(RDX, 0));
            a_.jcc(CC_NE, *slow);
            a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(g_.tv.unit_cells));
            a_.mov_load(RDX, mem(RDX, 0));
            a_.test(RDX, RDX);
            a_.jcc(CC_E, *slow);
            a_.bind(have);
            a_.mov_load(RAX, mem_idx(RDX, RCX, 8, 0));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, *slow);
            a_.mov_imm64(R11, static_cast<uint64_t>(kTopString) << 48);
            a_.or_(RAX, R11);
            a_.jmp(*merge);
            a_.bind(*slow);
        } else if (ndesc->special == 5 && ndesc->argc == 1 && n.b >= 0 && config().inline_charcode) {
            // Array.isArray(x): true for an array, false for anything that is no object; a proxy (and a function, which could be one) is the helper's.
            merge = &new_label();
            slow = &new_label();
            Label& no = new_label();
            const Reg x = use_g(n.b, RAX);
            a_.mov(RCX, x);
            a_.shr_imm(RCX, 48);
            a_.cmp32_imm(RCX, kTopFunction);
            a_.jcc(CC_E, *slow);
            a_.cmp32_imm(RCX, kTopObject);
            a_.jcc(CC_NE, no);
            a_.mov(RDX, x);
            a_.shl_imm(RDX, 16);
            a_.shr_imm(RDX, 16);
            a_.mov_load(RCX, mem(RDX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
            a_.cmp32_imm(RCX, static_cast<int32_t>(Object::ObjectType::Proxy));
            a_.jcc(CC_E, *slow);
            a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
            a_.jcc(CC_NE, no);
            a_.mov_imm64(RAX, kTrueBits);
            a_.jmp(*merge);
            a_.bind(no);
            a_.mov_imm64(RAX, kFalseBits);
            a_.jmp(*merge);
            a_.bind(*slow);
        }
        else if (((ndesc->special == 2 && ndesc->argc == 1 && n.b >= 0) || (ndesc->special == 6 && ndesc->argc == 0)) && n.a >= 0 && config().inline_pushpop) {
            // a.push(x) and a.pop() on an array the helper's dense case would take, in place: an array whose elements are verified dense with their extras
            // (no holes, nothing sparse, length the element count), and whose prototype word carries no flag (extensible, no prototype of anything, no
            // descriptor at all, so neither an index descriptor nor one on length). A push also wants room in the storage and the chain the memo of
            // proto_chain_has_no_indices() vouches for (the same head, the same epoch, the answer yes); a pop wants an element. The counters move as
            // store_dense_element and set_array_length_coerced would move them for this case, and the dense flag stays as true as it was. Anything
            // else, the memo's first question included, is the helper's, which answers it and fills the memo for the next time.
            const bool push = ndesc->special == 2;
            merge = &new_label();
            slow = &new_label();
            const Reg v = push ? use_g(n.b, RAX) : RAX;
            const Reg r = use_g(n.a, RDX);
            const int32_t len_off = static_cast<int32_t>(-JitObjectLayout::kExtrasBack + static_cast<int64_t>(JitObjectLayout::kElementsLengthOff));
            const int32_t alen_off = static_cast<int32_t>(-JitObjectLayout::kExtrasBack + static_cast<int64_t>(offsetof(ButterflyExtras, array_length)));
            const int32_t cap_off = -static_cast<int32_t>(sizeof(Value)) + static_cast<int32_t>(offsetof(ButterflyCore, elements_capacity));
            const int32_t elem0 = -static_cast<int32_t>(JitObjectLayout::kElementBase * 8);
            // (The object's tag taken off: what is left is its address, with nothing above bit 47 -- anything else is no object.)
            a_.mov_imm64(RCX, static_cast<uint64_t>(kTopObject) << 48);
            a_.xor_(RCX, r);
            a_.mov(RDX, RCX);
            a_.shr_imm(RCX, 48);
            a_.jcc(CC_NE, *slow);
            a_.mov_load(RCX, mem(RDX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
            a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
            a_.jcc(CC_NE, *slow);
            if (push && n.imm2) {
                // (Array.prototype, flagless: the chain the unit's prototype epoch vouches for, which says the rest -- see Builder::native_call.)
                a_.mov_imm64(RCX, n.imm2);
                a_.cmp_load(RCX, mem(RDX, static_cast<int32_t>(JitObjectLayout::proto())));
                a_.jcc(CC_NE, *slow);
            } else {
                a_.test8_mem_imm(mem(RDX, static_cast<int32_t>(JitObjectLayout::proto())), 0xF);
                a_.jcc(CC_NE, *slow);
            }
            if (push && !n.imm2) {
                // (With no flag, the prototype word is the chain's head as the memo keeps it.)
                a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(g_.tv.chain_answer));
                a_.cmp8_mem_imm(mem(RCX), 1);
                a_.jcc(CC_NE, *slow);
                a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(g_.tv.chain_head));
                a_.mov_load(RCX, mem(RCX));
                a_.cmp_load(RCX, mem(RDX, static_cast<int32_t>(JitObjectLayout::proto())));
                a_.jcc(CC_NE, *slow);
                a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(g_.tv.chain_epoch));
                a_.mov_load(RCX, mem(RCX));
                a_.mov_imm64(R11, reinterpret_cast<uint64_t>(g_.tv.proto_epoch));
                a_.cmp_load(RCX, mem(R11));
                a_.jcc(CC_NE, *slow);
            }
            a_.mov_load(R11, mem(RDX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.test(R11, R11);
            a_.jcc(CC_E, *slow);
            a_.mov_load32(RCX, mem(R11, -static_cast<int32_t>(sizeof(Value))));
            a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
            a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
            a_.jcc(CC_NE, *slow);
            a_.mov_load32(RCX, mem(R11, len_off));
            a_.cmp32_load(RCX, mem(R11, alen_off));
            a_.jcc(CC_NE, *slow);
            if (push) {
                a_.cmp32_load(RCX, mem(R11, cap_off));
                a_.jcc(CC_AE, *slow);
                a_.neg64(RCX);
                a_.shl_imm(RCX, 3);
                a_.add(RCX, R11);
                a_.mov_store(mem(RCX, elem0), v);
                a_.mov_load32(RCX, mem(R11, len_off));
                a_.add32_imm(RCX, 1);
                a_.mov_store32(mem(R11, len_off), RCX);
                a_.mov_store32(mem(R11, alen_off), RCX);
                emit_barrier_check(n.b, RDX, v);
                // (The barrier's call, when it makes one, leaves nothing in the scratch registers: the new length is read again.)
                if (!(loc_[id].kind == kNone && config().lean_result)) {      // (nothing reads the new length: none is made)
                    const Reg r2 = use_g(n.a, RDX);
                    if (r2 != RDX) a_.mov(RDX, r2);
                    a_.shl_imm(RDX, 16);
                    a_.shr_imm(RDX, 16);
                    a_.mov_load(R11, mem(RDX, static_cast<int32_t>(JitObjectLayout::butterfly())));
                    a_.mov_load32(RCX, mem(R11, len_off));
                    a_.cvtsi2sd32(XMM15, RCX);
                    a_.movq_from_xmm(RAX, XMM15);
                }
            } else {
                a_.test32(RCX, RCX);
                a_.jcc(CC_E, *slow);
                a_.sub32_imm(RCX, 1);
                a_.mov_store32(mem(R11, len_off), RCX);
                a_.mov_store32(mem(R11, alen_off), RCX);
                a_.neg64(RCX);
                a_.shl_imm(RCX, 3);
                a_.add(RCX, R11);
                a_.mov_load(RAX, mem(RCX, elem0));
                a_.mov_imm64(RDX, std::bit_cast<uint64_t>(Value()));     // (the slot past the end holds nothing alive)
                a_.mov_store(mem(RCX, elem0), RDX);
            }
            a_.jmp(*merge);
            a_.bind(*slow);
        }
        // Laid out in the frame (the spill slots are addressed from rsp, so rsp must not move before they are read):
        // [0] argument 0, [8] argument 1, [16] the receiver.
        const int32_t area = native_args_ * 8;
        const uint64_t undefined_bits = std::bit_cast<uint64_t>(Value());
        for (int k = 0; k < 3; k++) {
            const int32_t operand = k == 2 ? n.a : k == 0 ? n.b : n.c;
            if (operand >= 0) {
                const Reg r = use_g(operand, RAX);
                a_.mov_store(mem(RSP, area + k * 8), r);
            } else {
                a_.mov_imm64(RAX, undefined_bits);
                a_.mov_store(mem(RSP, area + k * 8), RAX);
            }
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov(abi::A0, RBX);
        a_.mov_imm64(abi::A1, n.imm);
        a_.mov_load(abi::A2, mem(RSP, bytes + area + 16));
        a_.lea(abi::A3, mem(RSP, bytes + area));
        call_c(reinterpret_cast<const void*>(&helper_call_native));
        restore_live(bytes, &cur_ls_);
        a_.cmp_imm(RAX, -1);
        a_.jcc(CC_E, dl);
        if (merge) a_.bind(*merge);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::CheckTyped: {
        const Reg o = use_g(n.a, RAX);
        Label& dl = deopt_label(n.state);
        // A plain view of the type this site was built for, inside its buffer, which is neither resizable nor detached and has its storage.
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        a_.and32_imm(RDX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
        a_.cmp32_imm(RDX, static_cast<int32_t>(JitTypedLayout::kTypedArrayType));
        a_.jcc(CC_NE, dl);
        a_.cmp32_mem_imm(mem(o, static_cast<int32_t>(JitTypedLayout::array_type())), static_cast<int32_t>(n.aux));
        a_.jcc(CC_NE, dl);
        a_.cmp8_mem_imm(mem(o, static_cast<int32_t>(JitTypedLayout::length_tracking())), 0);
        a_.jcc(CC_NE, dl);
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitTypedLayout::buffer())));
        a_.test(RDX, RDX);
        a_.jcc(CC_E, dl);
        a_.cmp8_mem_imm(mem(RDX, static_cast<int32_t>(JitTypedLayout::buf_resizable())), 0);
        a_.jcc(CC_NE, dl);
        a_.cmp8_mem_imm(mem(RDX, static_cast<int32_t>(JitTypedLayout::buf_detached())), 0);
        a_.jcc(CC_NE, dl);
        a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitTypedLayout::buf_store())));
        a_.test(RDX, RDX);
        a_.jcc(CC_E, dl);
        a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitTypedLayout::store_data())));
        a_.test(RDX, RDX);
        a_.jcc(CC_E, dl);
        return;
    }
    case K::TypedData: {
        const Reg o = use_g(n.a, RAX);
        const Reg d = def_g(id, RDX);
        // (CheckTyped vouched for every pointer on the way.)
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitTypedLayout::buffer())));
        a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitTypedLayout::buf_store())));
        a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitTypedLayout::store_data())));
        a_.mov_load(R11, mem(o, static_cast<int32_t>(JitTypedLayout::byte_offset())));
        a_.add(RDX, R11);
        if (d != RDX) a_.mov(d, RDX);
        commit_g(id, d);
        return;
    }
    case K::LoadTyped: case K::StoreTyped: {
        const bool store = n.op == K::StoreTyped;
        const bool int_val = store && n.imm == 1;           // the value is an int32 (in a general register), not a double
        const Reg o = use_g(n.a, RAX);
        const Reg i = use_g(n.b, RCX);
        Xmm x = XMM0;
        Reg xi = RAX;
        Label& dl = deopt_label(n.state);
        const auto type = static_cast<TypedArrayBase::ArrayType>(n.aux);
        a_.mov32(RCX, i);                                   // the index, zero-extended
        a_.cmp_load(RCX, mem(o, static_cast<int32_t>(JitTypedLayout::length())));
        a_.jcc(CC_AE, dl);
        // Where the elements start: the load's own operand, or (a store) read here, CheckTyped having vouched for the view.
        Reg base = RDX;
        if (!store) base = use_g(n.c, RDX);
        else {
            if (!int_val) x = use_x(n.c, XMM0);             // (first: a constant goes through RDX)
            a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitTypedLayout::buffer())));
            a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitTypedLayout::buf_store())));
            a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitTypedLayout::store_data())));
            a_.mov_load(R11, mem(o, static_cast<int32_t>(JitTypedLayout::byte_offset())));
            a_.add(RDX, R11);
            if (int_val) xi = use_g(n.c, RAX);              // (after: o may be in RAX)
        }
        uint8_t scale = 1;
        switch (type) {
        case TypedArrayBase::ArrayType::INT16: case TypedArrayBase::ArrayType::UINT16: scale = 2; break;
        case TypedArrayBase::ArrayType::INT32: case TypedArrayBase::ArrayType::UINT32: case TypedArrayBase::ArrayType::FLOAT32: scale = 4; break;
        case TypedArrayBase::ArrayType::FLOAT64: scale = 8; break;
        default: break;
        }
        const Mem at = mem_idx(base, RCX, scale, 0);
        if (!store) {
            if (n.rep == Rep::I32) {
                const Reg d = def_g(id, RAX);
                switch (type) {
                case TypedArrayBase::ArrayType::INT8: a_.movsx8_load(d, at); break;
                case TypedArrayBase::ArrayType::UINT8: a_.movzx8_load(d, at); break;
                case TypedArrayBase::ArrayType::INT16: a_.movsx16_load(d, at); break;
                case TypedArrayBase::ArrayType::UINT16: a_.movzx16_load(d, at); break;
                default: a_.mov_load32(d, at); break;
                }
                commit_g(id, d);
                return;
            }
            const Xmm d = def_x(id, XMM0);
            switch (type) {
            case TypedArrayBase::ArrayType::FLOAT64: a_.movsd_load(d, at); break;
            case TypedArrayBase::ArrayType::FLOAT32: a_.movss_load(d, at); a_.cvtss2sd(d, d); break;
            default:
                switch (type) {
                case TypedArrayBase::ArrayType::INT8: a_.movsx8_load(RAX, at); break;
                case TypedArrayBase::ArrayType::UINT8: a_.movzx8_load(RAX, at); break;
                case TypedArrayBase::ArrayType::INT16: a_.movsx16_load(RAX, at); break;
                case TypedArrayBase::ArrayType::UINT16: a_.movzx16_load(RAX, at); break;
                default: a_.mov_load32(RAX, at); break;
                }
                a_.xorpd(d, d);
                if (type == TypedArrayBase::ArrayType::UINT32) a_.cvtsi2sd64(d, RAX);
                else a_.cvtsi2sd32(d, RAX);
                break;
            }
            commit_x(id, d);
            return;
        }
        switch (type) {
        case TypedArrayBase::ArrayType::FLOAT64: a_.movsd_store(at, x); break;
        case TypedArrayBase::ArrayType::FLOAT32: a_.cvtsd2ss(XMM15, x); a_.movss_store(at, XMM15); break;
        default:
            if (!int_val) {
                // The integer the interpreter's own store takes: a truncation that fits 64 bits, else its general path.
                a_.cvttsd2si64(RAX, x);
                a_.mov_imm64(R11, 0x8000000000000000ull);
                a_.cmp(RAX, R11);
                a_.jcc(CC_E, dl);
#ifdef QUANTA_JIT_ARCH_A64
                // fcvtzs saturates where x86 answers the one indefinite value: the top end (2^63 and up, +Infinity) goes the general way too.
                a_.mov_imm64(R11, 0x7FFFFFFFFFFFFFFFull);
                a_.cmp(RAX, R11);
                a_.jcc(CC_E, dl);
#endif
                xi = RAX;
            }
            if (scale == 1) a_.mov_store8(at, xi);
            else if (scale == 2) a_.mov_store16(at, xi);
            else a_.mov_store32(at, xi);
            break;
        }
        return;
    }
    case K::Rt: {
        const int32_t area = native_args_ * 8;
        // `obj instanceof F` of a constructor the unit knows (a global the unit was compiled as, see Object::fold_slot) with a body: F's `prototype` looked for
        // up the chain of an object here, with no call and nothing saved; anything else (not an object, Symbol.hasInstance defined anywhere, no prototype
        // made yet, a proxy on the chain) goes the generic way below.
        Label* fast_done = nullptr;
        if (n.aux == kRtToPropKey && n.a >= 0) {
            // Already a key (a string, or for ToPropertyKey a number): itself, with no call.
            const bool strict = reinterpret_cast<const JitCode::OptUnit::RtDesc*>(n.imm)->t_type != 0;
            Label& slow = new_label();
            Label& same = new_label();
            fast_done = &new_label();
            const Reg v = use_g(n.a, RAX);
            a_.mov(RCX, v);
            a_.shr_imm(RCX, 48);
            a_.cmp32_imm(RCX, kTopString);
            a_.jcc(CC_E, same);
            if (!strict) {
                // A number: a double's top bits (below 0x7FF0, or a negative one from 0x8000 to below 0xFFF0) or the boxed NaN and infinities.
                a_.cmp32_imm(RCX, 0x7FF0);
                a_.jcc(CC_B, same);
                a_.cmp32_imm(RCX, 0x7FF8);
                a_.jcc(CC_E, same);
                a_.cmp32_imm(RCX, 0x7FFA);
                a_.jcc(CC_E, same);
                a_.cmp32_imm(RCX, 0x7FFB);
                a_.jcc(CC_E, same);
                a_.cmp32_imm(RCX, 0x8000);
                a_.jcc(CC_B, slow);
                a_.cmp32_imm(RCX, 0xFFF0);
                a_.jcc(CC_B, same);
            }
            a_.jmp(slow);
            a_.bind(same);
            if (v != RAX) a_.mov(RAX, v);
            a_.jmp(*fast_done);
            a_.bind(slow);
        }
        if (n.aux == kRtBinary && n.a >= 0 && n.b >= 0 && config().inline_instanceof && config().const_instanceof &&
            static_cast<BinaryExpression::Operator>(n.imm & 0xFF) == BinaryExpression::Operator::INSTANCEOF && g_.n[n.b].op == K::ConstTagged) {
            const Value fv = std::bit_cast<Value>(g_.n[n.b].imm);
            if (fv.is_function() && fv.as_function()->get_executable()) {
                Label& slow = new_label();
                Label& loop = new_label();
                Label& no = new_label();
                fast_done = &new_label();
                const Reg l = use_g(n.a, RAX);
                a_.mov(RCX, l);
                a_.shr_imm(RCX, 48);
                a_.cmp32_imm(RCX, kTopObject);
                a_.jcc(CC_NE, slow);
                a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Object::has_instance_broken_anywhere_addr()));
                a_.cmp8_mem_imm(mem(R11), 0);
                a_.jcc(CC_NE, slow);
                a_.mov_imm64(R11, reinterpret_cast<uint64_t>(fv.as_function()));
                a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitObjectLayout::function_prototype())));
                a_.test(R11, R11);
                a_.jcc(CC_E, slow);
                a_.mov(RDX, l);
                a_.shl_imm(RDX, 16);
                a_.shr_imm(RDX, 16);                                                      // obj
                a_.bind(loop);
                a_.mov_load32(RCX, mem(RDX, static_cast<int32_t>(JitObjectLayout::shape())));
                a_.and32_imm(RCX, 0x1F);
                a_.cmp32_imm(RCX, static_cast<int32_t>(Object::ObjectType::Proxy));
                a_.jcc(CC_E, slow);
                a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitObjectLayout::proto())));
                a_.and_imm(RDX, -16);
                a_.jcc(CC_E, no);
                a_.cmp(RDX, R11);
                a_.jcc(CC_NE, loop);
                if (n.rep == Rep::Bool) a_.mov_imm32(RAX, 1); else a_.mov_imm64(RAX, kTrueBits);
                a_.jmp(*fast_done);
                a_.bind(no);
                if (n.rep == Rep::Bool) a_.mov_imm32(RAX, 0); else a_.mov_imm64(RAX, kFalseBits);
                a_.jmp(*fast_done);
                a_.bind(slow);
            }
        }
        // `arr[i]` of an array whose elements are all there (known dense), with i a whole number below their count: the element, with nothing saved. Anything else
        // (a hole somewhere, a key that is not such a number, another kind of object) goes on below.
        // `obj[k]` with k a short string the unit knows (a name the code computed, folded): the site's machine-code cache read for that key alone, with
        // the key's words and its entry in the table known here, and nothing saved. A miss goes on to the general read below.
        bool const_key = false;
        bool keyic_before = false;      // (the site's cache was read above, before saving: the general road below does not read it again)
        if (n.aux == kRtGetKeyed && n.a >= 0 && n.b >= 0 && g_.n[n.b].op == K::ConstTagged) {
            const Value kv = std::bit_cast<Value>(g_.n[n.b].imm);
            const_key = !kv.is_number();
            const String* ks = kv.is_string() ? kv.as_string() : nullptr;
            uint32_t idx_unused;
            if (ks && !ks->is_link() && config().rt_const_key && keyic_layout().on && !array_index_key(kv, idx_unused)) {
                const std::string& kstr = ks->str();
                if (!kstr.empty() && kstr.size() <= 16) {
                    keyic_before = true;
                    using JD = JitCode::OptUnit::RtDesc;
                    uint64_t q1, q2;
                    keyed_key_words(kstr.data(), kstr.size(), q1, q2);
                    const uint32_t len = static_cast<uint32_t>(kstr.size());
                    const int32_t way = static_cast<int32_t>(keyed_way_index(q1, q2, len) * sizeof(JD::KeyWay));
                    const int32_t first = static_cast<int32_t>(JD::kKeyWays * sizeof(JD::KeyWay));
                    Label& slow = new_label();
                    Label& found = new_label();
                    if (!fast_done) fast_done = &new_label();
                    const Reg o = use_g(n.a, RAX);
                    a_.mov(RDX, o);
                    a_.shr_imm(RDX, 48);
                    a_.cmp32_imm(RDX, kTopObject);
                    a_.jcc(CC_NE, slow);
                    a_.mov(RCX, o);
                    a_.shl_imm(RCX, 16);
                    a_.shr_imm(RCX, 16);
                    a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
                    a_.jcc(CC_NE, slow);
                    a_.mov_imm64(R11, n.imm);
                    a_.mov_load(R11, mem(R11, static_cast<int32_t>(offsetof(JD, kh))));
                    a_.test(R11, R11);
                    a_.jcc(CC_E, slow);
                    a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
                    for (int32_t at : {first, way}) {
                        Label& miss = new_label();
                        a_.cmp_load(RDX, mem(R11, at + static_cast<int32_t>(offsetof(JD::KeyWay, shape))));
                        a_.jcc(CC_NE, miss);
                        a_.cmp32_mem_imm(mem(R11, at + static_cast<int32_t>(offsetof(JD::KeyWay, len))), static_cast<int32_t>(len));
                        a_.jcc(CC_NE, miss);
                        a_.mov_imm64(RAX, q1);
                        a_.cmp_load(RAX, mem(R11, at + static_cast<int32_t>(offsetof(JD::KeyWay, q1))));
                        a_.jcc(CC_NE, miss);
                        a_.mov_imm64(RAX, q2);
                        a_.cmp_load(RAX, mem(R11, at + static_cast<int32_t>(offsetof(JD::KeyWay, q2))));
                        a_.jcc(CC_NE, miss);
                        a_.mov_load32(RAX, mem(R11, at + static_cast<int32_t>(offsetof(JD::KeyWay, slot))));
                        a_.jmp(found);
                        a_.bind(miss);
                    }
                    a_.jmp(slow);
                    a_.bind(found);
                    a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::butterfly())));
                    a_.test(RCX, RCX);
                    a_.jcc(CC_E, slow);
                    a_.mov_load32(RDX, mem(RCX, -static_cast<int32_t>(sizeof(Value))));      // the core's capacity word
                    a_.and32_imm(RDX, 0x1FFFFFFF);
                    a_.cmp(RDX, RAX);
                    a_.jcc(CC_BE, slow);
                    a_.mov_load(RAX, mem_idx(RCX, RAX, 8, 0));
                    a_.jmp(*fast_done);
                    a_.bind(slow);
                }
            }
        }
        if (n.aux == kRtGetKeyed && n.a >= 0 && n.b >= 0 && config().rt_dense_index && !const_key) {
            Label& slow = new_label();
            if (!fast_done) fast_done = &new_label();
            const Reg o = use_g(n.a, RAX);
            if (n.c >= 0 && g_.n[n.c].rep == Rep::I32) {
                // (The key's int32 itself, which the builder passed along: see Builder's keyed read.)
                const Reg ki = use_g(n.c, RCX);
                a_.mov32(R11, ki);
            } else {
            const Reg k = use_g(n.b, RCX);
            // (A key that is not a number is a NaN as a double, and a negative one converts to a negative int32: the round trip and the sign test below send both on.)
            if (!config().rt_key_trim) {
                a_.mov(RDX, k);
                a_.shr_imm(RDX, 52);
                a_.cmp32_imm(RDX, 0x7FF);
                a_.jcc(CC_AE, slow);                                                  // not a number, or a negative one
            }
            a_.movq_to_xmm(XMM15, k);
            a_.cvttsd2si32(R11, XMM15);
            a_.cvtsi2sd32(XMM14, R11);
            a_.ucomisd(XMM15, XMM14);
            a_.jcc(CC_P, slow);
            a_.jcc(CC_NE, slow);
            }
            a_.test32(R11, R11);
            a_.jcc(CC_S, slow);
            a_.mov(RDX, o);
            a_.shr_imm(RDX, 48);
            a_.cmp32_imm(RDX, kTopObject);
            a_.jcc(CC_NE, slow);
            a_.mov(RDX, o);
            a_.shl_imm(RDX, 16);
            a_.shr_imm(RDX, 16);
            a_.mov_load32(RAX, mem(RDX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.and32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
            a_.cmp32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kArrayType));
            a_.jcc(CC_NE, slow);
            a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.test(RDX, RDX);
            a_.jcc(CC_E, slow);
            a_.mov_load32(RAX, mem(RDX, -static_cast<int32_t>(sizeof(Value))));
            a_.and32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
            a_.cmp32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
            a_.jcc(CC_NE, slow);
            a_.cmp32_load(R11, mem(RDX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
            a_.jcc(CC_AE, slow);
            a_.neg64(R11);
            a_.mov_load(RAX, mem_idx(RDX, R11, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))));
            a_.jmp(*fast_done);
            a_.bind(slow);
        }
        // `arr[i] = v` with i an index inside a verified dense array's elements: the store and its barrier here, before anything is saved (what the helper's
        // dense_element_store_slot would do for it). Anything else, an append included, is the helper's.
        if (n.aux == kRtSetKeyed && n.a >= 0 && n.b >= 0 && n.c >= 0 && config().rt_dense_store) {
            Label& slow = new_label();
            if (!fast_done) fast_done = &new_label();
            const Reg k = use_g(n.b, RCX);
            // (A key that is not a number is a NaN as a double, and a negative one converts to a negative int32: the round trip and the sign test below send both on.)
            if (!config().rt_key_trim) {
                a_.mov(RDX, k);
                a_.shr_imm(RDX, 52);
                a_.cmp32_imm(RDX, 0x7FF);
                a_.jcc(CC_AE, slow);                                                  // not a number, or a negative one
            }
            a_.movq_to_xmm(XMM15, k);
            a_.cvttsd2si32(R11, XMM15);
            a_.cvtsi2sd32(XMM14, R11);
            a_.ucomisd(XMM15, XMM14);
            a_.jcc(CC_P, slow);
            a_.jcc(CC_NE, slow);
            a_.test32(R11, R11);
            a_.jcc(CC_S, slow);
            const Reg o = use_g(n.a, RAX);
            a_.mov(RDX, o);
            a_.shr_imm(RDX, 48);
            a_.cmp32_imm(RDX, kTopObject);
            a_.jcc(CC_NE, slow);
            a_.mov(RDX, o);
            a_.shl_imm(RDX, 16);
            a_.shr_imm(RDX, 16);
            a_.mov_load32(RAX, mem(RDX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.and32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
            a_.cmp32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kArrayType));
            a_.jcc(CC_NE, slow);
            a_.mov_load(RCX, mem(RDX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.test(RCX, RCX);
            a_.jcc(CC_E, slow);
            a_.mov_load32(RAX, mem(RCX, -static_cast<int32_t>(sizeof(Value))));
            a_.and32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
            a_.cmp32_imm(RAX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
            a_.jcc(CC_NE, slow);
            a_.cmp32_load(R11, mem(RCX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
            a_.jcc(CC_AE, slow);
            a_.neg64(R11);
            // (The value in a register the barrier leaves alone: its own, or RAX, which the checks above are done with.)
            const Reg v = use_g(n.c, RAX);
            a_.mov_store(mem_idx(RCX, R11, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))), v);
            emit_barrier_check(n.c, RDX, v);
            a_.mov_imm64(RAX, std::bit_cast<uint64_t>(Value()));
            a_.jmp(*fast_done);
            a_.bind(slow);
        }
        // `obj[key]` of an ordinary object without descriptors and a short flat string key, a pair the site's machine-code cache holds: the slot, read with
        // two registers borrowed on the stack and nothing else saved (the cache as the general road below reads it, after saving everything).
        if (n.aux == kRtGetKeyed && n.a >= 0 && n.b >= 0 && !const_key && config().rt_key_early && keyic_layout().on) {
            keyic_before = true;
            using JD = JitCode::OptUnit::RtDesc;
            const KeyIcLayout& kl = keyic_layout();
            Label& slow = new_label();
            Label& out = new_label();
            Label& found = new_label();
            Label& four = new_label();
            Label& one = new_label();
            Label& words = new_label();
            if (!fast_done) fast_done = &new_label();
            const Reg o = use_g(n.a, RAX);
            const Reg k = use_g(n.b, RCX);
            a_.mov(R11, k);
            a_.mov(RDX, o);
            a_.mov(RAX, R11);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, kTopString);
            a_.jcc(CC_NE, slow);
            a_.mov(RAX, RDX);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, kTopObject);
            a_.jcc(CC_NE, slow);
            a_.mov_imm64(RAX, 0x0000FFFFFFFFFFFFull);
            a_.mov(RCX, RDX);
            a_.and_(RCX, RAX);                                                        // the object
            a_.and_(R11, RAX);                                                        // the key's cell
            a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
            a_.jcc(CC_NE, slow);
            a_.test8_mem_imm(mem(R11, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);
            a_.jcc(CC_NE, slow);
            a_.mov_imm64(RAX, n.imm);
            a_.cmp_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(JD, kh))), 0);
            a_.jcc(CC_E, slow);
            a_.mov_load(RDX, mem(R11, 8));                                            // the byte count
            a_.test(RDX, RDX);
            a_.jcc(CC_E, slow);
            a_.cmp_imm(RDX, 16);
            a_.jcc(CC_A, slow);
            a_.push(RSI);
            a_.push(RDI);
            a_.mov_load(RSI, mem(R11, 0));                                            // the bytes
            a_.mov(R11, RDX);                                                         // R11: the count; RAX, RDX: the key's two words
            a_.cmp_imm(R11, 8);
            a_.jcc(CC_B, four);
            a_.mov_load(RAX, mem(RSI, 0));
            a_.mov_load(RDX, mem_idx(RSI, R11, 1, -8));
            a_.jmp(words);
            a_.bind(four);
            a_.cmp_imm(R11, 4);
            a_.jcc(CC_B, one);
            a_.mov_load32(RAX, mem(RSI, 0));
            a_.mov_load32(RDX, mem_idx(RSI, R11, 1, -4));
            a_.jmp(words);
            a_.bind(one);
            a_.movzx8_load(RAX, mem(RSI, 0));
            a_.mov(RDI, R11);
            a_.shr_imm(RDI, 1);
            a_.movzx8_load(RDI, mem_idx(RSI, RDI, 1, 0));
            a_.shl_imm(RDI, 8);
            a_.movzx8_load(RDX, mem_idx(RSI, R11, 1, -1));
            a_.or_(RDX, RDI);
            a_.bind(words);
            a_.mov_imm64(RDI, n.imm);
            a_.mov_load(RDI, mem(RDI, static_cast<int32_t>(offsetof(JD, kh))));         // the table
            a_.mov_load(RSI, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));   // the shape word
            {
                const int32_t m = static_cast<int32_t>(JD::kKeyWays * sizeof(JD::KeyWay));
                Label& miss = new_label();
                a_.cmp_load(RSI, mem(RDI, m + static_cast<int32_t>(offsetof(JD::KeyWay, shape))));
                a_.jcc(CC_NE, miss);
                a_.cmp32_load(R11, mem(RDI, m + static_cast<int32_t>(offsetof(JD::KeyWay, len))));
                a_.jcc(CC_NE, miss);
                a_.cmp_load(RAX, mem(RDI, m + static_cast<int32_t>(offsetof(JD::KeyWay, q1))));
                a_.jcc(CC_NE, miss);
                a_.cmp_load(RDX, mem(RDI, m + static_cast<int32_t>(offsetof(JD::KeyWay, q2))));
                a_.jcc(CC_NE, miss);
                a_.mov_load32(RAX, mem(RDI, m + static_cast<int32_t>(offsetof(JD::KeyWay, slot))));
                a_.jmp(found);
                a_.bind(miss);
            }
            // keyed_way_index, into RSI, with RDI for the folds (the table and the shape word are read again after it).
            a_.mov(RSI, RDX);
            a_.shr_imm(RSI, 3);
            a_.xor_(RSI, RAX);
            a_.add(RSI, R11);
            for (uint8_t sh : {32, 16, 8}) {
                a_.mov(RDI, RSI);
                a_.shr_imm(RDI, sh);
                a_.xor_(RSI, RDI);
            }
            a_.and32_imm(RSI, static_cast<int32_t>(JD::kKeyWays - 1));
            static_assert(sizeof(JD::KeyWay) == 32);
            a_.shl_imm(RSI, 5);
            a_.mov_imm64(RDI, n.imm);
            a_.mov_load(RDI, mem(RDI, static_cast<int32_t>(offsetof(JD, kh))));
            a_.add(RDI, RSI);
            a_.mov_load(RSI, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.cmp_load(RSI, mem(RDI, static_cast<int32_t>(offsetof(JD::KeyWay, shape))));
            a_.jcc(CC_NE, out);
            a_.cmp32_load(R11, mem(RDI, static_cast<int32_t>(offsetof(JD::KeyWay, len))));
            a_.jcc(CC_NE, out);
            a_.cmp_load(RAX, mem(RDI, static_cast<int32_t>(offsetof(JD::KeyWay, q1))));
            a_.jcc(CC_NE, out);
            a_.cmp_load(RDX, mem(RDI, static_cast<int32_t>(offsetof(JD::KeyWay, q2))));
            a_.jcc(CC_NE, out);
            a_.mov_load32(RAX, mem(RDI, static_cast<int32_t>(offsetof(JD::KeyWay, slot))));
            a_.bind(found);
            a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.test(RCX, RCX);
            a_.jcc(CC_E, out);
            a_.mov_load32(RDX, mem(RCX, -static_cast<int32_t>(sizeof(Value))));      // the core's capacity word
            a_.and32_imm(RDX, 0x1FFFFFFF);
            a_.cmp(RDX, RAX);
            a_.jcc(CC_BE, out);
            a_.mov_load(RAX, mem_idx(RCX, RAX, 8, 0));
            a_.pop(RDI);
            a_.pop(RSI);
            a_.jmp(*fast_done);
            a_.bind(out);
            a_.pop(RDI);
            a_.pop(RSI);
            a_.bind(slow);
        }
        // typeof, from the tag: one of the thread's eight answers (Value::typeof_names), with nothing saved; a proxy (typeof asks whether its target was
        // callable) goes on below.
        if (n.aux == kRtTypeof && n.a >= 0 && n.imm2) {
            static constexpr uint8_t kTypeofOfTop[16] = {0, 1, 3, 3, 5, 6, 7, 1, 4, 2, 4, 4, 4, 4, 4, 4};     // 0x7FF0.. -> the answer's index (0x7FF7 checked first)
            Label& slow = new_label();
            Label& number = new_label();
            Label& object = new_label();
            Label& load = new_label();
            if (!fast_done) fast_done = &new_label();
            const Reg v = use_g(n.a, RAX);
            a_.mov(RCX, v);
            a_.shr_imm(RCX, 48);
            a_.sub32_imm(RCX, 0x7FF0);
            a_.cmp32_imm(RCX, 15);
            a_.jcc(CC_A, number);
            a_.cmp32_imm(RCX, 7);
            a_.jcc(CC_E, object);
            a_.mov_imm64(R11, reinterpret_cast<uint64_t>(&kTypeofOfTop[0]));
            a_.movzx8_load(RCX, mem_idx(R11, RCX, 1, 0));
            a_.bind(load);
            a_.mov_imm64(R11, n.imm2);
            a_.mov_load(RAX, mem_idx(R11, RCX, 8, 0));
            a_.jmp(*fast_done);
            a_.bind(number);
            a_.mov_imm32(RCX, 4);
            a_.jmp(load);
            a_.bind(object);
            a_.mov(RCX, v);
            a_.shl_imm(RCX, 16);
            a_.shr_imm(RCX, 16);
            a_.mov_load32(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.and32_imm(RCX, 0x1F);
            a_.cmp32_imm(RCX, static_cast<int32_t>(Object::ObjectType::Proxy));
            a_.jcc(CC_E, slow);
            a_.mov_imm32(RCX, 1);
            a_.jmp(load);
            a_.bind(slow);
        }
        // Two strings compared for equality, answered before anything is saved when helper_str_equal's first answers decide it: the same cell is equal, and two
        // atoms (string literals, property names, a Scheme program's symbols) are equal only as the same cell, with one engine. Anything else goes on below.
        if (n.aux == 0 && n.a >= 0 && n.b >= 0 && n.c < 0 && config().inline_charcode && config().inline_atom_eq) {
            using BO = BinaryExpression::Operator;
            const auto bop = static_cast<BO>(n.imm & 0xFF);
            static const auto ib = [] { size_t b; uint8_t m; String::jit_interned_bit(b, m); return std::pair<size_t, uint8_t>(b, m); }();
            if ((bop == BO::STRICT_EQUAL || bop == BO::EQUAL || bop == BO::STRICT_NOT_EQUAL || bop == BO::NOT_EQUAL) && ib.second) {
                const bool want = bop == BO::STRICT_EQUAL || bop == BO::EQUAL;
                Label& slow = new_label();
                Label& same = new_label();
                if (!fast_done) fast_done = &new_label();
                const Reg l = use_g(n.a, RAX);
                const Reg r = use_g(n.b, RDX);
                a_.mov(RCX, l);
                a_.shr_imm(RCX, 48);
                a_.cmp32_imm(RCX, kTopString);
                a_.jcc(CC_NE, slow);
                a_.mov(RCX, r);
                a_.shr_imm(RCX, 48);
                a_.cmp32_imm(RCX, kTopString);
                a_.jcc(CC_NE, slow);
                a_.cmp(l, r);
                a_.jcc(CC_E, same);
                Label& diff = new_label();
                // (Few bytes, or two atoms, answered here, before anything is saved.)
                str_bytes_eq_any(l, r, same, diff, slow);
                a_.bind(diff);
                if (n.rep == Rep::Bool) a_.mov_imm32(RAX, want ? 0 : 1); else a_.mov_imm64(RAX, want ? kFalseBits : kTrueBits);
                a_.jmp(*fast_done);
                a_.bind(same);
                if (n.rep == Rep::Bool) a_.mov_imm32(RAX, want ? 1 : 0); else a_.mov_imm64(RAX, want ? kTrueBits : kFalseBits);
                a_.jmp(*fast_done);
                a_.bind(slow);
            }
        }
        // A third operand (kRtSetKeyed's value) goes to the frame's accumulator, where the helper reads it.
        if (n.c >= 0 && n.aux != kRtGetKeyed) { const Reg r = use_g(n.c, RAX); a_.mov_store(mem(RBX, static_cast<int32_t>(kOffAcc)), r); }
        if (n.a >= 0) { const Reg r = use_g(n.a, RAX); a_.mov_store(mem(RSP, area), r); }
        if (n.b >= 0) { const Reg r = use_g(n.b, RAX); a_.mov_store(mem(RSP, area + 8), r); }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        Label* rt_done = nullptr;
        {
            // Two strings: equality and `+` asked of small helpers directly (pointer-equal strings answered here), not through the generic operator.
            using BO = BinaryExpression::Operator;
            const auto bop = static_cast<BO>(n.imm & 0xFF);
            const bool eq_op = bop == BO::STRICT_EQUAL || bop == BO::EQUAL || bop == BO::STRICT_NOT_EQUAL || bop == BO::NOT_EQUAL;
            if (n.aux == 0 && n.a >= 0 && n.b >= 0 && config().inline_charcode && (eq_op || bop == BO::ADD)) {
                const bool want = bop == BO::STRICT_EQUAL || bop == BO::EQUAL;
                Label& generic = new_label();
                rt_done = &new_label();
                a_.mov_load(abi::A0, mem(RSP, bytes + area));
                a_.mov_load(abi::A1, mem(RSP, bytes + area + 8));
                a_.mov(RAX, abi::A0);
                a_.shr_imm(RAX, 48);
                a_.cmp32_imm(RAX, kTopString);
                a_.jcc(CC_NE, generic);
                a_.mov(RAX, abi::A1);
                a_.shr_imm(RAX, 48);
                a_.cmp32_imm(RAX, kTopString);
                a_.jcc(CC_NE, generic);
                if (eq_op) {
                    Label& diff = new_label();
                    a_.cmp(abi::A0, abi::A1);
                    a_.jcc(CC_NE, diff);
                    a_.mov_imm64(RAX, want ? kTrueBits : kFalseBits);
                    a_.jmp(*rt_done);
                    a_.bind(diff);
                    a_.mov_imm32(abi::A2, want ? 1u : 0u);
                    call_c(reinterpret_cast<const void*>(&helper_str_equal));
                    a_.jmp(*rt_done);
                } else {
                    call_c(reinterpret_cast<const void*>(&helper_str_concat));
                    a_.test(RAX, RAX);
                    a_.jcc(CC_NE, *rt_done);
                }
                a_.bind(generic);
            }
        }
        if (n.aux == kRtBinary && n.a >= 0 && n.b >= 0 && config().inline_instanceof &&
            static_cast<BinaryExpression::Operator>(n.imm & 0xFF) == BinaryExpression::Operator::INSTANCEOF) {
            // `obj instanceof F` for an object and a function with a body, while nothing has its own Symbol.hasInstance: F's `prototype` looked for up obj's chain,
            // here. A native F (a bound function among them), a prototype not made yet, a proxy on the chain: the generic operator.
            Label& generic = new_label();
            Label& loop = new_label();
            Label& yes = new_label();
            Label& no = new_label();
            rt_done = &new_label();
            Label& object = new_label();
            a_.mov_load(abi::A0, mem(RSP, bytes + area));
            a_.mov_load(abi::A1, mem(RSP, bytes + area + 8));
            a_.mov(RAX, abi::A1);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, kTopFunction);
            a_.jcc(CC_NE, generic);
            a_.mov_imm64(R11, reinterpret_cast<uint64_t>(Object::has_instance_broken_anywhere_addr()));
            a_.cmp8_mem_imm(mem(R11), 0);
            a_.jcc(CC_NE, generic);
            a_.mov_imm64(R11, 0x0000FFFFFFFFFFFFull);
            a_.mov(RCX, abi::A1);
            a_.and_(RCX, R11);                                                        // F
            a_.cmp_mem_imm(mem(RCX, static_cast<int32_t>(JitObjectLayout::function_executable())), 0);
            a_.jcc(CC_E, generic);                                                    // a native (a bound function, a proxy among them)
            a_.mov(RAX, abi::A0);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, kTopObject);
            a_.jcc(CC_E, object);
            // Not an object (a function is one, and goes the generic way): false, before F's `prototype` is asked for.
            a_.cmp32_imm(RAX, kTopBigInt);
            a_.jcc(CC_BE, no);                                                        // undefined .. a BigInt, and the positive numbers below them
            a_.cmp32_imm(RAX, kTopNaN);
            a_.jcc(CC_E, no);
            a_.cmp32_imm(RAX, 0x8000);
            a_.jcc(CC_AE, no);                                                        // the negative numbers
            a_.jmp(generic);
            a_.bind(object);
            a_.mov_load(R8, mem(RCX, static_cast<int32_t>(JitObjectLayout::function_prototype())));
            a_.test(R8, R8);
            a_.jcc(CC_E, generic);
            a_.mov(RDX, abi::A0);
            a_.and_(RDX, R11);                                                        // obj
            a_.bind(loop);
            a_.mov_load32(RAX, mem(RDX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.and32_imm(RAX, 0x1F);
            a_.cmp32_imm(RAX, static_cast<int32_t>(Object::ObjectType::Proxy));
            a_.jcc(CC_E, generic);
            a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitObjectLayout::proto())));
            a_.and_imm(RDX, -16);
            a_.jcc(CC_E, no);
            a_.cmp(RDX, R8);
            a_.jcc(CC_NE, loop);
            a_.bind(yes);
            if (n.rep == Rep::Bool) a_.mov_imm32(RAX, 1); else a_.mov_imm64(RAX, kTrueBits);
            a_.jmp(*rt_done);
            a_.bind(no);
            if (n.rep == Rep::Bool) a_.mov_imm32(RAX, 0); else a_.mov_imm64(RAX, kFalseBits);
            a_.jmp(*rt_done);
            a_.bind(generic);
        }
        if (n.aux == kRtGetKeyed && n.a >= 0 && n.b >= 0 && keyic_layout().on && !(keyic_before && config().rt_keyic_once)) {
            // `obj[key]` of an ordinary object without descriptors, whose shape word and key bytes a way of the site's cache names: the slot, read here.
            using JD = JitCode::OptUnit::RtDesc;
            const KeyIcLayout& kl = keyic_layout();
            Label& generic = new_label();
            Label& found = new_label();
            Label& four = new_label();
            Label& one = new_label();
            Label& words = new_label();
            rt_done = &new_label();
            a_.mov_load(abi::A0, mem(RSP, bytes + area));
            a_.mov_load(abi::A1, mem(RSP, bytes + area + 8));
            a_.mov(RAX, abi::A1);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, kTopString);
            a_.jcc(CC_NE, generic);
            a_.mov(RAX, abi::A0);
            a_.shr_imm(RAX, 48);
            a_.cmp32_imm(RAX, kTopObject);
            a_.jcc(CC_NE, generic);
            a_.mov_imm64(R8, 0x0000FFFFFFFFFFFFull);
            a_.mov(RCX, abi::A0);
            a_.and_(RCX, R8);
            a_.and_(R8, abi::A1);                                                     // the key's cell
            a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
            a_.jcc(CC_NE, generic);
            a_.test8_mem_imm(mem(R8, static_cast<int32_t>(kl.flags_offset)), kl.cons_bit);   // a rope or a slice: not its bytes
            a_.jcc(CC_NE, generic);
            a_.mov_load(R9, mem(R8, 8));                                              // the byte count
            a_.test(R9, R9);
            a_.jcc(CC_E, generic);
            a_.cmp_imm(R9, 16);
            a_.jcc(CC_A, generic);
            a_.mov_load(R10, mem(R8, 0));                                             // the bytes
            // The key's two words, as keyed_key_words makes them: RAX and R10.
            a_.cmp_imm(R9, 8);
            a_.jcc(CC_B, four);
            a_.mov_load(RAX, mem(R10, 0));
            a_.add(R10, R9);
            a_.mov_load(R10, mem(R10, -8));
            a_.jmp(words);
            a_.bind(four);
            a_.cmp_imm(R9, 4);
            a_.jcc(CC_B, one);
            a_.mov_load32(RAX, mem(R10, 0));
            a_.add(R10, R9);
            a_.mov_load32(R10, mem(R10, -4));
            a_.jmp(words);
            a_.bind(one);
            a_.movzx8_load(RAX, mem(R10, 0));
            a_.mov(abi::A0, R9);
            a_.shr_imm(abi::A0, 1);
            a_.add(abi::A0, R10);
            a_.movzx8_load(abi::A0, mem(abi::A0, 0));
            a_.shl_imm(abi::A0, 8);
            a_.add(R10, R9);
            a_.movzx8_load(R10, mem(R10, -1));
            a_.or_(R10, abi::A0);
            a_.bind(words);
            // The entry keyed_way_index names: R11.
            a_.mov_imm64(R11, n.imm);
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(offsetof(JD, kh))));
            a_.test(R11, R11);
            a_.jcc(CC_E, generic);
            a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
            {
                // The site's first pair, before the table (a site that reads one key of one shape is most of them).
                Label& miss = new_label();
                const int32_t m = static_cast<int32_t>(JD::kKeyWays * sizeof(JD::KeyWay));
                a_.mov_load(abi::A0, mem(R11, m + static_cast<int32_t>(offsetof(JD::KeyWay, shape))));
                a_.cmp(abi::A0, RDX);
                a_.jcc(CC_NE, miss);
                a_.mov_load32(abi::A0, mem(R11, m + static_cast<int32_t>(offsetof(JD::KeyWay, len))));
                a_.cmp(abi::A0, R9);
                a_.jcc(CC_NE, miss);
                a_.mov_load(abi::A0, mem(R11, m + static_cast<int32_t>(offsetof(JD::KeyWay, q1))));
                a_.cmp(abi::A0, RAX);
                a_.jcc(CC_NE, miss);
                a_.mov_load(abi::A0, mem(R11, m + static_cast<int32_t>(offsetof(JD::KeyWay, q2))));
                a_.cmp(abi::A0, R10);
                a_.jcc(CC_NE, miss);
                a_.mov_load32(RAX, mem(R11, m + static_cast<int32_t>(offsetof(JD::KeyWay, slot))));
                a_.jmp(found);
                a_.bind(miss);
            }
            a_.mov(RDX, R10);
            a_.shr_imm(RDX, 3);
            a_.xor_(RDX, RAX);
            a_.add(RDX, R9);
            for (uint8_t sh : {32, 16, 8}) {
                a_.mov(abi::A0, RDX);
                a_.shr_imm(abi::A0, sh);
                a_.xor_(RDX, abi::A0);
            }
            a_.and32_imm(RDX, static_cast<int32_t>(JD::kKeyWays - 1));
            static_assert(sizeof(JD::KeyWay) == 32);
            a_.shl_imm(RDX, 5);
            a_.add(R11, RDX);
            a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.mov_load(abi::A0, mem(R11, static_cast<int32_t>(offsetof(JD::KeyWay, shape))));
            a_.cmp(abi::A0, RDX);
            a_.jcc(CC_NE, generic);
            a_.mov_load32(abi::A0, mem(R11, static_cast<int32_t>(offsetof(JD::KeyWay, len))));
            a_.cmp(abi::A0, R9);
            a_.jcc(CC_NE, generic);
            a_.mov_load(abi::A0, mem(R11, static_cast<int32_t>(offsetof(JD::KeyWay, q1))));
            a_.cmp(abi::A0, RAX);
            a_.jcc(CC_NE, generic);
            a_.mov_load(abi::A0, mem(R11, static_cast<int32_t>(offsetof(JD::KeyWay, q2))));
            a_.cmp(abi::A0, R10);
            a_.jcc(CC_NE, generic);
            a_.mov_load32(RAX, mem(R11, static_cast<int32_t>(offsetof(JD::KeyWay, slot))));
            a_.jmp(found);
            a_.bind(found);
            a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.test(RCX, RCX);
            a_.jcc(CC_E, generic);
            a_.mov_load32(RDX, mem(RCX, -static_cast<int32_t>(sizeof(Value))));      // the core's capacity word
            a_.and32_imm(RDX, 0x1FFFFFFF);
            a_.cmp(RDX, RAX);
            a_.jcc(CC_BE, generic);
            a_.shl_imm(RAX, 3);
            a_.add(RCX, RAX);
            a_.mov_load(RAX, mem(RCX, 0));
            a_.jmp(*rt_done);
            a_.bind(generic);
        }
        a_.mov(abi::A0, RBX);
        if (n.a >= 0) a_.mov_load(abi::A1, mem(RSP, bytes + area));
        if (n.b >= 0) a_.mov_load(abi::A2, mem(RSP, bytes + area + 8));
        a_.mov_imm64(abi::A3, n.imm);
        call_c(kRtHelpers[n.aux]);
        if (n.rep == Rep::Bool) {
            // (A result the operator always gives as a boolean, wanted as one: true and false become 1 and 0; the two values that say it threw stay as they are, for the exits below.)
            Label& not_true = new_label();
            Label& conv_done = new_label();
            a_.mov_imm64(R11, kTrueBits);
            a_.cmp(RAX, R11);
            a_.jcc(CC_NE, not_true);
            a_.mov_imm32(RAX, 1);
            a_.jmp(conv_done);
            a_.bind(not_true);
            a_.mov_imm64(R11, kFalseBits);
            a_.cmp(RAX, R11);
            a_.jcc(CC_NE, conv_done);
            a_.mov_imm32(RAX, 0);
            a_.bind(conv_done);
        }
        if (rt_done) a_.bind(*rt_done);
        restore_live(bytes, &cur_ls_);
        emit_rt_exits(n.state);
        if (fast_done) a_.bind(*fast_done);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::CallFn: {
        Label& dl = deopt_label(n.state);
        // The frame slots at native_args_: [0..7] the arguments, [8] the receiver, [9] the argument count and the pc, [10] the site's cache.
        const int32_t area = native_args_ * 8;
        const uint64_t undefined_bits = std::bit_cast<uint64_t>(Value());
        const uint32_t argc = n.aux & 0x0F;
        for (uint32_t k = 0; k < kCallFnMaxArgs; k++) {
            const int32_t operand = k == 0 ? n.c : (k - 1 < n.ins.size() ? n.ins[k - 1] : -1);
            if (k < argc && operand >= 0) {
                const Reg r = use_g(operand, RAX);
                a_.mov_store(mem(RSP, area + k * 8), r);
            }
        }
        {
            const Reg r = use_g(n.b, RAX);
            a_.mov_store(mem(RSP, area + 8 * kCallFnRecvSlot), r);
        }
        (void)undefined_bits;
        const Reg callee = use_g(n.a, RAX);
        if (callee != RAX) a_.mov(RAX, callee);       // (RAX is not touched by the save below)
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov(abi::A0, RBX);
        a_.mov(abi::A1, RAX);
        a_.mov_load(abi::A2, mem(RSP, bytes + area + 8 * kCallFnRecvSlot));
        a_.lea(abi::A3, mem(RSP, bytes + area));
        if (config().native_calls) {
            // The site's cache: a callee that has a native entry is called through it, directly; anything else through the helper (which fills the cache when it finds one).
            g_.call_ics.push_back(std::make_unique<JitCallIC>());
            JitCallIC* ic = g_.call_ics.back().get();
            Label& rest = new_label();
            Label& after = new_label();
            // In line: the cache's first way only, which is the callee nearly every site has. The other ways and the helper are on the cold side,
            // so a call costs the code it runs and not four ways of it (a unit makes dozens of these).
            const uint32_t instr_pc = n.aux >> 8;
            auto direct = [this, instr_pc](int w) {
                a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, entry) + 8 * w)));
                a_.mov_store32_imm(mem(RBX, static_cast<int32_t>(FrameOff::instr_pc)), instr_pc);      // (where a stack trace names the call)
                if (abi::kShadow) a_.sub_imm(RSP, abi::kShadow);
                a_.call_reg(RAX);
                if (abi::kShadow) a_.add_imm(RSP, abi::kShadow);
            };
            a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(ic));
            a_.cmp_load(abi::A1, mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, fn_bits))));
            a_.jcc(CC_NE, rest);
            direct(0);
            a_.bind(after);
            if (const void* scan = g_.tv.call_scan) cold_.push_back([this, &rest, &after, scan, aux = n.aux]() {
                // (the thread's shared cold side: RAX the cache, R11 the call's count, flags and pc)
                a_.bind(rest);
                a_.mov_imm64(R11, static_cast<uint64_t>(aux));
                a_.mov_imm64(R10, reinterpret_cast<uint64_t>(scan));
                if (abi::kShadow) a_.sub_imm(RSP, abi::kShadow);
                a_.call_reg(R10);
                if (abi::kShadow) a_.add_imm(RSP, abi::kShadow);
                a_.jmp(after);
            });
            else cold_.push_back([this, &rest, &after, ic, direct, aux = n.aux, slot_ic = bytes + area + 8 * kCallFnIcSlot, slot_meta = bytes + area + 8 * kCallFnMetaSlot]() {
                Label& generic = new_label();
                a_.bind(rest);
                // (a site that has found nothing: one test, not the other compares)
                a_.cmp32_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, any))), 0);
                a_.jcc(CC_E, generic);
                Label* hit[JitCallIC::kWays];
                // The code ways first: a site that misses its first way is mostly one that is handed a new closure of the same code at each call (a
                // Scheme-style loop made and called in place), which none of the function ways can hold; a function a function way holds is found by its code
                // way as well when it has one (the same entry for every closure of the code).
                Label* chit[JitCallIC::kCodeWays];
                Label& fn_ways = new_label();
                if (config().code_ways) {
                    a_.cmp32_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, code_any))), 0);
                    a_.jcc(CC_E, fn_ways);
                    a_.mov(R11, abi::A1);
                    a_.shr_imm(R11, 48);
                    a_.cmp32_imm(R11, 0x7FF9);
                    a_.jcc(CC_NE, generic);
                    a_.mov(R11, abi::A1);
                    a_.shl_imm(R11, 16);
                    a_.shr_imm(R11, 16);
                    a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitObjectLayout::function_executable())));
                    a_.test(R11, R11);                          // a native function has no executable, and an unbound code way holds 0: that would be a hit with no entry
                    a_.jcc(CC_E, fn_ways);
                    for (int w = 0; w < JitCallIC::kCodeWays; w++) {
                        chit[w] = &new_label();
                        a_.cmp_load(R11, mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, fn_bits) + 8 * (JitCallIC::kWays + w))));
                        a_.jcc(CC_E, *chit[w]);
                    }
                }
                a_.bind(fn_ways);
                for (int w = 1; w < JitCallIC::kWays; w++) {
                    hit[w] = &new_label();
                    a_.cmp_load(abi::A1, mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, fn_bits) + 8 * w)));
                    a_.jcc(CC_E, *hit[w]);
                }
                a_.jmp(generic);
                for (int w = 1; w < JitCallIC::kWays; w++) {
                    a_.bind(*hit[w]);
                    direct(w);
                    a_.jmp(after);
                }
                if (config().code_ways)
                    for (int w = 0; w < JitCallIC::kCodeWays; w++) {
                        a_.bind(*chit[w]);
                        direct(JitCallIC::kWays + w);
                        a_.jmp(after);
                    }
                a_.bind(generic);
                a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(ic));
                a_.mov_store(mem(RSP, slot_ic), RAX);        // (the helper learns which cache it is for)
                a_.mov_imm64(RAX, static_cast<uint64_t>(aux));       // (and the call's count of arguments, flags and pc: a native entry needs none of it)
                a_.mov_store(mem(RSP, slot_meta), RAX);
                call_c(g_.tv.call_entry);
                a_.jmp(after);
            });
        } else {
            a_.mov_imm64(RAX, static_cast<uint64_t>(n.aux));
            a_.mov_store(mem(RSP, bytes + area + 8 * kCallFnMetaSlot), RAX);
            call_c(g_.tv.call_entry);
        }
        restore_live(bytes, &cur_ls_);
        {
            // The three sentinels (threw, rethrow, not a function) are the three largest words; no Value is one of them.
            Label& special = new_label();
            a_.cmp_imm(RAX, -3);
            a_.jcc(CC_AE, special);
            if (!(g_.root_handlers && n.state >= 0) && config().shared_exits) {
                cold_.push_back([this, &special, dl = &dl]() {
                    a_.bind(special);
                    a_.cmp_imm(RAX, -1);
                    a_.jcc(CC_E, threw_exit());
                    a_.cmp_imm(RAX, -2);
                    a_.jcc(CC_E, rethrow_exit());
                    a_.jmp(*dl);
                });
            } else
            cold_.push_back([this, &special, dl = &dl, state = n.state, root_pc = n.aux >> 8]() {
                Label& threw = new_label();
                Label& rethrow = new_label();
                a_.bind(special);
                a_.cmp_imm(RAX, -1);
                a_.jcc(CC_E, threw);
                a_.cmp_imm(RAX, -2);
                a_.jcc(CC_E, rethrow);
                a_.jmp(*dl);
                a_.bind(threw);
                if (g_.root_handlers && state >= 0) {
                    // The root has try regions: the registers go back to the frame as they were at the call, and the handler (if the call is in a region) is found here.
                    emit_state_flush(g_.states[state]);
                    a_.mov(abi::A0, RBX);
                    a_.mov_imm32(abi::A1, root_pc);
                    call_c(reinterpret_cast<const void*>(&helper_throw_resume));
                    a_.jmp(step_exit_);
                } else {
                    a_.mov_imm32(RAX, static_cast<uint32_t>(kStepFinished));
                    a_.jmp(step_exit_);
                }
                a_.bind(rethrow);
                if (g_.root_handlers && state >= 0) emit_state_flush(g_.states[state]);
                a_.mov_imm32(RAX, static_cast<uint32_t>(kStepRethrow));
                a_.jmp(step_exit_);
            });
        }
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NewLiteral: {
        Label& dl = deopt_label(n.state);
        Label slow, made;
        const bool inline_alloc = emit_inline_literal(n.imm, slow);
        if (inline_alloc) {
            a_.jmp(made);
            a_.bind(slow);
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_imm64(abi::A0, n.imm);
        a_.mov_load(abi::A1, mem(RBX, static_cast<int32_t>(kOffCtx)));
        call_c(reinterpret_cast<const void*>(&helper_new_literal));
        restore_live(bytes, &cur_ls_);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        if (inline_alloc) a_.bind(made);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NewArray: {
        Label& dl = deopt_label(n.state);
        Label slow, made;
        const bool inline_alloc = emit_inline_array(static_cast<uint32_t>(n.aux), slow);
        if (inline_alloc) {
            a_.jmp(made);
            a_.bind(slow);
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_imm64(abi::A0, n.aux);
        a_.mov_load(abi::A1, mem(RBX, static_cast<int32_t>(kOffCtx)));
        call_c(reinterpret_cast<const void*>(&helper_new_array));
        restore_live(bytes, &cur_ls_);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        if (inline_alloc) a_.bind(made);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NewArrayConst: {
        Label& dl = deopt_label(n.state);
        // A literal of numbers, booleans, null and undefined (nothing a barrier has to hear of) small enough for an image: made in place as `new_array_literal` makes
        // it, its elements written from the constants, its count set and the array marked dense (every index below the length is there, nothing else is).
        const auto* cvals = reinterpret_cast<const Value*>(n.imm);
        bool plain_consts = config().inline_array_const && n.aux >= 1 && n.aux <= ObjectFactory::kInlineArrayMax;
        for (uint32_t i = 0; plain_consts && i < n.aux; i++)
            if (!(cvals[i].is_finite_double() || cvals[i].is_boolean() || cvals[i].is_nullish())) plain_consts = false;
        Label slowc, madec;
        if (plain_consts && emit_inline_array(n.aux, slowc)) {
            a_.mov(RCX, RAX);
            a_.shl_imm(RCX, 16);
            a_.shr_imm(RCX, 16);
            a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            for (uint32_t i = 0; i < n.aux; i++) {
                a_.mov_imm64(R11, std::bit_cast<uint64_t>(cvals[i]));
                a_.mov_store(mem(RDX, -static_cast<int32_t>((JitObjectLayout::kElementBase + i) * sizeof(Value))), R11);
            }
            a_.mov_store32_imm(mem(RDX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)), n.aux);
            a_.mov_load32(R11, mem(RDX, -static_cast<int32_t>(sizeof(Value))));
            a_.or32_imm(R11, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit));
            a_.mov_store32(mem(RDX, -static_cast<int32_t>(sizeof(Value))), R11);
            a_.jmp(madec);
            a_.bind(slowc);
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_imm64(abi::A0, n.imm);
        a_.mov_imm64(abi::A1, n.aux);
        a_.mov_load(abi::A2, mem(RBX, static_cast<int32_t>(kOffCtx)));
        call_c(reinterpret_cast<const void*>(&helper_new_array_const));
        restore_live(bytes, &cur_ls_);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        a_.bind(madec);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::DefineElem: {
        Label& dl = deopt_label(n.state);
        const Reg o = use_g(n.a, RAX);
        const Reg v = use_g(n.b, RDX);
        if (fresh_literal(n.a, n.aux)) {
            // The array this unit has just made, with room for all its elements and seen by nobody yet: nothing to ask but that the elements run
            // unbroken to here (a literal with a gap leaves).
            a_.mov(RAX, o);
            a_.shl_imm(RAX, 16);
            a_.shr_imm(RAX, 16);
            a_.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::butterfly())));
            const Mem length = mem(RCX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff));
            a_.cmp32_mem_imm(length, static_cast<int32_t>(n.aux));
            a_.jcc(CC_NE, dl);
            a_.mov_store(mem(RCX, -static_cast<int32_t>((JitObjectLayout::kElementBase + n.aux) * sizeof(Value))), v);
            a_.mov_store32_imm(length, n.aux + 1);
            const bool fresh_def = fresh_store(id);
            if (config().dense_prefix && n.aux + 1 == literal_size(n.a)) {
                // The last element: every index below the length is there and nothing else is, so the array is dense (as NewArrayConst marks its own), and
                // the first indexed read of it asks nobody.
                a_.mov_load32(R11, mem(RCX, -static_cast<int32_t>(sizeof(Value))));
                a_.or32_imm(R11, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit));
                a_.mov_store32(mem(RCX, -static_cast<int32_t>(sizeof(Value))), R11);
            }
            emit_barrier_check(n.b, RAX, v, false, fresh_def);
            return;
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.push(o);
        a_.push(v);
        a_.pop(abi::A2);
        a_.pop(abi::A0);
        a_.mov_imm64(abi::A1, n.aux);
        call_c(reinterpret_cast<const void*>(&helper_define_elem));
        restore_live(bytes, &cur_ls_);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        return;
    }
    case K::CheckNotNullish: {
        const Reg s = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        a_.sub32_imm(RCX, 0x7FF0);
        a_.cmp32_imm(RCX, 1);
        a_.jcc(CC_BE, deopt_label(n.state));
        if (d != s) a_.mov(d, s);
        commit_g(id, d);
        return;
    }
    case K::NewObject: {
        Label& dl = deopt_label(n.state);
        const Reg fr = use_g(n.a, RAX);
        a_.push(fr);
        Label slow, made;
        const bool inline_alloc = emit_inline_new(n.imm, slow);
        if (inline_alloc) {
            a_.pop(RCX);
            a_.jmp(made);
            a_.bind(slow);
        }
        a_.mov_imm64(RCX, n.imm);
        a_.push(RCX);
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_load(abi::A1, mem(RSP, bytes));
        a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
        call_c(reinterpret_cast<const void*>(&helper_new_object));
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        if (inline_alloc) a_.bind(made);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NewEnv: {
        Label& dl = deopt_label(n.state);
        const Reg fr = use_g(n.a, RAX);
        a_.push(fr);
        a_.push(RCX);
        Label slow, made;
        const void* known_exe = nullptr;
        if (n.aux & 0x10000u) { auto it = g_.env_exe.find(id); if (it != g_.env_exe.end()) known_exe = it->second; }
        const bool inline_env = emit_inline_env(n.imm, n.imm2, n.aux & 0xFFFFu, slow, known_exe);
        if (inline_env) {
            a_.pop(RCX);
            a_.pop(RCX);
            a_.jmp(made);
            a_.bind(slow);
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
        a_.mov(abi::A1, RBX);
        call_c(reinterpret_cast<const void*>(&helper_new_call_env));
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        if (inline_env) a_.bind(made);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NewBlockEnv: case K::AdvanceEnv: {
        Label& dl = deopt_label(n.state);
        const Reg ev = use_g(n.a, RAX);
        a_.push(ev);
        a_.push(RCX);
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
        a_.mov_imm64(abi::A1, n.imm);
        a_.mov_imm64(abi::A2, n.aux);
        a_.mov(abi::A3, RBX);
        call_c(reinterpret_cast<const void*>(n.op == K::NewBlockEnv ? reinterpret_cast<const void*>(&helper_new_block_env) : reinterpret_cast<const void*>(&helper_advance_env)));
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::IterElem: {
        Label& dl = deopt_label(n.state);
        const Reg ar = use_g(n.a, RAX);
        const Xmm ix = use_x(n.b, XMM0);
        a_.movq_from_xmm(RCX, ix);
        a_.push(ar);
        a_.push(RCX);
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
        a_.mov_load(abi::A1, mem(RSP, bytes));
        call_c(reinterpret_cast<const void*>(&helper_iter_elem));
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.cmp_imm(RAX, -1);
        a_.jcc(CC_E, dl);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::CheckIterArray: {
        Label& dl = deopt_label(n.state);
        const Reg ar = use_g(n.a, RAX);
        a_.push(ar);
        a_.push(RCX);
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov_load(abi::A0, mem(RSP, bytes + kPushBytes));
        call_c(reinterpret_cast<const void*>(&helper_iter_array_ok));
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        return;
    }
    case K::LoadEnvName: case K::InitEnvName: case K::StoreEnvName: {
        // One helper call, the frame and (when the node names one) the environment as the helper's first arguments. A failure leaves through the deopt path before anything was done.
        const bool load = n.op == K::LoadEnvName;
        const int32_t env_node = load ? n.a : n.b;
        Label& dl = deopt_label(n.state);
        const Reg ev = env_node >= 0 ? use_g(env_node, RAX) : RAX;
        const Reg vv = load ? RAX : use_g(n.a, RCX);
        a_.push(ev);
        a_.push(vv);
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.sub_imm(RSP, 16);
        a_.mov(abi::A0, RBX);
        if (env_node >= 0) a_.mov_load(abi::A1, mem(RSP, 16 + bytes + kPushBytes)); else a_.mov_imm32(abi::A1, 0);
        a_.mov_imm64(abi::A2, n.imm);
        if (load) a_.mov(abi::A3, RSP); else a_.mov_load(abi::A3, mem(RSP, 16 + bytes));
        call_c(reinterpret_cast<const void*>(load ? reinterpret_cast<const void*>(&helper_env_load_by) : n.op == K::InitEnvName ? reinterpret_cast<const void*>(&helper_env_init_by) : reinterpret_cast<const void*>(&helper_env_store_by)));
        a_.mov_load(R11, mem(RSP, 0));
        a_.add_imm(RSP, 16);
        Label& ok = new_label();
        a_.test32(RAX, RAX);
        a_.jcc(CC_NE, ok);
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.jmp(dl);
        a_.bind(ok);
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        if (load) {
            const Reg d = def_g(id, RDX);
            a_.mov(d, R11);
            commit_g(id, d);
        }
        return;
    }
    case K::IsIterDone: {
        const Reg a = use_g(n.a, RAX);
        const Reg d = def_g(id, RDX);
        a_.mov_imm64(RCX, kIterDone);
        a_.cmp(a, RCX);
        a_.mov_imm32(RAX, 0);
        a_.setcc(CC_E, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::FnEnv: {
        Label& dl = deopt_label(n.state);
        const Reg fr = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        a_.mov(RCX, fr);
        a_.shl_imm(RCX, 16);
        a_.shr_imm(RCX, 16);
        a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::function_closure_environment())));
        a_.test(RCX, RCX);
        a_.jcc(CC_E, dl);
        a_.mov(d, RCX);
        commit_g(id, d);
        return;
    }
    case K::EnvOuter: {
        const Reg e = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        a_.mov_load(d, mem(e, static_cast<int32_t>(JitEnvLayout::outer())));
        commit_g(id, d);
        return;
    }
    case K::CheckEnvLayout: {
        Label& dl = deopt_label(n.state);
        const Reg e = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        Label& cold = new_label();
        a_.cmp32_mem_imm(mem(e, static_cast<int32_t>(Environment::jit_layout_id_offset())), static_cast<int32_t>(n.imm));
        a_.jcc(CC_NE, cold);
        if (d != e) a_.mov(d, e);
        commit_g(id, d);
        // (Laid out some other way: the chunk's reads go back to their own tests when the unit is built again.)
        cold_.push_back([this, &cold, dl = &dl, flag = n.imm2]() {
            a_.bind(cold);
            a_.mov_imm64(R11, flag);
            a_.movzx8_load(RCX, mem(R11, 0));
            a_.or32_imm(RCX, 1);
            a_.mov_store8(mem(R11, 0), RCX);
            a_.jmp(*dl);
        });
        return;
    }
    case K::RootEnv: {
        // (As a root's load from its frame reads it: the frame's own, or its context's when it has no call info.)
        Label& dl = deopt_label(n.state);
        Label& via_ctx = new_label();
        Label& have = new_label();
        const Reg d = def_g(id, RAX);
        a_.cmp_mem_imm(mem(RBX, static_cast<int32_t>(kOffCallInfo)), 0);
        a_.jcc(CC_E, via_ctx);
        a_.mov_load(d, mem(RBX, static_cast<int32_t>(kOffCurLexEnv)));
        a_.jmp(have);
        a_.bind(via_ctx);
        a_.mov_load(d, mem(RBX, static_cast<int32_t>(kOffCtx)));
        a_.mov_load(d, mem(d, static_cast<int32_t>(JitEnvLayout::ctx_lexical_environment())));
        a_.bind(have);
        a_.test(d, d);
        a_.jcc(CC_E, dl);
        commit_g(id, d);
        return;
    }
    case K::EnvHop: {
        Label& dl = deopt_label(n.state);
        const Reg e = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        a_.mov_load(d, mem(e, static_cast<int32_t>(JitEnvLayout::outer())));
        a_.test(d, d);
        a_.jcc(CC_E, dl);
        commit_g(id, d);
        return;
    }
    case K::FrameOp: {
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov(abi::A0, RBX);
        a_.mov_imm64(abi::A1, n.aux);
        a_.mov_imm64(abi::A2, n.imm);
        call_c(reinterpret_cast<const void*>(&helper_frame_op));
        restore_live(bytes, &cur_ls_);
        if (n.rep == Rep::None) return;
        a_.test(RAX, RAX);
        a_.jcc(CC_E, deopt_label(n.state));
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NewClosure: {
        Label& dl = deopt_label(n.state);
        // A root's closure (imm2 bit 0): when the copy cannot make it, the handler's way (aux: the template's index), which knows the frame's `this` and new.target.
        const bool root = (n.imm2 & 1) != 0;
        Label* root_slow = root ? &new_label() : nullptr;
        Label* root_join = root ? &new_label() : nullptr;
        if (root) {
            cold_.push_back([this, root_slow, root_join, dl_ = &dl, idx = n.aux]() {
                a_.bind(*root_slow);
                int32_t bytes;
                save_live(bytes);
                a_.mov(abi::A0, RBX);
                a_.mov_imm64(abi::A1, static_cast<uint64_t>(Op::CreateClosure));
                a_.mov_imm64(abi::A2, idx);
                call_c(reinterpret_cast<const void*>(&helper_frame_op));
                restore_live(bytes);
                a_.test(RAX, RAX);
                a_.jcc(CC_E, *dl_);
                a_.jmp(*root_join);
            });
        }
        const uint32_t name_desc = root ? 0 : n.aux;
        const Reg ev = use_g(n.a, RAX);
        const Reg tv = use_g(n.b, RCX);
        a_.push(ev);
        a_.push(tv);
        Label slow, made;
        const bool inline_fn = emit_inline_closure(n, slow);
        if (inline_fn) {
            a_.pop(RCX);
            a_.pop(RCX);
            a_.jmp(made);
            a_.bind(slow);
        }
        if (root) {
            // (The root's closure the copy did not make: the handler's way, which knows the frame's `this` and new.target.)
            a_.pop(RCX);
            a_.pop(RCX);
            a_.jmp(*root_slow);
            if (inline_fn) a_.bind(made);
            a_.bind(*root_join);
            const Reg d = def_g(id, RAX);
            if (d != RAX) a_.mov(d, RAX);
            commit_g(id, d);
            return;
        }
        int32_t bytes;
        save_live(bytes, &cur_ls_);
        a_.mov(abi::A0, RBX);
        a_.mov_load(abi::A1, mem(RSP, bytes + kPushBytes));
        a_.mov_load(abi::A2, mem(RSP, bytes));
        a_.mov_imm64(abi::A3, n.imm);
        call_c(reinterpret_cast<const void*>(&helper_new_closure));
        if (name_desc) {
            // The name the unit folded into the closure (see the builder), given here to the one the helper made.
            a_.test(RAX, RAX);
            Label& none = new_label();
            a_.jcc(CC_E, none);
            a_.mov(abi::A0, RAX);
            a_.mov_imm64(abi::A1, reinterpret_cast<uint64_t>(g_.rtdescs[name_desc - 1].get()));
            call_c(reinterpret_cast<const void*>(&helper_closure_take_name));
            a_.bind(none);
        }
        restore_live(bytes, &cur_ls_);
        a_.pop(RCX);
        a_.pop(RCX);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        if (inline_fn) a_.bind(made);
        if (root) a_.bind(*root_join);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::LoadProtoPoly: {
        const Reg o = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        const Graph::ProtoPoly& p = g_.proto_polys[n.aux];
        Label& dl = deopt_label(n.state);
        Label& done = new_label();
        // The block's branch is the callee test of this read (IsFn, fused, right after it): each case's method is a known word, so each case goes to the side
        // the test would pick, with no compare after the read.
        Label* side[2] = {nullptr, nullptr};      // (false, true)
        std::vector<uint64_t> pass_bits;
        if (config().poly_branch && loc_[id].kind == kGpr && static_cast<Reg>(loc_[id].reg) == d &&
            !(id < static_cast<int32_t>(split_slot_.size()) && split_slot_[id] >= 0)) {      // (nothing to write after the value is made)
            const int32_t blk = cur_blk_;
            const int32_t c = blk >= 0 ? fused_cmp_[blk] : -1;
            if (c >= 0 && g_.n[c].op == K::IsFn && g_.n[c].a == id && isfn_consts(g_.n[c], pass_bits)) {
                int32_t before = -1, last = -1;
                for (int32_t x : g_.b[blk].nodes) if (!g_.n[x].dead) { before = last; last = x; }
                if (last == c && before == id && fused_not_[blk] < 0) {
                    side[1] = blk_label_[g_.b[blk].term.t];
                    side[0] = blk_label_[g_.b[blk].term.f];
                }
            }
        }
        auto case_end = [&](uint8_t k) {
            if (side[0] && (p.kind[k] == 1 || p.kind[k] == 3 || p.kind[k] == 2)) {
                const bool pass = p.kind[k] != 2 && std::find(pass_bits.begin(), pass_bits.end(), p.value[k]) != pass_bits.end();
                a_.jmp(*side[pass ? 1 : 0]);
            } else {
                a_.jmp(done);
            }
        };
        if (fault_obj_ >= 0) { fault_sites_.push_back({static_cast<uint32_t>(a_.size()), fault_label_}); fault_obj_ = -1; }
        if (p.same_shape) {
            // (The CheckShape before it has vouched for the shape and the descriptors: the prototype alone decides.)
            a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::proto())));
            a_.shr_imm(RCX, 4);
            a_.shl_imm(RCX, 4);
            for (uint8_t k = 0; k < p.n; k++) {
                Label& miss = new_label();
                a_.mov_imm64(R11, p.proto[k]);
                a_.cmp(RCX, R11);
                a_.jcc(CC_NE, miss);
                if (p.kind[k] == 0) {
                    a_.mov_imm64(RDX, p.holder[k]);
                    a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitObjectLayout::butterfly())));
                    a_.mov_load(d, mem(RDX, static_cast<int32_t>(p.slot[k] * sizeof(Value))));
                } else if (p.kind[k] == 1 || p.kind[k] == 3) {
                    a_.mov_imm64(d, p.value[k]);
                } else {
                    a_.mov_imm64(d, std::bit_cast<uint64_t>(Value()));
                }
                case_end(k);
                a_.bind(miss);
            }
            a_.jmp(dl);
            a_.bind(done);
            commit_g(id, d);
            return;
        }
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        // (What every case's shape's facts say, checked before it: no object of those shapes has had a descriptor map, and each has had the case's prototype.)
        bool all_nodesc = true;
        for (uint8_t k = 0; k < p.n; k++) if (!(g_.facts_of(p.word[k]) & Shape::kFactDesc)) all_nodesc = false;
        if (!all_nodesc) {
            a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
            a_.jcc(CC_NE, dl);
        }
        for (uint8_t k = 0; k < p.n; k++) {
            Label& miss = new_label();
            cmp_word(RCX, p.word[k], RDX);
            a_.jcc(CC_NE, miss);
            const auto fi = g_.shape_facts.find(p.word[k] & ~uint64_t(31));
            const bool known_proto = fi != g_.shape_facts.end() && (fi->second.first & Shape::kFactMixed) && fi->second.second == p.proto[k];
            if (!known_proto) {
                a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::proto())));
                a_.shr_imm(RDX, 4);
                a_.shl_imm(RDX, 4);
                a_.mov_imm64(R11, p.proto[k]);
                a_.cmp(RDX, R11);
                a_.jcc(CC_NE, miss);
            }
            if (p.kind[k] == 0) {
                a_.mov_imm64(RDX, p.holder[k]);
                a_.mov_load(RDX, mem(RDX, static_cast<int32_t>(JitObjectLayout::butterfly())));
                a_.mov_load(d, mem(RDX, static_cast<int32_t>(p.slot[k] * sizeof(Value))));
            } else if (p.kind[k] == 1 || p.kind[k] == 3) {
                a_.mov_imm64(d, p.value[k]);
            } else {
                a_.mov_imm64(d, std::bit_cast<uint64_t>(Value()));
            }
            case_end(k);
            a_.bind(miss);
        }
        a_.jmp(dl);
        a_.bind(done);
        commit_g(id, d);
        return;
    }
    case K::LoadPoly: {
        const Reg o = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        const Graph::Poly& p = g_.polys[n.aux];
        Label& dl = deopt_label(n.state);
        Label& done = new_label();
        if (fault_obj_ >= 0) { fault_sites_.push_back({static_cast<uint32_t>(a_.size()), fault_label_}); fault_obj_ = -1; }
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        // An object with a descriptor map of its own may override the slot: not served here, as for CheckShape. (None of the shapes' objects has had one: Shape::facts.)
        bool all_nodesc = true;
        for (uint8_t k = 0; k < p.n; k++) if (!(g_.facts_of(p.word[k]) & Shape::kFactDesc)) all_nodesc = false;
        if (!all_nodesc) {
            a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
            a_.jcc(CC_NE, dl);
        }
        for (uint8_t k = 0; k < p.n; k++) {
            Label& miss = new_label();
            cmp_word(RCX, p.word[k], RDX);
            a_.jcc(CC_NE, miss);
            a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.mov_load(d, mem(RCX, static_cast<int32_t>(p.slot[k] * sizeof(Value))));
            a_.jmp(done);
            a_.bind(miss);
        }
        if (p.miss) {
            // None of the shapes: the receiver's own slot through helper_poly_miss, which says when it cannot (kPolyMissNone) and the unit leaves after all.
            Label& slow = new_label();
            a_.jmp(slow);
            JitCode::OptUnit::RtDesc* md = p.miss;
            cold_.push_back([this, o, d, md, &slow, &done, &dl]() {
                a_.bind(slow);
                int32_t bytes;
                save_live(bytes);
                if (o != abi::A0) a_.mov(abi::A0, o);
                a_.mov_imm64(abi::A1, reinterpret_cast<uint64_t>(md));
                call_c(reinterpret_cast<const void*>(&helper_poly_miss));
                restore_live(bytes);
                a_.mov_imm64(RCX, kPolyMissNone);
                a_.cmp(RAX, RCX);
                a_.jcc(CC_E, dl);
                if (d != RAX) a_.mov(d, RAX);
                a_.jmp(done);
            });
        } else {
            a_.jmp(dl);
        }
        a_.bind(done);
        commit_g(id, d);
        return;
    }
    case K::IsNullish: {
        const Reg a = use_g(n.a, RAX);
        const Reg d = def_g(id, RDX);
        a_.mov(RCX, a);
        a_.shr_imm(RCX, 48);
        a_.sub32_imm(RCX, 0x7FF0);            // undefined is 0x7FF0, null 0x7FF1
        a_.cmp32_imm(RCX, 1);
        a_.mov_imm32(RAX, 0);
        a_.setcc(CC_BE, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::NotBool: {
        const Reg a = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        a_.mov_imm32(RCX, 1);
        if (d != a) a_.mov32(d, a);
        a_.xor32(d, RCX);
        commit_g(id, d);
        return;
    }
    case K::TruthyF: {
        const Xmm a = use_x(n.a, XMM0);
        const Reg d = def_g(id, RAX);
        a_.xor32(RAX, RAX);
        a_.xor32(RCX, RCX);
        a_.xorpd(XMM1, XMM1);
        a_.ucomisd(a, XMM1);
        a_.setcc(CC_NE, RAX);      // not zero ...
        a_.setcc(CC_NP, RCX);      // ... and not NaN
        a_.and32(RAX, RCX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::Truthy: {
        const Reg s = use_g(n.a, RDX);
        const Reg d = def_g(id, RAX);
        Label& generic = new_label();
        Label& done = new_label();
        Label& is_true = new_label();
        Label& is_false = new_label();
        Label& finite = new_label();
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 52);
        a_.cmp32_imm(RCX, 0x7FF);
        a_.jcc(CC_NE, finite);
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        a_.cmp32_imm(RCX, 0x7FF3); a_.jcc(CC_E, is_true);
        a_.cmp32_imm(RCX, 0x7FF2); a_.jcc(CC_E, is_false);
        a_.cmp32_imm(RCX, 0x7FF0); a_.jcc(CC_E, is_false);
        a_.cmp32_imm(RCX, 0x7FF1); a_.jcc(CC_E, is_false);
        a_.cmp32_imm(RCX, 0x7FF7); a_.jcc(CC_E, is_true);
        a_.cmp32_imm(RCX, 0x7FF9); a_.jcc(CC_E, is_true);
        // A flat string: true when it has bytes (String::empty), read here; a rope is the helper's.
        static const String::JitLayout* const tlay = [] { static String::JitLayout l; return String::jit_layout(l) ? &l : nullptr; }();
        if (tlay && config().inline_truthy_str) {
            a_.cmp32_imm(RCX, kTopString);
            a_.jcc(CC_NE, generic);
            a_.mov(RCX, s);
            a_.shl_imm(RCX, 16);
            a_.shr_imm(RCX, 16);
            a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(tlay->cons_off)), tlay->cons_mask);
            a_.jcc(CC_NE, generic);
            a_.cmp_mem_imm(mem(RCX, static_cast<int32_t>(tlay->data_size_off)), 0);
            a_.jcc(CC_E, is_false);
            a_.jmp(is_true);
        }
        a_.jmp(generic);
        a_.bind(finite);
        a_.mov(RCX, s);
        a_.add(RCX, RCX);
        a_.xor32(RAX, RAX);
        a_.test(RCX, RCX);
        a_.setcc(CC_NE, RAX);
        a_.jmp(done);
        a_.bind(is_true);
        a_.mov_imm32(RAX, 1);
        a_.jmp(done);
        a_.bind(is_false);
        a_.xor32(RAX, RAX);
        a_.bind(done);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        cold_.push_back([this, s, d, &generic, &done]() {
            a_.bind(generic);
            int32_t bytes;
            save_live(bytes);
            if (s != abi::A0) a_.mov(abi::A0, s);
            call_c(reinterpret_cast<const void*>(&helper_truthy));
            restore_live(bytes);
            a_.jmp(done);
        });
        return;
    }
    case K::NotTdz: {
        const Reg s = use_g(n.a, RAX);
        a_.mov_imm64(RCX, kTdzBits);
        a_.cmp(s, RCX);
        a_.jcc(CC_E, deopt_label(n.state));
        const Reg d = def_g(id, RAX);
        if (d != s) a_.mov(d, s);
        commit_g(id, d);
        return;
    }
    case K::StoreReg: {
        const Reg s = use_g(n.a, RAX);
        Reg rb = R12;
        if (!native_) { a_.mov_load(R11, mem(RBX, static_cast<int32_t>(kOffRegs))); rb = R11; }
        a_.mov_store(mem(rb, static_cast<int32_t>(n.aux * sizeof(Value))), s);
        return;
    }
    case K::StoreAcc: {
        const Reg s = use_g(n.a, RAX);
        a_.mov_store(mem(RBX, static_cast<int32_t>(kOffAcc)), s);
        return;
    }
    case K::Step: {
        const uint8_t op = g_.chunk->code[n.aux];
        int32_t bytes = 0;
        if (n.light) save_live(bytes);              // the values that live across it
        a_.mov(abi::A0, RBX);
        a_.mov_imm32(abi::A1, n.aux);
        a_.mov_imm32(abi::A2, static_cast<uint32_t>(n.imm));
        a_.mov_imm32(abi::A3, kNoOperand);
        call_c(reinterpret_cast<const void*>(kStepFns[op]));
        if (n.light) restore_live(bytes);
        const Reg d = def_g(id, RAX);
        if (d != RAX) a_.mov32(d, RAX);
        commit_g(id, d);
        return;
    }
    case K::StepExit: {
        const Reg s = use_g(n.a, RAX);
        if (n.imm == kNoPc) {
            a_.mov32(RAX, s);
            a_.jmp(step_exit_);
            return;
        }
        Label& cold = new_label();
        a_.cmp32_imm(s, static_cast<int32_t>(n.imm));
        if (n.aux) {      // (a branch: the other pc it goes on at, plus one)
            Label& on = new_label();
            a_.jcc(CC_E, on);
            a_.cmp32_imm(s, static_cast<int32_t>(n.aux - 1));
            a_.jcc(CC_NE, cold);
            a_.bind(on);
        } else a_.jcc(CC_NE, cold);
        cold_.push_back([this, s, state = n.state, &cold]() {
            a_.bind(cold);
            a_.mov32(RAX, s);
            if (state >= 0) {
                // (The write back uses the scratch registers, so the step's answer waits in the frame's spare slot.)
                const Mem keep = mem(RSP, native_args_ * 8);
                a_.mov_store(keep, RAX);
                emit_state_flush(g_.states[state]);
                a_.mov_load(RAX, keep);
            }
            a_.jmp(step_exit_);
        });
        return;
    }
    case K::Poll: {
        Label& cold = new_label();
        Label& back = new_label();
        a_.sub32_mem_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, sp_counter))), 1);
        a_.jcc(CC_LE, cold);
        a_.bind(back);
        cold_.push_back([this, &cold, &back]() {
            a_.bind(cold);
            int32_t bytes;
            save_live(bytes);
            a_.mov(abi::A0, R14);
            call_c(reinterpret_cast<const void*>(&helper_poll));
            restore_live(bytes);
            a_.jmp(back);
        });
        return;
    }
    case K::LoadThis: {
        const Reg d = def_g(id, RAX);
        Label& dl = deopt_label(n.state);
        a_.cmp8_mem_imm(mem(RBX, static_cast<int32_t>(kOffThisResolved)), 0);
        a_.jcc(CC_E, dl);
        a_.mov_load(RCX, mem(RBX, static_cast<int32_t>(kOffCtx)));
        a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitCallLayout::ctx_call_state())));
        a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(g_cfg.this_needs_super_off)), g_cfg.this_needs_super_mask);
        a_.jcc(CC_NE, dl);
        a_.mov_load(d, mem(RBX, static_cast<int32_t>(kOffThisValue)));
        commit_g(id, d);
        return;
    }
    case K::LoadEnv: case K::StoreEnv: {
        const bool store = n.op == K::StoreEnv;
        // A load with an operand reads the scope chain captured by that function (an inlined callee's variables from the
        // enclosing functions): anything unusual about the chain leaves through the deopt path.
        const bool from_fn = store ? n.b >= 0 : n.a >= 0;
        // aux bit 16: the operand is the bits of an environment (an inlined callee's own), not a function whose captured scope is read
        const bool env_operand = (n.aux & 0x10000) != 0;
        Label& dl = deopt_label(n.state);
        Label& via_ctx = new_label();
        Label& have = new_label();
        // aux bit 17: the store initializes the binding (it may be uninitialized, or a constant)
        const bool init_store = store && (n.aux & 0x20000) != 0;
        // A load that misses its slot asks the runtime to find the binding, and so does the first store into the running scope, whose slot is only laid out.
        const bool soft_init = init_store && !from_fn;
        // ... and so does a store into the running scope whose slot is not where the unit was built to find it (the scope laid out another way at run time): the
        // store by name, where leaving would cost a rebuild of the whole unit for every such site.
        const bool soft_store = store && !init_store && !from_fn && config().soft_env_store;
        // aux bit 21: a load through a scope node that stands for the frame's own (K::RootEnv): a miss looks the name up from the frame, as a root's load does.
        const bool soft_operand = !store && from_fn && (n.aux & 0x200000) != 0;
        Label& slow = ((store && !soft_init && !soft_store) || (from_fn && !soft_operand)) ? dl : new_label();
        Label& done = new_label();
        const Reg v = store ? use_g(n.a, RDX) : RDX;
        if (from_fn) {
            const Reg fr = use_g(store ? n.b : n.a, RAX);
            a_.mov(RAX, fr);
            if (!env_operand) {
                a_.shl_imm(RAX, 16);
                a_.shr_imm(RAX, 16);
                a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitObjectLayout::function_closure_environment())));
            }
        } else {
            a_.cmp_mem_imm(mem(RBX, static_cast<int32_t>(kOffCallInfo)), 0);
            a_.jcc(CC_E, via_ctx);
            a_.mov_load(RAX, mem(RBX, static_cast<int32_t>(kOffCurLexEnv)));
            a_.jmp(have);
            a_.bind(via_ctx);
            a_.mov_load(RAX, mem(RBX, static_cast<int32_t>(kOffCtx)));
            a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitEnvLayout::ctx_lexical_environment())));
        }
        a_.bind(have);
        const K env_op = from_fn && env_operand ? g_.n[store ? n.b : n.a].op : K::LoadReg;
        if (!(env_op == K::NewEnv || env_op == K::CheckEnvLayout || env_op == K::EnvHop || env_op == K::FnEnv || env_op == K::RootEnv)) {      // (a made one is never null: K::NewEnv leaves the unit when it cannot make one; the others leave when there is none)
            a_.test(RAX, RAX);
            a_.jcc(CC_E, slow);
        }
        for (uint32_t h = (n.aux >> 8) & 0xFF; h > 0; h--) {      // the enclosing scopes, for a variable of an outer function
            a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitEnvLayout::outer())));
            a_.test(RAX, RAX);
            a_.jcc(CC_E, slow);
        }
        const uint32_t slot_index = n.aux & 0xFF;
        // An environment this unit made (K::NewEnv, seeded by its chunk's plan) holds the plan's binding in this entry for good: seeded bindings are never deleted
        // and entries never move, and a parameter's or a var's binding is initialized and mutable from the start. Its key, and those flags, need no test.
        bool known_key = false, known_init = false, known_mut = false;
        if (from_fn && env_operand && (n.aux & 0x40000) && ((n.aux >> 8) & 0xFF) == 0) {
            // A scope the unit tested the layout of (K::CheckEnvLayout): its seed plan holds this key here, and says whether the binding starts initialized and mutable.
            known_key = true;
            known_init = (n.aux & 0x80000) != 0;
            known_mut = (n.aux & 0x100000) != 0;
        }
        // (The same holds of an entry in the array behind the inline ones: an environment made from the plan has that array sized to the plan, and when it grows
        // later the entries keep their places in the new one. Its pointer is read as ever; its capacity, the key and the flags need no test.)
        if (from_fn && env_operand && config().fresh_env && ((n.aux >> 8) & 0xFF) == 0 &&
            (slot_index < JitEnvLayout::kInlineSlots || config().fresh_env_ext)) {
            const int32_t en = store ? n.b : n.a;
            const Node& E = g_.n[en];
            if (E.op == K::NewEnv && E.imm) {
                const BytecodeChunk* ec = reinterpret_cast<const BytecodeChunk*>(E.imm);
                if (ec->env && slot_index < ec->env->env_seed_plan.size() && reinterpret_cast<uint64_t>(ec->env->env_seed_plan[slot_index].key) == n.imm) {
                    const auto& se = ec->env->env_seed_plan[slot_index];
                    known_key = true;
                    known_init = se.param_index >= 0 || (se.flags & 1) == 0;
                    known_mut = se.param_index >= 0 || (se.flags & 2) == 0;
                }
            }
        }
        // The entry: one of the inline ones, or one in the exact-sized array behind them.
        Reg base = RAX;
        int32_t disp;
        if (slot_index < JitEnvLayout::kInlineSlots) {
            disp = static_cast<int32_t>(JitEnvLayout::entry(slot_index));
        } else {
            const uint32_t e = slot_index - JitEnvLayout::kInlineSlots;
            if (!known_key) {
                a_.mov_load32(RCX, mem(RAX, static_cast<int32_t>(JitEnvLayout::ext_capacity())));
                a_.and32_imm(RCX, 0xFFFF);
                a_.cmp32_imm(RCX, static_cast<int32_t>(e));
                a_.jcc(CC_BE, slow);
            }
            a_.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitEnvLayout::ext())));
            base = RCX;
            disp = static_cast<int32_t>(e * JitEnvLayout::kEntrySize);
        }
        if (!known_key) {
            a_.mov_imm64(R11, n.imm);
            a_.cmp_load(R11, mem(base, disp + static_cast<int32_t>(JitEnvLayout::key())));
            a_.jcc(CC_NE, slow);
        }
        if (!init_store && !known_init) {
            a_.cmp8_mem_imm(mem(base, disp + static_cast<int32_t>(JitEnvLayout::initialized())), 0);
            a_.jcc(CC_E, slow);
        }
        if (store) {
            if (!init_store && !known_mut) {
                a_.cmp8_mem_imm(mem(base, disp + static_cast<int32_t>(JitEnvLayout::mutable_flag())), 0);
                a_.jcc(CC_E, dl);
            }
            a_.mov_store(mem(base, disp + static_cast<int32_t>(JitEnvLayout::value())), v);
            if (init_store) a_.mov_store8_imm(mem(base, disp + static_cast<int32_t>(JitEnvLayout::initialized())), 1);
            emit_env_barrier_check(n.a, v, fresh_store(id));
            if (soft_init || soft_store) {
                a_.bind(done);
                const uint64_t key = n.imm;
                cold_.push_back([this, &slow, &done, dl_ = &dl, key, v, soft_store]() {
                    a_.bind(slow);
                    int32_t bytes;
                    save_live(bytes);
                    a_.mov(abi::A3, v);
                    a_.mov_imm64(abi::A2, key);
                    a_.mov_imm64(abi::A1, 0);
                    a_.mov(abi::A0, RBX);
                    call_c(reinterpret_cast<const void*>(soft_store ? reinterpret_cast<const void*>(&helper_env_store_by) : reinterpret_cast<const void*>(&helper_env_init_by)));
                    restore_live(bytes);
                    if (soft_store) {
                        a_.test(RAX, RAX);
                        a_.jcc(CC_E, *dl_);       // (a binding that is not a plain mutable one: the interpreter's store says what happens)
                    }
                    a_.jmp(done);
                });
            }
        } else {
            const Reg d = def_g(id, RDX);
            a_.mov_load(d, mem(base, disp + static_cast<int32_t>(JitEnvLayout::value())));
            a_.bind(done);
            commit_g(id, d);
            if (from_fn && !soft_operand) return;
            const uint64_t key = n.imm;
            const Reg dd = d;
            cold_.push_back([this, &slow, &done, dl_ = &dl, key, dd]() {
                a_.bind(slow);
                int32_t bytes;
                save_live(bytes);
                a_.sub_imm(RSP, 16);
                a_.mov(abi::A0, RBX);
                a_.mov_imm64(abi::A1, key);
                a_.mov(abi::A2, RSP);
                call_c(reinterpret_cast<const void*>(&helper_env_load));
                a_.mov_load(RDX, mem(RSP, 0));
                a_.add_imm(RSP, 16);
                a_.mov32(R11, RAX);        // (the answer kept where the registers put back leave it: one restore for both ways out)
                restore_live(bytes);
                a_.test32(R11, R11);
                a_.jcc(CC_E, *dl_);
                a_.mov(dd, RDX);
                a_.jmp(done);
            });
        }
        return;
    }
    case K::CheckFn: {
        const Reg s = use_g(n.a, RAX);
        Label& dl = deopt_label(n.state);
        // The function the site was built with: one compare of the whole tagged word (a function made by the same declaration site passes the second test below).
        const uint64_t known = n.aux == 1 ? n.imm : n.imm2;
        Label& ok = new_label();
        if (known) {
            const Value kv(reinterpret_cast<Function*>(known));
            a_.mov_imm64(RDX, std::bit_cast<uint64_t>(kv));
            a_.cmp(s, RDX);
            if (n.aux == 1) { a_.jcc(CC_NE, dl); return; }
            a_.jcc(CC_E, ok);
        }
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        a_.cmp32_imm(RCX, 0x7FF9);                 // QUIET_NAN | TAG_FUNCTION
        a_.jcc(CC_NE, dl);
        a_.mov(RCX, s);
        a_.shl_imm(RCX, 16);
        a_.shr_imm(RCX, 16);
        if (n.aux == 0) a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::function_executable())));
        a_.mov_imm64(RDX, n.imm);
        a_.cmp(RCX, RDX);
        a_.jcc(CC_NE, dl);
        a_.bind(ok);
        return;
    }
    case K::LoadLookup: {
        const Reg d = def_g(id, RAX);
        // (A root's guards do not leave the unit: what they guard is the short way, and the name is looked up where they fail.)
        Label& leave = deopt_label(n.state);
        Label& miss = new_label();
        const bool root_load = (n.aux & 0x100) != 0;
        Label& dl = root_load ? miss : leave;
        Label& again = new_label();
        Label& done = new_label();
        a_.bind(again);
        if (n.aux & 0x100) {
            a_.mov_load(RCX, mem(RBX, static_cast<int32_t>(kOffLookup)));
            if (n.imm) a_.add_imm(RCX, static_cast<int32_t>(n.imm));
        } else {
            a_.mov_imm64(RCX, n.imm);
        }
        a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(JitEnvLayout::shadow_epoch_addr()));
        a_.mov_load32(RDX, mem(RDX));
        a_.cmp32_load(RDX, mem(RCX, static_cast<int32_t>(JitLookupLayout::shadow_epoch())));
        if (n.aux & 0x200) {
            // The closure's entry is stale (or empty): fill it from the chunk's shared one, then look again.
            Label& stale = new_label();
            a_.jcc(CC_NE, stale);
            cold_.push_back([this, &stale, &again, dl = &dl, off = n.imm]() {
                a_.bind(stale);
                int32_t bytes;
                save_live(bytes);
                a_.mov(abi::A0, RBX);
                a_.mov_imm64(abi::A1, off);
                call_c(reinterpret_cast<const void*>(&helper_lookup_refresh));
                restore_live(bytes);
                a_.test(RAX, RAX);
                a_.jcc(CC_E, *dl);
                a_.jmp(again);
            });
        } else {
            a_.jcc(CC_NE, dl);
        }
        const uint32_t form = n.aux & 3;
        Label& form_dict = new_label();
        Label& form_obj = new_label();
        Label& reval = new_label();
        const bool reval_ok = (n.aux & 0x100) || n.imm2;
        if (reval_ok) {
            // A descriptor was defined somewhere since the entry was learned: the entry is checked again (not the whole lookup made again) and the unit goes on.
            cold_.push_back([this, &reval, &again, dl = &dl, off = n.imm, root = (n.aux & 0x100) != 0, name = n.imm2]() {
                a_.bind(reval);
                int32_t bytes;
                save_live(bytes);
                if (root) {
                    a_.mov(abi::A0, RBX);
                    a_.mov_imm64(abi::A1, off);
                    call_c(reinterpret_cast<const void*>(&helper_lookup_revalidate));
                } else {
                    a_.mov_imm64(abi::A0, off);
                    a_.mov_imm64(abi::A1, name);
                    call_c(reinterpret_cast<const void*>(&helper_lookup_revalidate_entry));
                }
                restore_live(bytes);
                a_.test(RAX, RAX);
                a_.jcc(CC_E, *dl);
                a_.jmp(again);
            });
        }
        if (form == 3) {
            // The form the entry has when the unit runs.
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kDict);
            a_.jcc(CC_E, form_dict);
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kShape);
            a_.jcc(CC_E, form_obj);
        }
        if (form == 0 || form == 3) {
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kSlot);
            a_.jcc(CC_NE, dl);
            a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitLookupLayout::slot())));
            a_.mov_load(d, mem(RDX));
            if (form == 3) a_.jmp(done);
        }
        if (form == 2 || form == 3) {
            // A global in dictionary mode: its value sits in a descriptor of the binding object.
            if (form == 3) a_.bind(form_dict);
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kDict);
            a_.jcc(CC_NE, dl);
            a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitLookupLayout::dict_desc())));
            a_.mov_load(R11, mem(RCX, static_cast<int32_t>(JitLookupLayout::env())));
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitEnvLayout::binding_object())));
            a_.test(R11, R11);
            a_.jcc(CC_E, dl);
            a_.mov_load(RAX, mem(R11, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.shr_imm(RAX, 5);
            a_.shl_imm(RAX, 5);
            a_.test(RAX, RAX);
            a_.jcc(CC_NE, dl);                       // it must still have no shape
            a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.desc_epoch));
            a_.mov_load(RAX, mem(RAX));
            a_.cmp_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::descriptor_epoch())));
            a_.jcc(CC_NE, reval_ok ? reval : dl);
            a_.cmp8_mem_imm(mem(RDX, static_cast<int32_t>(JitObjectLayout::descriptor_type())), 0);      // (type_ is one byte)
            a_.jcc(CC_NE, dl);
            a_.mov_load(d, mem(RDX, static_cast<int32_t>(JitObjectLayout::descriptor_value())));
            if (form == 3) a_.jmp(done);
        }
        if (form == 1 || form == 3) {
            if (form == 3) a_.bind(form_obj);
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kShape);
            a_.jcc(CC_NE, dl);
            a_.mov_load(RDX, mem(RCX, static_cast<int32_t>(JitLookupLayout::obj_shape())));
            a_.mov_load(R11, mem(RCX, static_cast<int32_t>(JitLookupLayout::env())));
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitEnvLayout::binding_object())));
            a_.test(R11, R11);
            a_.jcc(CC_E, dl);
            a_.mov_load(RAX, mem(R11, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.shr_imm(RAX, 5);
            a_.shl_imm(RAX, 5);
            a_.cmp(RAX, RDX);
            a_.jcc(CC_NE, dl);
            a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.desc_epoch));
            a_.mov_load(RAX, mem(RAX));
            a_.cmp_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::descriptor_epoch())));
            a_.jcc(CC_NE, reval_ok ? reval : dl);
            a_.mov_load32(RDX, mem(RCX, static_cast<int32_t>(JitLookupLayout::obj_slot_index())));
            a_.and_imm(RDX, 0xFFFF);                 // the kind and the flag lie after the index
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.mov_load(d, mem_idx(R11, RDX, 8, 0));
        }
        if (root_load) {
            cold_.push_back([this, &miss, &done, out = &leave, d, off = n.imm]() {
                a_.bind(miss);
                int32_t bytes;
                save_live(bytes);
                a_.mov(abi::A0, RBX);
                a_.mov_imm64(abi::A1, off);
                call_c(reinterpret_cast<const void*>(&helper_lookup_value));
                restore_live(bytes);
                a_.mov_imm64(RCX, kTdzBits);
                a_.cmp(RAX, RCX);
                a_.jcc(CC_E, *out);
                if (d != RAX) a_.mov(d, RAX);
                a_.jmp(done);
            });
        }
        a_.bind(done);
        commit_g(id, d);
        return;
    }
    case K::CheckLookupRes: case K::StoreLookup: {
        const bool store = n.op == K::StoreLookup;
        Label& dl = deopt_label(n.state);
        const Reg v = store ? use_g(n.a, RDX) : RDX;
        if (n.aux & 0x100) {
            a_.mov_load(RCX, mem(RBX, static_cast<int32_t>(kOffLookup)));
            if (n.imm) a_.add_imm(RCX, static_cast<int32_t>(n.imm));
        } else {
            a_.mov_imm64(RCX, n.imm);
        }
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(JitEnvLayout::shadow_epoch_addr()));
        a_.mov_load32(RAX, mem(RAX));
        a_.cmp32_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::shadow_epoch())));
        a_.jcc(CC_NE, dl);
        Label& done = new_label();
        if (store) {
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::writable())), 0);
            a_.jcc(CC_E, dl);
            // The store made here for a value that holds no cell (a number, a boolean, undefined): what the helper does for it, without the call. A value that may hold
            // a cell, and any entry that does not pass a check, goes to the helper (which records the cell for the collector).
            Label& slow = new_label();
            Label& reload_slow = new_label();
            Label& not_slot = new_label();
            const Node& vn = g_.n[n.a];
            bool no_cell = vn.op == K::BoxF64 || vn.op == K::BoxBool;
            if (vn.op == K::ConstTagged) {
                Value c;
                std::memcpy(&c, &vn.imm, 8);
                no_cell = c.is_undefined() || c.is_null() || c.is_number() || c.is_boolean();
            }
            // A value that may hold a cell is stored here too, and then the collector is told as a store into any environment or object tells it: the
            // environment the binding is in, or the global object (the container is old, and once the filter has seen it the next store is a few instructions).
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kSlot);
            a_.jcc(CC_NE, not_slot);
            a_.mov_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::slot())));
            a_.mov_store(mem(RAX), v);
            if (!no_cell) {
                a_.mov_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::env())));
                emit_env_barrier_check(n.a, v);
            }
            a_.jmp(done);
            a_.bind(not_slot);
            const auto& flags = JitObjectLayout::descriptor_flags();
            // The binding object, which both object forms need, still without a shape (a dictionary global) or with the entry's shape.
            a_.mov_load(R11, mem(RCX, static_cast<int32_t>(JitLookupLayout::env())));
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitEnvLayout::binding_object())));
            a_.test(R11, R11);
            a_.jcc(CC_E, slow);
            a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.desc_epoch));
            a_.mov_load(RAX, mem(RAX));
            a_.cmp_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::descriptor_epoch())));
            a_.jcc(CC_NE, slow);
            a_.mov_load(RAX, mem(R11, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.shr_imm(RAX, 5);
            a_.shl_imm(RAX, 5);
            Label& shape_form = new_label();
            if (flags.byte != SIZE_MAX) {
                a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kDict);
                a_.jcc(CC_NE, shape_form);
                a_.test(RAX, RAX);
                a_.jcc(CC_NE, slow);                     // it must still have no shape
                a_.mov_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::dict_desc())));
                a_.cmp8_mem_imm(mem(RAX, static_cast<int32_t>(JitObjectLayout::descriptor_type())), 0);
                a_.jcc(CC_NE, slow);                     // a data descriptor
                a_.test8_mem_imm(mem(RAX, static_cast<int32_t>(JitObjectLayout::descriptor_attributes())), static_cast<uint8_t>(PropertyAttributes::Writable));
                a_.jcc(CC_E, slow);                      // that is writable
                a_.movzx8_load(R11, mem(RAX, static_cast<int32_t>(flags.byte)));
                a_.and32_imm(R11, flags.has_value | flags.cached);
                a_.cmp32_imm(R11, flags.has_value);
                a_.jcc(CC_NE, slow);                     // that holds a value no cache has copied
                a_.mov_store(mem(RAX, static_cast<int32_t>(JitObjectLayout::descriptor_value())), v);
                if (!no_cell) {
                    a_.mov(RAX, R11);
                    emit_barrier_check(n.a, RAX, v, true);
                }
                a_.jmp(done);
            }
            a_.bind(shape_form);
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kShape);
            a_.jcc(CC_NE, slow);
            a_.cmp_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::obj_shape())));
            a_.jcc(CC_NE, slow);
            a_.mov_load32(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::obj_slot_index())));
            a_.and_imm(RAX, 0xFFFF);                     // the kind and the flag lie after the index
            // The global object watched for constants (Object::fold_global_slot): a slot some unit was compiled from is written by the runtime, which moves the epoch.
            {
                Label& plain = new_label();
                a_.test8_mem_imm(mem(R11, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(Object::kUsedAsPrototype));
                a_.jcc(CC_E, plain);
                if (!g_.tv.const_slots) { a_.jmp(slow); }
                else {
                    static_assert(Object::kConstSlots >= 0x10000, "the index is masked to 16 bits above");
                    // (RCX, the entry, is the helper's argument on the slow path: the table goes through it only on the way to a store, and the way to the helper
                    // takes the entry again first)
                    a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(g_.tv.const_slots));
                    a_.test8_mem_imm(mem_idx(RCX, RAX, 1, 0), Object::kConstSlowStore);
                    if (!config().proto_global_store) {
                        a_.jcc(CC_NE, reload_slow);
                    } else {
                        // Every slot of a watched global that is somebody's prototype goes to the runtime; what the runtime does there for a slot no unit was compiled from
                        // (no kFolded) is only to move the prototype epoch when a function is replaced. A slot that does not hold one is stored here.
                        a_.jcc(CC_E, plain);
                        a_.test8_mem_imm(mem_idx(RCX, RAX, 1, 0), Object::kConstFolded);
                        a_.jcc(CC_NE, reload_slow);
                        a_.mov_load(RCX, mem(R11, static_cast<int32_t>(JitObjectLayout::butterfly())));
                        a_.mov_load(RCX, mem_idx(RCX, RAX, 8, 0));
                        a_.shr_imm(RCX, 48);
                        a_.cmp32_imm(RCX, 0x7FF9);
                        a_.jcc(CC_E, reload_slow);
                    }
                }
                a_.bind(plain);
            }
            if (!no_cell) a_.mov(RDX == v ? RCX : RDX, R11);       // (the global object, for the barrier: RCX is not needed past here)
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.mov_store(mem_idx(R11, RAX, 8, 0), v);
            if (!no_cell) {
                a_.mov(RAX, RDX == v ? RCX : RDX);
                emit_barrier_check(n.a, RAX, v, true);
            }
            a_.jmp(done);
            a_.bind(reload_slow);
            if (n.aux & 0x100) {
                a_.mov_load(RCX, mem(RBX, static_cast<int32_t>(kOffLookup)));
                if (n.imm) a_.add_imm(RCX, static_cast<int32_t>(n.imm));
            } else {
                a_.mov_imm64(RCX, n.imm);
            }
            a_.bind(slow);
        } else {
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kSlot);
            a_.jcc(CC_E, done);
            // The object form's check made here, as the helper makes it: the global object still with the entry's shape, under the descriptor epoch the entry
            // was made under (the same facts the store above writes under). Anything else asks the helper.
            Label& ask = new_label();
            a_.cmp8_mem_imm(mem(RCX, static_cast<int32_t>(JitLookupLayout::kind())), JitLookupLayout::kShape);
            a_.jcc(CC_NE, ask);
            a_.mov_load(R11, mem(RCX, static_cast<int32_t>(JitLookupLayout::env())));
            a_.mov_load(R11, mem(R11, static_cast<int32_t>(JitEnvLayout::binding_object())));
            a_.test(R11, R11);
            a_.jcc(CC_E, ask);
            a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(g_.tv.desc_epoch));
            a_.mov_load(RAX, mem(RAX));
            a_.cmp_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::descriptor_epoch())));
            a_.jcc(CC_NE, ask);
            a_.mov_load(RAX, mem(R11, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.shr_imm(RAX, 5);
            a_.shl_imm(RAX, 5);
            a_.cmp_load(RAX, mem(RCX, static_cast<int32_t>(JitLookupLayout::obj_shape())));
            a_.jcc(CC_E, done);
            a_.bind(ask);
        }
        int32_t bytes;
        save_live(bytes);
        a_.push(RCX);
        if (store) a_.push(v);
        if (store) a_.pop(abi::A1);
        a_.pop(abi::A0);
        if (store) call_c(reinterpret_cast<const void*>(&helper_lookup_store));
        else call_c(reinterpret_cast<const void*>(&helper_lookup_resolvable));
        restore_live(bytes);
        a_.test(RAX, RAX);
        a_.jcc(CC_E, dl);
        a_.bind(done);
        return;
    }
    case K::CheckPlainElems: {
        const Reg o = use_g(n.a, RAX);
        Label& dl = deopt_label(n.state);
        Label& typed = new_label();
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
        a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kOrdinaryType));
        a_.jcc(CC_E, typed);
        if (n.aux == 1) {
            a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
            a_.jcc(CC_E, typed);
            a_.cmp32_imm(RCX, static_cast<int32_t>(Object::ObjectType::Arguments));
        } else {
            a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
        }
        a_.jcc(CC_NE, dl);
        a_.bind(typed);
        a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasIndexDescriptor));
        a_.jcc(CC_NE, dl);
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.test(RDX, RDX);
        a_.jcc(CC_E, dl);
        a_.mov_load32(RCX, mem(RDX, -static_cast<int32_t>(sizeof(Value))));
        a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kExtrasBit));
        a_.jcc(CC_E, dl);
        return;
    }
    case K::LoadElemPlain: case K::StoreElemPlain: {
        const bool store = n.op == K::StoreElemPlain;
        Label& threw = new_label();
        Label& rethrow = new_label();
        cold_.push_back([this, &threw, &rethrow]() {
            a_.bind(threw);
            a_.mov_imm32(RAX, static_cast<uint32_t>(kStepFinished));
            a_.jmp(step_exit_);
            a_.bind(rethrow);
            a_.mov_imm32(RAX, static_cast<uint32_t>(kStepRethrow));
            a_.jmp(step_exit_);
        });
        // The call: the receiver and the index are where the operands are, the value (a store) is parked in the frame's accumulator.
        auto call_helper = [this, store, &threw, &rethrow, imm = n.imm](Reg o, Reg i) {
            a_.push(o);
            a_.push(i);
            int32_t bytes;
            save_live(bytes);
            a_.mov(abi::A0, RBX);
            // (A push is kPushBytes: two words on arm64, where sp stays 16-aligned.)
            a_.mov_load(abi::A1, mem(RSP, bytes + kPushBytes));
            a_.mov_load(abi::A2, mem(RSP, bytes));
            a_.mov_imm64(abi::A3, imm);
            if (store) call_c(reinterpret_cast<const void*>(&helper_plain_store));
            else call_c(reinterpret_cast<const void*>(&helper_plain_load));
            restore_live(bytes);
            a_.add_imm(RSP, 2 * kPushBytes);
            a_.cmp_imm(RAX, -1);
            a_.jcc(CC_E, threw);
            a_.cmp_imm(RAX, -2);
            a_.jcc(CC_E, rethrow);
        };
        if (store) {
            // An element the object holds (in the storage, and not undefined, which is what a hole reads as) is written in place; the rest is the helper's.
            const Reg o = use_g(n.a, RAX);
            const Reg i = use_g(n.b, RCX);
            const Reg v = use_g(n.c, RDX);
            Label& cold = new_label();
            Label& done = new_label();
            a_.mov_load(R11, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.cmp32_load(i, mem(R11, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
            a_.jcc(CC_AE, cold);
            if (i != RCX) a_.mov32(RCX, i);
            a_.neg64(RCX);
            a_.cmp32_mem_imm(mem_idx(R11, RCX, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value)) + 4), 0x7FF00000);
            a_.jcc(CC_E, cold);
            a_.mov_store(mem_idx(R11, RCX, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))), v);
            emit_barrier_check(n.c, o, v);
            a_.bind(done);
            cold_.push_back([this, na = n.a, nb = n.b, nc = n.c, &cold, &done, call_helper]() {
                a_.bind(cold);
                const Reg v2 = use_g(nc, RDX);
                a_.mov_store(mem(RBX, static_cast<int32_t>(kOffAcc)), v2);
                const Reg o2 = use_g(na, RAX);
                const Reg i2 = use_g(nb, RCX);
                call_helper(o2, i2);
                a_.jmp(done);
            });
            return;
        }
        const Reg o = use_g(n.a, RAX);
        const Reg i = use_g(n.b, RCX);
        const Reg d = def_g(id, RAX);
        Label& cold = new_label();
        Label& back = new_label();
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.cmp32_load(i, mem(RDX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
        a_.jcc(CC_AE, cold);
        if (i != RCX) a_.mov32(RCX, i);
        a_.neg64(RCX);
        a_.mov_load(d, mem_idx(RDX, RCX, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))));
        a_.mov_imm64(RDX, std::bit_cast<uint64_t>(Value()));
        a_.cmp(d, RDX);
        a_.jcc(CC_E, cold);
        a_.bind(back);
        cold_.push_back([this, na = n.a, nb = n.b, d, &cold, &back, call_helper]() {
            a_.bind(cold);
            // (The operands are fetched again: the load above may have written over a scratch register one of them was in.)
            const Reg o2 = use_g(na, RAX);
            const Reg i2 = use_g(nb, RCX);
            call_helper(o2, i2);
            if (d != RAX) a_.mov(d, RAX);
            a_.jmp(back);
        });
        commit_g(id, d);
        return;
    }
    case K::CheckProto: {
        const Reg o = use_g(n.a, RAX);
        Label& dl = deopt_label(n.state);
        if (fault_obj_ >= 0) { fault_sites_.push_back({static_cast<uint32_t>(a_.size()), fault_label_}); fault_obj_ = -1; }
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::proto())));
        a_.and_imm(RCX, desc_by_proto_[id] == 2 ? -8 : -16);       // (the flags off; but the descriptor flag, for the shape check before it)
        if (n.imm <= 0x7FFFFFFFull) {
            a_.cmp_imm(RCX, static_cast<int32_t>(n.imm));
        } else {
            a_.mov_imm64(RDX, n.imm);
            a_.cmp(RCX, RDX);
        }
        a_.jcc(CC_NE, dl);
        return;
    }
    case K::CheckEpoch: {
        Label& dl = deopt_label(n.state);
        const uint32_t eaux = n.aux & 0xF;      // (0x10: a global split's own, see LdaLookup)
        if (eaux == 2) {
            auto* guard = reinterpret_cast<HeldPropertyGuard*>(n.imm);
            Label& moved = new_label();
            Label& back = new_label();
            a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(g_.tv.desc_epoch));
            a_.mov_load(RCX, mem(RCX));
            a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(&guard->epoch));
            a_.mov_load(RDX, mem(RDX));
            a_.cmp(RCX, RDX);
            a_.jcc(CC_NE, moved);
            a_.bind(back);
            Label* out = &dl;
            cold_.push_back([this, guard, out, &moved, &back]() {
                a_.bind(moved);
                int32_t bytes;
                save_live(bytes);
                a_.mov_imm64(abi::A0, reinterpret_cast<uint64_t>(guard));
                call_c(reinterpret_cast<const void*>(&helper_held_property));
                restore_live(bytes);
                a_.test(RAX, RAX);
                a_.jcc(CC_E, *out);
                a_.jmp(back);
            });
            return;
        }
        if (eaux == 3 && !(config().epoch_patch && config().shadow_patch && kPatchable)) {
            // The binding shadow epoch (32 bits).
            a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(JitEnvLayout::shadow_epoch_addr()));
            a_.mov_load32(RCX, mem(RCX));
            a_.cmp32_imm(RCX, static_cast<int32_t>(n.imm));
            a_.jcc(CC_NE, dl);
            return;
        }
#if defined(__linux__) && defined(__x86_64__)
        if (config().epoch_patch) {
            const uint64_t expect = eaux == 3 ? (n.imm & 0xFFFFFFFFull) : n.imm;
            // Right after another such no-op, with nothing done between and no other way in: one site for both, leaving at the first one's
            // deoptimization (its state, which nothing since has changed) when either moves.
            const int32_t evar = n.state >= 0 ? g_.states[n.state].edge_var : 0;
            auto extras = [&](uint32_t off, Label* at) {      // (the checks value numbering gave this one to make: Graph::epoch_extra)
                auto ex = g_.epoch_extra.find(id);
                if (ex != g_.epoch_extra.end()) for (auto& [xa, xi] : ex->second) epoch_sites_.push_back({off, at, static_cast<uint8_t>(xa & 0xF), xi});
            };
            if (config().merge_epoch_sites && last_nop_end_ == a_.size() && last_nop_binds_ == a_.binds && last_nop_label_ && last_nop_evar_ == evar) {
                epoch_sites_.push_back({last_nop_off_, last_nop_label_, static_cast<uint8_t>(eaux), expect});
                extras(last_nop_off_, last_nop_label_);
                return;
            }
            last_nop_off_ = static_cast<uint32_t>(a_.size());
            last_nop_label_ = &dl;
            last_nop_evar_ = evar;
            epoch_sites_.push_back({last_nop_off_, &dl, static_cast<uint8_t>(eaux), expect});
            extras(last_nop_off_, &dl);
            static const uint8_t kNop5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
            for (uint8_t b : kNop5) a_.byte(b);
            last_nop_end_ = a_.size();
            last_nop_binds_ = a_.binds;
            return;
        }
#endif
        if (eaux == 5) {
            // A shape's facts (Shape::facts): those this unit needs off are off still.
            a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(reinterpret_cast<const Shape*>(n.imm & ~uint64_t(31))->facts_addr()));
            a_.test8_mem_imm(mem(RCX, 0), static_cast<uint8_t>(n.imm & 7));
            a_.jcc(CC_NE, dl);
            return;
        }
        a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(eaux == 4 ? g_.tv.const_epoch : eaux ? g_.tv.desc_epoch : g_.tv.proto_epoch));
        a_.mov_load(RCX, mem(RCX));
        cmp_word(RCX, n.imm, RDX);
        a_.jcc(CC_NE, dl);
        return;
    }
    case K::LoadHolder: {
        const Reg d = def_g(id, RAX);
        a_.mov_imm64(RCX, n.imm);
        a_.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.mov_load(d, mem(RCX, static_cast<int32_t>(n.aux * sizeof(Value))));
        commit_g(id, d);
        return;
    }
    case K::CheckObj: {
        // A known object (the global object a global split reads, a constant receiver): its tag is the one checked for, so the pointer is the constant's low 48
        // bits and there is nothing to check.
        if (n.aux != 4 && g_.n[n.a].op == K::ConstTagged &&
            (g_.n[n.a].imm >> 48) == (n.aux == 2 ? 0x7FF4u : n.aux == 3 ? 0x7FF9u : 0x7FF7u)) {
            const Reg d = def_g(id, RAX);
            a_.mov_imm64(d, g_.n[n.a].imm & 0xFFFFFFFFFFFFull);
            commit_g(id, d);
            return;
        }
        const Reg s = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
#ifdef QUANTA_JIT_ARCH_A64
        if (n.aux != 4) {
            // The tag against the top 16 bits (a shifted compare), then the pointer is the low 48 (one and): the operand stays intact for the deoptimization.
            a_.cmp_top16_imm(s, n.aux == 2 ? 0x7FF4 : n.aux == 3 ? 0x7FF9 : 0x7FF7);    // aux 2: a string, 3: a function
            a_.jcc(CC_NE, deopt_label(n.state));
            a_.and_low48(d, s);
            commit_g(id, d);
            return;
        }
#else
        if (n.aux != 4 && fault_ok_[id] && d != s) {
            // The tag taken off with one xor: of the right tag, the pointer; of any other, a value whose high bits make an address the hardware refuses,
            // which the CheckShape right after loads through (see compute_fault_pairs).
            a_.mov_imm64(d, static_cast<uint64_t>(n.aux == 2 ? 0x7FF4u : n.aux == 3 ? 0x7FF9u : 0x7FF7u) << 48);
            a_.xor_(d, s);
            fault_obj_ = id;
            fault_label_ = &deopt_label(n.state);
            commit_g(id, d);
            return;
        }
        if (n.aux != 4) {
            // Rotated, the tag is the low 16 bits (one 16-bit compare) and the pointer the high 48 (one shift): the checked value itself stays intact for the
            // deoptimization when the result goes to another register than the operand.
            const Reg t = d != s ? d : RCX;
            a_.mov(t, s);
            a_.rol_imm(t, 16);
            a_.cmp16_imm(t, n.aux == 2 ? 0x7FF4 : n.aux == 3 ? 0x7FF9 : 0x7FF7);      // aux 2: a string, 3: a function
            a_.jcc(CC_NE, deopt_label(n.state));
            a_.shr_imm(t, 16);
            if (t != d) a_.mov(d, t);
            commit_g(id, d);
            return;
        }
#endif
        a_.mov(RCX, s);
        a_.shr_imm(RCX, 48);
        if (n.aux == 4) {
            // An object or a function.
            Label& ok = new_label();
            a_.cmp32_imm(RCX, 0x7FF7);
            a_.jcc(CC_E, ok);
            a_.cmp32_imm(RCX, 0x7FF9);
            a_.jcc(CC_NE, deopt_label(n.state));
            a_.bind(ok);
        } else {
            a_.cmp32_imm(RCX, n.aux == 2 ? 0x7FF4 : n.aux == 3 ? 0x7FF9 : 0x7FF7);      // aux 2: a string, 3: a function
            a_.jcc(CC_NE, deopt_label(n.state));
        }
        if (d != s) a_.mov(d, s);
        a_.shl_imm(d, 16);
        a_.shr_imm(d, 16);
        commit_g(id, d);
        return;
    }
    case K::CheckShape: {
        const Reg o = use_g(n.a, RAX);
        Label& dl = deopt_label(n.state);
        if (fault_obj_ >= 0) { fault_sites_.push_back({static_cast<uint32_t>(a_.size()), fault_label_}); fault_obj_ = -1; }
        if (n.imm <= 0x7FFFFFFFull) {
            a_.cmp_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::shape())), static_cast<int32_t>(n.imm));
        } else {
            a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
            a_.mov_imm64(RDX, n.imm);
            a_.cmp(RCX, RDX);
        }
        a_.jcc(CC_NE, dl);
        if (n.aux & 1) return;       // (the global object's guard: its descriptors are the descriptor epoch's)
        // (No object of the shape has had a descriptor map, nor any been a prototype that the stores after it write: the shape's facts, checked beside it.)
        if ((g_.facts_of(n.imm) & Shape::kFactDesc) && (proto_by_shape_[id] != 1 || (g_.facts_of(n.imm) & Shape::kFactProto))) return;
        if (desc_by_proto_[id] == 1) return;     // (the CheckProto right after tests the flag: see compute_fault_pairs)
        if (proto_by_shape_[id] == 1) {
            // (and the prototype flag, for the stores after it: see compute_proto_by_shape)
            Label& cold = new_label();
            a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors | Object::kUsedAsPrototype));
            a_.jcc(CC_NE, cold);
            cold_.push_back([this, o, &cold, dl = &dl]() {
                a_.bind(cold);
                a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(Object::kUsedAsPrototype));
                a_.jcc(CC_E, *dl);
                a_.mov_imm64(R11, reinterpret_cast<uint64_t>(&g_.chunk->no_env_layout));
                a_.movzx8_load(RCX, mem(R11, 0));
                a_.or32_imm(RCX, 2);
                a_.mov_store8(mem(R11, 0), RCX);
                a_.jmp(*dl);
            });
            return;
        }
        a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
        a_.jcc(CC_NE, dl);
        return;
    }
    case K::LoadBfly: {
        const Reg o = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        if (fault_obj_ >= 0) { fault_sites_.push_back({static_cast<uint32_t>(a_.size()), fault_label_}); fault_obj_ = -1; }
        a_.mov_load(d, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        commit_g(id, d);
        return;
    }
    case K::LoadSlot: {
        if (n.b >= 0) {
            const Reg bf = use_g(n.b, RCX);
            const Reg d = def_g(id, RAX);
            a_.mov_load(d, mem(bf, static_cast<int32_t>(n.aux * sizeof(Value))));
            commit_g(id, d);
            return;
        }
        const Reg o = use_g(n.a, RAX);
        const Reg d = def_g(id, RAX);
        if (config().direct_slots && n.aux < 64) {
            // An object whose slots are in its own cell (the butterfly right after the header and the core, as an object made with room for its properties has it):
            // the slot is read from the object itself, so the read does not wait for the butterfly pointer to load; the compare that tells this case from the
            // other runs beside it. Anything else (slots in a block of their own, a function's larger header) reads through the pointer, out of line.
            const int32_t inl = static_cast<int32_t>(sizeof(Object) + sizeof(ButterflyCore));
            Label& other = new_label();
            Label& back = new_label();
            a_.lea(RCX, mem(o, inl));
            a_.cmp_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.jcc(CC_NE, other);
            a_.mov_load(d, mem(o, inl + static_cast<int32_t>(n.aux * sizeof(Value))));
            a_.bind(back);
            const uint32_t slot = n.aux;
            cold_.push_back([this, o, d, slot, &other, &back]() {
                a_.bind(other);
                a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
                a_.mov_load(d, mem(RCX, static_cast<int32_t>(slot * sizeof(Value))));
                a_.jmp(back);
            });
            commit_g(id, d);
            return;
        }
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.mov_load(d, mem(RCX, static_cast<int32_t>(n.aux * sizeof(Value))));
        commit_g(id, d);
        return;
    }
    case K::StoreSlot: {
        const Reg o = use_g(n.a, RAX);
        const Reg v = use_g(n.b, RDX);
        if (fresh_store(id)) {
            // An object this unit has just made: nobody inherits from it yet, and the collector has not marked it.
            if (n.c >= 0) {
                const Reg bf = use_g(n.c, RCX);
                a_.mov_store(mem(bf, static_cast<int32_t>(n.aux * sizeof(Value))), v);
            } else {
                a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
                a_.mov_store(mem(RCX, static_cast<int32_t>(n.aux * sizeof(Value))), v);
            }
            emit_barrier_check(n.b, o, v, false, true);
            return;
        }
        // An object somebody inherits from takes the store out of line (helper_proto_slot_store): its methods are constants elsewhere.
        Label& proto_store = new_label();
        Label& stored = new_label();
        if (proto_by_shape_[id] != 2 && !(id < static_cast<int32_t>(g_.store_noproto.size()) && g_.store_noproto[id])) {
            a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(Object::kUsedAsPrototype));
            a_.jcc(CC_NE, proto_store);
        }
        if (n.c >= 0) {
            const Reg bf = use_g(n.c, RCX);
            a_.mov_store(mem(bf, static_cast<int32_t>(n.aux * sizeof(Value))), v);
        } else {
            a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.mov_store(mem(RCX, static_cast<int32_t>(n.aux * sizeof(Value))), v);
        }
        emit_barrier_check(n.b, o, v);
        a_.bind(stored);
        const uint32_t slot = n.aux;
        cold_.push_back([this, o, v, slot, &proto_store, &stored]() {
            a_.bind(proto_store);
            int32_t bytes;
            save_live(bytes);
            a_.push(o);
            a_.push(v);
            a_.pop(abi::A1);
            a_.pop(abi::A0);
            a_.mov_imm64(abi::A2, slot);
            call_c(reinterpret_cast<const void*>(&helper_proto_slot_store));
            restore_live(bytes);
            a_.jmp(stored);
        });
        return;
    }
    case K::StoreTrans: {
        const Reg o = use_g(n.a, RAX);
        const Reg v = use_g(n.b, RDX);
        Label& dl = deopt_label(n.state);
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.mov_load32(R11, mem(RCX, -static_cast<int32_t>(sizeof(Value))));        // the core's capacity word
        a_.and32_imm(R11, 0x1FFFFFFF);                                               // (the three flag bits are above it)
        a_.cmp32_imm(R11, static_cast<int32_t>(n.aux));
        a_.jcc(CC_B, dl);
        a_.mov_store(mem(RCX, static_cast<int32_t>((n.aux - 1) * sizeof(Value))), v);
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        a_.and_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
        a_.mov_imm64(R11, n.imm);
        a_.or_(RCX, R11);
        a_.mov_store(mem(o, static_cast<int32_t>(JitObjectLayout::shape())), RCX);
        emit_barrier_check(n.b, o, v, false, fresh_store(id));
        return;
    }
    case K::StorePoly: {
        const Reg o = use_g(n.a, RAX);
        const Reg v = use_g(n.b, RDX);
        const Graph::StorePolyDesc& sp = g_.store_polys[n.aux];
        Label& dl = deopt_label(n.state);
        Label& done = new_label();
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        for (uint8_t k = 0; k < sp.n; k++) {
            Label& miss = new_label();
            cmp_word(RCX, sp.word[k], R11);
            a_.jcc(CC_NE, miss);
            if (sp.kind[k] == 0) {
                // An own slot: an object with descriptors of its own, or one somebody inherits from, is the runtime's.
                a_.test8_mem_imm(mem(o, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors | Object::kUsedAsPrototype));
                a_.jcc(CC_NE, dl);
                a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
                a_.mov_store(mem(RCX, static_cast<int32_t>(sp.slot[k] * sizeof(Value))), v);
            } else {
                // Adding it: the prototype word (with its flags all clear: extensible, nobody's prototype, no descriptors) is the transition's, and the cell has the room.
                a_.mov_imm64(R11, sp.proto[k]);
                a_.cmp_load(R11, mem(o, static_cast<int32_t>(JitObjectLayout::proto())));
                a_.jcc(CC_NE, dl);
                a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
                a_.test(RCX, RCX);                                // an object with no slots yet has no butterfly: the runtime gives it one
                a_.jcc(CC_E, dl);
                a_.mov_load32(R11, mem(RCX, -static_cast<int32_t>(sizeof(Value))));
                a_.and32_imm(R11, 0x1FFFFFFF);
                a_.cmp32_imm(R11, static_cast<int32_t>(sp.slot[k]));
                a_.jcc(CC_B, dl);
                a_.mov_store(mem(RCX, static_cast<int32_t>((sp.slot[k] - 1) * sizeof(Value))), v);
                a_.mov_imm64(R11, sp.to[k] | static_cast<uint64_t>(Object::ObjectType::Ordinary));
                a_.mov_store(mem(o, static_cast<int32_t>(JitObjectLayout::shape())), R11);
            }
            a_.jmp(done);
            a_.bind(miss);
        }
        a_.jmp(dl);
        a_.bind(done);
        emit_barrier_check(n.b, o, v, false, fresh_store(id));
        return;
    }
    case K::CheckDense: case K::CheckDenseSt: {
        const Reg o = use_g(n.a, RAX);
        Label& dl = deopt_label(n.state);
        if (fault_obj_ >= 0) { fault_sites_.push_back({static_cast<uint32_t>(a_.size()), fault_label_}); fault_obj_ = -1; }
        a_.mov_load(RCX, mem(o, static_cast<int32_t>(JitObjectLayout::shape())));
        a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
        a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
        a_.jcc(CC_NE, dl);
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.test(RDX, RDX);
        a_.jcc(CC_E, dl);
        a_.mov_load32(RCX, mem(RDX, -static_cast<int32_t>(sizeof(Value))));
        a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
        a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
        Label& cold = new_label();
        Label& back = new_label();
        a_.jcc(CC_NE, cold);
        a_.bind(back);
        cold_.push_back([this, o, store = n.op == K::CheckDenseSt, &cold, &back, &dl]() {
            a_.bind(cold);
            if (store && config().dense_prefix) {
                // An array dense but for a tail of holes, already known as one (kDensePrefixBit): a store into it is the store's to make (below its elements in
                // place, at their end the append's), with no call.
                a_.mov_load32(RCX, mem(RDX, -static_cast<int32_t>(sizeof(Value))));
                a_.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDensePrefixBit | JitObjectLayout::kExtrasBit));
                a_.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDensePrefixBit | JitObjectLayout::kExtrasBit));
                a_.jcc(CC_E, back);
            }
            int32_t bytes;
            save_live(bytes);
            a_.mov(abi::A0, o);
            a_.mov_imm32(abi::A1, store ? 1 : 0);
            call_c(reinterpret_cast<const void*>(&helper_dense_check));
            restore_live(bytes);
            a_.test(RAX, RAX);
            a_.jcc(CC_E, dl);
            a_.jmp(back);
        });
        return;
    }
    case K::NonNegI32: {
        const Reg s2 = use_g(n.a, RAX);
        if (g_.n[n.a].rlo < 0) {
            a_.test32(s2, s2);
            a_.jcc(CC_S, deopt_label(n.state));
        }
        const Reg d = def_g(id, RAX);
        if (d != s2) a_.mov32(d, s2);
        commit_g(id, d);
        return;
    }
    case K::ToIndex: {
        const Xmm x = use_x(n.a, XMM0);
        const Reg d = def_g(id, RAX);
        Label& dl = deopt_label(n.state);
        a_.cvttsd2si32(RCX, x);
        a_.cvtsi2sd32(XMM1, RCX);
        a_.ucomisd(x, XMM1);
        a_.jcc(CC_P, dl);
        a_.jcc(CC_NE, dl);
        a_.test32(RCX, RCX);
        a_.jcc(CC_S, dl);
        a_.mov32(d, RCX);
        commit_g(id, d);
        return;
    }
    case K::LoadElem: {
        const Reg o = use_g(n.a, RAX);
        const Reg i = use_g(n.b, RCX);
        const Reg d = def_g(id, RAX);
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.cmp32_load(i, mem(RDX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
        a_.jcc(CC_AE, deopt_label(n.state));
        if (i != RCX) a_.mov32(RCX, i);
        a_.neg64(RCX);
        a_.mov_load(d, mem_idx(RDX, RCX, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))));
        commit_g(id, d);
        return;
    }
    case K::StoreElem: {
        const Reg o = use_g(n.a, RAX);
        const Reg i = use_g(n.b, RCX);
        const Reg v = use_g(n.c, RDX);
        Label& cold = new_label();
        Label& done = new_label();
        a_.mov_load(R11, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.cmp32_load(i, mem(R11, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
        a_.jcc(CC_AE, cold);
        if (i != RCX) a_.mov32(RCX, i);
        a_.neg64(RCX);
        a_.mov_store(mem_idx(R11, RCX, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))), v);
        emit_barrier_check(n.c, o, v);
        a_.bind(done);
        // At or past the end of the storage: the append (or the store into an array that is dense but for its tail of holes) is the runtime's, which does the barrier too.
        cold_.push_back([this, o, i, v, &cold, &done, dl = &deopt_label(n.state), vn = n.c]() {
            a_.bind(cold);
            if (config().dense_prefix) emit_append_in_place(o, i, v, vn, done);
            int32_t bytes;
            save_live(bytes);
            a_.push(o);
            a_.push(i);
            a_.push(v);
            a_.pop(abi::A2);
            a_.pop(abi::A1);
            a_.pop(abi::A0);
            call_c(reinterpret_cast<const void*>(&helper_store_elem));
            restore_live(bytes);
            a_.test(RAX, RAX);
            a_.jcc(CC_E, *dl);
            a_.jmp(done);
        });
        return;
    }
    case K::ModF: {
        const Xmm a = use_x(n.a, XMM0);
        const Xmm b = use_x(n.b, XMM1);
        const Xmm d = def_x(id, XMM0);
        Label& cold = new_label();
        Label& done = new_label();
        Label& have = new_label();
        // Both operands int32-valued, the divisor neither 0 nor -1: a hardware remainder.
        a_.cvttsd2si32(RAX, a);
        a_.cvtsi2sd32(XMM15, RAX);
        a_.ucomisd(a, XMM15);
        a_.jcc(CC_P, cold);
        a_.jcc(CC_NE, cold);
        a_.cvttsd2si32(RCX, b);
        a_.cvtsi2sd32(XMM15, RCX);
        a_.ucomisd(b, XMM15);
        a_.jcc(CC_P, cold);
        a_.jcc(CC_NE, cold);
        a_.test32(RCX, RCX);
        a_.jcc(CC_E, cold);
        a_.cmp32_imm(RCX, -1);
        a_.jcc(CC_E, cold);
        a_.mov32(R11, RAX);
        a_.rem32(RDX, RAX, RCX);
        a_.test32(RDX, RDX);
        a_.jcc(CC_NE, have);
        {   // a zero remainder takes the dividend's sign
            Label& negz = new_label();
            a_.test32(R11, R11);
            a_.jcc(CC_S, negz);
            a_.bind(have);
            a_.cvtsi2sd32(d, RDX);
            a_.jmp(done);
            a_.bind(negz);
            a_.mov_imm64(RDX, 0x8000000000000000ull);
            a_.movq_to_xmm(d, RDX);
        }
        a_.bind(done);
        commit_x(id, d);
        cold_.push_back([this, a, b, d, &cold, &done]() {
            a_.bind(cold);
            if (b != XMM1) a_.movapd(XMM1, b);
            if (a != XMM0) a_.movapd(XMM0, a);
            int32_t bytes;
            save_live(bytes);
            call_c(reinterpret_cast<const void*>(&helper_fmod));
            restore_live(bytes);
            if (d != XMM0) a_.movapd(d, XMM0);
            a_.jmp(done);
        });
        return;
    }
    case K::StrLen: case K::StrElem: {
        static const String::JitLayout* const slay = [] { static String::JitLayout l; return String::jit_layout(l) ? &l : nullptr; }();
        if (!slay) { why_ = "no string layout"; return; }
        Label& dl = deopt_label(n.state);
        const Reg o = use_g(n.a, RAX);
        // A string made of pieces (`s.replace(...)`'s answer), or one whose bytes have not been asked about yet: made flat and asked, on the cold
        // side, and checked again; one that is not all single bytes leaves.
        Label& check = new_label();
        Label& prep = new_label();
        a_.bind(check);
        a_.movzx8_load(RCX, mem(o, static_cast<int32_t>(slay->cons_off)));
        a_.and32_imm(RCX, slay->cons_mask);
        a_.jcc(CC_NE, config().str_prepare ? prep : dl);
        a_.movzx8_load(RCX, mem(o, static_cast<int32_t>(slay->ascii_off)));
        a_.and32_imm(RCX, slay->ascii_mask);
        a_.cmp32_imm(RCX, slay->ascii_one);
        a_.jcc(CC_NE, config().str_prepare ? prep : dl);
        if (config().str_prepare) {
            cold_.push_back([this, &prep, &check, dl = &dl, o]() {
                a_.bind(prep);
                int32_t bytes;
                save_live(bytes);
                a_.mov(abi::A0, o);
                call_c(reinterpret_cast<const void*>(&helper_str_prepare));
                restore_live(bytes);
                a_.test(RAX, RAX);
                a_.jcc(CC_E, *dl);
                a_.jmp(check);
            });
        }
        if (n.op == K::StrLen) {
            const Xmm d = def_x(id, XMM0);
            a_.mov_load(RCX, mem(o, static_cast<int32_t>(slay->data_size_off)));
            a_.cvtsi2sd64(d, RCX);
            commit_x(id, d);
            return;
        }
        const Reg i = use_g(n.b, RDX);
        a_.mov32(RCX, i);                       // (zero-extended: a negative index fails the unsigned bound)
        a_.cmp_load(RCX, mem(o, static_cast<int32_t>(slay->data_size_off)));
        a_.jcc(CC_AE, dl);
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(slay->data_ptr_off)));
        a_.movzx8_load(RCX, mem_idx(RDX, RCX, 1));
        a_.cmp32_imm(RCX, 128);
        a_.jcc(CC_AE, dl);
        // The thread's one-character cell for the byte; one not made yet (or of another heap) is made by the helper on the cold side, instead of
        // leaving: a unit that left here walked every string by stepping from then on.
        Label& cell_slow = new_label();
        Label& cell_done = new_label();
        const bool cell_help = config().str_prepare;
        a_.mov_imm64(R11, reinterpret_cast<uint64_t>(g_.tv.heap_active));
        a_.mov_load(R11, mem(R11, 0));
        a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(g_.tv.char_owner));
        a_.cmp_load(R11, mem(RDX, 0));
        a_.jcc(CC_NE, cell_help ? cell_slow : dl);
        a_.mov_imm64(RDX, reinterpret_cast<uint64_t>(g_.tv.char_cells));
        const Reg d = def_g(id, RAX);
        a_.mov_load(d, mem_idx(RDX, RCX, 8, 0));
        a_.test(d, d);
        a_.jcc(CC_E, cell_help ? cell_slow : dl);
        a_.mov_imm64(R11, static_cast<uint64_t>(kTopString) << 48);
        a_.or_(d, R11);
        a_.bind(cell_done);
        if (cell_help) {
            cold_.push_back([this, &cell_slow, &cell_done, dl = &dl, d]() {
                a_.bind(cell_slow);
                int32_t bytes;
                save_live(bytes);
                a_.mov32(abi::A0, RCX);
                call_c(reinterpret_cast<const void*>(&helper_single_char));
                restore_live(bytes);
                a_.test(RAX, RAX);
                a_.jcc(CC_E, *dl);
                a_.mov(d, RAX);
                a_.jmp(cell_done);
            });
        }
        commit_g(id, d);
        return;
    }
    case K::ArrayLen: {
        const Reg o = use_g(n.a, RAX);
        if (n.rep == Rep::I32) {
            const Reg d = def_g(id, RAX);
            a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
            a_.mov_load32(d, mem(RDX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
            commit_g(id, d);
            return;
        }
        const Xmm d = def_x(id, XMM0);
        a_.mov_load(RDX, mem(o, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a_.mov_load32(RCX, mem(RDX, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
        a_.cvtsi2sd64(d, RCX);
        commit_x(id, d);
        return;
    }

    default:
        why_ = "unlowered node";
        return;
    }
}

// A branch on an integer comparison that nothing else uses is a compare and a conditional jump, not a flag turned into a number and tested again.
inline void Emitter::compute_fusion() {
    fused_cmp_.assign(g_.b.size(), -1);
    fused_not_.assign(g_.b.size(), -1);
    std::vector<uint32_t> uses(g_.n.size(), 0);
    auto count = [&](int32_t x) { if (x >= 0) uses[x]++; };
    for (int32_t blk : order_) {
        for (int32_t id : g_.b[blk].nodes) {
            const Node& nd = g_.n[id];
            if (nd.dead) continue;
            count(nd.a); count(nd.b); count(nd.c);
            for (int32_t o : nd.ins) count(o);
        }
        const Term& t = g_.b[blk].term;
        if (t.cond >= 0) count(t.cond);
    }
    for (const State& st : g_.states) for (auto& [v, d] : st.defs) count(d);
    for (int32_t blk : order_) {
        const Term& t = g_.b[blk].term;
        if (t.kind != T::Branch || t.cond < 0 || uses[t.cond] != 1) continue;
        int32_t cond = t.cond;
        int32_t inv = -1;
        if (g_.n[cond].op == K::NotBool && g_.n[cond].a >= 0 && uses[g_.n[cond].a] == 1 && config().fuse_not) {
            // `if (!(x == null))`, `if (!(a < b))`: the comparison under the not, branching the other way.
            inv = cond;
            cond = g_.n[cond].a;
        }
        const K ck = g_.n[cond].op;
#ifdef QUANTA_JIT_ARCH_A64
        const bool fusable = ck == K::CmpI || ck == K::LtF || ck == K::GtF || ck == K::LeF || ck == K::GeF || ck == K::EqF || ck == K::NeF;
#else
        std::vector<uint64_t> fn_bits;
        const bool fusable = ck == K::CmpI || ck == K::LtF || ck == K::GtF || ck == K::LeF || ck == K::GeF || ck == K::EqF || ck == K::NeF || ck == K::IsNullish || ck == K::IsNum || ck == K::TruthyF ||
                             (ck == K::Truthy && config().fuse_truthy) ||
                             (ck == K::IsFn && isfn_consts(g_.n[cond], fn_bits));
#endif
        if (!fusable) continue;
        int32_t last = -1, before = -1;
        for (int32_t id : g_.b[blk].nodes) if (!g_.n[id].dead) { before = last; last = id; }
        if (inv < 0) {
            if (last == cond && g_.n[cond].blk == blk) fused_cmp_[blk] = cond;
        } else if (last == inv && before == cond && g_.n[cond].blk == blk && g_.n[inv].blk == blk) {
            fused_cmp_[blk] = cond;
            fused_not_[blk] = inv;
        }
    }
}

inline void Emitter::emit_term(int32_t blk, size_t layout_index) {
    Term t = g_.b[blk].term;
    if (fused_not_[blk] >= 0) std::swap(t.t, t.f);      // (the branch is on the comparison the not was taken of)
    const int32_t next_blk = layout_index + 1 < order_.size() ? order_[layout_index + 1] : -1;
    auto goto_blk = [&](int32_t target) { if (target != next_blk) a_.jmp(*blk_label_[target]); };
    switch (t.kind) {
    case T::Jump:
        emit_phi_moves(blk, t.t);
        goto_blk(t.t);
        return;
    case T::Branch: {
        if (fused_cmp_[blk] >= 0) {
            const Node& cn = g_.n[fused_cmp_[blk]];
#ifdef QUANTA_JIT_ARCH_A64
            if (cn.op != K::CmpI) {
                // fcmp leaves "unordered" as C=1, V=1: each "yes" below is false for a NaN and its "no" true (as the setcc forms of these nodes read them).
                const Xmm a = use_x(cn.a, XMM0);
                const Xmm b = use_x(cn.b, XMM1);
                Cond yes, no;
                switch (cn.op) {
                case K::LtF: yes = CC_S; no = CC_NS; break;      // MI / PL
                case K::GtF: yes = CC_G; no = CC_LE; break;      // GT / LE
                case K::LeF: yes = CC_BE; no = CC_A; break;      // LS / HI
                case K::GeF: yes = CC_GE; no = CC_L; break;      // GE / LT
                case K::EqF: yes = CC_E; no = CC_NE; break;
                default: yes = CC_NE; no = CC_E; break;           // NeF: not equal, or unordered
                }
                a_.ucomisd(a, b);
                if (t.t == next_blk) { a_.jcc(no, *blk_label_[t.f]); }
                else { a_.jcc(yes, *blk_label_[t.t]); goto_blk(t.f); }
                return;
            }
#else
            if (cn.op == K::EqF || cn.op == K::NeF) {
                // Equal is ZF set and PF clear (a NaN sets both); not equal is the rest.
                const Xmm a = use_x(cn.a, XMM0);
                const Xmm b = use_x(cn.b, XMM1);
                a_.ucomisd(a, b);
                Label& other = new_label();
                if (cn.op == K::EqF) {
                    if (t.t == next_blk) { a_.jcc(CC_NE, *blk_label_[t.f]); a_.jcc(CC_P, *blk_label_[t.f]); }
                    else { a_.jcc(CC_P, other); a_.jcc(CC_E, *blk_label_[t.t]); a_.bind(other); goto_blk(t.f); }
                } else {
                    if (t.t == next_blk) { a_.jcc(CC_P, other); a_.jcc(CC_E, *blk_label_[t.f]); a_.bind(other); }
                    else { a_.jcc(CC_NE, *blk_label_[t.t]); a_.jcc(CC_P, *blk_label_[t.t]); goto_blk(t.f); }
                }
                return;
            }
            if (cn.op == K::Truthy) {
                // A tagged value's truth, branched on as it is found (as K::Truthy computes it): a number unless it is 0 or NaN, true and false, undefined and null,
                // an object or a function, a flat string by its byte count; anything else (a rope, a symbol, a BigInt, a boxed NaN or infinity) asks the helper.
                const Reg s = use_g(cn.a, RDX);
                Label& yes = *blk_label_[t.t];
                Label& no = *blk_label_[t.f];
                Label& generic = new_label();
                Label& finite = new_label();
                a_.mov(RCX, s);
                a_.shr_imm(RCX, 52);
                a_.cmp32_imm(RCX, 0x7FF);
                a_.jcc(CC_NE, finite);
                a_.mov(RCX, s);
                a_.shr_imm(RCX, 48);
                static const String::JitLayout* const tlay0 = [] { static String::JitLayout l; return String::jit_layout(l) ? &l : nullptr; }();
                Label* str_first = nullptr;
                if (config().truthy_bits && tlay0 && config().inline_truthy_str && config().truthy_str_first) {
                    // (A string asked first: it is the kind whose truth takes the most to tell, and the one most of these branches meet.)
                    str_first = &new_label();
                    a_.cmp32_imm(RCX, kTopString);
                    a_.jcc(CC_E, *str_first);
                }
                if (config().truthy_bits) {
                    // (The tag as a bit: objects, true and functions are true, undefined, null and false are false, by one test each.)
                    a_.sub32_imm(RCX, 0x7FF0);
                    a_.mov_imm32(R11, (1u << (0x7FF7 - 0x7FF0)) | (1u << (0x7FF3 - 0x7FF0)) | (1u << (0x7FF9 - 0x7FF0)));
                    a_.bt(R11, RCX);
                    a_.jcc(CC_B, yes);
                    a_.mov_imm32(R11, (1u << 0) | (1u << (0x7FF1 - 0x7FF0)) | (1u << (0x7FF2 - 0x7FF0)));
                    a_.bt(R11, RCX);
                    a_.jcc(CC_B, no);
                    a_.add32_imm(RCX, 0x7FF0);
                } else {
                    a_.cmp32_imm(RCX, 0x7FF7); a_.jcc(CC_E, yes);
                    a_.cmp32_imm(RCX, 0x7FF0); a_.jcc(CC_E, no);
                    a_.cmp32_imm(RCX, 0x7FF3); a_.jcc(CC_E, yes);
                    a_.cmp32_imm(RCX, 0x7FF2); a_.jcc(CC_E, no);
                    a_.cmp32_imm(RCX, 0x7FF1); a_.jcc(CC_E, no);
                    a_.cmp32_imm(RCX, 0x7FF9); a_.jcc(CC_E, yes);
                }
                static const String::JitLayout* const tlay = tlay0;
                if (tlay && config().inline_truthy_str) {
                    if (str_first) {
                        a_.jmp(generic);
                        a_.bind(*str_first);
                    } else {
                        a_.cmp32_imm(RCX, kTopString);
                        a_.jcc(CC_NE, generic);
                    }
                    a_.mov(RCX, s);
                    a_.shl_imm(RCX, 16);
                    a_.shr_imm(RCX, 16);
                    a_.test8_mem_imm(mem(RCX, static_cast<int32_t>(tlay->cons_off)), tlay->cons_mask);
                    a_.jcc(CC_NE, generic);
                    a_.cmp_mem_imm(mem(RCX, static_cast<int32_t>(tlay->data_size_off)), 0);
                    a_.jcc(CC_E, no);
                    a_.jmp(yes);
                } else {
                    a_.jmp(generic);
                }
                a_.bind(finite);
                a_.mov(RCX, s);
                a_.add(RCX, RCX);
                a_.test(RCX, RCX);
                if (t.t == next_blk) a_.jcc(CC_E, no);
                else { a_.jcc(CC_NE, yes); goto_blk(t.f); }
                cold_.push_back([this, s, &generic, &yes, &no]() {
                    a_.bind(generic);
                    int32_t bytes;
                    save_live(bytes);
                    if (s != abi::A0) a_.mov(abi::A0, s);
                    call_c(reinterpret_cast<const void*>(&helper_truthy));
                    restore_live(bytes);
                    a_.test32(RAX, RAX);
                    a_.jcc(CC_NE, yes);
                    a_.jmp(no);
                });
                return;
            }
            if (cn.op == K::TruthyF) {
                // True unless zero or NaN: unordered (PF) is false, equal to zero (ZF) is false.
                const Xmm a = use_x(cn.a, XMM0);
                a_.xorpd(XMM1, XMM1);
                a_.ucomisd(a, XMM1);
                a_.jcc(CC_P, *blk_label_[t.f]);
                if (t.t == next_blk) a_.jcc(CC_E, *blk_label_[t.f]);
                else { a_.jcc(CC_NE, *blk_label_[t.t]); goto_blk(t.f); }
                return;
            }
            if (cn.op == K::IsNum) {
                // A number: not all ones in the exponent, or the boxed NaN or one of the infinities (0x7FF8, 0x7FFA, 0x7FFB in the top 16 bits), as IsNum's value.
                const Reg a = use_g(cn.a, RAX);
                Label& yes = t.t == next_blk ? new_label() : *blk_label_[t.t];
                a_.mov(RCX, a);
                a_.shr_imm(RCX, 52);
                a_.cmp32_imm(RCX, 0x7FF);
                a_.jcc(CC_NE, yes);
                a_.mov(RCX, a);
                a_.shr_imm(RCX, 48);
                a_.cmp32_imm(RCX, 0x7FF8);
                a_.jcc(CC_E, yes);
                a_.sub32_imm(RCX, 0x7FFA);
                a_.cmp32_imm(RCX, 1);
                a_.jcc(CC_BE, yes);
                if (t.t == next_blk) { a_.jmp(*blk_label_[t.f]); a_.bind(yes); }
                else goto_blk(t.f);
                return;
            }
            if (cn.op == K::IsFn) {
                // (isfn_consts: the method read is one of a few known words, and the ones that pass are these)
                std::vector<uint64_t> bits;
                isfn_consts(cn, bits);
                const Reg a = use_g(cn.a, RAX);
                for (uint64_t b : bits) {
                    a_.mov_imm64(RCX, b);
                    a_.cmp(a, RCX);
                    a_.jcc(CC_E, *blk_label_[t.t]);
                }
                if (t.f != next_blk) a_.jmp(*blk_label_[t.f]);
                return;
            }
            if (cn.op == K::IsNullish) {
                // undefined is 0x7FF0 in the top 16 bits, null 0x7FF1.
                const Reg a = use_g(cn.a, RAX);
                a_.mov(RCX, a);
                a_.shr_imm(RCX, 48);
                a_.sub32_imm(RCX, 0x7FF0);
                a_.cmp32_imm(RCX, 1);
                if (t.t == next_blk) { a_.jcc(CC_A, *blk_label_[t.f]); }
                else { a_.jcc(CC_BE, *blk_label_[t.t]); goto_blk(t.f); }
                return;
            }
            if (cn.op != K::CmpI) {
                // (ucomisd leaves "unordered" as ZF=CF=1: above and above-or-equal are false for a NaN, their inverses true.)
                const Xmm a = use_x(cn.a, XMM0);
                const Xmm b = use_x(cn.b, XMM1);
                const bool swap = cn.op == K::LtF || cn.op == K::LeF;
                const Cond yes = (cn.op == K::LtF || cn.op == K::GtF) ? CC_A : CC_AE;
                const Cond no = (cn.op == K::LtF || cn.op == K::GtF) ? CC_BE : CC_B;
                if (swap) a_.ucomisd(b, a); else a_.ucomisd(a, b);
                if (t.t == next_blk) { a_.jcc(no, *blk_label_[t.f]); }
                else { a_.jcc(yes, *blk_label_[t.t]); goto_blk(t.f); }
                return;
            }
#endif
            static const Cond cc[6] = {CC_L, CC_G, CC_LE, CC_GE, CC_E, CC_NE};
            static const Cond inv[6] = {CC_GE, CC_LE, CC_G, CC_L, CC_NE, CC_E};
            const Reg a = use_g(cn.a, RAX);
            if (g_.n[cn.b].op == K::ConstI32) a_.cmp32_imm(a, static_cast<int32_t>(g_.n[cn.b].imm));
            else a_.cmp32(a, use_g(cn.b, RCX));
            if (t.t == next_blk) { a_.jcc(inv[cn.aux], *blk_label_[t.f]); }
            else { a_.jcc(cc[cn.aux], *blk_label_[t.t]); goto_blk(t.f); }
            return;
        }
        if (g_.n[t.cond].op == K::ConstBool) {               // (the other way is never taken)
            goto_blk(g_.n[t.cond].imm ? t.t : t.f);
            return;
        }
        const Reg c = use_g(t.cond, RAX);
        a_.test32(c, c);
        if (t.t == next_blk) { a_.jcc(CC_E, *blk_label_[t.f]); }
        else { a_.jcc(CC_NE, *blk_label_[t.t]); goto_blk(t.f); }
        return;
    }
    case T::Return: {
        const Reg v = use_g(t.cond, RAX);
#ifdef QUANTA_NATIVE_SLIM
        if (native_) {
            // A native unit hands its value back in rax at once: no status, no accumulator.
            if (v != RAX) a_.mov(RAX, v);
            a_.jmp(*native_restore_);
            return;
        }
#endif
        a_.mov_store(mem(RBX, static_cast<int32_t>(kOffAcc)), v);
        a_.xor32(RAX, RAX);
        a_.jmp(epilogue_);
        return;
    }
    case T::StepBranch: {
        const Reg s = use_g(t.cond, RAX);
        a_.mov32(RAX, s);
        a_.cmp32_imm(RAX, static_cast<int32_t>(t.tpc));
        a_.jcc(CC_E, *blk_label_[t.t]);
        a_.cmp32_imm(RAX, static_cast<int32_t>(t.fpc));
        if (t.f == next_blk) a_.jcc(CC_NE, step_exit_);
        else { a_.jcc(CC_E, *blk_label_[t.f]); a_.jmp(step_exit_); }
        return;
    }
    case T::Exit:
        a_.jmp(step_exit_);
        return;
    case T::Bail:
        a_.mov_store32_imm(mem(RBX, static_cast<int32_t>(kOffPc)), t.tpc);
        a_.mov_store32_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, bail_exit))), 1);
        a_.mov_imm32(RAX, 2);
        a_.jmp(epilogue_);
        return;
    default:
        why_ = "block without a terminator";
        return;
    }
}

// The entry another unit's generated code calls (K::CallFn through a native thunk). C ABI like helper_call_fn: A0 the caller's frame, A1 the callee, A2 the receiver,
// A3 the arguments. The unit's prologue, then the frame this call runs on is made in the native frame from the thunk's template, the registers of the thunk (the callee,
// the receiver, the arguments) are written, and control goes to the unit's entry for pc 0. The value comes back in rax (the tail below), or one of the sentinels of helper_call_fn.
inline void Emitter::emit_native_entry() {
#ifdef QUANTA_NATIVE_SLIM
    // Two doors into the same code. The one generated code calls keeps only the two registers the unit itself depends on (the allocator's are the caller's to save, and the
    // call site does for the values that live across it); the one C++ calls (the helper) keeps every callee-saved register, as a C function must.
    Label& common = new_label();
    native_slim_off_ = static_cast<uint32_t>(a_.size());
    a_.push(RBX); a_.push(R14);
    a_.mov_imm32(R11, 1);
    a_.jmp(common);
    native_entry_off_ = static_cast<uint32_t>(a_.size());
    a_.push(RBP); a_.push(RBX); a_.push(R12); a_.push(R13); a_.push(R14); a_.push(R15);
    a_.mov_imm32(R11, 2);
    a_.bind(common);
#else
    native_entry_off_ = static_cast<uint32_t>(a_.size());
    native_slim_off_ = native_entry_off_;
#ifdef QUANTA_JIT_ARCH_A64
    a_.enter_frame();
#else
    a_.push(RBP); a_.push(RBX); a_.push(R12); a_.push(R13); a_.push(R14); a_.push(R15);
    if (abi::kPreservesRdiRsi) { a_.push(RDI); a_.push(RSI); }
#endif
    a_.mov_imm32(R11, 2);
#endif
    if (frame_bytes_) a_.sub_imm(RSP, frame_bytes_);
#ifdef QUANTA_JIT_WIN64
    for (int i = 0; i < 10; i++) a_.movups_store(mem(RSP, xmm_save_off_ + 16 * i), static_cast<Xmm>(6 + i));
#endif
    a_.mov(R12, abi::A0);          // the caller's frame
    a_.mov(R13, abi::A1);          // the callee
    a_.mov(R15, abi::A2);          // the receiver
    a_.mov(RBP, abi::A3);          // the arguments
    const int32_t frame_rel = native_off_;
    const int32_t ci_rel = frame_rel + static_cast<int32_t>((sizeof(VM::Frame) + 15) & ~size_t(15));
    const int32_t saves_rel = ci_rel + 16;
    const int32_t resolved_rel = saves_rel + 8 * 64;
    const int32_t bank_rel = resolved_rel + 8 * 8;
    a_.lea(RBX, mem(RSP, frame_rel));
    // Only what generated code and the helpers it calls read is stored now; the rest of the frame is made by native_frame_complete when a deoptimization or an exception
    // needs the interpreter to have one.
    a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(native_->tmpl->chunk));
    a_.mov_store(mem(RBX, static_cast<int32_t>(FrameOff::chunk)), RAX);
    a_.mov_load(RAX, mem(R12, static_cast<int32_t>(kOffCtx)));
    a_.mov_store(mem(RBX, static_cast<int32_t>(kOffCtx)), RAX);
    a_.xor32(RAX, RAX);
    a_.mov_store(mem(RBX, static_cast<int32_t>(kOffCallInfo)), RAX);       // (the thunk has no scope of its own: the context's is the one)
    a_.mov_store8_imm(mem(RBX, static_cast<int32_t>(FrameOff::feedback_rooted)), 1);
    // The registers: the callee, the receiver, the arguments.
    a_.lea(RCX, mem(RBX, bank_rel - frame_rel));
    a_.mov_store(mem(RBX, static_cast<int32_t>(kOffRegs)), RCX);
    a_.mov_store(mem(RCX, 0), R13);
    a_.mov_store(mem(RCX, 8), R15);
    for (uint32_t i = 0; i < native_->argc; i++) {
        a_.mov_load(RDX, mem(RBP, static_cast<int32_t>(8 * i)));
        a_.mov_store(mem(RCX, static_cast<int32_t>(16 + 8 * i)), RDX);
    }
    // The caller of the call (for what the interpreter finishes of it), and the frame is the base of its own activation: stackless frames made under it (by the helpers it
    // calls, or by the interpreter after a deoptimization) link to it, and nothing of the caller's activation is touched.
    a_.mov_store(mem(RBX, static_cast<int32_t>(FrameOff::caller)), R12);
    a_.mov_store(mem(RBX, static_cast<int32_t>(FrameOff::base)), RBX);
    a_.xor32(RAX, RAX);
    a_.mov_store(mem(RBX, static_cast<int32_t>(FrameOff::active)), RAX);
    a_.mov_store8(mem(RBX, static_cast<int32_t>(FrameOff::native_entered)), R11);
    a_.lea(R12, mem(RBX, bank_rel - frame_rel));       // (the registers of the unit: the bank)
    a_.mov_imm64(R14, reinterpret_cast<uint64_t>(native_->rt));
    a_.sub32_mem_imm(mem(R14, static_cast<int32_t>(offsetof(JitRt, native_runs))), -1);
    for (int32_t blk : order_)
        if (g_.b[blk].synthetic && g_.b[blk].osr_pc == 0) { a_.jmp(*blk_label_[blk]); return; }
    why_ = "no entry for pc 0";
}

// What a unit entered through its native entry does at the end: the value (or an exception pending, or a finish the interpreter has to do) goes to the native caller.
inline void Emitter::emit_native_tail(Label& restore_full) {
#ifdef QUANTA_NATIVE_SLIM
    Label& restore = *native_restore_;
    Label& restore_slim = new_label();
#else
    Label& restore = restore_full;
#endif
    Label& cold = new_label();
    Label& unlink = new_label();
    a_.test(RAX, RAX);                        // kStatusFinished
    a_.jcc(CC_NE, cold);
    a_.mov_load(RAX, mem(RBX, static_cast<int32_t>(kOffAcc)));
    a_.bind(unlink);
    a_.jmp(restore);
    a_.bind(cold);
    Label& threw = new_label();
    a_.cmp_imm(RAX, static_cast<int32_t>(kStatusThrew));
    a_.jcc(CC_E, threw);
    a_.mov(abi::A0, RBX);
    a_.mov(abi::A1, RAX);
    a_.mov(abi::A2, R14);                      // (which unit it is: a thunk can have been built again while this activation of the old one ran)
    call_c(reinterpret_cast<const void*>(&native_exit));
    a_.jmp(restore);                           // (native_exit has unlinked the frame itself)
    a_.bind(threw);
    a_.mov_imm64(RAX, ~0ull);                  // helper_call_fn's "threw"
    a_.jmp(unlink);
#ifdef QUANTA_NATIVE_SLIM
    a_.bind(restore);
    a_.cmp8_mem_imm(mem(RBX, static_cast<int32_t>(FrameOff::native_entered)), 1);
    a_.jcc(CC_NE, restore_full);
    a_.bind(restore_slim);
    if (frame_bytes_) a_.add_imm(RSP, frame_bytes_);
    a_.pop(R14); a_.pop(RBX);
    a_.ret();
#endif
}

inline bool Emitter::emit(std::vector<uint8_t>& out, std::vector<std::pair<uint32_t, uint32_t>>& entries) {
    if (!allocate()) return false;
    compute_fusion();
    blk_label_.assign(g_.b.size(), nullptr);
    state_label_.assign(g_.states.size(), nullptr);
    for (int32_t blk : order_) blk_label_[blk] = &new_label();
#ifdef QUANTA_NATIVE_SLIM
    if (native_) native_restore_ = &new_label();
#endif

    mark("prologue");
    // Prologue: the entry address arrives in the third argument register.
#ifdef QUANTA_JIT_ARCH_A64
    a_.enter_frame();
#else
    a_.push(RBP); a_.push(RBX); a_.push(R12); a_.push(R13); a_.push(R14); a_.push(R15);
    if (abi::kPreservesRdiRsi) { a_.push(RDI); a_.push(RSI); }
#endif
    if (frame_bytes_) a_.sub_imm(RSP, frame_bytes_);
#ifdef QUANTA_JIT_WIN64
    for (int i = 0; i < 10; i++) a_.movups_store(mem(RSP, xmm_save_off_ + 16 * i), static_cast<Xmm>(6 + i));
#endif
    a_.mov(RBX, abi::A0);
    a_.mov(R14, abi::A1);
    if (native_) a_.mov_load(R12, mem(RBX, static_cast<int32_t>(kOffRegs)));
    a_.jmp_reg(abi::A2);

    compute_fresh_stores();
    compute_fault_pairs();
    compute_proto_by_shape();      // (after compute_fault_pairs: a shape guard whose flag test the prototype check makes is left alone)
    for (size_t i = 0; i < order_.size() && !why_; i++) {
        const int32_t blk = order_[i];
        cur_blk_ = blk;
        a_.bind(*blk_label_[blk]);
        if (g_.b[blk].synthetic && g_.b[blk].osr_pc >= 0)
            entries.push_back({static_cast<uint32_t>(g_.b[blk].osr_pc), static_cast<uint32_t>(a_.size())});
        if (!config().bin_dir.empty()) code_fmap_.push_back({static_cast<uint32_t>(a_.size()), g_.b[blk].func});
        for (int32_t id : g_.b[blk].nodes) {
            if (g_.n[id].dead) continue;
            if (id == fused_cmp_[blk] || id == fused_not_[blk]) continue;
            switch (g_.n[id].op) {
            case K::FrameOp:
            case K::CallFn: case K::Rt: case K::CallNative: case K::NewLiteral: case K::NewArray: case K::NewArrayConst: case K::DefineElem: case K::NewObject: case K::NewEnv: case K::NewClosure: case K::NewBlockEnv: case K::AdvanceEnv: case K::IterElem: case K::CheckIterArray: case K::LoadEnvName: case K::InitEnvName: case K::StoreEnvName:
                cur_ls_ = live_across(id);
                // (A native entry does not keep the allocator's registers: the call site keeps the ones that live across it.)
                cur_ls_.callee_saved = g_.n[id].op == K::CallFn;
                break;
            default:
                cur_ls_ = LiveSet();
                break;
            }
            if (code_map_on_ && (g_.n[id].op == K::Rt || g_.n[id].op == K::LoadEnv || g_.n[id].op == K::StoreEnv || g_.n[id].op == K::EqTag || g_.n[id].op == K::NeTag)) {
                // (The generic operation's kind and operator in the map: QUANTA_OPT_BIN, QUANTA_OPT_LOG. An environment access says where its scope comes from
                // (r the frame's, f a function's or a scope node's), its hops and what knows the key; a tagged comparison its kind.)
                static std::set<std::string> rt_names;
                char nm[64];
                const Node& nn = g_.n[id];
                if (nn.op == K::Rt) std::snprintf(nm, sizeof nm, "Rt:%u:%u", static_cast<unsigned>(nn.aux), static_cast<unsigned>(nn.imm & 0xFF));
                else if (nn.op == K::EqTag || nn.op == K::NeTag) std::snprintf(nm, sizeof nm, "%s:%u", kname(nn.op), static_cast<unsigned>(nn.aux));
                else {
                    const int32_t eo = nn.op == K::StoreEnv ? nn.b : nn.a;
                    std::snprintf(nm, sizeof nm, "%s:%s:%u:%s%s", kname(nn.op), eo >= 0 ? "f" : "r", static_cast<unsigned>((nn.aux >> 8) & 0xFF),
                                  eo >= 0 ? kname(g_.n[eo].op) : "-", (nn.aux & 0x40000) ? ":lay" : "");
                }
                static std::mutex rt_names_mu;
                std::lock_guard<std::mutex> lock(rt_names_mu);
                mark(rt_names.insert(nm).first->c_str());
            } else mark(kname(g_.n[id].op));
            cur_pos_ = pos_[id];
            cold_mask_ = config().cold_live ? node_cold_mask(id) : 0;
            emit_node(id);
            cold_mask_ = 0;      // (what is emitted outside a node's own code keeps every register)
            if (why_) break;
            if (id < static_cast<int32_t>(split_slot_.size()) && split_slot_[id] >= 0) {
                // (A split value is kept in its slot as well, for the frame states that need it after its register is given to another.)
                const Loc& sl = loc_[id];
                if (sl.kind == kGpr) a_.mov_store(mem(RSP, split_slot_[id] * 8), static_cast<Reg>(sl.reg));
                else if (sl.kind == kXmm) a_.movsd_store(mem(RSP, split_slot_[id] * 8), static_cast<Xmm>(sl.reg));
            }
        }
        if (why_) break;
        mark("term/phi-moves");
        cur_pos_ = bend_[blk];
        emit_term(blk, i);
    }
    if (why_) return false;

    // Shared tails.
    a_.bind(step_exit_);       // eax = a Step's result that was not the fall-through
    {
        Label& finished = new_label();
        Label& rethrow = new_label();
        Label& bail = new_label();
        a_.cmp32_imm(RAX, kStepFinished);
        a_.jcc(CC_E, finished);
        a_.cmp32_imm(RAX, kStepRethrow);
        a_.jcc(CC_E, rethrow);
        a_.cmp32_imm(RAX, kStepBail);
        a_.jcc(CC_E, bail);
        a_.mov_store32(mem(RBX, static_cast<int32_t>(kOffPc)), RAX);   // continue at that pc in the interpreter
        a_.bind(bail);
        a_.mov_imm32(RAX, 2);
        a_.jmp(epilogue_);
        a_.bind(finished);
        if (native_) a_.mov_imm32(RAX, static_cast<uint32_t>(kStatusThrew)); else a_.xor32(RAX, RAX);      // (a native unit has no step: the exit means a call left an exception pending)
        a_.jmp(epilogue_);
        a_.bind(rethrow);
        a_.mov_imm32(RAX, 1);
        a_.jmp(epilogue_);
    }
    mark("cold:slow paths+guard exits");
    cur_pos_ = INT32_MAX;      // (a split value is read from its slot here)
    in_cold_flush_ = true;
    for (size_t i = 0; i < cold_.size(); i++) {
        if (code_map_on_) mark(cold_kname(cold_.ops[i]));
        // (copied out: the piece may append more, which can move the list's storage)
        std::function<void()> piece = cold_[i];
        cold_mask_ = cold_.masks[i];
        piece();
    }
    in_cold_flush_ = false;
    cold_mask_ = 0;
    mark("cold:shared exits");
    emit_shared_exits();
#ifndef QUANTA_JIT_ARCH_A64
    if (num_stub_) { mark("cold:num stub"); emit_num_stub(); }
    if (i32_stub_) { mark("cold:i32 stub"); emit_i32_stub(); }
#endif
    mark("cold:deopt stubs");
    for (size_t s = 0; s < state_label_.size(); s++) {
        if (!state_label_[s]) continue;
        a_.bind(*state_label_[s]);
        emit_deopt_stub(static_cast<int32_t>(s));
    }
    emit_deopt_routine();
    if (why_) return false;
    mark("native entry");
    if (native_) emit_native_entry();
    if (why_) return false;
    mark("epilogue");
    a_.bind(epilogue_);
    Label& restore = new_label();
    if (native_) {
        a_.cmp8_mem_imm(mem(RBX, static_cast<int32_t>(FrameOff::native_entered)), 0);
        a_.jcc(CC_E, restore);
        emit_native_tail(restore);
    }
    a_.bind(restore);
#ifdef QUANTA_JIT_WIN64
    for (int i = 0; i < 10; i++) a_.movups_load(static_cast<Xmm>(6 + i), mem(RSP, xmm_save_off_ + 16 * i));
#endif
    if (frame_bytes_) a_.add_imm(RSP, frame_bytes_);
#ifdef QUANTA_JIT_ARCH_A64
    a_.leave_frame();
    if (a_.failed()) return fail("branch out of range");
#else
    if (abi::kPreservesRdiRsi) { a_.pop(RSI); a_.pop(RDI); }
    a_.pop(R15); a_.pop(R14); a_.pop(R13); a_.pop(R12); a_.pop(RBX); a_.pop(RBP);
    a_.ret();
    if (config().forward_jumps) a_.forward_jumps();
#endif
    out = std::move(a_.buf);
    return true;
}

#endif  // QUANTA_OPT_BACKEND

// ===========================================================================
// Configuration and entry points
// ===========================================================================

inline void dump_chunk(const BytecodeChunk& chunk, uint32_t pc) {
    static std::unordered_set<const BytecodeChunk*> seen;
    if (!seen.insert(&chunk).second) return;
    Graph g;
    g.chunk = &chunk;
    Builder b(g);
    if (!b.build({pc}, config().max_insns)) {
        std::fprintf(stderr, "[opt] chunk %p refused: %s\n", static_cast<const void*>(&chunk), g.why ? g.why : "?");
        return;
    }
    std::fprintf(stderr, "[opt] chunk %p (%u bytes of bytecode), offer at pc %u\n", static_cast<const void*>(&chunk),
                 static_cast<unsigned>(chunk.code.size()), pc);
    dump(g, stderr);
}


inline bool has_calls(const BytecodeChunk& chunk) {
    for (uint32_t pc = 0; pc < chunk.code.size();) {
        if (chunk.code[pc] >= static_cast<uint8_t>(Op::kCount)) return false;
        const Op op = static_cast<Op>(chunk.code[pc]);
        if (op == Op::Call || op == Op::CallResolved || op == Op::Construct || op == Op::CallViaFunctionCall || op == Op::CallViaFunctionApply) return true;
        pc += 1 + static_cast<uint32_t>(op_operand_bytes(op));
    }
    return false;
}

inline std::vector<JitRt*>& all_rts() { static std::vector<JitRt*> v; return v; }
inline std::map<std::tuple<const BytecodeChunk*, uint32_t, uint32_t>, uint64_t>& exit_tally() { static std::map<std::tuple<const BytecodeChunk*, uint32_t, uint32_t>, uint64_t> m; return m; }

inline void print_unit_stats() {
    if (!config().log) return;
    {
        std::vector<std::pair<uint64_t, std::tuple<const BytecodeChunk*, uint32_t, uint32_t>>> v;
        for (auto& [k, n] : exit_tally()) v.push_back({n, k});
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 25; i++)
            std::fprintf(stderr, "[opt-exit] %8llu chunk=%p status=%u resume_pc=%u op=%s\n", static_cast<unsigned long long>(v[i].first), static_cast<const void*>(std::get<0>(v[i].second)), std::get<1>(v[i].second), std::get<2>(v[i].second),
                         std::get<2>(v[i].second) < std::get<0>(v[i].second)->code.size() ? op_name(static_cast<Op>(std::get<0>(v[i].second)->code[std::get<2>(v[i].second)])) : "?");
    }
    for (JitRt* rt : all_rts())
        std::fprintf(stderr, "[opt] unit pc %u: %llu runs, %llu exits, %llu cycles inside\n", rt->opt_pc, (unsigned long long)rt->opt_runs, (unsigned long long)rt->opt_exits, (unsigned long long)rt->opt_cycles);
}

// A JitCode a chunk gets for the optimizing tier when the baseline JIT has none (it was refused or is
// off): stepping needs a private copy of the bytecode with a stop byte behind it and a table of the
// places a step may stop at.
inline JitCode* ensure_jitcode(const BytecodeChunk& chunk) {
    if (chunk.jit) return chunk.jit.get();
    std::unique_ptr<JitCode, JitCodeDeleter> jc(new JitCode());
    const uint32_t size = static_cast<uint32_t>(chunk.code.size());
    jc->code_size = size;
    jc->code_copy.assign(chunk.code.data(), chunk.code.data() + size);
    jc->code_copy.push_back(kHaltOp);
    jc->native_off.assign(size, 0);
    for (uint32_t pc = 0; pc < size;) {
        jc->native_off[pc] = 1;
        pc += 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(chunk.code[pc])));
    }
    // A step in a try region may end at the handler: the places it stops at include the handlers, as the baseline JIT's own table says.
    jc->has_handlers = chunk.handlers && !chunk.handlers->empty();
    if (chunk.handlers) {
        for (const HandlerEntry& h : *chunk.handlers) {
            bool seen = false;
            for (uint32_t p : jc->handler_pcs) seen |= (p == h.handler_pc);
            if (!seen && jc->handler_pcs.size() < 8) jc->handler_pcs.push_back(h.handler_pc);
        }
    }
    jc->owner_thread = &g_thread_marker;
    chunk.jit = std::move(jc);
    return chunk.jit.get();
}

// Whether a function's unit only reads: it stores nothing but to the frame's own registers, calls nothing, allocates nothing, loops nowhere, and a guard that
// fails leaves it before anything was done (so the ordinary call can do the whole call again). Such a unit can run on a frame the caller never made
// (Jit.inc: unit_leaf_call); `regs` is the number of registers that frame needs.
inline bool leaf_graph(const Graph& g, uint8_t& regs) {
    if (!g.fn_entry || !g.chunk || g.chunk->register_count > 16 || g.chunk->parameter_count > 16) return false;
    for (int32_t blk : g.rpo) {
        const Block& B = g.b[blk];
        if (B.term.kind == T::StepBranch || B.loop_header) return false;
        for (int32_t id : B.nodes) {
            const Node& nd = g.n[id];
            if (nd.dead) continue;
            switch (nd.op) {
            case K::ConstTagged: case K::ConstF64: case K::ConstBool: case K::ConstI32: case K::LoadReg: case K::LoadAcc: case K::Phi:
            case K::ToNum: case K::ToTagged: case K::ToBool: case K::CheckNum: case K::BoxF64: case K::BoxBool: case K::ToI32: case K::I32ToF64: case K::U32ToF64:
            case K::AddF: case K::SubF: case K::MulF: case K::DivF: case K::NegF: case K::ModF: case K::AndI: case K::OrI: case K::XorI: case K::ShlI: case K::SarI:
            case K::ShrI: case K::NotI: case K::LtF: case K::GtF: case K::LeF: case K::GeF: case K::EqF: case K::NeF: case K::EqTag: case K::NeTag: case K::NotBool:
            case K::Truthy: case K::TruthyF: case K::NotTdz: case K::StoreReg: case K::StoreAcc: case K::CheckObj: case K::CheckShape: case K::LoadSlot: case K::LoadBfly:
            case K::CheckDense: case K::ToIndex: case K::LoadElem: case K::ArrayLen: case K::LoadThis: case K::NonNegI32: case K::CheckFn: case K::CheckProto:
            case K::CheckEpoch: case K::LoadHolder: case K::LoadPoly: case K::LoadProtoPoly: case K::CheckNotNullish: case K::IsFn: case K::IsNum: case K::Trap: case K::CheckBits: case K::CheckKey: case K::MathF: case K::RawF64: case K::TruncKey:
            case K::IsNullish: case K::LoadTyped: case K::AddI: case K::SubI: case K::MulI: case K::CheckI32: case K::CmpI: case K::CheckTyped: case K::TypedData: case K::EnvHop: case K::FnEnv: case K::CheckEnvLayout: case K::RootEnv:
                break;
            default:
                return false;
            }
        }
    }
    regs = static_cast<uint8_t>(std::max<uint32_t>(g.chunk->register_count, g.chunk->parameter_count));
    return true;
}

#ifdef QUANTA_OPT_BACKEND
// Builds, allocates and emits. On success the chunk's JitCode has its optimized entry points.
// ---- compiles, and the compile thread ----
// A compile has a front half that reads what the JS thread goes on changing (the frame it was asked from, the caches the interpreter fills, the heap) and runs
// there: Builder::build. The back half -- the passes of finalize() and the emitter -- reads only the graph, the bytecode, and objects the graph names (kept alive
// by the job's roots, and not freed while the job runs: the collector waits for it, see compile_quiesce). With QUANTA_OPT_CONCURRENT (on by default) it runs on a
// thread of its own while the JS thread goes on interpreting, and the unit is installed at the next offer of the same chunk and pc (compile_poll).
struct CompileJob {
    enum Result : int { kOk = 0, kRefused, kRetry, kCodegen };
    std::unique_ptr<Graph> g;
    std::unique_ptr<Builder> b;
    std::set<Builder::Site> no_inline;
    int attempt = 0;
    bool deferred = false;              // build() left finalize() to the back half
    Avoid avoid;                        // (deferred) the chunk's Avoid as it was when the graph was built
    const BytecodeChunk* chunk = nullptr;
    uint32_t pc = 0;
    bool native = false;
    Emitter::NativeInfo ninfo;
    std::unique_ptr<JitCode::OptUnit> made;     // (deferred) the unit the code is made for: ninfo.rt is its rt
    Function* owner = nullptr;          // the function of the frame the compile was asked from
    bool has_peek = false;
    std::vector<Value> held;            // what the graph names that only it may keep alive until the unit is installed
    std::unique_ptr<ValueVectorRoot> root;
    std::unique_ptr<Emitter> em;
    std::vector<uint8_t> bytes;
    std::vector<std::pair<uint32_t, uint32_t>> entries;
    Result result = kRefused;
    std::atomic<int> state{0};          // 0 queued, 1 running, 2 done
    std::atomic<int>* inflight = nullptr;
    std::chrono::steady_clock::time_point t0;
    double back_ms = 0;
};

inline void Graph::capture_thread() {
    tv.realm = &g_current_realm;
    tv.live_engines = &Engine::live_heaps_;     // (each site that reads it checks the realm too: only another heap is a reason to leave)
    tv.desc_epoch = JitObjectLayout::descriptor_epoch_addr();
    tv.proto_epoch = JitObjectLayout::proto_epoch_addr();
    tv.const_epoch = Object::const_epoch_addr();
    tv.const_slots = Object::const_slot_table();
    tv.call_entry = compiled_call_entry();
    tv.call_scan = compiled_call_scan();
    tv.sweep_gen = &Collector::sweep_generation_;
    tv.heap_active = Heap::active_addr();
    String::jit_single_cells(tv.char_owner, tv.char_cells, tv.unit_owner, tv.unit_cells);
    Object::chain_memo_addresses(tv.chain_head, tv.chain_epoch, tv.chain_answer);
    Heap::jit_alloc_base(tv.alloc);
    max_helper_calls = config().max_helper_calls;
    unit_callee = chunk && chunk->unit_callee;
}

inline thread_local bool g_budget_pending = false;     // the last compile was turned down for the code budget only: the chunk is offered again later
inline thread_local bool g_compile_pending = false;    // the last offer found (or left) the chunk's compile running on the compile thread: offer it again soon

// Whether a compile may start now (the bisecting limits, the code budgets).
inline bool compile_admit(const BytecodeChunk& chunk, uint32_t pc, bool native) {
    {
        const uint32_t ordinal = config().seen++;
        if (config().log) std::fprintf(stderr, "[opt] compile ordinal %u: chunk %p pc %u (%zu bytes of bytecode)%s\n", ordinal, static_cast<const void*>(&chunk), pc, chunk.code.size(), native ? " [native thunk]" : "");
        if (ordinal < config().skip || ordinal - config().skip >= config().limit) return false;
    }
    // The code the units alive now add up to is held to the budget (what dies with its chunk is given back). A function that keeps being offered to the tier past it is hot, and
    // the code that is alive may be that of a part of the program that has finished: after kBudgetOffers offers of one chunk the budget grows by a step (up to a ceiling), and the
    // offers before are turned down without the chunk being given up on (budget_pending: the caller offers it again).
    g_budget_pending = false;
    // What the tier makes in all is held to the budget too, plus a few megabytes a second after the first seconds of the process: units that deoptimize are made again and again, and
    // the memory that makes costs does not come back with the code (the code freed, the process stays as large as the work made it).
    static const auto g_first_compile = std::chrono::steady_clock::now();
    {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_first_compile).count();
        const size_t allowed = config().code_budget + (secs > config().code_grace ? static_cast<size_t>((secs - config().code_grace) * static_cast<double>(config().code_rate)) : 0);
        // A chunk that keeps being offered once the allowance is spent is hot now (a function whose unit died, which the program goes on calling): after
        // made_offers offers the allowance grows by a step for it, up to code_extra_max in all, instead of leaving it to the interpreter until time grows it.
        static thread_local size_t g_made_extra = 0;
        static thread_local std::unordered_map<const BytecodeChunk*, uint32_t> g_made_offers;
        if (g_cfg.opt_made_bytes >= allowed + g_made_extra && config().made_offers) {
            uint32_t& offers = g_made_offers[&chunk];
            if (++offers >= config().made_offers && g_made_extra + config().code_step <= config().code_extra_max) {
                offers = 0;
                g_made_extra = g_cfg.opt_made_bytes - allowed + config().code_step;
                if (config().log) std::fprintf(stderr, "[opt] code made grows to %zu bytes (chunk %p is hot)\n", allowed + g_made_extra, static_cast<const void*>(&chunk));
            }
        }
        if (g_cfg.opt_made_bytes >= allowed + g_made_extra) { if (config().log) std::fprintf(stderr, "[opt] refused (code made): %zu bytes made, %zu allowed, chunk %p pc %u\n", g_cfg.opt_made_bytes, allowed + g_made_extra, static_cast<const void*>(&chunk), pc); g_budget_pending = true; return false; }   // (the allowance grows with time: not a verdict on the chunk)
    }
    static thread_local size_t g_budget_extra = 0;
    static thread_local std::unordered_map<const BytecodeChunk*, uint32_t> g_budget_offers;
    if (g_cfg.opt_live_bytes >= config().code_budget + g_budget_extra && config().reclaim) opt_reclaim();
    if (g_cfg.opt_live_bytes >= config().code_budget + g_budget_extra) {
        uint32_t& offers = g_budget_offers[&chunk];
        if (offers < config().budget_offers) {
            offers++;
            g_budget_pending = true;
            return false;
        }
        static const auto first_compile = std::chrono::steady_clock::now();
        const bool young = std::chrono::duration<double>(std::chrono::steady_clock::now() - first_compile).count() < config().code_grace;
        if (young || g_budget_extra + config().code_step > config().code_extra_max) {
            if (config().log) std::fprintf(stderr, "[opt] refused (code budget): %zu bytes alive, %zu allowed\n", g_cfg.opt_live_bytes, config().code_budget + g_budget_extra);
            return false;
        }
        g_budget_extra += config().code_step;
        offers = 0;
        if (config().log) std::fprintf(stderr, "[opt] code budget grows to %zu bytes (chunk %p is hot)\n", config().code_budget + g_budget_extra, static_cast<const void*>(&chunk));
    }
    return true;
}

// The front half: the graph, built on this thread (retrying without a call site that turns out to need a step). False when refused (logged).
inline bool compile_build(CompileJob& j, const Frame* peek, bool defer) {
    for (;; j.attempt++) {
        j.b.reset();
        j.g = std::make_unique<Graph>();
        Graph& g = *j.g;
        g.chunk = j.chunk;
        g.frame = peek;
        if (peek) g.snapshot_entry(*peek);
        g.entry_pc = j.pc;
        g.fn_entry = j.pc == 0;
        g.native_thunk = j.native;
        g.capture_thread();
        j.b = std::make_unique<Builder>(g, &j.no_inline);
        if (defer) j.b->defer_finalize();
        j.deferred = defer;
        if (j.b->build({j.pc}, config().max_insns)) return true;
        if (g.failed_site.first && j.attempt < 8) {
            if (config().log) std::fprintf(stderr, "[opt] not inlining the call at pc %u of chunk %p: %s\n", g.failed_site.second, static_cast<const void*>(g.failed_site.first), g.why ? g.why : "?");
            j.no_inline.insert(g.failed_site);
            // (and the chunk keeps it: its next build, after a unit of it has died, would find the same site and build everything again before it)
            if (config().keep_no_inline) deopt_feedback(*j.chunk).no_inline.insert(g.failed_site);
            continue;
        }
        if (g.too_small) j.chunk->entry_too_small = true;
        if (config().log) std::fprintf(stderr, "[opt] refused (%s): %u bytes of bytecode at pc %u chunk=%p\n", g.why ? g.why : "?", static_cast<unsigned>(j.chunk->code.size()), j.pc, static_cast<const void*>(j.chunk));
        return false;
    }
}

// The back half: finalize() (when the build left it) and the code. Reads nothing the JS thread changes.
inline void compile_back(CompileJob& j) {
    const auto t0 = std::chrono::steady_clock::now();
    Graph& g = *j.g;
    j.result = CompileJob::kOk;
    if (j.deferred && !j.b->finish()) j.result = g.failed_site.first && j.attempt < 8 ? CompileJob::kRetry : CompileJob::kRefused;
    if (j.result == CompileJob::kOk) {
        if (config().dump) dump(g, stderr);
        j.em = std::make_unique<Emitter>(g);
        j.em->set_native(j.native ? &j.ninfo : nullptr);
        if (!j.em->emit(j.bytes, j.entries)) j.result = CompileJob::kCodegen;
    }
    j.back_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// What a back half that did not make code says (logged); the chunk learns that it is too small to enter.
inline void compile_refused(CompileJob& j) {
    Graph& g = *j.g;
    if (j.result == CompileJob::kCodegen) {
        if (config().log) std::fprintf(stderr, "[opt] refused in codegen (%s): %u bytes of bytecode at pc %u chunk=%p\n", j.em && j.em->why() ? j.em->why() : "?", static_cast<unsigned>(j.chunk->code.size()), j.pc, static_cast<const void*>(j.chunk));
        return;
    }
    if (g.too_small) j.chunk->entry_too_small = true;
    if (config().log) std::fprintf(stderr, "[opt] refused (%s): %u bytes of bytecode at pc %u chunk=%p\n", g.why ? g.why : "?", static_cast<unsigned>(j.chunk->code.size()), j.pc, static_cast<const void*>(j.chunk));
}

// The code made into a unit (on the JS thread).
inline bool compile_install(CompileJob& j, JitCode::OptUnit& unit) {
    Graph& g = *j.g;
    std::vector<uint8_t>& bytes = j.bytes;
    std::vector<std::pair<uint32_t, uint32_t>>& entries = j.entries;
    const uint32_t pc = j.pc;
    if (config().log && bytes.size() > 100000) {
        const auto& cm = j.em->code_map();
        for (size_t k = 0; k < cm.size(); k++) std::fprintf(stderr, "[opt]   section %-32s %8u bytes\n", cm[k].second, (k + 1 < cm.size() ? cm[k + 1].first : static_cast<uint32_t>(bytes.size())) - cm[k].first);
        std::fprintf(stderr, "[opt]   states %zu nodes %zu blocks %zu\n", g.states.size(), g.n.size(), g.b.size());
    }
    void* mem = nullptr;
    size_t size = 0;
    uint8_t* start = nullptr;
    // An epoch check compiled to a no-op whose epoch has moved since the build is a jump already.
    const std::vector<FaultSiteOut> fsites = j.em->fault_sites();
    std::vector<EpochSiteOut> esites = j.em->epoch_sites();
    for (auto it = esites.begin(); it != esites.end();) {
        if (!epoch_site_holds(it->kind, it->expect)) { epoch_site_jump(bytes.data() + it->off, it->off, it->target); it = esites.erase(it); }
        else ++it;
    }
    if (!alloc_exec(bytes, mem, size, start)) return false;
    epoch_sites_add(mem, start, esites);
    fault_sites_add(mem, start, fsites);
    if (perfmap::enabled()) {
        const Function* owner = j.owner;
        // (A native thunk is named for the callee it stands for.)
        const BytecodeChunk* named = j.chunk;
        if (j.native && g.funcs.size() > 1 && g.funcs[1].fnp) { owner = g.funcs[1].fnp; if (g.funcs[1].chunk) named = g.funcs[1].chunk; }
        perfmap::note(start, bytes.size(), j.native ? "opt-native" : "opt", owner ? owner->get_name().c_str() : (j.has_peek ? "(top level)" : nullptr), named, pc);
    }
    g_cfg.opt_live_bytes += size;
    g_cfg.opt_made_bytes += size;
    unit.deopt = j.em->take_deopt_table();
    unit.rt->deopt = unit.deopt.get();
    unit.mem = mem;
    unit.mem_size = size;
    unit.code_bytes = bytes.size();
    unit.base = start;
    unit.entry = reinterpret_cast<decltype(unit.entry)>(start);
    if (j.native) { unit.native_off = j.em->native_entry_off(); unit.native_slim_off = j.em->native_slim_off(); }
    unit.rt->sp_counter = g_cfg.safepoint_reload;
    unit.rt->stress = static_cast<int32_t>(config().stress);
    unit.rt->opt_pc = pc;
    all_rts().push_back(unit.rt.get());
    unit.entries = std::move(entries);
    unit.leaf = config().leaf && leaf_graph(g, unit.leaf_regs);
    unit.guards = j.em->guard_kinds;
    unit.guard_origins = std::move(j.em->guard_origins);
    unit.descs = std::move(g.descs);
    unit.natives = std::move(g.natives);
    g_last_thunk_big = g.thunk_big;
    for (Function* f : g.keep_fns) unit.inl_keep.push_back(f);
    unit.obj_keep = g.keep_objs;
    unit.rtdescs = std::move(g.rtdescs);
    unit.call_ics = std::move(g.call_ics);
    if (g.funcs.size() > 1) {
        // What a deoptimization inside an inlined callee needs to rebuild the interpreter frames it stands for.
        unit.root_vars = g.acc_var + 1;
        unit.inl.resize(g.funcs.size());
        for (size_t k = 1; k < g.funcs.size(); k++) {
            const Func& fn = g.funcs[k];
            if (fn.fnp) unit.inl_keep.push_back(fn.fnp);
            if (fn.gbody) unit.inl_keep.push_back(fn.gbody);
            unit.inl[k] = {fn.chunk, fn.parent, fn.var_base, fn.nregs, fn.call_pc, fn.call_len, fn.gctor, fn.gbody, fn.env_var >= 0, fn.cur_env_var >= 0, fn.args_var, fn.argc};
        }
        unit.inl_states.resize(g.states.size());
        for (size_t k = 0; k < g.states.size(); k++) {
            unit.inl_states[k].func = g.states[k].func;
            unit.inl_states[k].pc = g.states[k].pc;
            if (g.states[k].func == 0) continue;
            for (auto& [v, d] : g.states[k].defs) if (v > g.acc_var) unit.inl_states[k].vars.push_back(v);
        }
        unit.inl_words = g.inl_words;
        unit.inl_depth = g.inl_depth;
        unit.inl_strict = g.inl_strict;
        unit.inl_scratch_mem.reset(new uint64_t[g.nvars - unit.root_vars]());
        unit.rt->inl_scratch = unit.inl_scratch_mem.get();
    }
    if (!config().bin_dir.empty()) {
        // For looking at the code the tier makes: the bytes as they are in the arena (the addresses inside them are the ones of this run), and where each entry is.
        static uint32_t unit_count = 0;
        const uint32_t n = unit_count++;
        const std::string path = config().bin_dir + "/unit_" + std::to_string(n) + ".bin";
        if (FILE* out = std::fopen(path.c_str(), "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), out);
            std::fclose(out);
            if (FILE* mf = std::fopen((config().bin_dir + "/unit_" + std::to_string(n) + ".map").c_str(), "wb")) {
                for (auto& [off, kind] : j.em->code_map()) std::fprintf(mf, "%u %s\n", off, kind);
                std::fclose(mf);
            }
            if (FILE* ff = std::fopen((config().bin_dir + "/unit_" + std::to_string(n) + ".fmap").c_str(), "wb")) {
                for (auto& [off, f] : j.em->code_fmap_) {
                    const Function* fp = f >= 0 && f < static_cast<int32_t>(g.funcs.size()) ? g.funcs[f].fnp : nullptr;
                    const BytecodeChunk* fc = f >= 0 && f < static_cast<int32_t>(g.funcs.size()) ? g.funcs[f].chunk : nullptr;
                    uint32_t line = 0, col = 0;
                    if (fc) fc->position_at(0, line, col);
                    std::fprintf(ff, "%u %d L%u:%s\n", off, f, line, fp ? fp->get_name().c_str() : "?");
                }
                std::fclose(ff);
            }
            if (FILE* idx = std::fopen((config().bin_dir + "/index.txt").c_str(), "ab")) {
                std::fprintf(idx, "%u %s pc=%u bytecode=%u code=%zu inlined=%u base=%llx entries=", n, j.owner ? j.owner->get_name().c_str() : "?", pc,
                             static_cast<unsigned>(j.chunk->code.size()), bytes.size(), g.inl_count, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(start)));
                for (size_t e = 0; e < unit.entries.size(); e++) std::fprintf(idx, "%s%u:%u", e ? "," : "", unit.entries[e].first, unit.entries[e].second);
                std::fprintf(idx, "\n");
                std::fclose(idx);
            }
        }
    }
    if (config().log && j.owner) std::fprintf(stderr, "[opt] compiling function \"%s\"\n", j.owner->get_name().c_str());
    if (config().log) std::fprintf(stderr, "[opt] compiled loop at pc %u of %u bytes of bytecode -> %zu bytes of code, %zu entries, %u calls inlined\n",
                                   pc, static_cast<unsigned>(j.chunk->code.size()), bytes.size(), unit.entries.size(), g.inl_count);
    return true;
}

inline bool compile(const BytecodeChunk& chunk, uint32_t pc, const Frame* peek, JitCode::OptUnit& unit, const Emitter::NativeInfo* native = nullptr) {
    prof_phase::Scope phase_scope(prof_phase::kOptCompile);
    if (!compile_admit(chunk, pc, native != nullptr)) return false;
    const auto t0 = std::chrono::steady_clock::now();
    struct Timer { std::chrono::steady_clock::time_point t0; ~Timer() { if (config().log) { long rss = 0; if (FILE* sf = std::fopen("/proc/self/statm", "r")) { long a; if (std::fscanf(sf, "%ld %ld", &a, &rss) != 2) rss = 0; std::fclose(sf); } std::fprintf(stderr, "[opt] compile took %.3f ms (rss %ld KB)\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), rss * 4); } } } timer{t0};
    CompileJob j;
    j.chunk = &chunk;
    j.pc = pc;
    j.native = native != nullptr;
    if (native) j.ninfo = *native;
    j.owner = peek ? peek->owner : nullptr;
    j.has_peek = peek != nullptr;
    if (!compile_build(j, peek, false)) return false;
    compile_back(j);
    if (j.result != CompileJob::kOk) { compile_refused(j); return false; }
    return compile_install(j, unit);
}

// ---- the compile thread ----
struct CompileQueue {
    std::mutex m;
    std::condition_variable work, done;
    std::deque<CompileJob*> q;
    bool started = false;
    int running = 0;        // a job the thread has taken and not finished
};
inline CompileQueue& compile_queue() { static CompileQueue* q = new CompileQueue; return *q; }      // (never destroyed: the thread waits on it until the process ends)
inline thread_local std::atomic<int> t_compiles_inflight{0};       // this JS thread's jobs queued or running
// The JS thread's jobs, by (chunk, pc, native thunk).
inline thread_local std::map<std::tuple<const BytecodeChunk*, uint32_t, bool>, std::unique_ptr<CompileJob>> g_pending_compiles;

inline bool concurrent_compiles() {
    static const bool on = [] { const char* e = std::getenv("QUANTA_OPT_CONCURRENT"); return !(e && e[0] == '0'); }();
    return on;
}

inline void* compile_thread_main(void*) {
    CompileQueue& Q = compile_queue();
    for (;;) {
        CompileJob* j;
        {
            std::unique_lock<std::mutex> lk(Q.m);
            Q.work.wait(lk, [&] { return !Q.q.empty(); });
            j = Q.q.front();
            Q.q.pop_front();
            Q.running = 1;
            j->state.store(1, std::memory_order_relaxed);
        }
        compile_back(*j);
        j->b.reset();       // (what only the passes needed)
        {
            std::lock_guard<std::mutex> lk(Q.m);
            std::atomic<int>* inflight = j->inflight;
            j->state.store(2, std::memory_order_release);      // (the job is the JS thread's from here)
            inflight->fetch_sub(1, std::memory_order_release);
            Q.running = 0;
        }
        Q.done.notify_all();
    }
    return nullptr;
}

// The collector's entry: nothing is marked or freed while one of this thread's jobs reads the heap.
inline void compile_quiesce() {
    if (t_compiles_inflight.load(std::memory_order_acquire) == 0) return;
    CompileQueue& Q = compile_queue();
    std::unique_lock<std::mutex> lk(Q.m);
    Q.done.wait(lk, [] { return t_compiles_inflight.load(std::memory_order_acquire) == 0; });
}
inline void compile_wait_all_at_exit() {
    CompileQueue& Q = compile_queue();
    std::unique_lock<std::mutex> lk(Q.m);
    // (The job the thread is running as well as the queued ones: the build reads the program's chunks and functions, which the exit then takes down.)
    Q.done.wait_for(lk, std::chrono::seconds(5), [&] { return Q.q.empty() && Q.running == 0; });
}

inline bool compile_thread_start() {
    CompileQueue& Q = compile_queue();
    if (Q.started) return true;
    // (The passes recurse no deeper than the JS thread's build did, but that one has a large stack.)
    if (!platform::start_detached_thread(&compile_thread_main, size_t(64) << 20)) return false;
    Q.started = true;
    Collector::quiesce_hook_ = &compile_quiesce;
    std::atexit(&compile_wait_all_at_exit);
    return true;
}

// Starts the compile of (chunk, pc) on the compile thread. True when it was handed over (g_compile_pending is set); false when refused here.
inline bool compile_submit(const BytecodeChunk& chunk, uint32_t pc, const Frame* peek, const Emitter::NativeInfo* native, std::set<Builder::Site> no_inline = {}, int attempt = 0) {
    prof_phase::Scope phase_scope(prof_phase::kOptCompile);
    {
        std::lock_guard<std::mutex> lk(compile_queue().m);
        if (!compile_thread_start()) return false;
    }
    if (!compile_admit(chunk, pc, native != nullptr)) return false;
    auto j = std::make_unique<CompileJob>();
    j->t0 = std::chrono::steady_clock::now();
    j->chunk = &chunk;
    j->pc = pc;
    j->native = native != nullptr;
    j->made = std::make_unique<JitCode::OptUnit>();
    if (native) { j->ninfo = *native; j->ninfo.rt = j->made->rt.get(); }
    j->owner = peek ? peek->owner : nullptr;
    j->has_peek = peek != nullptr;
    j->no_inline = std::move(no_inline);
    j->attempt = attempt;
    if (!compile_build(*j, peek, true)) return false;
    Graph& g = *j->g;
    g.frame = nullptr;
    if (chunk.ic_feedback && chunk.ic_feedback->deopt) {
        j->avoid = *static_cast<const Avoid*>(chunk.ic_feedback->deopt.get());
        j->b->set_avoid(&j->avoid);
    } else {
        j->b->set_avoid(nullptr);
    }
    if (j->owner) j->held.push_back(Value(j->owner));
    for (const Func& fn : g.funcs) {
        if (fn.fnp) j->held.push_back(Value(fn.fnp));
        if (fn.gbody) j->held.push_back(Value(fn.gbody));
    }
    for (const auto& d : g.rtdescs) if (d->owner) j->held.push_back(Value(d->owner));
    for (Function* f : g.keep_fns) j->held.push_back(Value(f));
    for (Object* o : g.keep_objs) j->held.push_back(Value(o));
    j->root = std::make_unique<ValueVectorRoot>(&j->held);
    j->inflight = &t_compiles_inflight;
    CompileJob* raw = j.get();
    g_pending_compiles[{&chunk, pc, native != nullptr}] = std::move(j);
    t_compiles_inflight.fetch_add(1, std::memory_order_relaxed);
    {
        CompileQueue& Q = compile_queue();
        std::lock_guard<std::mutex> lk(Q.m);
        Q.q.push_back(raw);
    }
    compile_queue().work.notify_one();
    g_compile_pending = true;
    return true;
}

// The compile of (chunk, pc) handed over earlier: -1 none, 0 still running (g_compile_pending), 1 made into `unit`, 2 refused, 3 started again (a call site that needs
// a step is left out: g_compile_pending).
inline int compile_poll(const BytecodeChunk& chunk, uint32_t pc, bool native, const Frame* peek, JitCode::OptUnit& unit, const Emitter::NativeInfo* native_info = nullptr) {
    auto it = g_pending_compiles.find({&chunk, pc, native});
    if (it == g_pending_compiles.end()) return -1;
    CompileJob& j = *it->second;
    if (j.state.load(std::memory_order_acquire) != 2) { g_compile_pending = true; return 0; }
    prof_phase::Scope phase_scope(prof_phase::kOptCompile);
    std::unique_ptr<CompileJob> jp = std::move(it->second);
    g_pending_compiles.erase(it);
    if (config().log) std::fprintf(stderr, "[opt] compile thread: %.3f ms, taken %.3f ms after it was asked for (chunk %p pc %u)\n", j.back_ms,
                                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - j.t0).count(), static_cast<const void*>(&chunk), pc);
    if (j.result == CompileJob::kRetry && peek && (!native || native_info)) {
        if (config().log) std::fprintf(stderr, "[opt] not inlining the call at pc %u of chunk %p: %s\n", j.g->failed_site.second, static_cast<const void*>(j.g->failed_site.first), j.g->why ? j.g->why : "?");
        std::set<Builder::Site> ni = std::move(j.no_inline);
        ni.insert(j.g->failed_site);
        if (config().keep_no_inline) deopt_feedback(chunk).no_inline.insert(j.g->failed_site);
        const int attempt = j.attempt + 1;
        jp.reset();
        return compile_submit(chunk, pc, peek, native ? native_info : nullptr, std::move(ni), attempt) ? 3 : 2;
    }
    if (j.result != CompileJob::kOk) { compile_refused(j); return 2; }
    if (!compile_install(j, *j.made)) return 2;
    unit = std::move(*j.made);
    return 1;
}
#endif

}  // namespace opt
