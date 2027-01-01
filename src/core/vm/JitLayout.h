/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_VM_JITLAYOUT_H
#define QUANTA_VM_JITLAYOUT_H

// Data the baseline JIT's generated code reads directly. Kept apart from
// Jit.inc (which needs the interpreter's Frame) so that it can live in
// namespace Quanta, where BytecodeChunk's `JitCode` forward declaration and
// the `friend struct Jit*Layout` declarations in Object and Environment
// already point.

#include "quanta/core/engine/CallStack.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/runtime/ArrayBuffer.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/TypedArray.h"
#include "quanta/core/vm/Bytecode.h"
#include <cstddef>
#include <cstring>
#include <new>
#include <memory>
#include <tuple>
#include <cstdint>
#include <deque>
#include <exception>
#include <vector>

// Targets the baseline JIT can run on: x86-64 and AArch64, each on Linux, macOS and Windows,
// each with a way to get executable memory (JitPlatform.h). Anywhere else every function stays
// with the interpreter.
#if defined(__x86_64__) && (defined(__linux__) || defined(__APPLE__) || defined(_WIN32))
#define QUANTA_JIT_PLATFORM_OK 1
#define QUANTA_JIT_ARCH_X64 1
#elif defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__) || defined(_WIN32))
#define QUANTA_JIT_PLATFORM_OK 1
#define QUANTA_JIT_ARCH_A64 1
#endif

// Which x86-64 calling convention generated code uses to reach the C++ helpers and
// to be entered. Windows uses the Microsoft one (arguments in rcx, rdx, r8, r9 with
// 32 bytes of shadow space, rdi and rsi preserved); everything else uses System V.
// QUANTA_JIT_FORCE_WIN64 selects the Microsoft convention on any x86-64 target by
// declaring every function the generated code touches with clang's ms_abi
// attribute, which is how that half of the code generator is exercised and tested
// without a Windows machine.
#if defined(QUANTA_JIT_ARCH_X64) && (defined(_WIN32) || defined(QUANTA_JIT_FORCE_WIN64))
#define QUANTA_JIT_WIN64 1
#endif
#if defined(QUANTA_JIT_FORCE_WIN64) && !defined(_WIN32)
#define QUANTA_JIT_ABI __attribute__((ms_abi))
#else
#define QUANTA_JIT_ABI
#endif

namespace Quanta {

// One inline cache owned by a JIT'd GetNamed/SetNamed site. The key is the
// receiver's whole tagged shape word (Shape* | ObjectType), so a hit also
// proves the receiver is an Ordinary object -- the only type whose own named
// properties are certain to live in shape slots.
struct JitIC {
    // A site owns a block of this many entries, so a site that sees a few shapes
    // (the common polymorphic case) still hits.
    static constexpr uint32_t kWays = 4;
    enum Kind : uint32_t {
        Empty = 0,
        Own = 1,          // the property is in the receiver's own shape slot
        ProtoSlot = 2,    // inherited: a data slot of `holder`
        ProtoValue = 3,   // inherited: `value` was copied out of the holder's descriptor map
    };
    // ~0 = empty. Not 0: a dictionary-mode Ordinary object has a null shape and
    // an Ordinary type, so its shape word IS 0.
    uint64_t shape_word = ~0ull;
    uint32_t slot = 0;
    uint32_t kind = Empty;
    uint32_t pad = 0;
    uint32_t signature = 0;        // first entry of a block: what the feedback looked like when it was last copied
    // Inherited reads (they mirror FeedbackBody::ProtoEntry, which the interpreter
    // trusts under exactly these conditions): the receiver's [[Prototype]], the
    // global prototype epoch the entry was learned at and, for a cached value,
    // the global descriptor epoch.
    uint64_t proto_word = 0;
    uint64_t proto_epoch = 0;
    uint64_t desc_epoch = 0;
    Object* holder = nullptr;      // GC cells: JitCode is traced through its chunk (jit_trace)
    Value value;
};

// The part of a JitCode the generated code itself reads, addressed from r14.
// Where the values a unit's deoptimizations write back to the frame are, kept as data: a stub that only said which state it is, and one routine per unit
// that saves the registers, replaced a copy of the write-back in machine code for every state (four fifths of the code the tier made).
struct DeoptTable {
    enum Where : uint8_t { Gpr, Xmm, Stack, Const };                    // index: into the saved registers, the spill slots, or `constants`
    enum Rep : uint8_t { Tagged, F64, I32, Bool };
    struct Slot { uint16_t var; uint16_t index; Where where; Rep rep; };
    struct State { uint32_t pc = 0, first = 0, count = 0; uint32_t virt_first = 0, virt_count = 0; };
    // An object the unit never made (Builder::scalar_replace), made when a state that names it is left by: the description it would have been made from, and its
    // slots' values, in the variables from kHidden + first on. `refs` are the places (variables, or other such objects' slots) that hold it. Inner ones come first.
    static constexpr uint32_t kHidden = 0x8000, kMaxHidden = 192;
    struct Virt { const void* desc = nullptr; uint16_t first = 0, n = 0; uint32_t ref_first = 0, ref_count = 0; };
    std::vector<Virt> virts;
    std::vector<uint16_t> refs;
    std::vector<State> states;                                          // by deoptimization state id (those without a stub are empty)
    std::vector<Slot> slots;
    std::vector<uint64_t> constants;
    uint32_t acc_var = 0;                                               // a var below it is a register, above it an inlined callee's
};

struct JitRt {
    const DeoptTable* deopt = nullptr;
    int32_t sp_counter = 0;            // back-edges left until the next GC safepoint
    uint32_t table_len = 0;
    const uint32_t* table = nullptr;   // bytecode pc -> offset of its native code (0 = none)
    uint8_t* base = nullptr;           // start of the executable mapping
    JitIC* ics = nullptr;              // r15 while generated code runs: the sites' caches
    // The words optimized code compares and combines values with, within a one-byte displacement of r14: each access is four bytes instead of seven, and
    // instead of ten for the word in the code. (What is hot of a program's code is about what the first-level instruction cache holds.)
    double one = 1.0;                  // Inc/Dec add +-one from memory instead of building it in a register
    double minus_one = -1.0;
    // The least tagged value as a signed integer (undefined, 0x7FF0...: a value at or above it is not a double; a negative double is below it), for the
    // optimizing tier's number check: one compare with memory.
    int64_t tag_floor = 0x7FF0000000000000ll;
    int64_t cell_floor = 0x7FF4000000000000ll;      // the first tag of a value that can hold a cell: as signed words, every number, undefined, null and boolean is below it
    // A double's bits doubled (the sign shifted out) are at or above this exactly when its exponent is all ones (a NaN or an infinity): the optimizing
    // tier's boxing check, one unsigned compare with memory.
    uint64_t box_floor = 0xFFE0000000000000ull;
    // null's bits, for a same-bits comparison with it from memory (Emitter, K::EqTag).
    static constexpr uint64_t kNullWord = 0x7FF1000000000000ull;
    uint64_t null_word = kNullWord;
    uint64_t object_tag = 0x7FF7000000000000ull;    // an object value's tag: taken off with one xor
    const uint32_t* poll_word = nullptr;            // Heap::poll_word_ of the unit's thread, when set (K::Poll)
    // The thread's shared stubs (Jit.inc, StubBuilder): the inline-cache logic
    // that every site would otherwise carry its own copy of. Generated code
    // calls them through this table.
    const void* stubs[8] = {};
    uint32_t last_deopt = 0;
    uint32_t last_guard = ~0u;         // the K op of the guard that took the last deoptimization (several guards share one state)
    uint32_t last_reason = 0;
    int32_t stress = 0;                // QUANTA_OPT_DEOPT_STRESS: guards left before the next forced deoptimization
    uint32_t native_runs = 0;          // activations through the native entry (a thunk's unit): how hot the callee is
    uint64_t opt_runs = 0, opt_exits = 0, opt_cycles = 0, opt_iters = 0;
    uint32_t opt_pc = 0;           // optimizing tier: the frame state a deoptimization came from
    // Optimizing tier: where a deoptimization inside an inlined callee leaves the variables that have no
    // register bank of their own (the interpreter frames are built from them right after).
    uint64_t* inl_scratch = nullptr;
    uint32_t last_origin = 0;          // 1 + the index in the unit's guard_origins of the instruction the failed guard checks for (0: not known)
    uint32_t bail_exit = 0;            // set by an exit into a block the unit left out (T::Bail), read and cleared by opt_unit_exit
    uint64_t cmp_scratch = 0;          // optimizing tier: one word of a string compared inline (Emitter::str_bytes_eq), held while the other is read
    uint64_t cmp_cell_a = 0;           // ... and the two strings' cells
    uint64_t cmp_cell_b = 0;
    const char* const* stack_floor = nullptr;   // where a native entry reads the floor of the stack it runs on (StackFloor.h); set for a thunk's unit
};
static_assert(sizeof(JitIC) == 64, "generated code scales an IC index by 64");

// The cache of one call site of generated code (K::CallFn): the callee it last found a native entry for (the Value's bits) and that entry. Filled by helper_call_fn.
struct JitCallIC {
    static constexpr int kWays = 8;
    // Ways kWays and on name a callee by its code (its FunctionExecutable's address) instead of its identity: the closures a function makes at every call share
    // one entry when the entry stands on the code alone (helper_call_fn's thunk key is the executable). The cold side of a call compares them.
    static constexpr int kCodeWays = 4;
    uint64_t fn_bits[kWays + kCodeWays] = {};     // the callees it has found a native entry for (the Values' bits; 0 for none), then the code ways' executables
    void* entry[kWays + kCodeWays] = {};
    const void* code_chunk[kCodeWays] = {};       // a code way's bytecode chunk (jit::forget_code_ways empties the ways of a chunk whose entry comes to need the closure)
    uint32_t any = 0;                 // nonzero once a way is bound: a site that never found a native entry skips the compares
    uint32_t code_any = 0;            // nonzero once a code way is bound
    uint32_t result_dead = 0;         // nobody reads what the call answers (a native whose result is all there is of it need not make one)
};

struct JitCode {
    JitRt rt;                          // must stay first: r14 points at it
    void* mem = nullptr;
    size_t mem_size = 0;
    size_t code_bytes = 0;
    // (Frame*, JitCode*, native address to start at) -> 0 finished (result in
    // Frame::acc), 1 rethrow `pending`, 2 continue in the interpreter at Frame::pc
    uint64_t (QUANTA_JIT_ABI *entry)(void*, JitCode*, const void*) = nullptr;
    // The bytecode as the interpreter runs it while stepping one instruction:
    // identical to the chunk's own, except that a stop byte is written over the
    // instruction the step must end at (see jit_step).
    std::vector<uint8_t> code_copy;
    // The bytecode the interpreter runs after generated code has handed it a call: the instruction after each call is kJitResumeOp, which goes back in.
    std::vector<uint8_t> resume_code;
    std::vector<uint32_t> native_off;
    std::vector<JitIC> ics;
    std::vector<uint32_t> handler_pcs;
    std::exception_ptr pending;
    const void* owner_thread = nullptr;
    uint32_t code_size = 0;
    // Self-profile: how often generated code left its fast paths (a stub miss or a
    // step) against how often it was entered. A function that keeps missing is
    // faster interpreted, and is switched off (see jit::tally).
    uint32_t entries = 0;
    uint32_t slow = 0;
    bool disabled = false;
    uint32_t start_off = 0;        // native offset of the instruction at pc 0
    bool has_handlers = false;     // the chunk has try regions: a step must stop at their landing pads
    // Optimizing tier (Opt.inc). Separate from `entry`/`native_off` above: its code can be entered
    // only at the points listed in each unit, and a chunk that was never baseline-compiled still
    // gets a JitCode (entry == nullptr) because stepping needs code_copy and the offset table.
    // One unit per loop nest that got hot.
    struct OptUnit {
        void* mem = nullptr;
        size_t mem_size = 0;
        size_t code_bytes = 0;
        uint32_t built_deaths = 0;                           // the chunk's count of lessons (Avoid::deaths) when the unit's graph was built
        uint8_t* base = nullptr;
        uint64_t (QUANTA_JIT_ABI *entry)(void*, JitRt*, const void*) = nullptr;
        std::vector<std::pair<uint32_t, uint32_t>> entries;   // (bytecode pc, native offset)
        // What the generated code addresses (r14): the GC poll counter. Heap-allocated so that its
        // address survives the unit being moved between JitCodes when the baseline JIT replaces one.
        std::unique_ptr<JitRt> rt = std::make_unique<JitRt>();
        std::unique_ptr<BytecodeChunk::DirectCall> direct;   // what the chunk's direct call enters this unit with (BytecodeChunk::direct points here)
        std::vector<std::unique_ptr<JitCallIC>> call_ics;   // one per K::CallFn site
        uint32_t native_slim_off = 0;                        // the same entry for calls from generated code, which saves what it needs itself (see Emitter::emit_native_entry)
        uint32_t native_off = 0;                             // the native offset of the entry a native caller calls (0: none), see Emitter::emit_native_entry
        bool leaf = false;                                   // a unit that only reads (see DirectCall::leaf)
        uint8_t leaf_regs = 0;
        uint32_t deopts = 0;
        uint32_t bails = 0;                                  // exits into blocks the unit left out (a loop's unit: frames that go on past the loop)
        // Inlined callees (index 0 is the root and unused): what rebuilding their interpreter frames needs.
        struct InlFrame {
            const BytecodeChunk* chunk = nullptr;
            int32_t parent = -1;
            uint32_t var_base = 0, nregs = 0, call_pc = 0, call_len = 0;
            bool gctor = false;       // a constructor run for `new` whose body is not private (it can call): its interpreter frame is a construction's
            Function* body = nullptr; // (a forwarding constructor) the method whose body this frame runs
            bool env = false;         // an environment-mode callee: the environment it runs in was made by the unit, and sits (as the bits of its address) in the variable after the function's
            bool cur_env = false;     // it runs with block scopes the unit made: the environment open at a deoptimization is in the variable after the environment's
            int32_t args_var = -1;    // a body that passes its arguments on (`f.apply(this, arguments)`): the first of argc variables holding the arguments it was called with
            uint32_t argc = 0;
        };
        // What an inlined `new` allocates (helper_new_object): the object takes its final shape at once.
        struct NewDesc {
            Shape* from = nullptr; Shape* to = nullptr; Object* proto = nullptr; uint32_t nslots = 0;
            // The bytes of the finished object the first `new` made (its header, the inline butterfly's core, its slots): the next ones copy them (the butterfly pointer is the cell's own).
            uint32_t tmpl_bytes = 0;
            uint64_t proto_bits = 0;      // the constructor's `prototype` value the copy is valid for
            uint64_t proto_raw = ~0ull;   // the same as the object's address when it is an object (what the constructor's slot holds), else none (~0: never matched)
            bool plain = false;           // a constructor of no plan: the object is the bare one `new` makes (copied while the constructor's slot hint is `hint`)
            uint32_t hint = 0;
            uint32_t claimed = 0;         // the size of template emitted code takes for granted once proto_raw matches (0: none does)
            // The code being emitted takes `n` for the size: false when other code of the desc took another, or its template is of another.
            bool claim_bytes(uint32_t n) {
                if ((claimed && claimed != n) || (tmpl_bytes && tmpl_bytes != n)) return false;
                claimed = n;
                return true;
            }
            bool fits_claim() const { return !claimed || claimed == tmpl_bytes; }
            // A constructor of no plan whose object the unit takes to be bare: this shape word (the root's, its slots in its cell) and room for so many slots, or the
            // `new` leaves (helper_new_object_slow). 0: nothing is taken for granted.
            uint64_t bare_word = 0;
            uint32_t bare_room = 0;
            uint32_t guess_bytes = 0;     // the template's size the unit was built expecting (from the constructor's slot hint then): what an inline `new` allocates
            uint64_t tmpl[(24 + 8 + Object::kInlineCtorSlots * 8) / 8] = {};
        };
        std::vector<std::unique_ptr<NewDesc>> descs;
        // A native function a unit calls directly (helper_call_native): what it may be given, and how many arguments.
        struct NativeDesc {
            Function* fn = nullptr; uint8_t argc = 0; uint8_t recv = 0; bool any_arg = false; uint8_t special = 0;   // special: 1 charCodeAt, 2 charAt
            // s.indexOf(c) (special 8, one argument) of one single-byte string s, learned by helper_call_native: s's bits, the sweep generation it was seen
            // in (a sweep could free s and put another string in its cell), and for each byte below 128 one more than its first index in s, or 0.
            uint64_t idx_hay = 0; uint64_t idx_gen = 0; uint16_t idx_table[128] = {};
            // s.charCodeAt(i) (special 1) of one long string with multi-byte text, learned by helper_call_native once the site has read it often: the
            // cell's address and the sweep generation it was seen in, and its code units, in a copy the site owns, which the generated code reads.
            uint64_t cc_cell = 0, cc_gen = 0, cc_len = 0; const char16_t* cc_units = nullptr;
            uint64_t cc_cand = 0; uint64_t cc_cand_hits = 0;
            std::u16string cc_buf;
        };
        std::vector<std::unique_ptr<NativeDesc>> natives;
        // A property access the unit makes through the interpreter's generic path (K::Rt): the name, the site's feedback,
        // the function the access is made for, and the root's pc a throw is reported at.
        std::unique_ptr<DeoptTable> deopt;
        struct RtDesc {
            const std::string* name = nullptr; FeedbackSlot* slot = nullptr; Function* owner = nullptr; uint32_t pc = 0; bool is_length = false; bool is_prototype = false; KeyedFeedback* kf = nullptr;
            const std::string* flags = nullptr;      // (a regular expression literal: name is its pattern)
            // The property-adding store this site did last (helper_rt_setnamed): the shape it started from and ended in, the prototype and the epoch it was valid under.
            Shape* t_from = nullptr; Shape* t_to = nullptr; Object* t_proto = nullptr; uint64_t t_epoch = 0; uint8_t t_type = 0;
            // A `.length` read that last met a typed array whose own length it could answer (helper_rt_getnamed fills it): the view's shape and prototype
            // words and the two epochs that held, which the generated code compares before it reads the length itself.
            uint64_t tl_word = 0, tl_proto = 0, tl_pe = 0, tl_de = 0;
            // A named read built before its site had learned anything: the last ordinary object's shape word and own data slot the helper answered it from, which
            // the generated code compares first (~0: nothing yet; no object has that word).
            uint64_t ic_word = ~0ull; uint32_t ic_slot = 0;
            // The last object with a descriptor map this read found no entry for its name in (helper_rt_getnamed's desc_miss), and the map's version
            // and the sweep generation that answer held under.
            const Object* dm_obj = nullptr; uint64_t dm_epoch = 0, dm_gen = ~0ull;
            // A keyed read's own data properties the generated code reads without a call (helper_rt_getkeyed fills it): a table of kKeyWays entries, made when
            // the site first learns one and placed by keyed_way_index, each an ordinary object's shape word, the key's bytes (1 to 16 of them, as their count and
            // two words that between them hold every byte: keyed_key_words) and the slot. Shape word 0: an empty entry. The bytes, not the string: a key made
            // afresh each time (a decoded op name) is still the same key, and nothing here has to keep a string alive.
            struct KeyWay { uint64_t shape; uint64_t q1; uint64_t q2; uint32_t len; uint32_t slot; };
            static constexpr uint32_t kKeyWays = 16;          // and one more after them: the first pair the site learned, compared before the table
            KeyWay* kh = nullptr;
            uint32_t kh_fills = 0;
            uint32_t misses = 0;                       // (a polymorphic read's miss path, helper_poly_miss) the receivers of other shapes it has served
            const void* named_exe = nullptr;          // (helper_rt_setfnname) the executable whose declaration site already holds this name
            // A keyed read of a function's property (`String[k]` with k "fromCharCode", `f[k]` with k "call"): the last function, key and where the value was
            // (its own slot, or a prototype's), valid while the function's shape word and the descriptor epoch (and for a prototype's, its prototype and the
            // prototype epoch) are what they were. The function is compared by address and its shape word, the key by its bytes, so nothing here has to be kept alive.
            struct FnMemo { const void* obj = nullptr; const void* holder = nullptr; const void* proto = nullptr; uint64_t word = 0, desc_epoch = 0, proto_epoch = 0, q1 = 0, q2 = 0; uint32_t len = 0, slot = 0; };
            FnMemo fm;
            RtDesc() = default;
            RtDesc(const RtDesc&) = delete;
            RtDesc& operator=(const RtDesc&) = delete;
            ~RtDesc() { delete[] kh; }
        };
        std::vector<std::unique_ptr<RtDesc>> rtdescs;
        uint64_t seen_runs = 0;                 // runs (and native runs) when the reclaim pass last looked
        uint8_t idle = 0;                       // reclaim passes it has gone through without running
        std::vector<InlFrame> inl;
        std::vector<Object*> obj_keep;          // objects the code holds as constants (Builder::const_kept): jit_trace keeps them alive
        std::vector<Function*> inl_keep;        // the functions inlined here (and the bodies of forwarding constructors): the unit's code was made for their chunks, jit_trace keeps them alive
        struct InlState { int32_t func = 0; uint32_t pc = 0; std::vector<uint32_t> vars; };   // vars: global variable numbers
        std::vector<InlState> inl_states;       // by deopt state id; func 0 for a state of the root
        uint32_t root_vars = 0;                 // variables [0, root_vars) live in the root's register bank
        uint32_t inl_words = 0, inl_depth = 0;  // arena words and frames the deepest inlined chain needs
        std::unique_ptr<uint64_t[]> inl_scratch_mem;   // the buffer JitRt::inl_scratch points at
        bool inl_strict = false;                // the strictness the inlined callees were checked against
        uint64_t runs = 0, exits = 0;
        uint32_t first_pc = 0;
        std::vector<std::pair<int32_t, uint32_t>> guard_origins;   // (function, pc) of the instruction a guard checks for: a state is shared by every guard emitted until the next side effect, so its pc can be an earlier instruction's
        std::vector<std::tuple<uint32_t, const char*, int32_t>> guards;   // deopt state id -> (pc, kind of the guard, phi variable or -1)
    };
    std::vector<OptUnit> opt_units;
    uint8_t opt_state = 0;         // 0 on, 2 given up on (too many deoptimizations)
    uint32_t opt_deopts = 0;
};

// Marks the cells a chunk's JIT caches keep alive (called from BytecodeChunk::trace).
void jit_trace(const JitCode* code, Visitor& v);

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif

// What the generated code of a direct call (the call stub, Jit.inc) reads and writes of the context, the call stack and the function.
struct JitCallLayout {
    static size_t ctx_lexical_env() { return offsetof(Context, lexical_environment_); }
    static size_t ctx_filename() { return offsetof(Context, current_filename_); }          // const std::string* (what the call stack's frame names)
    static size_t ctx_call_state() { return offsetof(Context, call_); }                    // CallState*: strict and this_needs_super are bytes of it
    static size_t function_closure_context() { return offsetof(Function, closure_context_); }
    static size_t stack_frames() { return offsetof(CallStack, frames_); }                   // the vector's first word: the frames
    static size_t stack_depth() { return offsetof(CallStack, depth_); }
    static void probe_set_exception(Context& c) { c.has_exception_ = true; }
};

// Field offsets of Object the generated code uses.
struct JitObjectLayout {
    static size_t proto() { return offsetof(Object, proto_); }         // TaggedProto word
    static size_t shape() { return offsetof(Object, shape_); }         // TaggedShapePtr word
    static size_t butterfly() { return offsetof(Object, butterfly_); } // Value* to shape slot 0
    static size_t descriptor_type() { return offsetof(PropertyDescriptor, type_); }       // 0: a data descriptor
    static size_t descriptor_value() { return offsetof(PropertyDescriptor, value_); }
    static size_t descriptor_attributes() { return offsetof(PropertyDescriptor, attributes_); }
    // Where the bit fields of a descriptor sit, found once by setting each one on a blank descriptor (the layout of bit fields is the compiler's): the byte that holds
    // has_value_ and value_cached_, with the mask of each. The byte is SIZE_MAX when the two do not share one, and the store a unit makes to a dictionary global then goes
    // through the helper.
    struct DescriptorFlags { size_t byte; uint8_t has_value; uint8_t cached; };
    static const DescriptorFlags& descriptor_flags() {
        static const DescriptorFlags f = [] {
            alignas(PropertyDescriptor) unsigned char a[sizeof(PropertyDescriptor)];
            alignas(PropertyDescriptor) unsigned char b[sizeof(PropertyDescriptor)];
            alignas(PropertyDescriptor) unsigned char c[sizeof(PropertyDescriptor)];
            std::memset(a, 0, sizeof a); std::memset(b, 0, sizeof b); std::memset(c, 0, sizeof c);
            new (a) PropertyDescriptor();
            auto* pb = new (b) PropertyDescriptor();
            auto* pc = new (c) PropertyDescriptor();
            pb->has_value_ = !reinterpret_cast<PropertyDescriptor*>(a)->has_value_;
            pc->value_cached_ = true;
            DescriptorFlags r{SIZE_MAX, 0, 0};
            size_t hb = SIZE_MAX, cb = SIZE_MAX;
            uint8_t hm = 0, cm = 0;
            for (size_t i = 0; i < sizeof(PropertyDescriptor); ++i) {
                if (a[i] != b[i]) { if (hb != SIZE_MAX || __builtin_popcount(a[i] ^ b[i]) != 1) return r; hb = i; hm = static_cast<uint8_t>(a[i] ^ b[i]); }
                if (a[i] != c[i]) { if (cb != SIZE_MAX || __builtin_popcount(a[i] ^ c[i]) != 1) return r; cb = i; cm = static_cast<uint8_t>(a[i] ^ c[i]); }
            }
            if (hb == SIZE_MAX || hb != cb || reinterpret_cast<PropertyDescriptor*>(c)->value_cached_ != true) return r;
            r.byte = hb; r.has_value = hm; r.cached = cm;
            return r;
        }();
        return f;
    }
    static size_t function_closure_environment() { return offsetof(Function, closure_environment_); }
    static size_t function_closure_context() { return offsetof(Function, closure_context_); }
    static size_t function_executable() { return offsetof(Function, executable_); }
    static size_t function_own_slot_hint() { return offsetof(Function, own_slot_hint_); }
    static size_t function_prototype() { return offsetof(Function, prototype_); }       // Object*: the `prototype` object, null while it is pending or not an object   // FunctionExecutable* (the ref holds only it)
    // The instance's name caches, as compiled_call_lookup finds them: instance_data_ (a NonNativeInstanceData* for a function with bytecode, or null), then the
    // lookup_cache vector in it (begin, end, capacity).
    static size_t function_instance_data() { return offsetof(Function, instance_data_); }
    static size_t instance_lookup_cache() {
        static_assert(sizeof(Function::InstanceFeedback::lookup_cache) == 3 * sizeof(void*), "the lookup cache vector is begin, end, capacity");
        return offsetof(Function::NonNativeInstanceData, feedback) + offsetof(Function::InstanceFeedback, lookup_cache);
    }
    static constexpr uint64_t kHasDescriptors = Object::kHasDescriptors;
    static constexpr uint64_t kHasIndexDescriptor = Object::kHasIndexDescriptor;
    static constexpr uint64_t kProtoFlagMask = 0x7;                    // flag bits below kHasDescriptors
    static constexpr uint64_t kApartBit = 0x20;                        // an ordinary object's slots are not right behind its header (TaggedShapePtr::kApart)
    static constexpr uint64_t kShapeLowBits = 0x3F;                    // all that is not the Shape's address
    static constexpr uint64_t kShapeTypeMask = 0x1F;                   // ObjectType lives in the shape word's low bits
    // ButterflyCore sits one Value below the butterfly pointer; its first
    // word is shape_capacity with three flag bits on top.
    static constexpr uint32_t kShapeCapacityMask = ~Object::kButterflyFlagBits;
    static constexpr uint32_t kDenseVerifiedBit = Object::kDenseVerifiedBit;
    static constexpr uint32_t kDensePrefixBit = Object::kDensePrefixBit;
    static constexpr uint32_t kExtrasBit = Object::kButterflyExtrasBit;
    // element i lives at butterfly_[-kElementBase - i]; the extras (elements_length
    // first) sit at byte offset -kExtrasBack from butterfly_.
    static constexpr int64_t kElementBase = static_cast<int64_t>(Object::kFullHeaderWidths) + 1;
    static constexpr int64_t kExtrasBack = static_cast<int64_t>(sizeof(ButterflyCore) + sizeof(ButterflyExtras));
    static constexpr size_t kElementsLengthOff = offsetof(ButterflyExtras, elements_length);
    // The ObjectTypes the JIT tests for.
    static constexpr uint64_t kOrdinaryType = static_cast<uint64_t>(Object::ObjectType::Ordinary);
    static constexpr uint64_t kArrayType = static_cast<uint64_t>(Object::ObjectType::Array);
    // The address of this thread's epoch counters. JIT code only ever runs on
    // the thread that compiled it (checked at entry), so the address is stable.
    static const uint64_t* proto_epoch_addr() { return &Object::proto_epoch_; }
    static const uint64_t* descriptor_epoch_addr() { return &Object::descriptor_epoch_; }
};

// A typed array view and the buffer behind it, as generated code reads them.
struct JitTypedLayout {
    using TA = TypedArrayBase;
    static size_t buffer() { return offsetof(TA, buffer_); }                 // shared_ptr<ArrayBuffer>: the first word is the pointer
    static size_t byte_offset() { return offsetof(TA, byte_offset_); }
    static size_t jit_data() { return offsetof(TA, jit_data_); }             // uint8_t*: where the elements start, once CheckTyped has passed
    static size_t length() { return offsetof(TA, length_); }
    static size_t array_type() { return offsetof(TA, array_type_); }         // a 32-bit enum
    static size_t length_tracking() { return offsetof(TA, is_length_tracking_); }
    static size_t buf_store() { return offsetof(ArrayBuffer, store_); }      // shared_ptr<BackingStore>: the first word is the pointer
    static size_t buf_detached() { return offsetof(ArrayBuffer, is_detached_); }
    static size_t buf_resizable() { return offsetof(ArrayBuffer, is_resizable_); }
    static size_t store_data() { return offsetof(ArrayBuffer::BackingStore, data); }
    static size_t buf_fast_data() { return offsetof(ArrayBuffer, fast_data_); }   // uint8_t*: the bytes, or null when the view has to be checked the long way
    static constexpr uint64_t kTypedArrayType = static_cast<uint64_t>(Object::ObjectType::TypedArray);
};

// Fields of a chunk's name-lookup cache entry (BytecodeChunk::LookupCacheEntry) the generated code reads.
struct JitLookupLayout {
    using E = BytecodeChunk::LookupCacheEntry;
    static constexpr size_t kSize = sizeof(E);
    static size_t env() { return offsetof(E, env); }
    static size_t slot() { return offsetof(E, slot_); }
    // The three pointer forms share one word; `kind` says which one it holds.
    static size_t obj_shape() { return offsetof(E, shape_); }
    static size_t kind() { return offsetof(E, kind); }
    static size_t writable() { return offsetof(E, writable); }
    static_assert(offsetof(E, kind) == offsetof(E, obj_slot_index) + 2 && offsetof(E, writable) == offsetof(E, kind) + 1);
    static constexpr uint8_t kSlot = E::KSlot, kShape = E::KShape, kDict = E::KDict;
    static size_t descriptor_epoch() { return offsetof(E, descriptor_epoch); }
    static size_t obj_slot_index() { return offsetof(E, obj_slot_index); }
    static size_t shadow_epoch() { return offsetof(E, shadow_epoch); }
    static size_t dict_desc() { return offsetof(E, dict_); }
};

struct JitEnvLayout {
    using Entry = Environment::SlotMap::InlineEntry;
    static constexpr uint32_t kInlineSlots = static_cast<uint32_t>(Environment::SlotMap::kInlineCapacity);
    static size_t ctx_lexical_environment() { return offsetof(Context, lexical_environment_); }
    // Byte offsets, from the Environment, of inline slot `index`'s key, value and flags.
    static size_t entry(uint32_t index) {
        return offsetof(Environment, slots_) + offsetof(Environment::SlotMap, inline_entries) + index * sizeof(Entry);
    }
    // (The word that holds the name in its low 48 bits and the flags above them.)
    static size_t key() { return offsetof(Entry, slot) + sizeof(Value); }
    static uint64_t key_shifted(uint64_t key) { return key << 16; }      // (the word shifted left by 16, for a slot of this name)
    static size_t value() { return offsetof(Entry, slot) + offsetof(Environment::BindingSlot, value); }
    static size_t flags() { return offsetof(Entry, slot) + Environment::BindingSlot::kFlagByte; }
    static constexpr uint8_t kInitialized = Environment::BindingSlot::kInitializedBit, kMutable = Environment::BindingSlot::kMutableBit;
    static size_t binding_object() { return offsetof(Environment, binding_object_); }
    static size_t escaped() { return offsetof(Environment, escaped_); }
    static size_t outer() { return offsetof(Environment, outer_environment_); }
    // Slots past the inline ones: a pointer to an exact-sized array that is never reallocated.
    static size_t ext() { return offsetof(Environment, slots_) + offsetof(Environment::SlotMap, ext); }
    static size_t ext_capacity() { return offsetof(Environment, slots_) + offsetof(Environment::SlotMap, ext_capacity); }
    static constexpr size_t kEntrySize = sizeof(Entry);
    static constexpr uint32_t kMaxSlots = static_cast<uint32_t>(Environment::SlotMap::kMaxReservedSlots);
    static const uint32_t* shadow_epoch_addr() { return &Environment::s_binding_shadow_epoch; }
};

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

}  // namespace Quanta

#endif
