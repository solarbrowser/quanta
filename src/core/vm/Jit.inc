// -*- C++ -*-
/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifdef QUANTA_JIT_PLATFORM_OK
#define QUANTA_JIT_ENABLED 1
#endif

#ifdef QUANTA_JIT_ENABLED

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace {
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
constexpr size_t kOffRegs = offsetof(Frame, regs);
constexpr size_t kOffAcc = offsetof(Frame, acc);
constexpr size_t kOffPc = offsetof(Frame, pc);
constexpr size_t kOffLookup = offsetof(Frame, lookup_cache_data);
constexpr size_t kOffThisValue = offsetof(Frame, this_value);
constexpr size_t kOffThisResolved = offsetof(Frame, this_resolved);
constexpr size_t kOffCtx = offsetof(Frame, ctx);
constexpr size_t kOffLookupCache = offsetof(Frame, lookup_cache_data);
constexpr size_t kOffCallInfo = offsetof(Frame, call_info);
constexpr size_t kOffCurLexEnv = offsetof(Frame, current_lexical_env);
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
}  // namespace

namespace jit {

#ifdef QUANTA_JIT_ARCH_A64
using namespace a64;
#else
using namespace x64;
#endif

// The calling convention generated code uses toward the C++ helpers (see
// QUANTA_JIT_WIN64 in JitLayout.h). Every site that passes arguments, reserves stack
// for a call, or enters/leaves generated code goes through these, so the two ABIs
// differ here and nowhere else:
//  - System V passes arguments in rdi, rsi, rdx, rcx and preserves rbx, rbp, r12-r15.
//  - Microsoft passes them in rcx, rdx, r8, r9, wants 32 bytes of shadow space at
//    rsp for the callee, and also preserves rdi and rsi. It has no red zone, which
//    generated code never relied on.
// Helpers take at most four arguments so that none of them needs a stack argument.
namespace abi {
#if defined(QUANTA_JIT_ARCH_A64)
// AAPCS64: arguments in x0-x3, which are RDI, RSI, RDX and RCX here (A64Asm.h's kPhys), no
// shadow space, and the generated code saves what it must itself (x19-x24, fp, lr).
constexpr Reg A0 = RDI, A1 = RSI, A2 = RDX, A3 = RCX;
constexpr int32_t kShadow = 0;
constexpr bool kPreservesRdiRsi = false;
#elif defined(QUANTA_JIT_WIN64)
constexpr Reg A0 = RCX, A1 = RDX, A2 = R8, A3 = R9;
constexpr int32_t kShadow = 32;                 // bytes a call needs reserved at rsp
constexpr bool kPreservesRdiRsi = true;
#else
constexpr Reg A0 = RDI, A1 = RSI, A2 = RDX, A3 = RCX;
constexpr int32_t kShadow = 0;
constexpr bool kPreservesRdiRsi = false;
#endif
}  // namespace abi


// ---------------------------------------------------------------------------
// Value encoding. These are asserted against the real Value class once at
// start-up (jit_selfcheck); if the NaN-boxing ever changes, the JIT switches
// itself off rather than generate code for an encoding it does not know.
// ---------------------------------------------------------------------------
constexpr uint64_t kTagShift = 48;
constexpr uint16_t kTopUndefined = 0x7FF0, kTopNull = 0x7FF1, kTopFalse = 0x7FF2, kTopTrue = 0x7FF3,
                   kTopString = 0x7FF4, kTopSymbol = 0x7FF5, kTopBigInt = 0x7FF6, kTopObject = 0x7FF7,
                   kTopNaN = 0x7FF8, kTopFunction = 0x7FF9;
constexpr uint64_t kFalseBits = static_cast<uint64_t>(kTopFalse) << kTagShift;
constexpr uint64_t kTrueBits = static_cast<uint64_t>(kTopTrue) << kTagShift;
constexpr uint64_t kUndefinedBits = static_cast<uint64_t>(kTopUndefined) << kTagShift;
constexpr uint64_t kNullBits = static_cast<uint64_t>(kTopNull) << kTagShift;
constexpr uint64_t kPayloadMask = 0x0000FFFFFFFFFFFFull;
// 2 * bits >= this <=> the exponent field is all ones (not a finite double).
constexpr uint64_t kFiniteLimit = 0xFFE0000000000000ull;

inline uint64_t cycle_counter() {
#ifdef QUANTA_JIT_ARCH_A64
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return __builtin_ia32_rdtsc();
#endif
}
inline uint64_t bits_of(const Value& v) { return std::bit_cast<uint64_t>(v); }
inline uint64_t bits_of_double(double d) { return std::bit_cast<uint64_t>(d); }

constexpr uint8_t kHaltOp = 0xFF;   // an opcode value no instruction uses; see h_JitHalt
constexpr uint32_t kNoOperand = 0xFFFFFFFFu;
constexpr int32_t kStepFinished = -1;
constexpr int32_t kStepRethrow = -2;
constexpr int32_t kStepBail = -3;
constexpr uint64_t kExitFinished = 0, kExitRethrow = 1, kExitBail = 2;

struct Config {
    bool enabled = false;
    bool opt = false;             // QUANTA_OPT: the optimizing tier gets first look at loops
    bool log = false;
    bool stats = false;
    bool trace = false;
    bool debug = false;           // stats || trace: the one flag the hot helpers test
    int32_t safepoint_reload = 64;
    uint32_t max_chunk_bytes = 1u << 20;  // larger bytecode is not attempted at all
    uint32_t max_step_percent = 10;   // refuse a chunk that is more than this share plain steps
    uint32_t max_call_percent = 100;  // refuse a chunk whose calls are more than this share of its instructions
    uint32_t mode = 0;             // 0: any hot function (default), 1: functions with loops only
    uint32_t max_slow_per_entry = 10;
    uint32_t threshold = 6;        // calls before a loop-free function is compiled
    const char* dump_dir = nullptr;
    size_t mapped_bytes = 0;
    size_t opt_made_bytes = 0;     // ... and all it has made
    size_t opt_live_bytes = 0;     // the optimizing tier's units that are alive now (their machine code; given back when their chunk dies)
    size_t max_mapped_bytes = 192u << 20;
    uint32_t compiled = 0, refused = 0;
    // Debug aids: compile only the functions numbered [skip, skip+limit) in the order they get hot.
    uint32_t limit = 0xFFFFFFFFu, skip = 0, seen = 0;
    uint64_t steps[256] = {};
    uint64_t step_cycles[256] = {};   // inclusive of anything the instruction runs
    std::unordered_map<uint64_t, std::pair<const BytecodeChunk*, uint32_t>> sites;
    std::unordered_map<uint64_t, uint64_t> site_counts;
    uint64_t step_total = 0;
    // Layout of the one bitfield the generated code tests.
    // Where the bits of the context the call stub tests live (found by selfcheck): the byte and the mask of each.
    bool ctx_bits_ok = false;
    size_t strict_off = 0, pending_off = 0, exc_off = 0;
    uint8_t strict_mask = 0, pending_mask = 0, exc_mask = 0;
    bool this_needs_super_inline = false;
    size_t this_needs_super_off = 0;
    uint8_t this_needs_super_mask = 0;
};
Config g_cfg;
thread_local char g_thread_marker;
#if !defined(QUANTA_JIT_ARCH_A64) && !defined(QUANTA_JIT_WIN64) && defined(__x86_64__)
#define QUANTA_NATIVE_SLIM 1
#endif
inline const bool g_native_test = [] { const char* e = std::getenv("QUANTA_NATIVE"); return !(e && e[0] == '0'); }();      // QUANTA_NATIVE=0: no native units for hot callees
inline const int g_native_at = [] { const char* e = std::getenv("QUANTA_NATIVE_AT"); return e ? std::atoi(e) : 300; }();
// The exception a helper caught on its way out of generated code, to be rethrown by whatever drives the outermost unit. One per thread, not one per chunk:
// with units that call each other the rethrow happens in the driver of a different chunk than the one that caught it.
thread_local std::exception_ptr g_pending_exc;

inline void note_site(const BytecodeChunk& chunk, uint32_t pc) {
    const uint64_t key = (reinterpret_cast<uint64_t>(&chunk) << 16) ^ (static_cast<uint64_t>(pc) * 0x9E3779B97F4A7C15ull);
    g_cfg.sites.emplace(key, std::make_pair(&chunk, pc));
    g_cfg.site_counts[key]++;
}

void print_stats() {
    if (!g_cfg.stats && !g_cfg.log) return;
    std::fprintf(stderr, "[jit] compiled=%u refused=%u steps=%llu\n", g_cfg.compiled, g_cfg.refused,
                 static_cast<unsigned long long>(g_cfg.step_total));
    if (g_cfg.stats) {
        // Top stepped opcodes: the list of what to translate next.
        for (int round = 0; round < 25; round++) {
            int best = -1;
            for (int i = 0; i < 256; i++) if (g_cfg.steps[i] && (best < 0 || g_cfg.steps[i] > g_cfg.steps[best])) best = i;
            if (best < 0) break;
            const char* nm = best < static_cast<int>(Op::kCount) ? op_name(static_cast<Op>(best)) : "?";
            std::fprintf(stderr, "[jit]   step op %3d %-24s count=%llu cycles/step=%llu\n", best, nm,
                         static_cast<unsigned long long>(g_cfg.steps[best]),
                         static_cast<unsigned long long>(g_cfg.step_cycles[best] / g_cfg.steps[best]));
            g_cfg.steps[best] = 0;
        }
        // The hottest individual sites.
        for (int round = 0; round < 25; round++) {
            uint64_t best_key = 0, best = 0;
            for (auto& kv : g_cfg.site_counts) if (kv.second > best) { best = kv.second; best_key = kv.first; }
            if (!best) break;
            auto [chunk, pc] = g_cfg.sites[best_key];
            const Op op = static_cast<Op>(chunk->code[pc]);
            std::string detail;
            const int n = op_operand_bytes(op);
            const char kind = op_operand_kind(op);
            if ((kind == 'g' || kind == 'G') && n >= 4) detail = chunk->name_at(read_u16(chunk->code.data(), pc + 2));
            else if (kind == 'n' && n >= 2) detail = chunk->name_at(read_u16(chunk->code.data(), pc + 1));
            else if (kind == 'N' && n >= 2) detail = chunk->name_at(read_u16(chunk->code.data(), pc + 1));
            std::fprintf(stderr, "[jit]   site %p pc=%u %-18s %-24s count=%llu\n", static_cast<const void*>(chunk), pc,
                         op_name(op), detail.c_str(), static_cast<unsigned long long>(best));
            g_cfg.site_counts[best_key] = 0;
        }
    }
}

bool selfcheck() {
    // Tags the generated code hard-codes.
    if (bits_of(Value()) != kUndefinedBits) return false;
    if (bits_of(Value::null()) != kNullBits) return false;
    if (bits_of(Value(false)) != kFalseBits || bits_of(Value(true)) != kTrueBits) return false;
    if ((bits_of(Value::nan()) >> kTagShift) != kTopNaN) return false;
    if (bits_of(Value(1.0)) != bits_of_double(1.0) || bits_of(Value(-0.0)) != bits_of_double(-0.0)) return false;
    Function* fake_fn = reinterpret_cast<Function*>(static_cast<uintptr_t>(0x1230));
    if (bits_of(Value(fake_fn)) != ((static_cast<uint64_t>(kTopFunction) << kTagShift) | 0x1230)) return false;
    if (!std::is_trivially_copyable_v<Value> || sizeof(Value) != 8) return false;
    if (static_cast<int>(Op::kCount) >= kHaltOp) return false;
    if (kHaltOp != 0xFF) return false;
    if (kHandlers[kHaltOp] != &h_JitHalt) return false;
    // The object tag is private to Value; check it through a real round trip
    // on a value the engine itself builds.
    {
        Object* probe = reinterpret_cast<Object*>(static_cast<uintptr_t>(0x4560));
        // Value(Object*) may inspect the object, so go through the tag the
        // public predicates expose instead: a value with the object tag must be
        // is_object() and nothing else.
        uint64_t b = (static_cast<uint64_t>(kTopObject) << kTagShift) | reinterpret_cast<uintptr_t>(probe);
        Value v = std::bit_cast<Value>(b);
        if (!v.is_object() || v.is_function() || v.is_string() || v.as_object() != probe) return false;
        uint64_t fb = (static_cast<uint64_t>(kTopFunction) << kTagShift) | 0x1230;
        if (!std::bit_cast<Value>(fb).is_function()) return false;
        uint64_t sb = (static_cast<uint64_t>(kTopString) << kTagShift) | 0x1230;
        if (!std::bit_cast<Value>(sb).is_string()) return false;
    }
    // Layout of Context's this_needs_super_ bitfield: set it on a zeroed
    // buffer and see which single bit moved.
    // The flags of the call in force are bytes of its CallState, which the context points at.
    g_cfg.this_needs_super_inline = true;
    g_cfg.this_needs_super_off = offsetof(CallState, this_needs_super);
    g_cfg.this_needs_super_mask = 1;
    g_cfg.strict_off = offsetof(CallState, strict);
    g_cfg.strict_mask = 1;
    // The same for the other flags a direct call of generated code looks at.
    {
        auto probe = [](auto&& set, size_t& off, uint8_t& mask) {
            alignas(Context) unsigned char buf[sizeof(Context)];
            std::memset(buf, 0, sizeof(buf));
            Context* c = reinterpret_cast<Context*>(buf);
            set(*c);
            int changed = 0;
            for (size_t i = 0; i < sizeof(buf); i++) if (buf[i]) { changed++; off = i; mask = buf[i]; }
            return changed == 1 && mask != 0 && (mask & (mask - 1)) == 0;
        };
        const bool b = probe([](Context& c) { c.set_pending_construct_call(true); }, g_cfg.pending_off, g_cfg.pending_mask);
        const bool d = probe([](Context& c) { JitCallLayout::probe_set_exception(c); }, g_cfg.exc_off, g_cfg.exc_mask);
        g_cfg.ctx_bits_ok = b && d;
    }
    return true;
}


#if defined(__linux__) && defined(__x86_64__)
// QUANTA_PROF=1: a sampling profile of which JS functions the time goes to, and whether it was spent in generated code.
// A debugging aid (the profile prints at exit); samples attribute to the function at the top of the call stack.
namespace prof {
// Everything the report needs is copied when a function is first sampled: the collector may free it before
// the report prints, and a signal handler can read the executable but not allocate.
struct Slot { Function* fn; uint32_t jit, interp, bytes; int entry; char name[40]; char file[56]; };
inline Slot g_slots[16384];
inline uintptr_t g_lo = ~uintptr_t(0), g_hi = 0;
inline uint32_t g_total = 0, g_total_jit = 0, g_idle = 0;
// Where in the function: the interpreter's last recorded instruction (instr_pc, written by every handler that can throw or call) of the innermost stackless frame.
// (The name is copied when the place is first sampled: the function may be collected before the report prints.)
struct PcSlot { Function* fn; uint32_t pc; uint32_t n; uint8_t op; char name[40]; };
inline PcSlot g_pcs[65536];
inline void (*g_pc_probe)(Function*) = nullptr;
inline void pc_probe(Function* fn) {
    if (!g_arena.slots || g_arena.depth == 0) return;
    const Frame& f = g_arena.slots[g_arena.depth - 1].frame();
    if (f.owner != fn || !f.code) return;
    const uint32_t pc = f.instr_pc;
    uint32_t h = ((static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fn) >> 4) * 2654435761u) ^ (pc * 40503u)) >> 16;
    for (uint32_t i = 0; i < 64; i++) {
        PcSlot& ps = g_pcs[(h + i) & 65535];
        if (!ps.fn) {
            ps.fn = fn; ps.pc = pc; ps.n = 0; ps.op = f.code[pc];
            const std::string& nm = fn->get_name();
            std::memcpy(ps.name, nm.data(), std::min(nm.size(), sizeof ps.name - 1));
        }
        if (ps.fn == fn && ps.pc == pc) { ps.n++; return; }
    }
}
inline bool g_on = false;
// QUANTA_PROF_RIP=file: every sample's instruction address (and whether the thread runs JavaScript) is also kept, and written to the file at exit,
// for a profile of the whole process by address (the generated code's names come from QUANTA_PERF_MAP's map).
inline uintptr_t* g_rips = nullptr;
inline std::atomic<uint32_t> g_nrips{0};
inline constexpr uint32_t kMaxRips = 1u << 21;
inline void handler(int, siginfo_t*, void* uc_) {
    auto* uc = static_cast<ucontext_t*>(uc_);
    const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    if (g_rips) {
        const uint32_t k = g_nrips.fetch_add(1, std::memory_order_relaxed);
        if (k < kMaxRips) g_rips[k] = rip | (uintptr_t(prof_phase::g_current & 0x7f) << 56) | (CallStack::current_or_null() ? 0 : (uintptr_t(1) << 63));
    }
    const bool in_jit = rip >= g_lo && rip < g_hi;
    CallStack* csp = CallStack::current_or_null();
    g_total++;
    if (in_jit) g_total_jit++;
    if (!csp || csp->depth() == 0) { g_idle++; return; }
    CallStack& cs = *csp;
    Function* fn = cs.frames()[cs.depth() - 1].function_ptr;
    if (!fn) { g_idle++; return; }
    const std::string* filename = cs.frames()[cs.depth() - 1].filename;
    uint32_t h = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fn) >> 4) * 2654435761u >> 18;
    for (uint32_t i = 0; i < 16384; i++) {
        Slot& sl = g_slots[(h + i) & 16383];
        if (!sl.fn) {
            sl.fn = fn;
            const FunctionExecutable* exe = fn->get_executable().get();
            const BytecodeChunk* c = exe ? exe->bytecode_chunk.get() : nullptr;
            sl.bytes = c ? static_cast<uint32_t>(c->code.size()) : 0;
            sl.entry = c ? static_cast<int>(c->opt_entry) : -1;
            const std::string& nm = fn->get_name();
            std::memcpy(sl.name, nm.data(), std::min(nm.size(), sizeof sl.name - 1));
            if (filename) {
                const size_t n = std::min(filename->size(), sizeof sl.file - 1);
                std::memcpy(sl.file, filename->data() + (filename->size() - n), n);  // (the end of the address: the file)
            }
        }
        if (sl.fn == fn) {
            (in_jit ? sl.jit : sl.interp)++;
            if (!in_jit && g_pc_probe) g_pc_probe(fn);
            return;
        }
    }
}
inline void start() {
    if (g_on) return;
    g_on = true;
    g_pc_probe = &pc_probe;
    struct sigaction sa{};
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    long us = 500;
    if (std::getenv("QUANTA_PROF_RIP")) {
        g_rips = static_cast<uintptr_t*>(std::calloc(kMaxRips, sizeof(uintptr_t)));
        if (const char* u = std::getenv("QUANTA_PROF_US")) us = std::max(10L, std::atol(u));
    }
    if (g_rips) {
        // The process's CPU timers tick at the kernel's rate (a few milliseconds): a high-resolution timer on the clock, delivered to this thread, samples finer.
        sigevent sev{};
        sev.sigev_notify = SIGEV_THREAD_ID;
        sev.sigev_signo = SIGPROF;
        sev._sigev_un._tid = static_cast<pid_t>(syscall(SYS_gettid));
        timer_t tid;
        if (timer_create(CLOCK_MONOTONIC, &sev, &tid) == 0) {
            itimerspec its{{0, us * 1000}, {0, us * 1000}};
            timer_settime(tid, 0, &its, nullptr);
            return;
        }
    }
    itimerval tv{{0, us}, {0, us}};
    setitimer(ITIMER_PROF, &tv, nullptr);
}
inline void note_code(void* p, size_t n) {
    g_lo = std::min(g_lo, reinterpret_cast<uintptr_t>(p));
    g_hi = std::max(g_hi, reinterpret_cast<uintptr_t>(p) + n);
}
inline void print() {
    if (!g_on) return;
    itimerval tv{};
    setitimer(ITIMER_PROF, &tv, nullptr);
    if (g_rips) {
        if (FILE* f = std::fopen(std::getenv("QUANTA_PROF_RIP"), "w")) {
            const uint32_t n = std::min(g_nrips.load(), kMaxRips);
            for (uint32_t i = 0; i < n; i++) std::fprintf(f, "%lx\n", static_cast<unsigned long>(g_rips[i]));
            std::fclose(f);
        }
        // Where the program and its libraries were loaded, to name the addresses outside the generated code.
        std::string mp = std::string(std::getenv("QUANTA_PROF_RIP")) + ".maps";
        if (FILE* in = std::fopen("/proc/self/maps", "r")) {
            if (FILE* out = std::fopen(mp.c_str(), "w")) {
                char buf[4096];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof buf, in)) > 0) std::fwrite(buf, 1, n, out);
                std::fclose(out);
            }
            std::fclose(in);
        }
    }
    std::vector<const Slot*> order;
    for (const Slot& sl : g_slots) if (sl.fn) order.push_back(&sl);
    std::sort(order.begin(), order.end(), [](const Slot* x, const Slot* y) { return x->jit + x->interp > y->jit + y->interp; });
    std::fprintf(stderr, "[prof] samples=%u in generated code=%u (%.1f%%) idle=%u\n", g_total, g_total_jit, g_total ? 100.0 * g_total_jit / g_total : 0.0, g_idle);
    for (size_t i = 0; i < order.size() && i < 30; i++) {
        const Slot& sl = *order[i];
        // (a function sampled early can have been collected since: its state is read only from a cell that is still a live object at that address)
        const Heap::ProbeResult live = Heap::exact_cell(sl.fn);
        const bool alive = live.cell == sl.fn && live.kind == CellKind::Object && static_cast<const Object*>(live.cell)->get_type() == Object::ObjectType::Function;
        const FunctionExecutable* pe = alive ? sl.fn->get_executable().get() : nullptr;
        const BytecodeChunk* lc = pe ? pe->bytecode_chunk.get() : nullptr;
        std::fprintf(stderr, "[prof] %5.1f%%  jit=%-6u interp=%-6u  %4u bytes  entry=%d(now %d calls %u verdict %u jit_state %u units %zu)  chunk=%p  %s\n", g_total ? 100.0 * (sl.jit + sl.interp) / g_total : 0.0,
                     sl.jit, sl.interp, sl.bytes, sl.entry, lc ? int(lc->opt_entry) : -1, lc ? unsigned(lc->opt_calls) : 0u, lc ? unsigned(lc->inline_state) : 0u, lc ? unsigned(lc->jit_state) : 0u,
                     lc && lc->jit ? lc->jit->opt_units.size() : size_t(0), static_cast<const void*>(lc), sl.name);
        std::fprintf(stderr, "[prof]          in %s\n", sl.file);
    }
    if (std::getenv("QUANTA_PROF_PC")) {
        std::vector<const PcSlot*> pv;
        for (const PcSlot& ps : g_pcs) if (ps.fn) pv.push_back(&ps);
        std::sort(pv.begin(), pv.end(), [](const PcSlot* x, const PcSlot* y) { return x->n > y->n; });
        for (size_t i = 0; i < pv.size() && i < 400; i++) {
            const PcSlot& ps = *pv[i];
            const char* opn = ps.op < static_cast<int>(Op::kCount) ? op_name(static_cast<Op>(ps.op)) : "?";
            std::fprintf(stderr, "[profpc] %5.1f%% %-10s pc=%-5u %s\n", g_total ? 100.0 * ps.n / g_total : 0.0, ps.name[0] ? ps.name : "?", ps.pc, opn);
        }
    }
}
}  // namespace prof
#endif

void init_once() {
    static bool done = false;
    if (done) return;
    done = true;
#if defined(__linux__) && defined(__x86_64__)
    if (std::getenv("QUANTA_PROF")) prof::start();
#endif
    const char* e = std::getenv("QUANTA_JIT");
    g_cfg.enabled = !(e && (e[0] == '0'));
    g_cfg.opt = true;       // the optimizing tier is on unless QUANTA_OPT=0
    if (const char* o = std::getenv("QUANTA_OPT")) g_cfg.opt = o[0] != '0';
    if (const char* l = std::getenv("QUANTA_JIT_LOG")) g_cfg.log = l[0] && l[0] != '0';
    if (const char* s = std::getenv("QUANTA_JIT_TRACE")) g_cfg.trace = s[0] && s[0] != '0';
    if (const char* s = std::getenv("QUANTA_JIT_STATS")) g_cfg.stats = s[0] && s[0] != '0';
    if (const char* t = std::getenv("QUANTA_JIT_MODE")) g_cfg.mode = static_cast<uint32_t>(std::atoi(t));
    if (const char* t = std::getenv("QUANTA_JIT_MAXSLOW")) g_cfg.max_slow_per_entry = static_cast<uint32_t>(std::atoi(t));
    if (const char* t = std::getenv("QUANTA_JIT_THRESHOLD")) g_cfg.threshold = static_cast<uint32_t>(std::atoi(t));
    if (const char* t = std::getenv("QUANTA_JIT_MAXMAPPED_MB")) g_cfg.max_mapped_bytes = static_cast<size_t>(std::atoi(t)) << 20;  // the machine code kept at once, in megabytes
    if (const char* d = std::getenv("QUANTA_JIT_DUMP")) g_cfg.dump_dir = d;
    if (const char* m = std::getenv("QUANTA_JIT_MAXBYTES")) g_cfg.max_chunk_bytes = static_cast<uint32_t>(std::atoi(m));
    if (const char* m = std::getenv("QUANTA_JIT_MAXCALLS")) g_cfg.max_call_percent = static_cast<uint32_t>(std::atoi(m));
    if (const char* m = std::getenv("QUANTA_JIT_MAXSTEPS")) g_cfg.max_step_percent = static_cast<uint32_t>(std::atoi(m));
    if (const char* m = std::getenv("QUANTA_JIT_LIMIT")) g_cfg.limit = static_cast<uint32_t>(std::atoi(m));
    if (const char* m = std::getenv("QUANTA_JIT_SKIP")) g_cfg.skip = static_cast<uint32_t>(std::atoi(m));
    g_cfg.debug = g_cfg.stats || g_cfg.trace;
    // A collection at every safepoint is what QUANTA_GC_STRESS asks for, so the
    // back-edge countdown must not defer one.
    if (std::getenv("QUANTA_GC_STRESS")) g_cfg.safepoint_reload = 1;
    if ((g_cfg.enabled || g_cfg.opt) && !selfcheck()) {
        g_cfg.enabled = false;
        g_cfg.opt = false;
        if (g_cfg.log) std::fprintf(stderr, "[jit] disabled: self-check failed\n");
    }
}

// ---------------------------------------------------------------------------
// Runtime helpers called from generated code. All noexcept: nothing may unwind
// through a native frame.
// ---------------------------------------------------------------------------

// Learns the inline caches of a GetNamed/SetNamed site from what the
// interpreter has learned in the chunk's feedback slot, which is the only thing
// they trust: the own entries (data slots, as the interpreter's fast handlers
// try them) and, for a read, the inherited ones under the conditions
// h_GetNamedFast checks. `block` is the site's first entry in JitCode::ics.
// Cheap when nothing changed: the feedback's shape counts are the signature.
void learn_ic(Frame* f, JitCode* jc, uint32_t pc, uint32_t block) noexcept {
    if (block + JitIC::kWays > jc->ics.size()) return;
    const uint32_t fb_index = read_u16(jc->code_copy.data(), pc + 4);
    if (fb_index >= f->chunk->feedback.size()) return;
    const FeedbackBody* fb = f->chunk->feedback[fb_index].peek();
    if (!fb) return;
    JitIC* ics = &jc->ics[block];
    // What the copy below depends on besides the entry counts: which inherited entries are current, and the
    // two epochs they were checked against. An epoch moves whenever any prototype or descriptor changes,
    // which retires the copy's inherited ways (the stub compares it) while the feedback is refreshed by the
    // interpreter without the counts moving -- a copy judged only by the counts then stayed retired for good,
    // and every read of an inherited method went to the helper.
    const uint64_t proto_now = Object::proto_epoch();
    const uint64_t desc_now = Object::descriptor_epoch();
    uint32_t current_proto = 0;
    if (!fb->proto_mega) {
        for (uint8_t k = 0; k < fb->proto_count; k++) {
            const FeedbackSlot::ProtoEntry& pe = fb->proto_entries[k];
            if (pe.proto_epoch == proto_now && (!pe.from_descriptor || pe.desc_epoch == desc_now)) current_proto++;
        }
    }
    const uint32_t sig = 0x80000000u | fb->count | (static_cast<uint32_t>(fb->proto_count) << 8) |
                         (static_cast<uint32_t>(fb->mega) << 16) | (static_cast<uint32_t>(fb->proto_mega) << 17) |
                         (static_cast<uint32_t>(f->feedback_rooted) << 18) | ((current_proto & 7u) << 19);
    const uint32_t epochs = static_cast<uint32_t>(proto_now) * 2654435761u ^ static_cast<uint32_t>(desc_now);
    if (ics[0].signature == sig && ics[0].pad == epochs) return;
    const bool is_set = static_cast<Op>(f->chunk->code[pc]) == Op::SetNamed;
    JitIC fresh[JitIC::kWays];
    uint32_t n = 0;
    if (!fb->mega) {
        for (uint8_t k = 0; k < fb->count && n < JitIC::kWays; k++) {
            const FeedbackSlot::Entry& e = fb->entries[k];
            if (!e.shape() || e.is_accessor) continue;
            fresh[n].shape_word = reinterpret_cast<uint64_t>(e.shape()) | JitObjectLayout::kOrdinaryType | (e.word & JitObjectLayout::kApartBit);
            fresh[n].slot = e.slot_index;
            fresh[n].kind = JitIC::Own;
            n++;
        }
    }
    if (!is_set && f->feedback_rooted && fb->proto_count != 0 && !fb->proto_mega) {
        for (uint8_t k = 0; k < fb->proto_count && n < JitIC::kWays; k++) {
            const FeedbackSlot::ProtoEntry& pe = fb->proto_entries[k];
            if (!pe.receiver_shape || !pe.prototype || pe.is_getter || pe.is_setter ||
                pe.proto_epoch != Object::proto_epoch()) continue;
            JitIC& ic = fresh[n];
            ic.shape_word = reinterpret_cast<uint64_t>(pe.receiver_shape) | JitObjectLayout::kOrdinaryType | (pe.receiver_word & JitObjectLayout::kApartBit);
            ic.proto_word = reinterpret_cast<uint64_t>(pe.prototype);
            ic.proto_epoch = pe.proto_epoch;
            if (pe.absent) {
                // A name nothing on the chain has: the shape says the receiver does not, and the epoch says
                // the chain has not changed, so the read is undefined. Served as a value copied out of the
                // chain, which is what it is (the descriptor epoch is only read, not relied on).
                ic.kind = JitIC::ProtoValue;
                ic.value = Value();
                ic.desc_epoch = Object::descriptor_epoch();
            } else if (pe.from_descriptor) {
                ic.kind = JitIC::ProtoValue;
                ic.value = pe.cached_value;
                ic.desc_epoch = pe.desc_epoch;
            } else if (pe.holder) {
                ic.kind = JitIC::ProtoSlot;
                ic.holder = pe.holder;
                ic.slot = pe.slot_index;
            } else {
                continue;
            }
            n++;
        }
    }
    for (uint32_t k = 0; k < JitIC::kWays; k++) ics[k] = fresh[k];   // unused entries stay Empty
    ics[0].signature = sig;
    ics[0].pad = epochs;
}

// Runs the one instruction at `pc` through the interpreter's own handler and
// returns to generated code at whichever instruction the handler stops before.
//
// How it stops: the interpreter's handlers tail-call straight into the next
// instruction, so the way to run exactly one is to make the next one a handler
// that returns. The JIT keeps a private copy of the bytecode (`code_copy`),
// identical to the chunk's, and for the duration of a step overwrites with
// kHaltOp the opcode byte of every place the instruction may continue at: the
// instruction after it, a branch target, and the chunk's exception handlers.
// h_JitHalt records where it stopped and returns. Frame::code points at the
// copy meanwhile; every other piece of state is the chunk's own.
//
// Stopping at *any* instruction boundary is a valid place to resume (the
// generated code has a label for each one), which is why it does not matter
// that a nested activation of the same chunk can run into a stop byte written
// by an outer step: it just stops there, early, and resumes natively.
//
// Returns the pc to continue at, or a kStep* code.
int32_t step_impl(Frame* f, uint32_t pc, uint32_t target, uint32_t ic_index) noexcept {
    JitCode* jc = f->chunk->jit.get();
    jc->slow++;
    const uint32_t size = jc->code_size;
    if (__builtin_expect(g_cfg.debug, 0)) {
        if (g_cfg.stats) { g_cfg.steps[f->chunk->code[pc]]++; g_cfg.step_total++; note_site(*f->chunk, pc); }
        if (g_cfg.trace) std::fprintf(stderr, "[jit] step pc=%u op=%u\n", pc, f->chunk->code[pc]);
    }

    const uint8_t op = f->chunk->code[pc];
    // The length the code generator decoded this instruction with. Not passed in: the
    // Microsoft ABI has four argument registers and a fifth would go on the stack.
    const uint32_t len = 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(op)));
    const uint8_t* saved_code = f->code;
    f->jit_halted = false;
    Value result;
    bool threw = false;

    if (target == kNoOperand && !jc->has_handlers && len <= 15) {
        // Nothing can leave this instruction except by falling through (no branch,
        // and no handler table for an exception to be routed through), so the
        // interpreter can run it on a private copy of just its own bytes with the
        // stop byte behind them. Frame::code is offset so the handler's usual
        // `code[pc + n]` lands in the copy while `pc` stays the chunk's real one
        // (positions, stack traces and instr_pc all want that).
        uint8_t stub[16];
        const uint8_t* src = f->chunk->code.data() + pc;
        if (pc + 16 <= size) {                        // two fixed-size copies, not a call to memcpy
            uint64_t lo, hi;
            std::memcpy(&lo, src, 8);
            std::memcpy(&hi, src + 8, 8);
            std::memcpy(stub, &lo, 8);
            std::memcpy(stub + 8, &hi, 8);
        } else {
            std::memcpy(stub, src, len);
        }
        stub[len] = kHaltOp;
        f->code = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(stub) - pc);
        try {
            result = kHandlers[op](*f, pc, f->acc, f->regs, f->code);
        } catch (...) {
            g_pending_exc = std::current_exception();
            threw = true;
        }
        f->code = saved_code;
    } else {
        uint8_t* code = jc->code_copy.data();
        struct Patch { uint32_t off; uint8_t orig; };
        constexpr uint32_t kMaxPatches = 12;
        Patch patches[kMaxPatches];
        uint32_t np = 0;
        auto patch = [&](uint32_t off) {
            if (off == pc || off >= size || np == kMaxPatches) return;   // [size] is a permanent stop byte
            for (uint32_t i = 0; i < np; i++) if (patches[i].off == off) return;
            patches[np++] = {off, code[off]};
            code[off] = kHaltOp;
        };
        patch(pc + len);
        if (target != kNoOperand) patch(target);
        for (uint32_t h : jc->handler_pcs) patch(h);
        // The instruction being stepped must read as itself even if an outer
        // activation of this same chunk (a recursive call, mid-step) has a stop
        // byte over it: handlers such as the fused ones read their own opcode back
        // from the code they run on.
        const uint8_t at_pc = code[pc];
        code[pc] = op;
        f->code = code;
        try {
            result = kHandlers[op](*f, pc, f->acc, f->regs, f->code);
        } catch (...) {
            g_pending_exc = std::current_exception();
            threw = true;
        }
        f->code = saved_code;
        while (np > 0) { --np; code[patches[np].off] = patches[np].orig; }
        code[pc] = at_pc;
    }

    if (threw) return kStepRethrow;
    if (f->jit_halted) {
        f->jit_halted = false;
        const uint32_t npc = f->pc;
        if (npc >= size) { return kStepFinished; }   // fell off the end: cannot happen in well-formed bytecode
        if (ic_index != kNoOperand) learn_ic(f, jc, pc, ic_index);
        if (jc->native_off[npc] == 0) return kStepBail;   // not an instruction start: let the interpreter sort it out
        return static_cast<int32_t>(npc);
    }
    f->acc = result;
    return kStepFinished;
}

QUANTA_JIT_ABI int32_t step(Frame* f, uint32_t pc, uint32_t target, uint32_t ic_index) noexcept {
    if (__builtin_expect(g_cfg.stats, 0)) {
        const uint8_t op = f->chunk->code[pc];
        const uint64_t t0 = cycle_counter();
        const int32_t r = step_impl(f, pc, target, ic_index);
        g_cfg.step_cycles[op] += cycle_counter() - t0;
        return r;
    }
    return step_impl(f, pc, target, ic_index);
}

// step() with the opcode known at compile time. A step's cost is dominated by the one indirect call into
// the interpreter's handler; made from a single place in step_impl it is predicted from a history of every
// opcode the program steps, made from one place per opcode it is the same target every time. Only the
// common shape is specialised (nothing leaves the instruction but falling through, no try region, bytes
// that fit the copy); anything else is step()'s.
template <int N>
QUANTA_JIT_ABI int32_t step_k(Frame* f, uint32_t pc, uint32_t target, uint32_t ic_index) noexcept {
    constexpr uint8_t op = static_cast<uint8_t>(N);
    JitCode* jc = f->chunk->jit.get();
    const uint32_t len = 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(op)));
    const uint32_t size = jc->code_size;
    if (__builtin_expect(g_cfg.debug, 0) || target != kNoOperand || jc->has_handlers || (f->chunk->handlers && !f->chunk->handlers->empty()) || len > 15 || pc + 16 > size)
        return step(f, pc, target, ic_index);
    jc->slow++;
    const uint8_t* saved_code = f->code;
    f->jit_halted = false;
    uint8_t stub[16];
    const uint8_t* src = f->chunk->code.data() + pc;
    uint64_t lo, hi;
    std::memcpy(&lo, src, 8);
    std::memcpy(&hi, src + 8, 8);
    std::memcpy(stub, &lo, 8);
    std::memcpy(stub + 8, &hi, 8);
    stub[len] = kHaltOp;
    f->code = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(stub) - pc);
    Value result;
    try {
        result = kHandlers[op](*f, pc, f->acc, f->regs, f->code);
    } catch (...) {
        g_pending_exc = std::current_exception();
        f->code = saved_code;
        return kStepRethrow;
    }
    f->code = saved_code;
    if (f->jit_halted) {
        f->jit_halted = false;
        const uint32_t npc = f->pc;
        if (npc >= size) return kStepFinished;
        if (ic_index != kNoOperand) learn_ic(f, jc, pc, ic_index);
        if (jc->native_off[npc] == 0) return kStepBail;
        return static_cast<int32_t>(npc);
    }
    f->acc = result;
    return kStepFinished;
}

using StepFn = int32_t (QUANTA_JIT_ABI *)(Frame*, uint32_t, uint32_t, uint32_t) noexcept;
template <size_t... I>
constexpr std::array<StepFn, 256> make_step_table(std::index_sequence<I...>) {
    return {{&step_k<static_cast<int>(I)>...}};
}
const std::array<StepFn, 256> kStepFns = make_step_table(std::make_index_sequence<256>{});

// The handler search CHECK_EXC does: the narrowest try region covering `pc`.
int32_t find_handler(const BytecodeChunk& chunk, uint32_t pc) noexcept {
    int32_t handler_pc = -1;
    uint32_t best_width = UINT32_MAX;
    if (chunk.handlers) for (const auto& h : *chunk.handlers) {
        if (pc >= h.start_pc && pc < h.end_pc) {
            const uint32_t width = h.end_pc - h.start_pc;
            if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
        }
    }
    return handler_pc;
}

// What CHECK_EXC does after a call that may have left an exception pending, then
// the safepoint the call handlers end with. Returns the pc to continue at.
[[gnu::always_inline]] inline int32_t after_op(Frame* f, JitCode* jc, uint32_t pc, uint32_t next) noexcept {
    if (f->ctx->has_exception()) {
        const int32_t handler_pc = find_handler(*f->chunk, pc);
        if (handler_pc < 0) { f->acc = Value(); return kStepFinished; }
        f->acc = f->ctx->get_exception();
        f->ctx->clear_exception();
        if (static_cast<uint32_t>(handler_pc) >= jc->code_size || jc->native_off[handler_pc] == 0) {
            f->pc = static_cast<uint32_t>(handler_pc);
            return kStepBail;
        }
        return handler_pc;
    }
    return static_cast<int32_t>(next);
}

[[gnu::always_inline]] inline int32_t after_call(Frame* f, JitCode* jc, uint32_t pc, uint32_t next) noexcept {
    const int32_t r = after_op(f, jc, pc, next);
    if (r == static_cast<int32_t>(next)) {
        // The result of the call is in Frame::acc and nowhere else, and a frame of a stackless call (an arena slot, which is malloc'd memory)
        // is not something the collector scans: the poll would free what the call returned. A copy on this stack is what it does see.
        const Value result = f->acc;
        __asm__ volatile("" : : "m"(result) : "memory");
        Collector::safepoint();
        __asm__ volatile("" : : "m"(result) : "memory");
    }
    return r;
}

// ---------------------------------------------------------------------------
// Fast helpers: the fast paths of the interpreter's handlers, for the cases
// the generated code does not inline. Each answers "handled" (1, with the
// result in Frame::acc where there is one) or "not mine" (0), and a 0 changes
// nothing, so the caller simply steps the instruction. They are plain
// functions of the same Frame the handlers use and never throw.
// ---------------------------------------------------------------------------

// GetNamed / GetNamedStar beyond the monomorphic own and inherited reads the
// generated code makes itself: the rest of h_GetNamedFast / h_GetNamedRest,
// minus the paths that call a getter (a call can throw and re-enter; the step
// does those).
int fast_get_named_impl(Frame* f, uint32_t pc, uint32_t ic_index) noexcept {
    f->chunk->jit->slow++;
    if (__builtin_expect(g_cfg.debug && g_cfg.stats, 0)) {
        note_site(*f->chunk, pc);
        if (g_cfg.trace && ic_index != kNoOperand && ic_index < f->chunk->jit->ics.size()) {
            const Value& rv = f->regs[f->chunk->code[pc + 1]];
            uint64_t shape_word = 0;
            if (rv.is_object()) shape_word = *reinterpret_cast<const uint64_t*>(reinterpret_cast<const char*>(rv.as_object()) + JitObjectLayout::shape());
            const JitIC& ic = f->chunk->jit->ics[ic_index];
            static int budget = 40; static uint64_t calls = 0; calls++;
            if (calls > 3000000 && budget-- > 0) std::fprintf(stderr, "[jit] get_named miss pc=%u recv_obj=%d shape_word=%llx ic.kind=%u ic.shape=%llx\n", pc, rv.is_object(),
                (unsigned long long)shape_word, ic.kind, (unsigned long long)ic.shape_word);
        }
    }
    const uint8_t* code = f->chunk->code.data();
    const Value& receiver = f->regs[code[pc + 1]];
    const FeedbackBody& fb = f->chunk->feedback[read_u16(code, pc + 4)].read();
    if (fb.own_desc_receiver() != nullptr && fb.own_desc_epoch() == Object::descriptor_epoch() &&
        as_object_like(receiver) == fb.own_desc_receiver()) {
        f->acc = fb.own_desc_value();
        return 1;
    }
    if (receiver.is_object()) {
        Object* obj = receiver.as_object();
        const auto type = obj->get_type();
        if (type == Object::ObjectType::Array) {
            if (fb.array_length && obj->has_only_dense_elements()) {
                f->acc = Value(static_cast<double>(obj->element_count()));
                return 1;
            }
            if (f->feedback_rooted && f->chunk->name_at(read_u16(code, pc + 2)) != "length" &&
                inherited_data_entry(fb, obj, f->acc)) {
                return 1;
            }
        } else if (type == Object::ObjectType::Map || type == Object::ObjectType::Set) {
            if (f->feedback_rooted && f->chunk->name_at(read_u16(code, pc + 2)) != "size" &&
                inherited_data_entry(fb, obj, f->acc)) {
                return 1;
            }
        } else if (shape_fast_path_ok(type)) {
            Shape* own_shape = obj->get_shape();
            for (uint8_t k = 0; k < fb.count; k++) {
                const FeedbackSlot::Entry& cand = fb.entries[k];
                if (cand.shape() != own_shape) continue;
                cand.met(obj->raw_shape_word());
                if (obj->has_any_descriptor_override()) break;
                if (const Value* slot = obj->get_shape_slot_unchecked(cand.slot_index)) {
                    if (!cand.is_accessor) { f->acc = *slot; return 1; }
                }
                break;
            }
            if (f->feedback_rooted && !fb.proto_mega && fb.proto_count > 0 && !obj->has_any_descriptor_override()) {
                Shape* rs = obj->get_shape();
                Object* p0 = obj->get_prototype_raw();
                const uint64_t pep = Object::proto_epoch();
                for (uint8_t k = 0; k < fb.proto_count; k++) {
                    const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                    if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                        if (pe.absent) { f->acc = Value(); return 1; }
                        if (pe.is_getter) return 0;
                        if (pe.from_descriptor) {
                            if (pe.desc_epoch == Object::descriptor_epoch()) { f->acc = pe.cached_value; return 1; }
                        } else if (const Value* hs = pe.holder->get_shape_slot_unchecked(pe.slot_index)) {
                            f->acc = *hs;
                            return 1;
                        }
                        return 0;
                    }
                }
            }
        }
    } else if (receiver.is_function()) {
        Object* obj = receiver.as_object();
        if (f->feedback_rooted && !fb.proto_mega && fb.proto_count > 0 && !obj->has_any_descriptor_override() &&
            function_proto_read_cacheable(f->chunk->name_at(read_u16(code, pc + 2)))) {
            Shape* rs = obj->get_shape();
            Object* p0 = obj->get_prototype_raw();
            const uint64_t pep = Object::proto_epoch();
            for (uint8_t k = 0; k < fb.proto_count; k++) {
                const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                    if (pe.absent) { f->acc = Value(); return 1; }
                    if (pe.is_getter) return 0;
                    if (pe.from_descriptor) {
                        if (pe.desc_epoch == Object::descriptor_epoch()) { f->acc = pe.cached_value; return 1; }
                    } else if (const Value* hs = pe.holder->get_shape_slot_unchecked(pe.slot_index)) {
                        f->acc = *hs;
                        return 1;
                    }
                    return 0;
                }
            }
        }
    } else {
        if (fb.prim_valid() && !fb.prim_is_getter() && fb.prim_desc_epoch() == Object::descriptor_epoch()) {
            using PK = Context::PrimitiveKind;
            PK kind = receiver.is_string()  ? PK::String
                    : receiver.is_number()  ? PK::Number
                    : receiver.is_boolean() ? PK::Boolean
                    : receiver.is_bigint()  ? PK::BigInt
                    : receiver.is_symbol()  ? PK::Symbol
                                            : PK::Count;
            if (kind != PK::Count && Context::primitive_prototype(kind) == fb.prim_proto()) {
                f->acc = fb.prim_value();
                return 1;
            }
        }
    }
    return 0;
}

QUANTA_JIT_ABI int fast_get_named(Frame* f, uint32_t pc, uint32_t ic_index) noexcept {
    const int handled = fast_get_named_impl(f, pc, ic_index);
    // The interpreter has already learned this site (that is what let the helper
    // answer), so the generated code's own cache can copy it now rather than wait
    // for a step that will never come.
    if (handled && ic_index != kNoOperand) learn_ic(f, f->chunk->jit.get(), pc, ic_index);
    return handled;
}

// SetNamed beyond the monomorphic own-slot store: the other learned shapes and
// the new-property transition cache (h_SetNamedFast / h_SetNamedRest).
int fast_set_named_impl(Frame* f, uint32_t pc) noexcept {
    f->chunk->jit->slow++;
    const uint8_t* code = f->chunk->code.data();
    const Value& receiver = f->regs[code[pc + 1]];
    const Value& acc = f->acc;
    if (!receiver.is_object()) return 0;
    Object* obj = receiver.as_object();
    if (!shape_fast_path_ok(obj->get_type())) return 0;
    const FeedbackBody& fb = f->chunk->feedback[read_u16(code, pc + 4)].read();
    Shape* own_shape = obj->get_shape();
    // The add the site has seen (h_SetNamedTransition's own test, in its order): a site that adds a property
    // has no own entry to find first, and the key is never looked up by name.
    if (!fb.transition_mega && fb.transition_count != 0) {
        const FeedbackSlot::TransitionEntry& te = fb.transitions[0];
        if (te.from_shape && te.from_shape == own_shape && te.prototype == obj->get_prototype_raw() &&
            te.proto_epoch == Object::proto_epoch() && obj->is_extensible() && !obj->has_any_descriptor_override()) {
            if (store_needs_barrier(acc)) Collector::write_barrier(obj);
            if (!obj->add_shape_property_in_place(acc, te.to_shape)) {
                obj->add_shape_property_cached(f->chunk->name_at(read_u16(code, pc + 2)), acc, te.to_shape);
            }
            return 1;
        }
    }
    for (uint8_t k = 0; k < fb.count; k++) {
        const FeedbackSlot::Entry& e = fb.entries[k];
        if (e.shape() != own_shape || e.is_accessor) continue;
        e.met(obj->raw_shape_word());
        if (obj->has_any_descriptor_override()) break;
        if (Value* slot = obj->get_shape_slot_unchecked(e.slot_index)) {
            write_barrier_for(obj, acc);
            obj->note_slot_store(slot, acc);
            *slot = acc;
            return 1;
        }
        break;
    }
    if (!fb.transition_mega && own_shape && obj->is_extensible()) {
        Object* proto0 = obj->get_prototype_raw();
        const uint64_t epoch = Object::proto_epoch();
        for (uint8_t i = 0; i < fb.transition_count; i++) {
            const auto& te = fb.transitions[i];
            if (te.from_shape != own_shape || te.prototype != proto0 || te.proto_epoch != epoch) continue;
            const std::string& name = f->chunk->name_at(read_u16(code, pc + 2));
            if (obj->has_descriptor_override(name)) break;
            write_barrier_for(obj, acc);
            obj->add_shape_property_cached(name, acc, te.to_shape);
            return 1;
        }
    }
    return 0;
}

QUANTA_JIT_ABI int fast_set_named(Frame* f, uint32_t pc, uint32_t ic_index) noexcept {
    const int handled = fast_set_named_impl(f, pc);
    // A store's cache holds own slots only (learn_ic): a site that has none, which is every site that adds
    // a property, has nothing to copy.
    if (handled && ic_index != kNoOperand) {
        const FeedbackBody* fb = f->chunk->feedback[read_u16(f->chunk->code.data(), pc + 4)].peek();
        if (fb && fb->count != 0) learn_ic(f, f->chunk->jit.get(), pc, ic_index);
    }
    return handled;
}

// LdaLookup / LdaLookupStar: every cached form (h_LdaLookupFast).
QUANTA_JIT_ABI int fast_lookup(Frame* f, uint32_t pc) noexcept {
    f->chunk->jit->slow++;
    const auto& entry = f->lookup_cache_data[read_u16(f->chunk->code.data(), pc + 1)];
    if (entry.shadow_epoch != Environment::binding_shadow_epoch()) return 0;
    if (entry.dict_desc()) {
        Object* bo = entry.env->get_binding_object();
        if (bo && !bo->get_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
            entry.dict_desc()->is_data_descriptor()) {
            f->acc = entry.dict_desc()->get_value();
            return 1;
        }
    } else if (entry.obj_shape()) {
        Object* bo = entry.env->get_binding_object();
        if (bo && bo->get_shape() == entry.obj_shape() && entry.descriptor_epoch == Object::descriptor_epoch()) {
            if (const Value* s = bo->get_shape_slot_unchecked(entry.obj_slot_index)) {
                f->acc = *s;
                return 1;
            }
        }
    } else if (entry.slot()) {
        f->acc = *entry.slot();
        return 1;
    }
    return 0;
}

// StaLookup / CheckLookupResolvable / StaLookupChecked: the cached forms of
// h_StaLookupFast, h_CheckLookupResolvableFast and h_StaLookupCheckedFast. A
// top-level script's own `let`/`var` that a loop writes is stored through here.
// kind 0 StaLookup, 1 CheckLookupResolvable, 2 StaLookupChecked.
QUANTA_JIT_ABI int fast_sta_lookup(Frame* f, uint32_t pc, uint32_t kind) noexcept {
    if (!f->lookup_cache_data) return 0;
    const uint8_t* code = f->chunk->code.data();
    const uint32_t name_at = kind == 2 ? pc + 2 : pc + 1;
    const auto& entry = f->lookup_cache_data[read_u16(code, name_at)];
    if (entry.shadow_epoch != Environment::binding_shadow_epoch()) return 0;
    if (kind == 1) {
        if (entry.slot() && !entry.obj_shape()) { f->acc = Value(true); return 1; }
        if (entry.obj_shape()) {
            Object* bo = entry.env->get_binding_object();
            if (bo && bo->get_shape() == entry.obj_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
                bo->get_shape_slot_unchecked(entry.obj_slot_index)) {
                f->acc = Value(true);
                return 1;
            }
        }
        return 0;
    }
    if (kind == 2) {
        const Value& resolved = f->regs[code[pc + 1]];
        if (!(resolved.is_boolean() && resolved.as_boolean())) return 0;
    }
    if (!entry.writable) return 0;
    const Value acc = f->acc;
    if (entry.slot() && !entry.obj_shape()) {
        Collector::write_barrier_env_for(entry.env, acc);
        *entry.slot() = acc;
        return 1;
    }
    if ((entry.obj_shape() || entry.dict_desc()) && store_via_object_entry(entry, acc)) return 1;
    return 0;
}

// The environment-slot forms (h_LdaEnvSlotFast, h_StaEnvSlotFast and their
// hop-walking counterparts): kind 0 LdaEnvSlot, 1 StaEnvSlot, 2 LdaEnvSlotAt,
// 3 StaEnvSlotAt.
QUANTA_JIT_ABI int fast_env_slot(Frame* f, uint32_t pc, uint32_t kind) noexcept {
    const uint8_t* code = f->chunk->code.data();
    Environment* env = frame_lexical_env(*f);
    uint32_t slot, name_at;
    if (kind >= 2) {
        for (uint8_t h = code[pc + 1]; h > 0 && env; h--) env = env->get_outer();
        slot = code[pc + 2]; name_at = pc + 3;
    } else {
        slot = code[pc + 1]; name_at = pc + 2;
    }
    if (!env) return 0;
    auto* e = env->inline_slot_interned(slot, f->chunk->names[read_u16(code, name_at)]);
    if (!e || !e->slot.initialized) return 0;
    if (kind & 1) {
        if (!e->slot.mutable_flag) return 0;
        Collector::write_barrier_env_for(env, f->acc);
        e->slot.value = f->acc;
    } else {
        f->acc = e->slot.value;
    }
    return 1;
}

// DefineOwn (h_DefineOwnFast): an object literal's property on a plain object, whether the site's object
// already has the literal's final shape (Op::CreateObjectT) or the add is the transition the site has seen.
// Not handled -- 0 -- is anything h_DefineOwnFast sends on: the step does it.
QUANTA_JIT_ABI int fast_define_own(Frame* f, uint32_t pc, uint32_t) noexcept {
    const uint8_t* code = f->chunk->code.data();
    const Value& target = f->regs[code[pc + 1]];
    if (!target.is_object()) return 0;
    Object* obj = target.as_object();
    if (!(shape_fast_path_ok(obj->get_type()) && obj->is_extensible() && !obj->has_any_descriptor_override())) return 0;
    const FeedbackBody* fb = f->chunk->feedback[read_u16(code, pc + 4)].peek();
    if (!fb) return 0;
    const Value& acc = f->acc;
    if (fb->lit_shape() && fb->lit_shape() == obj->get_shape()) {
        obj->note_slot_store(obj->shape_slot_for_cached_index(fb->lit_slot()), acc);
        *obj->shape_slot_for_cached_index(fb->lit_slot()) = acc;
        if (store_needs_barrier(acc)) Collector::write_barrier(obj);
        return 1;
    }
    if (fb->transition_mega || fb->transition_count == 0) return 0;
    const FeedbackSlot::TransitionEntry& te = fb->transitions[0];
    if (te.from_shape != obj->get_shape()) return 0;
    if (store_needs_barrier(acc)) Collector::write_barrier(obj);
    return obj->add_shape_property_in_place(acc, te.to_shape) ? 1 : 0;
}

// CreateObjectT once the literal has learned its shape (h_CreateObjectT); before that the step learns it.
QUANTA_JIT_ABI int fast_create_object_t(Frame* f, uint32_t pc, uint32_t) noexcept {
    const auto& t = f->chunk->ic_feedback->literal_templates[read_u16(f->chunk->code.data(), pc + 1)];
    if (!t.shape) return 0;
    Object* obj;
    if (t.count <= 16) {
        obj = ObjectFactory::create_object_with_slots((t.count + 1u) & ~1u).release();
    } else {
        obj = ObjectFactory::create_object().release();
        obj->reserve_property_slots(t.count);
    }
    obj->adopt_literal_shape(t.shape, t.count);
    Engine::fixup_new_object_realm(obj, f->ctx);
    f->acc = Value(obj);
    return 1;
}

// The by-name environment forms (h_LdaEnvFast, h_gen_StaEnvInit, h_gen_EnterLoopEnv, h_gen_ExitLoopEnv): none of
// them can throw or run script, so they are plain calls here instead of steps. kind: 0 LdaEnv, 1 LdaEnvStar
// (the value is also stored in the register the instruction names), 2 StaEnvInit, 3 EnterLoopEnv, 4 ExitLoopEnv.
QUANTA_JIT_ABI int fast_env_name(Frame* f, uint32_t pc, uint32_t kind) noexcept {
    const uint8_t* code = f->chunk->code.data();
    if (kind == 4) { frame_pop_block_scope(*f); return 1; }
    if (kind == 3) {
        const uint16_t idx = read_u16(code, pc + 1);
        const auto& vars = f->chunk->env->loop_envs[idx];
        frame_push_block_scope(*f, vars.size());
        Environment* env = frame_lexical_env(*f);
        const auto& keys = loop_env_keys_for(*f->chunk, idx);
        if (seed_scope_bindings(env, vars, keys, nullptr)) return 1;
        for (size_t i = 0; i < vars.size(); i++) {
            const auto& v = vars[i];
            if (v.is_lexical) {
                env->create_uninitialized_binding_interned(keys[i], !v.is_const);
                if (v.is_const) env->mark_const_binding(v.name);
            } else {
                env->create_binding_interned(keys[i], Value(), true);
            }
        }
        return 1;
    }
    const std::string* key = f->chunk->names[read_u16(code, pc + 1)];
    Environment* env = frame_lexical_env(*f);
    if (!env) return 0;
    if (kind == 2) {
        env->initialize_binding_interned(key, f->acc);
        return 1;
    }
    static const std::string* kThis = Shape::intern("this");
    if (key == kThis) return 0;
    Value out;
    if (!env->try_read_declarative_chain(key, out)) return 0;
    f->acc = out;
    return 1;
}

// SetKeyed's element stores (h_SetKeyedFast / h_SetKeyedElement): an in-range or
// appending store to a dense array, and a typed-array number store.
QUANTA_JIT_ABI int fast_set_keyed(Frame* f, uint32_t pc) noexcept {
    f->chunk->jit->slow++;
    const uint8_t* code = f->chunk->code.data();
    const Value& acc = f->acc;
    uint32_t index;
    if (!array_index_key(f->regs[code[pc + 2]], index)) return 0;
    const Value& recv = f->regs[code[pc + 1]];
    Object* dense;
    if (dense_element_store_slot(recv, index, dense) && dense->store_dense_element(index, acc)) return 1;
    if (acc.is_number()) {
        Object* obj = as_object_like(recv);
        if (obj && obj->get_type() == Object::ObjectType::TypedArray &&
            static_cast<TypedArrayBase*>(obj)->write_plain_number(index, acc.as_number())) {
            return 1;
        }
    }
    return 0;
}

// The binary operators' general path (every NUMERIC_/BITWISE_BINARY_HANDLER's
// `_slow`, and TestInstanceOf): acc = binary_slow(regs[r], acc), then the
// exception routing. `op` is the BinaryExpression::Operator.
QUANTA_JIT_ABI int32_t binary_op(Frame* f, uint32_t pc, uint32_t op) noexcept {
    JitCode* jc = f->chunk->jit.get();
    jc->slow++;
    if (__builtin_expect(g_cfg.stats, 0)) { g_cfg.steps[f->chunk->code[pc]]++; g_cfg.step_total++; }
    f->instr_pc = pc;
    try {
        const uint8_t* code = f->chunk->code.data();
        f->acc = binary_slow(*f->ctx, static_cast<BinOp>(op), f->regs[code[pc + 1]], f->acc);
    } catch (...) {
        g_pending_exc = std::current_exception();
        return kStepRethrow;
    }
    return after_op(f, jc, pc, pc + 2);
}

// Op::Call (kind 0) and Op::CallResolved (kind 1): the bodies of h_gen_Call and
// h_gen_CallResolved. A call is by far the most frequent thing the generated
// code cannot do inline, and routing it through `step` would pay the stop-byte
// machinery for an instruction that never needs it.
QUANTA_JIT_ABI int32_t call_op(Frame* f, uint32_t pc, uint32_t kind) noexcept {
    JitCode* jc = f->chunk->jit.get();
    if (__builtin_expect(g_cfg.stats, 0)) { g_cfg.steps[f->chunk->code[pc]]++; g_cfg.step_total++; }
    const uint8_t* code = f->chunk->code.data();
    Context& ctx = *f->ctx;
    f->instr_pc = pc;
    uint32_t next;
    try {
        const Value* regs = f->regs;
        Value receiver;
        uint32_t callee_reg, args_start, argc, name_idx;
        if (kind == 0 || kind == 2) {
            callee_reg = code[pc + 1]; args_start = code[pc + 2]; argc = code[pc + 3];
            name_idx = read_u16(code, pc + 4); next = pc + 6;
        } else {
            callee_reg = code[pc + 1]; receiver = regs[code[pc + 2]]; args_start = code[pc + 3]; argc = code[pc + 4];
            name_idx = read_u16(code, pc + 5); next = pc + 7;
        }
        const Value& callee = regs[callee_reg];
        std::span<const Value> call_args(regs + args_start, argc);
        Value acc;
        if (kind == 2) {
            // Op::Construct (h_gen_Construct).
            if (callee.is_function()) {
                Value old_new_target = ctx.get_new_target();
                ctx.set_new_target(callee);
                acc = callee.as_function()->construct(ctx, call_args);
                ctx.set_new_target(old_new_target);
            } else if (callee.is_object() && callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                acc = static_cast<Proxy*>(callee.as_object())->construct_trap(call_args);
            } else {
                ctx.throw_type_error(f->chunk->name_at(name_idx) + " is not a constructor");
            }
        } else if (callee.is_function()) {
            Function* fn = callee.as_function();
            // A pure native (Math.floor, charCodeAt) needs none of the layers between here
            // and the native itself. Not across realms: a native of another realm is called in
            // its own (call_native_in_realm), which only the general path does.
            if (fn->is_pure_native() && (!Engine::multi_engine() || !fn->runs_in_foreign_realm()) && !ctx.has_pending_construct_call() &&
                fn->call_pure_native(ctx, call_args, receiver, acc)) {
                f->acc = acc;
                return after_call(f, jc, pc, next);
            }
            acc = fn->fast_callable() ? fn->call_fast_gate(ctx, call_args, receiver)
                                      : fn->call_register_args(ctx, call_args, receiver);
        } else if (callee.is_object() && callee.as_object()->get_type() == Object::ObjectType::Proxy) {
            std::vector<Value> trap_args(call_args.begin(), call_args.end());
            acc = static_cast<Proxy*>(callee.as_object())->apply_trap(trap_args, receiver);
        } else {
            ctx.throw_type_error(f->chunk->name_at(name_idx) + " is not a function");
        }
        f->acc = acc;
    } catch (...) {
        g_pending_exc = std::current_exception();
        return kStepRethrow;
    }
    return after_call(f, jc, pc, next);
}

QUANTA_JIT_ABI void safepoint(Frame* f) noexcept {
    f->chunk->jit->rt.sp_counter = g_cfg.safepoint_reload;
    Collector::safepoint();
}

QUANTA_JIT_ABI void write_barrier(Object* obj) noexcept { Collector::write_barrier(obj); }

// ---------------------------------------------------------------------------
// The compiler.
// ---------------------------------------------------------------------------

struct Insn {
    uint32_t pc;
    uint8_t op;
    uint8_t len;
};

// Where an instruction's i16 jump offset sits (byte index from the opcode), or
// -1 when it never branches.
int branch_offset_pos(Op op) {
    switch (op) {
    case Op::Jump: case Op::JumpIfTrue: case Op::JumpIfFalse:
    case Op::JumpIfNotNullish: case Op::JumpIfNullish: case Op::JumpIfNotUndefined:
    case Op::JumpIfNotNumber: case Op::JumpIfNotString: case Op::JumpIfNotInt32:
        return 1;
    case Op::IteratorNextOrJump: return 3;
    case Op::TryCollectRestArray: return 4;
    default: return -1;
    }
}

// The BinaryExpression operator an arithmetic / comparison opcode stands for.
uint32_t binop_of(Op op) {
    using B = BinOp;
    switch (op) {
    case Op::Add: return static_cast<uint32_t>(B::ADD);
    case Op::Sub: return static_cast<uint32_t>(B::SUBTRACT);
    case Op::Mul: return static_cast<uint32_t>(B::MULTIPLY);
    case Op::Div: return static_cast<uint32_t>(B::DIVIDE);
    case Op::Mod: return static_cast<uint32_t>(B::MODULO);
    case Op::Exp: return static_cast<uint32_t>(B::EXPONENT);
    case Op::BitAnd: return static_cast<uint32_t>(B::BITWISE_AND);
    case Op::BitOr: return static_cast<uint32_t>(B::BITWISE_OR);
    case Op::BitXor: return static_cast<uint32_t>(B::BITWISE_XOR);
    case Op::Shl: return static_cast<uint32_t>(B::LEFT_SHIFT);
    case Op::Sar: return static_cast<uint32_t>(B::RIGHT_SHIFT);
    case Op::Shr: return static_cast<uint32_t>(B::UNSIGNED_RIGHT_SHIFT);
    case Op::TestEq: return static_cast<uint32_t>(B::EQUAL);
    case Op::TestNe: return static_cast<uint32_t>(B::NOT_EQUAL);
    case Op::TestStrictEq: return static_cast<uint32_t>(B::STRICT_EQUAL);
    case Op::TestStrictNe: return static_cast<uint32_t>(B::STRICT_NOT_EQUAL);
    case Op::TestLt: return static_cast<uint32_t>(B::LESS_THAN);
    case Op::TestGt: return static_cast<uint32_t>(B::GREATER_THAN);
    case Op::TestLe: return static_cast<uint32_t>(B::LESS_EQUAL);
    case Op::TestGe: return static_cast<uint32_t>(B::GREATER_EQUAL);
    case Op::TestInstanceOf: return static_cast<uint32_t>(B::INSTANCEOF);
    default: return 0xFFFFFFFFu;
    }
}

// Opcodes that suspend the frame (a generator's or async function's fiber
// switch) or hand control to machinery that expects to own the dispatch loop.
bool op_unsupported(Op op) {
    switch (op) {
    case Op::Yield: case Op::YieldStar: case Op::Await: case Op::SettleReturn:
    case Op::GetAsyncIterator: case Op::AsyncIteratorNextOrJump: case Op::AsyncIteratorClose:
    case Op::ReraiseGeneratorReturn:
    case Op::JumpLong:        // a function long enough to need it is not one the tiers take
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// Shared stubs. The inline-cache logic of a property access is a couple of
// dozen instructions; emitting it at every site made the generated code so
// large that a program with a few dozen hot functions no longer fit the L1
// instruction cache (the interpreter's handlers, shared by every function, do).
// So the logic is emitted once per thread, here, and a site is only the glue
// around a `call`.
//
// Convention: called with the generated code's pinned registers intact (rbx
// Frame, r12 register bank, r13 accumulator, r14 JitCode, r15 the site caches);
// may clobber rax, rcx, rdx, rsi, rdi, r8-r11 and the flags. CF = 0 on a hit,
// CF = 1 on a miss, in which case nothing visible has changed.
// ---------------------------------------------------------------------------
enum StubId { kStubGetNamed = 0, kStubSetNamed, kStubLookup, kStubGetKeyed, kStubSetKeyed, kStubCount };

struct StubSet {
    void* mem = nullptr;
    size_t size = 0;
    const void* entry[8] = {};
    bool tried = false;
};
// Per thread, not per process: the stubs embed the address of this thread's epoch
// counters (thread-local in Object) so that a check is one load, not a TLS lookup.
thread_local StubSet t_stubs;

QUANTA_JIT_ABI void write_barrier(Object* obj) noexcept;

// QUANTA_PERF_MAP=1: each piece of machine code made is written to /tmp/perf-<pid>.map as "start size name", the file
// `perf report` reads to name addresses in anonymous executable memory (without it they read [unknown] or [JIT]).
// Lines are flushed as they are written, because a page's process is ended by a signal and never closes the file.
namespace perfmap {
inline bool enabled() {
#if !defined(__linux__)
    return false;
#else
    static const bool on = [] { const char* e = std::getenv("QUANTA_PERF_MAP"); return e && e[0] && e[0] != '0'; }();
    return on;
#endif
}
inline void note(const void* start, size_t size, const char* kind, const char* name, const BytecodeChunk* chunk, uint32_t pc) {
#if defined(__linux__)
    if (!enabled() || !start || !size) return;
    static FILE* file = nullptr;
    static long file_pid = 0;
    const long pid = static_cast<long>(::getpid());
    if (!file || file_pid != pid) {   // (a forked process writes a file of its own)
        char path[64];
        std::snprintf(path, sizeof path, "/tmp/perf-%ld.map", pid);
        file = std::fopen(path, "a");
        file_pid = pid;
        if (!file) return;
    }
    // Where the function starts in its source (line:column), which names an anonymous one in a minified script.
    uint32_t line = 0, column = 0;
    if (chunk) chunk->position_at(0, line, column);
    std::fprintf(file, "%lx %zx %s %s %u:%u [%p@%u]\n", static_cast<unsigned long>(reinterpret_cast<uintptr_t>(start)), size, kind,
                 name && name[0] ? name : "(anonymous)", line, column, static_cast<const void*>(chunk), pc);
    std::fflush(file);
    // QUANTA_PERF_DUMP=dir: the code's bytes too, one file per unit named by its address (for a disassembler).
    static const char* dump_dir = std::getenv("QUANTA_PERF_DUMP");
    if (dump_dir && dump_dir[0]) {
        char path[512];
        std::snprintf(path, sizeof path, "%s/%lx.bin", dump_dir, static_cast<unsigned long>(reinterpret_cast<uintptr_t>(start)));
        if (FILE* out = std::fopen(path, "wb")) { std::fwrite(start, 1, size, out); std::fclose(out); }
    }
#else
    (void)start; (void)size; (void)kind; (void)name; (void)chunk; (void)pc;
#endif
}
}  // namespace perfmap

bool alloc_exec(const std::vector<uint8_t>& bytes, void*& mem, size_t& size, uint8_t*& start);
bool map_code(const std::vector<uint8_t>& bytes, void*& mem, size_t& size, uint8_t*& start);
bool seal_code(void* mem, size_t size);

// Loads the Object* of an object-tagged receiver in rax, or branches to `miss`.
void stub_unbox_object(Assembler& a, Label& miss) {
    a.mov(RCX, RAX);
    a.shr_imm(RCX, 48);
    a.cmp32_imm(RCX, kTopObject);
    a.jcc(CC_NE, miss);
    a.shl_imm(RAX, 16);
    a.shr_imm(RAX, 16);
}

// rdx = the first entry of the block whose shape word equals rcx, or `miss`.
// Unrolled rather than a loop: four compares against consecutive entries are
// straight-line, predictable code, and the common site is monomorphic and
// leaves after the first.
void stub_find_way(Assembler& a, Label& miss) {
    static_assert(JitIC::kWays == 4, "unrolled for four ways");
    Label found;
    a.cmp_load(RCX, mem(RDX, offsetof(JitIC, shape_word)));
    a.jcc(CC_E, found);
    for (int i = 1; i < 3; i++) {
        a.add_imm(RDX, sizeof(JitIC));
        a.cmp_load(RCX, mem(RDX, offsetof(JitIC, shape_word)));
        a.jcc(CC_E, found);
    }
    a.add_imm(RDX, sizeof(JitIC));
    a.cmp_load(RCX, mem(RDX, offsetof(JitIC, shape_word)));
    a.jcc(CC_NE, miss);
    a.bind(found);
}

// rsi = the butterfly of the object in `obj`, and ecx = how many shape slots it has.
void stub_slots(Assembler& a, Reg obj, Label& miss) {
    a.mov_load(RSI, mem(obj, static_cast<int32_t>(JitObjectLayout::butterfly())));
    a.test(RSI, RSI);
    a.jcc(CC_E, miss);
    a.mov_load32(RCX, mem(RSI, -static_cast<int32_t>(sizeof(Value))));
    a.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeCapacityMask));
}

static_assert(sizeof(std::span<const Value>) == 2 * sizeof(void*), "the stub stores a span as two words");
static constexpr uint32_t kEntryMaxDepth = 96;      // (see the optimizing tier's native entries: how deep calls nest on the native stack)
// Past kEntryMaxDepth a unit is still entered (through the runtime's entries, not the generated call's) while the thread's own stack has room to spare: a
// recursive function (a term rewriter, a tree walk) otherwise runs every level past the first few dozen in the interpreter. Not on a fiber's stack (a
// generator's or an async function's, a fraction of the thread's), and not on a thread whose stack is small or not known.
static const uint32_t kEntryDeepMax = [] { const char* e = std::getenv("QUANTA_ENTRY_DEPTH"); return e ? static_cast<uint32_t>(std::atoi(e)) : 800u; }();
static uintptr_t deep_entry_floor() {
    static thread_local uintptr_t floor = 0;
    if (__builtin_expect(floor == 0, 0)) {
        floor = UINTPTR_MAX;
#if defined(__linux__)
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            void* addr = nullptr;
            size_t size = 0;
            // (Half the stack kept free: the levels past the first ones run with the room the first ones would have had.)
            if (pthread_attr_getstack(&attr, &addr, &size) == 0 && size >= (4u << 20)) floor = reinterpret_cast<uintptr_t>(addr) + size / 2;
            pthread_attr_destroy(&attr);
        }
#endif
    }
    return floor;
}
static inline bool entry_depth_ok() {
    const uint32_t depth = CallStack::established().depth();
    if (__builtin_expect(depth <= kEntryMaxDepth, 1)) return true;
    if (depth > kEntryDeepMax || current_stack_floor()) return false;
    const char probe = 0;
    return reinterpret_cast<uintptr_t>(&probe) > deep_entry_floor();
}
alignas(16) inline const uint64_t g_undefined_pair[2] = {kUndefinedBits, kUndefinedBits};      // two undefined values, for filling a register bank two at a time

bool build_stubs() {
    StubSet& t = t_stubs;
    if (t.mem) return true;
    if (t.tried) return false;
    t.tried = true;
    Assembler a;
    Label l_ret_hit, l_ret_miss;
    auto finish_labels = [&]() {
        a.bind(l_ret_hit);  a.clc(); a.ret();
        a.bind(l_ret_miss); a.stc(); a.ret();
    };
    size_t offs[8] = {};

    // ---- get_named: rax = receiver bits, rdx = &ic; r13 = value ----------
    {
        offs[kStubGetNamed] = a.size();
        Label miss, inherited, as_value;
        stub_unbox_object(a, miss);
        a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::shape())));
        stub_find_way(a, miss);
        a.cmp32_mem_imm(mem(RDX, offsetof(JitIC, kind)), JitIC::Own);
        a.jcc(CC_NE, inherited);
        a.test8_mem_imm(mem(RAX, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors));
        a.jcc(CC_NE, miss);
        stub_slots(a, RAX, miss);
        a.mov_load32(RDI, mem(RDX, offsetof(JitIC, slot)));
        a.cmp32(RDI, RCX);
        a.jcc(CC_AE, miss);
        a.mov_load(R13, mem_idx(RSI, RDI, 8));
        a.clc(); a.ret();
        // Inherited: the receiver's [[Prototype]] and the global prototype epoch
        // are the facts the interpreter's ProtoEntry is keyed on.
        a.bind(inherited);
        a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::proto())));
        a.and_imm(RCX, -static_cast<int32_t>(JitObjectLayout::kProtoFlagMask + 1));   // bit 3 (has descriptors) must be 0
        a.cmp_load(RCX, mem(RDX, offsetof(JitIC, proto_word)));
        a.jcc(CC_NE, miss);
        a.mov_imm64(RCX, reinterpret_cast<uint64_t>(JitObjectLayout::proto_epoch_addr()));
        a.mov_load(RCX, mem(RCX));
        a.cmp_load(RCX, mem(RDX, offsetof(JitIC, proto_epoch)));
        a.jcc(CC_NE, miss);
        a.cmp32_mem_imm(mem(RDX, offsetof(JitIC, kind)), JitIC::ProtoValue);
        a.jcc(CC_E, as_value);
        a.mov_load(RAX, mem(RDX, offsetof(JitIC, holder)));       // a data slot of the holder
        stub_slots(a, RAX, miss);
        a.mov_load32(RDI, mem(RDX, offsetof(JitIC, slot)));
        a.cmp32(RDI, RCX);
        a.jcc(CC_AE, miss);
        a.mov_load(R13, mem_idx(RSI, RDI, 8));
        a.clc(); a.ret();
        a.bind(as_value);                                          // copied out of the holder's descriptor map
        a.mov_imm64(RCX, reinterpret_cast<uint64_t>(JitObjectLayout::descriptor_epoch_addr()));
        a.mov_load(RCX, mem(RCX));
        a.cmp_load(RCX, mem(RDX, offsetof(JitIC, desc_epoch)));
        a.jcc(CC_NE, miss);
        a.mov_load(R13, mem(RDX, offsetof(JitIC, value)));
        a.clc(); a.ret();
        a.bind(miss); a.stc(); a.ret();
    }

    // ---- set_named: rax = receiver bits, rdx = &ic, r13 = value ----------
    {
        offs[kStubSetNamed] = a.size();
        Label miss, no_barrier;
        stub_unbox_object(a, miss);
        a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::shape())));
        stub_find_way(a, miss);
        a.cmp32_mem_imm(mem(RDX, offsetof(JitIC, kind)), JitIC::Own);
        a.jcc(CC_NE, miss);
        a.test8_mem_imm(mem(RAX, static_cast<int32_t>(JitObjectLayout::proto())), static_cast<uint8_t>(JitObjectLayout::kHasDescriptors | Object::kUsedAsPrototype));   // (a prototype's store goes the long way: Object::note_slot_store)
        a.jcc(CC_NE, miss);
        stub_slots(a, RAX, miss);
        a.mov_load32(RDI, mem(RDX, offsetof(JitIC, slot)));
        a.cmp32(RDI, RCX);
        a.jcc(CC_AE, miss);
        // The remembered-set barrier the interpreter runs for any stored value
        // that can hold an edge (everything but numbers, booleans, undefined, null).
        a.mov(RCX, R13);
        a.shr_imm(RCX, 52);
        a.and32_imm(RCX, 0x7FF);
        a.cmp32_imm(RCX, 0x7FF);
        a.jcc(CC_NE, no_barrier);                 // a finite double
        a.mov(RCX, R13);
        a.shr_imm(RCX, 48);
        a.and32_imm(RCX, 0xF);                    // the tag
        a.cmp32_imm(RCX, 4);  a.jcc(CC_B, no_barrier);    // undefined, null, false, true
        a.cmp32_imm(RCX, 8);  a.jcc(CC_E, no_barrier);    // NaN
        a.cmp32_imm(RCX, 10); a.jcc(CC_E, no_barrier);    // -Infinity
        a.cmp32_imm(RCX, 11); a.jcc(CC_E, no_barrier);    // +Infinity
        // The call below is the only thing in a stub that can move the stack: the
        // caller's rsp is 16-aligned, the stub's return address makes it 8 off, and
        // five pushes put it back.
        a.push(RAX); a.push(RSI); a.push(RDI); a.push(RDX); a.push(RAX);
        a.save_link();
        a.mov(abi::A0, RAX);
        a.mov_store(mem(RBX, kOffAcc), R13);                      // keep the value visible to the collector
        if (abi::kShadow) a.sub_imm(RSP, abi::kShadow);           // a multiple of 16: alignment holds
        a.call_abs(reinterpret_cast<const void*>(&write_barrier));
        if (abi::kShadow) a.add_imm(RSP, abi::kShadow);
        a.restore_link();
        a.pop(RAX); a.pop(RDX); a.pop(RDI); a.pop(RSI); a.pop(RAX);
        a.bind(no_barrier);
        a.mov_store(mem_idx(RSI, RDI, 8), R13);
        a.clc(); a.ret();
        a.bind(miss); a.stc(); a.ret();
    }

    // ---- lookup: rax = &LookupCacheEntry; r13 = value --------------------
    {
        using LCE = BytecodeChunk::LookupCacheEntry;
        offs[kStubLookup] = a.size();
        Label miss, global_object, global_dict;
        a.mov_imm64(RCX, reinterpret_cast<uint64_t>(JitEnvLayout::shadow_epoch_addr()));
        a.mov_load32(RCX, mem(RCX));
        a.cmp32_load(RCX, mem(RAX, offsetof(LCE, shadow_epoch)));
        a.jcc(CC_NE, miss);
        a.cmp8_mem_imm(mem(RAX, offsetof(LCE, kind)), LCE::KDict);
        a.jcc(CC_E, global_dict);
        a.mov_load(RDX, mem(RAX, offsetof(LCE, shape_)));
        a.cmp8_mem_imm(mem(RAX, offsetof(LCE, kind)), LCE::KShape);
        a.jcc(CC_E, global_object);
        a.cmp8_mem_imm(mem(RAX, offsetof(LCE, kind)), LCE::KSlot);
        a.jcc(CC_NE, miss);
        a.mov_load(RCX, mem(RAX, offsetof(LCE, slot_)));
        a.mov_load(R13, mem(RCX));
        a.clc(); a.ret();
        a.bind(global_object);          // a data slot of the global object
        a.mov_load(RCX, mem(RAX, offsetof(LCE, env)));
        a.test(RCX, RCX);
        a.jcc(CC_E, miss);
        a.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitEnvLayout::binding_object())));
        a.test(RCX, RCX);
        a.jcc(CC_E, miss);
        a.mov_load(RSI, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
        a.and_imm(RSI, -static_cast<int32_t>(JitObjectLayout::kShapeLowBits + 1));   // Shape* without the type bits
        a.cmp(RSI, RDX);
        a.jcc(CC_NE, miss);
        a.mov_imm64(RSI, reinterpret_cast<uint64_t>(JitObjectLayout::descriptor_epoch_addr()));
        a.mov_load(RSI, mem(RSI));
        a.cmp_load(RSI, mem(RAX, offsetof(LCE, descriptor_epoch)));
        a.jcc(CC_NE, miss);
        stub_slots(a, RCX, miss);
        a.mov_load32(RDI, mem(RAX, offsetof(LCE, obj_slot_index)));
        a.and_imm(RDI, 0xFFFF);                 // the kind and the flag lie after the index
        a.cmp32(RDI, RCX);
        a.jcc(CC_AE, miss);
        a.mov_load(R13, mem_idx(RSI, RDI, 8));
        a.clc(); a.ret();
        a.bind(global_dict);            // a global in dictionary mode (a script with many `var`s and functions): its value sits in a descriptor of the binding object
        a.mov_load(RDX, mem(RAX, offsetof(LCE, dict_)));
        a.mov_load(RCX, mem(RAX, offsetof(LCE, env)));
        a.test(RCX, RCX);
        a.jcc(CC_E, miss);
        a.mov_load(RCX, mem(RCX, static_cast<int32_t>(JitEnvLayout::binding_object())));
        a.test(RCX, RCX);
        a.jcc(CC_E, miss);
        a.mov_load(RSI, mem(RCX, static_cast<int32_t>(JitObjectLayout::shape())));
        a.and_imm(RSI, -static_cast<int32_t>(JitObjectLayout::kShapeLowBits + 1));
        a.test(RSI, RSI);
        a.jcc(CC_NE, miss);             // it must still have no shape
        a.mov_imm64(RSI, reinterpret_cast<uint64_t>(JitObjectLayout::descriptor_epoch_addr()));
        a.mov_load(RSI, mem(RSI));
        a.cmp_load(RSI, mem(RAX, offsetof(LCE, descriptor_epoch)));
        a.jcc(CC_NE, miss);
        a.cmp8_mem_imm(mem(RDX, static_cast<int32_t>(JitObjectLayout::descriptor_type())), 0);       // (type_ is one byte: the attribute bits beside it are not zero)
        a.jcc(CC_NE, miss);
        a.mov_load(R13, mem(RDX, static_cast<int32_t>(JitObjectLayout::descriptor_value())));
        a.clc(); a.ret();
        a.bind(miss); a.stc(); a.ret();
    }

    // ---- get_keyed: rax = receiver bits, r13 = key; r13 = element --------
    {
        offs[kStubGetKeyed] = a.size();
        Label miss;
        stub_unbox_object(a, miss);
        a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::shape())));
        a.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
        a.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
        a.jcc(CC_NE, miss);
        a.mov_load(RSI, mem(RAX, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a.test(RSI, RSI);
        a.jcc(CC_E, miss);
        a.mov_load32(RCX, mem(RSI, -static_cast<int32_t>(sizeof(Value))));
        a.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
        a.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
        a.jcc(CC_NE, miss);
        // The key: a finite double that is exactly a non-negative int32.
        a.mov(RCX, R13);
        a.shr_imm(RCX, 52);
        a.and32_imm(RCX, 0x7FF);
        a.cmp32_imm(RCX, 0x7FF);
        a.jcc(CC_E, miss);
        a.movq_to_xmm(XMM0, R13);
        a.cvttsd2si32(RDI, XMM0);
        a.cvtsi2sd32(XMM1, RDI);
        a.ucomisd(XMM0, XMM1);
        a.jcc(CC_NE, miss);
        a.test32(RDI, RDI);
        a.jcc(CC_S, miss);
        a.cmp32_load(RDI, mem(RSI, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
        a.jcc(CC_AE, miss);
        a.mov32(RDI, RDI);
        a.neg64(RDI);
        a.mov_load(R13, mem_idx(RSI, RDI, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))));
        a.clc(); a.ret();
        a.bind(miss); a.stc(); a.ret();
    }

    // ---- set_keyed: rax = receiver bits, rcx = key bits, r13 = value -----
    {
        offs[kStubSetKeyed] = a.size();
        Label miss;
        a.mov(R8, RCX);                                  // the key (rcx is scratch below)
        a.mov(RCX, R13);                                 // the value: a number needs no write barrier
        a.shr_imm(RCX, 52);
        a.and32_imm(RCX, 0x7FF);
        a.cmp32_imm(RCX, 0x7FF);
        a.jcc(CC_E, miss);
        a.mov(RCX, R8);
        a.shr_imm(RCX, 52);
        a.and32_imm(RCX, 0x7FF);
        a.cmp32_imm(RCX, 0x7FF);
        a.jcc(CC_E, miss);
        a.movq_to_xmm(XMM0, R8);
        a.cvttsd2si32(RDI, XMM0);
        a.cvtsi2sd32(XMM1, RDI);
        a.ucomisd(XMM0, XMM1);
        a.jcc(CC_NE, miss);
        a.test32(RDI, RDI);
        a.jcc(CC_S, miss);
        stub_unbox_object(a, miss);
        a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::shape())));
        a.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kShapeTypeMask));
        a.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kArrayType));
        a.jcc(CC_NE, miss);
        a.mov_load(RSI, mem(RAX, static_cast<int32_t>(JitObjectLayout::butterfly())));
        a.test(RSI, RSI);
        a.jcc(CC_E, miss);
        a.mov_load32(RCX, mem(RSI, -static_cast<int32_t>(sizeof(Value))));
        a.and32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
        a.cmp32_imm(RCX, static_cast<int32_t>(JitObjectLayout::kDenseVerifiedBit | JitObjectLayout::kExtrasBit));
        a.jcc(CC_NE, miss);
        a.cmp32_load(RDI, mem(RSI, -static_cast<int32_t>(JitObjectLayout::kExtrasBack) + static_cast<int32_t>(JitObjectLayout::kElementsLengthOff)));
        a.jcc(CC_AE, miss);
        a.mov32(RDI, RDI);
        a.neg64(RDI);
        a.mov_store(mem_idx(RSI, RDI, 8, -static_cast<int32_t>(JitObjectLayout::kElementBase * sizeof(Value))), R13);
        a.clc(); a.ret();
        a.bind(miss); a.stc(); a.ret();
    }
    (void)finish_labels;

    for (const Label* l : {&l_ret_hit, &l_ret_miss}) if (!l->fixups.empty()) return false;
    uint8_t* start = nullptr;
    if (!alloc_exec(a.buf, t.mem, t.size, start)) return false;
    for (int i = 0; i < kStubCount; i++) t.entry[i] = start + offs[i];
    perfmap::note(start, a.buf.size(), "stubs", "baseline", nullptr, 0);
    return true;
}

class Compiler {
public:
    explicit Compiler(const BytecodeChunk& c) : chunk_(c) {}

    std::unique_ptr<JitCode, JitCodeDeleter> compile(const char*& why);

private:
    const BytecodeChunk& chunk_;
    Assembler a_;
    std::vector<Insn> insns_;
    std::vector<int32_t> insn_at_;    // pc -> index into insns_, -1 if not an instruction start
    std::vector<uint8_t> is_target_;  // pc -> some branch / handler lands here
    std::deque<Label> labels_;        // stable addresses
    std::vector<Label*> lbl_;         // per instruction
    std::vector<std::function<void()>> cold_;
    JitCode* jc_ = nullptr;
    uint32_t next_ic_ = 0;
    Label step_other_, exit_finished_, exit_rethrow_, exit_bail_, exit_bail_pc_, epilogue_;
    uint32_t code_size_ = 0;
    const char* fail_ = nullptr;
    uint32_t full_steps_ = 0;   // instructions that are nothing but a step into the interpreter

    // Whether acc is known to hold a boolean at the start of the instruction
    // being emitted (the previous instruction left it, and nothing can jump
    // here).
    bool acc_is_bool_ = false;

    Label& new_label() { labels_.emplace_back(); return labels_.back(); }
    bool fail(const char* why) { if (!fail_) fail_ = why; return false; }

    bool reg_ok(uint32_t r) const { return r < chunk_.register_count; }
    Mem reg_mem(uint32_t r) const { return mem(R12, static_cast<int32_t>(r * sizeof(Value))); }
    uint16_t u16(uint32_t at) const { return read_u16(chunk_.code.data(), at); }
    int16_t i16(uint32_t at) const { return read_i16(chunk_.code.data(), at); }

    bool decode();
    bool emit_all();
    void emit_prologue();
    void emit_shared_tails();
    void emit_insn(size_t idx);

    // -- building blocks --
    void finite_check(Reg bits, Reg tmp, Label& slow);
    void spill_acc() { a_.mov_store(mem(RBX, kOffAcc), R13); }
    void reload_acc() { a_.mov_load(R13, mem(RBX, kOffAcc)); }
    void emit_step_call(const Insn& in, uint32_t target, uint32_t ic);   // leaves eax = result, acc reloaded
    void emit_step(const Insn& in, uint32_t target = kNoOperand, uint32_t ic = kNoOperand);
    void emit_step_cold(const Insn& in, Label& slow, uint32_t target = kNoOperand, uint32_t ic = kNoOperand);
    void branch(int cond, uint32_t from_pc, uint32_t target_pc);   // cond < 0: unconditional
    Label& label_for_pc(uint32_t pc) { return *lbl_[insn_at_[pc]]; }
    Label* next_label(size_t idx) { return idx + 1 < insns_.size() ? lbl_[idx + 1] : nullptr; }

    // -- instructions --
    void emit_arith(const Insn& in, size_t idx);
    void emit_bitwise(const Insn& in, size_t idx);
    void emit_compare(const Insn& in, size_t idx);
    void emit_incdec(const Insn& in, size_t idx, bool inc);
    bool fusable_branch(size_t idx) const;
    bool acc_dead_at(uint32_t pc) const;
    bool fused_branch_ = false;      // set by emit_compare: the next instruction was folded into it
    void emit_truthiness(Label& when_true, Label& when_false, Label& slow);
    void emit_cond_jump(const Insn& in, size_t idx, bool jump_when_true, bool bool_known);
    void emit_get_named(const Insn& in, size_t idx, bool fused);
    void emit_set_named(const Insn& in, size_t idx);
    void emit_lookup(const Insn& in, size_t idx, bool fused);
    void emit_call(const Insn& in, uint32_t kind);
    void emit_env_slot(const Insn& in, size_t idx, bool store, bool fused);
    // helper-backed slow paths (see "Fast helpers")
    void emit_fast_cold(const Insn& in, Label& slow, const void* fn, uint32_t kind, bool produces_acc, Label& resume, uint32_t ic = kNoOperand);
    void emit_fast_inline(const Insn& in, const void* fn, uint32_t kind, bool produces_acc, int fused_dst);
    void emit_binary_cold(const Insn& in, Label& slow, uint32_t binop);
    void emit_set_keyed(const Insn& in, size_t idx);
    void emit_get_keyed(const Insn& in, size_t idx);
    void emit_this(const Insn& in, size_t idx, bool fused);
    bool suspends_ = false;      // the body has a yield or an await
};

bool Compiler::decode() {
    const uint8_t* code = chunk_.code.data();
    code_size_ = static_cast<uint32_t>(chunk_.code.size());
    insn_at_.assign(code_size_ + 1, -1);
    is_target_.assign(code_size_ + 1, 0);
    uint32_t pc = 0;
    while (pc < code_size_) {
        const uint8_t raw = code[pc];
        if (raw >= static_cast<uint8_t>(Op::kCount)) return fail("invalid opcode");
        const Op op = static_cast<Op>(raw);
        // (Suspending opcodes are compiled as a way out: the interpreter carries on there.)
        if (op == Op::JumpLong) return fail("a function too long for the tiers");
        if (op_unsupported(op)) suspends_ = true;
        const uint32_t len = 1 + static_cast<uint32_t>(op_operand_bytes(op));
        if (pc + len > code_size_) return fail("truncated instruction");
        insn_at_[pc] = static_cast<int32_t>(insns_.size());
        insns_.push_back({pc, raw, static_cast<uint8_t>(len)});
        pc += len;
    }
    if (pc != code_size_ || insns_.empty()) return fail("bad code size");
    // Branch targets must be instruction starts.
    for (const Insn& in : insns_) {
        const Op op = static_cast<Op>(in.op);
        const char kind = op_operand_kind(op);
        const int pos = branch_offset_pos(op);
        if (pos < 0) {
            if (kind == 'o' || kind == 'j' || kind == 'R') return fail("unknown branch form");
            continue;
        }
        const int64_t target = static_cast<int64_t>(in.pc) + in.len + i16(in.pc + pos);
        if (target < 0 || target >= code_size_ || insn_at_[target] < 0) return fail("bad branch target");
        is_target_[target] = 1;
    }
    for (const Insn& in : insns_) {
        const Op op = static_cast<Op>(in.op);
        if ((op == Op::Call || op == Op::CallResolved || op == Op::CallViaFunctionCall) && in.pc + in.len < code_size_) is_target_[in.pc + in.len] = 1;
    }
    if (chunk_.handlers) {
        for (const HandlerEntry& h : *chunk_.handlers) {
            if (h.genreturn_pc >= 0) {
                if (h.genreturn_pc >= static_cast<int32_t>(code_size_) || insn_at_[h.genreturn_pc] < 0) return fail("bad handler target");
                is_target_[h.genreturn_pc] = 1;
            }
            if (h.handler_pc >= code_size_ || insn_at_[h.handler_pc] < 0) return fail("bad handler target");
            is_target_[h.handler_pc] = 1;
        }
    }
    return true;
}

void Compiler::emit_prologue() {
    // uint64_t entry(Frame* a0, JitCode* a1, const void* a2)
#ifdef QUANTA_JIT_ARCH_A64
    a_.enter_frame();   // fp, lr and x19-x24, the registers the roles below live in
#else
    a_.push(RBP); a_.push(RBX); a_.push(R12); a_.push(R13); a_.push(R14); a_.push(R15);
    if (abi::kPreservesRdiRsi) { a_.push(RDI); a_.push(RSI); }   // callee-saved only on Windows
    // On entry rsp is 8 off a 16-byte boundary, and each push moves it by 8: after six
    // it is still 8 off, after eight too. Every call out needs it aligned, plus the
    // shadow space the Microsoft ABI wants at rsp for the callee.
    a_.sub_imm(RSP, 8 + abi::kShadow);
#endif
    a_.mov_imm64(RBP, kFiniteLimit);  // see finite_check
    a_.mov(RBX, abi::A0);
    a_.mov(R14, abi::A1);
    a_.mov_load(R12, mem(RBX, kOffRegs));
    a_.mov_load(R13, mem(RBX, kOffAcc));
    a_.mov_load(R15, mem(R14, static_cast<int32_t>(offsetof(JitRt, ics))));
    a_.jmp_reg(abi::A2);
}

void Compiler::emit_shared_tails() {
    // step_other_: eax = a pc or a kStep* code, acc already reloaded.
    a_.bind(step_other_);
    a_.test32(RAX, RAX);
    Label& generic = new_label();
    a_.jcc(CC_NS, generic);
    a_.cmp32_imm(RAX, kStepFinished);
    a_.jcc(CC_E, exit_finished_);
    a_.cmp32_imm(RAX, kStepRethrow);
    a_.jcc(CC_E, exit_rethrow_);
    a_.jmp(exit_bail_);
    a_.bind(generic);
    a_.mov32(RAX, RAX);          // the helper's int32 result leaves rax's upper half undefined
    // Dispatch on a pc through the chunk's pc -> native table, bounds-checked
    // here as well as by the helper that produced it.
    a_.cmp32_load(RAX, mem(R14, offsetof(JitRt, table_len)));
    a_.jcc(CC_AE, exit_bail_pc_);
    a_.mov_load(RCX, mem(R14, offsetof(JitRt, table)));
    a_.mov_load32(RDX, mem_idx(RCX, RAX, 4));
    a_.test32(RDX, RDX);
    a_.jcc(CC_E, exit_bail_pc_);
    a_.mov_load(RCX, mem(R14, offsetof(JitRt, base)));
    a_.add(RCX, RDX);
    a_.jmp_reg(RCX);

    a_.bind(exit_bail_pc_);
    a_.mov_store32(mem(RBX, kOffPc), RAX);
    a_.bind(exit_bail_);
    spill_acc();
    a_.mov_imm32(RAX, static_cast<uint32_t>(kExitBail));
    a_.jmp(epilogue_);

    a_.bind(exit_rethrow_);
    a_.mov_imm32(RAX, static_cast<uint32_t>(kExitRethrow));
    a_.jmp(epilogue_);

    a_.bind(exit_finished_);
    spill_acc();
    a_.mov_imm32(RAX, static_cast<uint32_t>(kExitFinished));
    a_.bind(epilogue_);
#ifdef QUANTA_JIT_ARCH_A64
    a_.leave_frame();   // returns the status in rax as x0
#else
    a_.add_imm(RSP, 8 + abi::kShadow);
    if (abi::kPreservesRdiRsi) { a_.pop(RSI); a_.pop(RDI); }
    a_.pop(R15); a_.pop(R14); a_.pop(R13); a_.pop(R12); a_.pop(RBX); a_.pop(RBP);
    a_.ret();
#endif
}

void Compiler::finite_check(Reg bits, Reg tmp, Label& slow) {
    // A finite double has an exponent field other than 0x7FF; every tagged value
    // (NaN and the infinities are tags too) has exactly 0x7FF. Doubling drops the
    // sign, leaving the exponent in the top eleven bits, so "all ones" is a single
    // unsigned compare against rbp (kFiniteLimit): three instructions and no
    // immediate, where masking the exponent out took five.
    a_.lea(tmp, mem_idx(bits, bits, 1));
    a_.cmp(tmp, RBP);
    a_.jcc(CC_AE, slow);
}

void Compiler::emit_step_call(const Insn& in, uint32_t target, uint32_t ic) {
    spill_acc();
    a_.mov(abi::A0, RBX);
    a_.mov_imm32(abi::A1, in.pc);
    a_.mov_imm32(abi::A2, target);
    a_.mov_imm32(abi::A3, ic);
    a_.call_abs(reinterpret_cast<const void*>(kStepFns[in.op]));
    reload_acc();
}

void Compiler::emit_step(const Insn& in, uint32_t target, uint32_t ic) {
    full_steps_++;
    emit_step_call(in, target, ic);
    const uint32_t next = in.pc + in.len;
    if (next < code_size_) {
        a_.cmp32_imm(RAX, static_cast<int32_t>(next));
        a_.jcc(CC_NE, step_other_);
    } else {
        a_.jmp(step_other_);
    }
}

void Compiler::emit_step_cold(const Insn& in, Label& slow, uint32_t target, uint32_t ic) {
    const uint32_t next = in.pc + in.len;
    Label* resume = (next < code_size_) ? &label_for_pc(next) : nullptr;
    cold_.push_back([this, in, &slow, target, ic, resume, next]() {
        a_.bind(slow);
        emit_step_call(in, target, ic);
        if (resume) {
            a_.cmp32_imm(RAX, static_cast<int32_t>(next));
            a_.jcc(CC_NE, step_other_);
            a_.jmp(*resume);
        } else {
            a_.jmp(step_other_);
        }
    });
}

// A branch to `target_pc` from the instruction at `from_pc`. A backward branch
// pays a countdown and, every sp_counter-th time, the GC safepoint the
// interpreter runs on each back edge.
void Compiler::branch(int cond, uint32_t from_pc, uint32_t target_pc) {
    Label& dest = label_for_pc(target_pc);
    if (target_pc > from_pc) {
        if (cond < 0) a_.jmp(dest); else a_.jcc(static_cast<Cond>(cond), dest);
        return;
    }
    if (cond < 0) {
        // The common loop back edge: count down inline and fall into the safepoint
        // only every sp_counter-th time, so the hot path is a subtract and one branch.
        a_.sub32_mem_imm(mem(R14, offsetof(JitRt, sp_counter)), 1);
        a_.jcc(CC_G, dest);
        spill_acc();
        a_.mov(abi::A0, RBX);
        a_.call_abs(reinterpret_cast<const void*>(&safepoint));
        a_.jmp(dest);
        return;
    }
    Label& back = new_label();
    a_.jcc(static_cast<Cond>(cond), back);
    cold_.push_back([this, &back, &dest]() {
        a_.bind(back);
        a_.sub32_mem_imm(mem(R14, offsetof(JitRt, sp_counter)), 1);
        a_.jcc(CC_G, dest);
        spill_acc();
        a_.mov(abi::A0, RBX);
        a_.call_abs(reinterpret_cast<const void*>(&safepoint));
        a_.jmp(dest);
    });
}

void Compiler::emit_arith(const Insn& in, size_t idx) {
    const uint32_t r = chunk_.code[in.pc + 1];
    Label& slow = new_label();
    a_.mov_load(RAX, reg_mem(r));
    finite_check(RAX, RCX, slow);
    finite_check(R13, RDX, slow);
    a_.movq_to_xmm(XMM0, RAX);
    a_.movq_to_xmm(XMM1, R13);
    switch (static_cast<Op>(in.op)) {
    case Op::Add: a_.addsd(XMM0, XMM1); break;
    case Op::Sub: a_.subsd(XMM0, XMM1); break;
    case Op::Mul: a_.mulsd(XMM0, XMM1); break;
    case Op::Div: a_.divsd(XMM0, XMM1); break;
    default: break;
    }
    a_.movq_from_xmm(RAX, XMM0);
    // An overflow to infinity (or 0/0) has to become the tagged form: the
    // interpreter's Value(double) does that, so leave it to the step.
    finite_check(RAX, RCX, slow);
    a_.mov(R13, RAX);
    emit_binary_cold(in, slow, binop_of(static_cast<Op>(in.op)));
    (void)idx;
}

void Compiler::emit_bitwise(const Insn& in, size_t idx) {
    const uint32_t r = chunk_.code[in.pc + 1];
    const Op op = static_cast<Op>(in.op);
    Label& slow = new_label();
    a_.mov_load(RAX, reg_mem(r));
    finite_check(RAX, RCX, slow);
    finite_check(R13, RDX, slow);
    a_.movq_to_xmm(XMM0, RAX);
    a_.movq_to_xmm(XMM1, R13);
    // cvttsd2si answers 0x80000000 for anything outside int32 (and for
    // INT_MIN itself); both go to the step, which does the full modular
    // ToInt32.
    a_.cvttsd2si32(RAX, XMM0);
    a_.cmp32_imm(RAX, INT32_MIN);
    a_.jcc(CC_E, slow);
    a_.cvttsd2si32(RCX, XMM1);
    a_.cmp32_imm(RCX, INT32_MIN);
    a_.jcc(CC_E, slow);
    switch (op) {
    case Op::BitAnd: a_.and32(RAX, RCX); break;
    case Op::BitOr: a_.or32(RAX, RCX); break;
    case Op::BitXor: a_.xor32(RAX, RCX); break;
    case Op::Shl: a_.shl32_cl(RAX); break;      // the hardware masks the count to 5 bits, as JS does
    case Op::Sar: a_.sar32_cl(RAX); break;
    case Op::Shr: a_.shr32_cl(RAX); break;
    default: break;
    }
    if (op == Op::Shr) a_.cvtsi2sd64(XMM0, RAX);   // a 32-bit op zero-extended into rax: unsigned
    else a_.cvtsi2sd32(XMM0, RAX);
    a_.movq_from_xmm(R13, XMM0);
    emit_binary_cold(in, slow, binop_of(op));
    (void)idx;
}

void Compiler::emit_compare(const Insn& in, size_t idx) {
    const uint32_t r = chunk_.code[in.pc + 1];
    const Op op = static_cast<Op>(in.op);
    const bool eq_family = op == Op::TestEq || op == Op::TestNe || op == Op::TestStrictEq || op == Op::TestStrictNe;
    const bool negate = op == Op::TestNe || op == Op::TestStrictNe;
    const bool strict = op == Op::TestStrictEq || op == Op::TestStrictNe;
    const bool fused = fusable_branch(idx);
    Label& slow = new_label();
    // When the branch is fused in, the boolean never exists on the fast path; every
    // slow path that does produce one resumes at the branch's own (cold) copy.
    Label& done = fused ? *lbl_[idx + 1] : new_label();
    Label& non_numeric = eq_family ? new_label() : slow;
    a_.mov_load(RAX, reg_mem(r));
    finite_check(RAX, RCX, non_numeric);
    finite_check(R13, RDX, non_numeric);
    a_.movq_to_xmm(XMM0, RAX);
    a_.movq_to_xmm(XMM1, R13);
    a_.ucomisd(XMM0, XMM1);      // regs[r] against acc; no NaN is possible past the checks
    Cond cc = CC_E;
    switch (op) {
    case Op::TestLt: cc = CC_B; break;
    case Op::TestLe: cc = CC_BE; break;
    case Op::TestGt: cc = CC_A; break;
    case Op::TestGe: cc = CC_AE; break;
    case Op::TestEq: case Op::TestStrictEq: cc = CC_E; break;
    case Op::TestNe: case Op::TestStrictNe: cc = CC_NE; break;
    default: break;
    }
    if (fused) {
        const Insn& jump = insns_[idx + 1];
        const bool jump_if_true = static_cast<Op>(jump.op) == Op::JumpIfTrue;
        const uint32_t target = jump.pc + jump.len + i16(jump.pc + 1);
        // Take the branch exactly when the comparison's truth equals what the jump wants.
        static const Cond inverse[] = {CC_O, CC_NO, CC_AE, CC_B, CC_NE, CC_E, CC_A, CC_BE};
        branch(jump_if_true ? cc : inverse[cc], jump.pc, target);
        fused_branch_ = true;
        // The branch instruction itself still has to exist for the slow paths and for
        // anything that resumes at it, but it is no longer on the hot path.
        cold_.push_back([this, idx]() {
            a_.bind(*lbl_[idx + 1]);
            const bool saved = acc_is_bool_;
            acc_is_bool_ = true;
            emit_insn(idx + 1);
            acc_is_bool_ = saved;
            if (idx + 2 < insns_.size()) a_.jmp(*lbl_[idx + 2]); else a_.jmp(exit_finished_);
        });
        emit_binary_cold(in, slow, binop_of(op));
    } else {
        a_.setcc(cc, RAX);
        a_.movzx8(RAX, RAX);
        a_.shl_imm(RAX, kTagShift);
        a_.mov_imm64(RCX, kFalseBits);
        a_.add(RAX, RCX);            // false + (1 << 48) is true
        a_.mov(R13, RAX);
        a_.bind(done);
        emit_binary_cold(in, slow, binop_of(op));
    }
    acc_is_bool_ = !fused;
    if (eq_family) {
        // Operands that are not both numbers: the cases decided by the tags alone.
        cold_.push_back([this, &non_numeric, &slow, &done, strict, negate]() {
            Label& res_true = new_label();
            Label& res_false = new_label();
            a_.bind(non_numeric);
            if (strict) {
                Label& same = new_label();
                a_.cmp(RAX, R13);
                a_.jcc(CC_E, same);
                // Different bits. Strings and BigInts can still be equal by content.
                a_.mov(RCX, RAX); a_.shr_imm(RCX, 48);
                a_.mov(RDX, R13); a_.shr_imm(RDX, 48);
                for (Reg t : {RCX, RDX}) {
                    a_.cmp32_imm(t, kTopString); a_.jcc(CC_E, slow);
                    a_.cmp32_imm(t, kTopBigInt); a_.jcc(CC_E, slow);
                }
                a_.jmp(res_false);
                a_.bind(same);
                // Identical bits: equal, except NaN, which equals nothing.
                a_.shr_imm(RAX, 48);
                a_.cmp32_imm(RAX, kTopNaN);
                a_.jcc(CC_E, res_false);
                a_.jmp(res_true);
            } else {
                // Loose: undefined and null are equal to each other and to nothing
                // else, an object included (apply_operator never converts it).
                Label& l_nullish = new_label();
                a_.mov(RCX, RAX); a_.shr_imm(RCX, 48);
                a_.mov(RDX, R13); a_.shr_imm(RDX, 48);
                a_.mov32(RSI, RCX); a_.sub32_imm(RSI, kTopUndefined);
                a_.mov32(RDI, RDX); a_.sub32_imm(RDI, kTopUndefined);
                a_.cmp32_imm(RSI, 2);
                a_.jcc(CC_B, l_nullish);
                a_.cmp32_imm(RDI, 2);
                a_.jcc(CC_AE, slow);                       // neither side is nullish
                a_.jmp(res_false);                         // only the right one is
                a_.bind(l_nullish);
                a_.cmp32_imm(RDI, 2);
                a_.jcc(CC_B, res_true);                    // both nullish
                a_.jmp(res_false);
            }
            a_.bind(res_true);
            a_.mov_imm64(R13, negate ? kFalseBits : kTrueBits);
            a_.jmp(done);
            a_.bind(res_false);
            a_.mov_imm64(R13, negate ? kTrueBits : kFalseBits);
            a_.jmp(done);
        });
    }
    (void)idx;
}

void Compiler::emit_incdec(const Insn& in, size_t idx, bool inc) {
    Label& slow = new_label();
    finite_check(R13, RCX, slow);
    a_.movq_to_xmm(XMM0, R13);
    a_.addsd_mem(XMM0, mem(R14, static_cast<int32_t>(inc ? offsetof(JitRt, one) : offsetof(JitRt, minus_one))));
    a_.movq_from_xmm(RAX, XMM0);
    finite_check(RAX, RCX, slow);
    a_.mov(R13, RAX);
    emit_step_cold(in, slow);
    (void)idx;
}

// Decides acc's truthiness from its tag alone and jumps to `when_true` or
// `when_false`; a string, BigInt, symbol, NaN or infinity goes to `slow`.
// Booleans, undefined, null, objects, functions and finite numbers are all it
// takes to cover nearly every condition a program tests.
// Whether the accumulator's value is certainly overwritten before anything reads
// it, starting at the instruction at `pc`: the loads that ignore it.
bool Compiler::acc_dead_at(uint32_t pc) const {
    if (pc >= code_size_ || insn_at_[pc] < 0) return false;
    switch (static_cast<Op>(chunk_.code[pc])) {
    case Op::Ldar: case Op::LdarStar: case Op::LdaZero: case Op::LdaZeroStar: case Op::LdaSmi: case Op::LdaSmiStar:
    case Op::LdaConst: case Op::LdaConstStar: case Op::LdaUndefined: case Op::LdaNull: case Op::LdaTrue: case Op::LdaFalse:
    case Op::LdaThis: case Op::LdaThisStar: case Op::LdaLookup: case Op::LdaLookupStar:
    case Op::LdaEnvSlot: case Op::LdaEnvSlotStar: case Op::GetNamed: case Op::GetNamedStar:
        return true;
    default:
        return false;
    }
}

// A comparison straight followed by a conditional jump that nothing else lands
// on, where neither way out reads the boolean: the jump can use the flags the
// comparison left, and the boolean is never built. A loop condition is exactly
// this, and it is most of what a tight numeric loop executes besides the work.
bool Compiler::fusable_branch(size_t idx) const {
    if (idx + 2 >= insns_.size()) return false;
    const Insn& jump = insns_[idx + 1];
    const Op op = static_cast<Op>(jump.op);
    if ((op != Op::JumpIfTrue && op != Op::JumpIfFalse) || is_target_[jump.pc]) return false;
    const uint32_t target = jump.pc + jump.len + i16(jump.pc + 1);
    return acc_dead_at(insns_[idx + 2].pc) && acc_dead_at(target);
}

void Compiler::emit_truthiness(Label& when_true, Label& when_false, Label& slow) {
    a_.mov(RAX, R13);
    a_.shr_imm(RAX, 48);
    a_.cmp32_imm(RAX, kTopTrue);      a_.jcc(CC_E, when_true);
    a_.cmp32_imm(RAX, kTopFalse);     a_.jcc(CC_E, when_false);
    a_.cmp32_imm(RAX, kTopObject);    a_.jcc(CC_E, when_true);
    a_.cmp32_imm(RAX, kTopFunction);  a_.jcc(CC_E, when_true);
    a_.cmp32_imm(RAX, kTopUndefined); a_.jcc(CC_E, when_false);
    a_.cmp32_imm(RAX, kTopNull);      a_.jcc(CC_E, when_false);
    finite_check(R13, RCX, slow);
    // A finite number is falsy only when it is +0 or -0: shift the sign out.
    a_.mov(RAX, R13);
    a_.add(RAX, RAX);
    a_.test(RAX, RAX);
    a_.jcc(CC_NE, when_true);
    a_.jmp(when_false);
}

void Compiler::emit_cond_jump(const Insn& in, size_t idx, bool jump_when_true, bool bool_known) {
    const uint32_t target = in.pc + in.len + i16(in.pc + 1);
    (void)idx;
    if (bool_known) {
        // Straight after a comparison: a boolean for certain, and bit 48 is the
        // difference between true and false.
        a_.bt_imm(R13, 48);
        branch(jump_when_true ? CC_B : CC_AE, in.pc, target);   // CF = 1 <=> true
        acc_is_bool_ = true;   // the accumulator is untouched on both paths
        return;
    }
    Label& slow = new_label();
    Label& go = new_label();     // the jump is taken
    Label& done = new_label();   // falls through
    emit_truthiness(jump_when_true ? go : done, jump_when_true ? done : go, slow);
    a_.bind(go);
    branch(-1, in.pc, target);
    emit_step_cold(in, slow, target);
    a_.bind(done);
}

// The own-property and inherited reads a site's JitIC can serve (see
// learn_ic); anything else asks the helper and then the step.
void Compiler::emit_get_named(const Insn& in, size_t idx, bool fused) {
    const uint32_t r = chunk_.code[in.pc + 1];
    const uint32_t ic_index = next_ic_++ * JitIC::kWays;
    // A site whose feedback already says the cache cannot serve it (many shapes,
    // or only accessors) goes straight to the helper instead of paying for a
    // stub call that always misses.
    if (const FeedbackBody* fb = chunk_.feedback[u16(in.pc + 4)].peek()) {
        const bool own = !fb->mega && fb->entries[0].shape() && !fb->entries[0].is_accessor;
        const bool inherited = fb->proto_count != 0 && !fb->proto_mega;
        if (!own && !inherited) {
            emit_fast_inline(in, reinterpret_cast<const void*>(&fast_get_named), kNoOperand, true,
                             fused ? static_cast<int>(chunk_.code[in.pc + 6]) : -1);
            (void)idx;
            return;
        }
    }
    Label& slow = new_label();
    Label& done = new_label();
    a_.mov_load(RAX, reg_mem(r));
    a_.lea(RDX, mem(R15, static_cast<int32_t>(ic_index * sizeof(JitIC))));
    a_.call_mem(mem(R14, static_cast<int32_t>(offsetof(JitRt, stubs) + kStubGetNamed * sizeof(void*))));
    a_.jcc(CC_B, slow);
    a_.bind(done);
    if (fused) a_.mov_store(reg_mem(chunk_.code[in.pc + 6]), R13);
    emit_fast_cold(in, slow, reinterpret_cast<const void*>(&fast_get_named), ic_index, true, done, ic_index);
    (void)idx;
}

// LdaLookup / LdaLookupStar: a name resolved through the scope chain, read from
// the instance's lookup cache the way h_LdaLookupFast does it -- a direct
// binding slot, or a data slot of the global object (a script's own `var`s and
// function declarations live there).
void Compiler::emit_lookup(const Insn& in, size_t idx, bool fused) {
    const uint32_t n = u16(in.pc + 1);
    constexpr int32_t entry_size = static_cast<int32_t>(sizeof(BytecodeChunk::LookupCacheEntry));
    Label& slow = new_label();
    Label& done = new_label();
    a_.mov_load(RAX, mem(RBX, kOffLookupCache));
    a_.test(RAX, RAX);
    a_.jcc(CC_E, slow);
    a_.add_imm(RAX, static_cast<int32_t>(n) * entry_size);
    a_.call_mem(mem(R14, static_cast<int32_t>(offsetof(JitRt, stubs) + kStubLookup * sizeof(void*))));
    a_.jcc(CC_B, slow);
    a_.bind(done);
    if (fused) a_.mov_store(reg_mem(chunk_.code[in.pc + 3]), R13);
    emit_fast_cold(in, slow, reinterpret_cast<const void*>(&fast_lookup), 0, true, done);
    (void)idx;
}

void Compiler::emit_set_named(const Insn& in, size_t idx) {
    const uint32_t r = chunk_.code[in.pc + 1];
    const uint32_t ic_index = next_ic_++ * JitIC::kWays;
    // A site that adds properties (a constructor's `this.x = ...`) has no own
    // entry to cache: its work is the transition, which the helper does.
    if (const FeedbackBody* fb = chunk_.feedback[u16(in.pc + 4)].peek()) {
        if (fb->mega || !fb->entries[0].shape() || fb->entries[0].is_accessor) {
            emit_fast_inline(in, reinterpret_cast<const void*>(&fast_set_named), kNoOperand, false, -1);
            (void)idx;
            return;
        }
    }
    Label& slow = new_label();
    a_.mov_load(RAX, reg_mem(r));
    a_.lea(RDX, mem(R15, static_cast<int32_t>(ic_index * sizeof(JitIC))));
    a_.call_mem(mem(R14, static_cast<int32_t>(offsetof(JitRt, stubs) + kStubSetNamed * sizeof(void*))));
    a_.jcc(CC_B, slow);
    const uint32_t next = in.pc + in.len;
    if (next < code_size_) emit_fast_cold(in, slow, reinterpret_cast<const void*>(&fast_set_named), ic_index, false, label_for_pc(next), ic_index);
    else emit_step_cold(in, slow, kNoOperand, ic_index);
    (void)idx;
}

// acc = regs[r][acc] for a dense, hole-free Array and an in-range integer
// index: the one case h_GetKeyedFast reads without a call. Typed arrays,
// strings, sparse or holey arrays and every other key are the step's.
void Compiler::emit_get_keyed(const Insn& in, size_t idx) {
    const uint32_t r = chunk_.code[in.pc + 1];
    Label& slow = new_label();
    a_.mov_load(RAX, reg_mem(r));
    a_.call_mem(mem(R14, static_cast<int32_t>(offsetof(JitRt, stubs) + kStubGetKeyed * sizeof(void*))));
    a_.jcc(CC_B, slow);
    // (The site has read a dense array's element: KeyedFeedback::saw_dense, for a cautious unit of the optimizing tier. RCX is the stub's scratch.)
    if (const uint32_t kfi = read_u16(chunk_.code.data(), in.pc + 2); chunk_.ic_feedback && kfi < chunk_.ic_feedback->keyed_feedback.size()) {
        KeyedFeedback* kf = const_cast<BytecodeChunk&>(chunk_).ic_feedback->keyed(kfi);
        a_.mov_imm64(RCX, reinterpret_cast<uint64_t>(&kf->saw_dense));
        a_.mov_store8_imm(mem(RCX, 0), 1);
    }
    emit_step_cold(in, slow);
    (void)idx;
}

// SetKeyed: a number stored into an in-range element of a dense array is a
// store; appends, other values and typed arrays go through the helper.
void Compiler::emit_set_keyed(const Insn& in, size_t idx) {
    const uint32_t r_obj = chunk_.code[in.pc + 1];
    const uint32_t r_key = chunk_.code[in.pc + 2];
    Label& slow = new_label();
    Label& done = new_label();
    a_.mov_load(RAX, reg_mem(r_obj));
    a_.mov_load(RCX, reg_mem(r_key));
    a_.call_mem(mem(R14, static_cast<int32_t>(offsetof(JitRt, stubs) + kStubSetKeyed * sizeof(void*))));
    a_.jcc(CC_B, slow);
    a_.bind(done);
    emit_fast_cold(in, slow, reinterpret_cast<const void*>(&fast_set_keyed), 0, false, done);
    (void)idx;
}

void Compiler::emit_call(const Insn& in, uint32_t kind) {
    const uint32_t next = in.pc + in.len;
    // The interpreter makes the call, the way it makes its own (no C++ between the two frames), and comes back in at the next instruction. Not in a body that
    // can be suspended: its frame is saved and restored around a yield, which the way back does not survive.
    if (next < code_size_ && !suspends_) {
        jc_->resume_code[next] = kJitResumeOp;
        spill_acc();
        a_.mov_store32_imm(mem(RBX, kOffPc), in.pc);
        a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(jc_->resume_code.data()));
        a_.mov_store(mem(RBX, static_cast<int32_t>(offsetof(Frame, code))), RAX);
        a_.mov_store8_imm(mem(RBX, static_cast<int32_t>(offsetof(Frame, inline_ok))), 1);
        a_.jmp(exit_bail_);
        return;
    }
    spill_acc();
    a_.mov(abi::A0, RBX);
    a_.mov_imm32(abi::A1, in.pc);
    a_.mov_imm32(abi::A2, kind);
    a_.call_abs(reinterpret_cast<const void*>(&call_op));
    reload_acc();
    if (next < code_size_) {
        a_.cmp32_imm(RAX, static_cast<int32_t>(next));
        a_.jcc(CC_NE, step_other_);
    } else {
        a_.jmp(step_other_);
    }
}

// A slow path that asks a fast helper first and steps only if it declines.
// `resume` is where generated code continues after a success: for an
// instruction whose result is stored by code after that label this is that
// label; otherwise the next instruction's.
void Compiler::emit_fast_cold(const Insn& in, Label& slow, const void* fn, uint32_t kind, bool produces_acc, Label& resume, uint32_t ic) {
    Label& step_label = new_label();
    cold_.push_back([this, in, &slow, &step_label, fn, kind, produces_acc, &resume]() {
        a_.bind(slow);
        spill_acc();
        a_.mov(abi::A0, RBX);
        a_.mov_imm32(abi::A1, in.pc);
        a_.mov_imm32(abi::A2, kind);
        a_.call_abs(fn);
        a_.test32(RAX, RAX);
        a_.jcc(CC_E, step_label);
        if (produces_acc) reload_acc();
        a_.jmp(resume);
    });
    emit_step_cold(in, step_label, kNoOperand, ic);
}

// An instruction made entirely of a fast helper (no inline fast path), with the
// step as its fallback.
void Compiler::emit_fast_inline(const Insn& in, const void* fn, uint32_t kind, bool produces_acc, int fused_dst) {
    Label& step_label = new_label();
    spill_acc();
    a_.mov(abi::A0, RBX);
    a_.mov_imm32(abi::A1, in.pc);
    a_.mov_imm32(abi::A2, kind);
    a_.call_abs(fn);
    a_.test32(RAX, RAX);
    a_.jcc(CC_E, step_label);
    if (produces_acc) reload_acc();
    if (fused_dst >= 0) a_.mov_store(reg_mem(static_cast<uint32_t>(fused_dst)), R13);
    emit_step_cold(in, step_label);
}

// The general path of a binary operator: acc = binary_slow(regs[r], acc).
void Compiler::emit_binary_cold(const Insn& in, Label& slow, uint32_t binop) {
    const uint32_t next = in.pc + in.len;
    Label* resume = (next < code_size_) ? &label_for_pc(next) : nullptr;
    cold_.push_back([this, in, &slow, binop, resume, next]() {
        a_.bind(slow);
        spill_acc();
        a_.mov(abi::A0, RBX);
        a_.mov_imm32(abi::A1, in.pc);
        a_.mov_imm32(abi::A2, binop);
        a_.call_abs(reinterpret_cast<const void*>(&binary_op));
        reload_acc();
        if (resume) {
            a_.cmp32_imm(RAX, static_cast<int32_t>(next));
            a_.jcc(CC_NE, step_other_);
            a_.jmp(*resume);
        } else {
            a_.jmp(step_other_);
        }
    });
}

// LdaEnvSlot / StaEnvSlot for a slot in the environment's inline entries (the
// first six bindings of a scope, which is nearly all of them). The environment is
// found the way frame_lexical_env() finds it: a frame that shares its caller's
// Context keeps its own in the Frame, any other uses the Context's. A store inlines
// only for a number, which needs no write barrier; the helper does the rest.
void Compiler::emit_env_slot(const Insn& in, size_t idx, bool store, bool fused) {
    const uint32_t slot = chunk_.code[in.pc + 1];
    const std::string* key = chunk_.names[u16(in.pc + 2)];
    Label& slow = new_label();
    Label& done = new_label();
    Label& have = new_label();
    Label& via_ctx = new_label();
    if (store) finite_check(R13, RCX, slow);
    a_.cmp_mem_imm(mem(RBX, kOffCallInfo), 0);
    a_.jcc(CC_E, via_ctx);
    a_.mov_load(RAX, mem(RBX, kOffCurLexEnv));
    a_.jmp(have);
    a_.bind(via_ctx);
    a_.mov_load(RAX, mem(RBX, kOffCtx));
    a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitEnvLayout::ctx_lexical_environment())));
    a_.bind(have);
    a_.test(RAX, RAX);
    a_.jcc(CC_E, slow);
    // The entry: the one in the environment itself, or one of those after it (its capacity says whether it has that many).
    int32_t disp;
    if (slot < JitEnvLayout::kInlineSlots) {
        disp = static_cast<int32_t>(JitEnvLayout::entry(slot));
    } else {
        const uint32_t e = slot - JitEnvLayout::kInlineSlots;
        a_.mov_load32(RCX, mem(RAX, static_cast<int32_t>(JitEnvLayout::ext_capacity())));
        a_.and32_imm(RCX, 0xFFFF);
        a_.cmp32_imm(RCX, static_cast<int32_t>(e));
        a_.jcc(CC_BE, slow);
        a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitEnvLayout::ext())));
        disp = static_cast<int32_t>(e * JitEnvLayout::kEntrySize);
    }
    // The compiler predicted this slot; the key says whether the prediction holds here.
    a_.mov_load(RCX, mem(RAX, disp + static_cast<int32_t>(JitEnvLayout::key())));
    a_.shl_imm(RCX, 16);
    a_.mov_imm64(R11, JitEnvLayout::key_shifted(reinterpret_cast<uint64_t>(key)));
    a_.cmp(RCX, R11);
    a_.jcc(CC_NE, slow);
    a_.test8_mem_imm(mem(RAX, disp + static_cast<int32_t>(JitEnvLayout::flags())), JitEnvLayout::kInitialized);
    a_.jcc(CC_E, slow);
    if (store) {
        a_.test8_mem_imm(mem(RAX, disp + static_cast<int32_t>(JitEnvLayout::flags())), JitEnvLayout::kMutable);
        a_.jcc(CC_E, slow);
        a_.mov_store(mem(RAX, disp + static_cast<int32_t>(JitEnvLayout::value())), R13);
    } else {
        a_.mov_load(R13, mem(RAX, disp + static_cast<int32_t>(JitEnvLayout::value())));
    }
    a_.bind(done);
    if (fused) a_.mov_store(reg_mem(chunk_.code[in.pc + 4]), R13);
    emit_fast_cold(in, slow, reinterpret_cast<const void*>(&fast_env_slot), store ? 1 : 0, !store, done);
    (void)idx;
}

void Compiler::emit_this(const Insn& in, size_t idx, bool fused) {
    Label& slow = new_label();
    a_.cmp8_mem_imm(mem(RBX, kOffThisResolved), 0);
    a_.jcc(CC_E, slow);
    a_.mov_load(RAX, mem(RBX, kOffCtx));
    a_.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitCallLayout::ctx_call_state())));
    a_.test8_mem_imm(mem(RAX, static_cast<int32_t>(g_cfg.this_needs_super_off)), g_cfg.this_needs_super_mask);
    a_.jcc(CC_NE, slow);
    a_.mov_load(R13, mem(RBX, kOffThisValue));
    if (fused) a_.mov_store(reg_mem(chunk_.code[in.pc + 1]), R13);
    emit_step_cold(in, slow);
    (void)idx;
}

void Compiler::emit_insn(size_t idx) {
    const Insn& in = insns_[idx];
    const Op op = static_cast<Op>(in.op);
    const uint8_t* code = chunk_.code.data();
    const bool was_bool = acc_is_bool_;
    acc_is_bool_ = false;
    // A label something branches to may be entered with any accumulator.
    const bool bool_known = was_bool && !is_target_[in.pc];

    auto step_only = [&]() { emit_step(in); };
    if (op_unsupported(op)) {
        spill_acc();
        a_.mov_imm32(RAX, in.pc);
        a_.jmp(exit_bail_pc_);
        return;
    }
    switch (op) {
    case Op::StaLookup:
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_sta_lookup), 0, false, -1);
        break;
    case Op::CheckLookupResolvable:
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_sta_lookup), 1, true, -1);
        break;
    case Op::StaLookupChecked:
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_sta_lookup), 2, false, -1);
        break;
    case Op::LdaZero: a_.mov_imm64(R13, bits_of_double(0.0)); break;
    case Op::LdaUndefined: a_.mov_imm64(R13, kUndefinedBits); break;
    case Op::LdaNull: a_.mov_imm64(R13, kNullBits); break;
    case Op::LdaTrue: a_.mov_imm64(R13, kTrueBits); acc_is_bool_ = true; break;
    case Op::LdaFalse: a_.mov_imm64(R13, kFalseBits); acc_is_bool_ = true; break;
    case Op::LdaSmi: a_.mov_imm64(R13, bits_of_double(static_cast<double>(static_cast<int8_t>(code[in.pc + 1])))); break;
    case Op::LdaConst: {
        const uint32_t k = u16(in.pc + 1);
        if (k >= chunk_.constants.size()) { fail("constant index"); return; }
        const Value& c = chunk_.constants[k];
        if (c.is_finite_double()) a_.mov_imm64(R13, bits_of(c));
        else { a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(&chunk_.constants[k])); a_.mov_load(R13, mem(RAX)); }
        break;
    }
    case Op::Ldar: if (!reg_ok(code[in.pc + 1])) { fail("register"); return; } a_.mov_load(R13, reg_mem(code[in.pc + 1])); break;
    case Op::Star: if (!reg_ok(code[in.pc + 1])) { fail("register"); return; } a_.mov_store(reg_mem(code[in.pc + 1]), R13); break;
    case Op::Mov:
        if (!reg_ok(code[in.pc + 1]) || !reg_ok(code[in.pc + 2])) { fail("register"); return; }
        a_.mov_load(RAX, reg_mem(code[in.pc + 1]));
        a_.mov_store(reg_mem(code[in.pc + 2]), RAX);
        break;
    case Op::LdarStar:
        if (!reg_ok(code[in.pc + 1]) || !reg_ok(code[in.pc + 2])) { fail("register"); return; }
        a_.mov_load(R13, reg_mem(code[in.pc + 1]));
        a_.mov_store(reg_mem(code[in.pc + 2]), R13);
        break;
    case Op::LdaSmiStar:
        if (!reg_ok(code[in.pc + 2])) { fail("register"); return; }
        a_.mov_imm64(R13, bits_of_double(static_cast<double>(static_cast<int8_t>(code[in.pc + 1]))));
        a_.mov_store(reg_mem(code[in.pc + 2]), R13);
        break;
    case Op::LdaZeroStar:
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        a_.mov_imm64(R13, bits_of_double(0.0));
        a_.mov_store(reg_mem(code[in.pc + 1]), R13);
        break;
    case Op::LdaConstStar: {
        const uint32_t k = u16(in.pc + 1);
        const uint32_t dst = code[in.pc + 3];
        if (k >= chunk_.constants.size() || !reg_ok(dst)) { fail("operand"); return; }
        const Value& c = chunk_.constants[k];
        if (c.is_finite_double()) a_.mov_imm64(R13, bits_of(c));
        else { a_.mov_imm64(RAX, reinterpret_cast<uint64_t>(&chunk_.constants[k])); a_.mov_load(R13, mem(RAX)); }
        a_.mov_store(reg_mem(dst), R13);
        break;
    }
    case Op::LdaThis:
    case Op::LdaThisStar:
        if (op == Op::LdaThisStar && !reg_ok(code[in.pc + 1])) { fail("register"); return; }
        if (g_cfg.this_needs_super_inline) emit_this(in, idx, op == Op::LdaThisStar);
        else step_only();
        break;
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        emit_arith(in, idx); break;
    case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::Sar:
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        emit_bitwise(in, idx); break;
    case Op::TestLt: case Op::TestGt: case Op::TestLe: case Op::TestGe:
    case Op::TestEq: case Op::TestNe: case Op::TestStrictEq: case Op::TestStrictNe:
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        emit_compare(in, idx); break;
    case Op::Inc: emit_incdec(in, idx, true); break;
    case Op::Dec: emit_incdec(in, idx, false); break;
    case Op::Neg: {
        Label& slow = new_label();
        finite_check(R13, RCX, slow);
        a_.mov_imm64(RAX, 0x8000000000000000ull);
        a_.xor_(R13, RAX);
        emit_step_cold(in, slow);
        break;
    }
    case Op::LogicalNot: {
        Label& slow = new_label();
        if (bool_known) {
            a_.mov_imm64(RAX, 1ull << 48);
            a_.xor_(R13, RAX);
            acc_is_bool_ = true;
            break;
        }
        Label& t = new_label();
        Label& fl = new_label();
        Label& done = new_label();
        emit_truthiness(t, fl, slow);
        a_.bind(t);
        a_.mov_imm64(R13, kFalseBits);
        a_.jmp(done);
        a_.bind(fl);
        a_.mov_imm64(R13, kTrueBits);
        a_.bind(done);
        emit_step_cold(in, slow);
        acc_is_bool_ = true;
        break;
    }
    case Op::ToNumeric:
    case Op::ToNumber: {
        // A number is already numeric: finite, NaN or an infinity (tags 8, 10, 11).
        Label& slow = new_label();
        Label& done = new_label();
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 52);
        a_.and32_imm(RAX, 0x7FF);
        a_.cmp32_imm(RAX, 0x7FF);
        a_.jcc(CC_NE, done);
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 48);
        a_.cmp32_imm(RAX, kTopNaN);  a_.jcc(CC_E, done);
        a_.cmp32_imm(RAX, 0x7FFA);   a_.jcc(CC_E, done);
        a_.cmp32_imm(RAX, 0x7FFB);   a_.jcc(CC_NE, slow);
        a_.bind(done);
        emit_step_cold(in, slow);
        break;
    }
    case Op::ToPropertyKey: {
        // A string or a number is left alone (see h_gen_ToPropertyKey).
        Label& slow = new_label();
        Label& done = new_label();
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 52);
        a_.and32_imm(RAX, 0x7FF);
        a_.cmp32_imm(RAX, 0x7FF);
        a_.jcc(CC_NE, done);
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 48);
        a_.cmp32_imm(RAX, kTopString); a_.jcc(CC_E, done);
        a_.cmp32_imm(RAX, kTopNaN);    a_.jcc(CC_E, done);
        a_.cmp32_imm(RAX, 0x7FFA);     a_.jcc(CC_E, done);
        a_.cmp32_imm(RAX, 0x7FFB);     a_.jcc(CC_NE, slow);
        a_.bind(done);
        emit_step_cold(in, slow);
        break;
    }
    case Op::CheckObjectCoercible: {
        Label& slow = new_label();
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 48);
        a_.sub32_imm(RAX, kTopUndefined);
        a_.cmp32_imm(RAX, 2);                 // undefined or null
        a_.jcc(CC_B, slow);
        emit_step_cold(in, slow);
        break;
    }
    case Op::Jump: {
        const uint32_t target = in.pc + in.len + i16(in.pc + 1);
        branch(-1, in.pc, target);
        break;
    }
    case Op::JumpIfTrue: emit_cond_jump(in, idx, true, bool_known); break;
    case Op::JumpIfFalse: emit_cond_jump(in, idx, false, bool_known); break;
    case Op::BitNot: {
        // ~acc for an int32-valued double; anything else (and INT_MIN, which cvttsd2si cannot tell from an overflow) is the step's.
        Label& slow = new_label();
        finite_check(R13, RDX, slow);
        a_.movq_to_xmm(XMM0, R13);
        a_.cvttsd2si32(RAX, XMM0);
        a_.cmp32_imm(RAX, INT32_MIN);
        a_.jcc(CC_E, slow);
        a_.mov_imm32(RCX, 0xFFFFFFFFu);
        a_.xor32(RAX, RCX);
        a_.cvtsi2sd32(XMM0, RAX);
        a_.movq_from_xmm(R13, XMM0);
        emit_step_cold(in, slow);
        break;
    }
    case Op::LdaTdz: a_.mov_imm64(R13, bits_of(Value::vm_tdz_sentinel())); break;
    case Op::LdaTdzStar:
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        a_.mov_imm64(R13, bits_of(Value::vm_tdz_sentinel()));
        a_.mov_store(reg_mem(code[in.pc + 1]), R13);
        break;
    case Op::JumpIfNullish: case Op::JumpIfNotNullish: {
        // undefined and null are adjacent tags, so one range test covers both.
        const uint32_t target = in.pc + in.len + i16(in.pc + 1);
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 48);
        a_.sub32_imm(RAX, kTopUndefined);
        a_.cmp32_imm(RAX, 2);
        branch(op == Op::JumpIfNullish ? CC_B : CC_AE, in.pc, target);
        break;
    }
    case Op::JumpIfNotUndefined: {
        const uint32_t target = in.pc + in.len + i16(in.pc + 1);
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 48);
        a_.cmp32_imm(RAX, kTopUndefined);
        branch(CC_NE, in.pc, target);
        break;
    }
    case Op::JumpIfNotNumber: {
        // The same test ToNumber leaves a number alone by: a finite double, or the NaN and infinity tags.
        const uint32_t target = in.pc + in.len + i16(in.pc + 1);
        Label& is_number = new_label();
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 52);
        a_.and32_imm(RAX, 0x7FF);
        a_.cmp32_imm(RAX, 0x7FF);
        a_.jcc(CC_NE, is_number);
        a_.mov(RAX, R13);
        a_.shr_imm(RAX, 48);
        a_.cmp32_imm(RAX, kTopNaN);  a_.jcc(CC_E, is_number);
        a_.cmp32_imm(RAX, 0x7FFA);   a_.jcc(CC_E, is_number);
        a_.cmp32_imm(RAX, 0x7FFB);   a_.jcc(CC_E, is_number);
        branch(-1, in.pc, target);
        a_.bind(is_number);
        break;
    }
    case Op::LdaEnv:
        if (u16(in.pc + 1) >= chunk_.names.size()) { fail("operand"); return; }
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_name), 0, true, -1); break;
    case Op::LdaEnvStar:
        if (u16(in.pc + 1) >= chunk_.names.size() || !reg_ok(code[in.pc + 3])) { fail("operand"); return; }
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_name), 1, true, code[in.pc + 3]); break;
    case Op::StaEnvInit:
        if (u16(in.pc + 1) >= chunk_.names.size()) { fail("operand"); return; }
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_name), 2, false, -1); break;
    case Op::EnterLoopEnv:
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_name), 3, false, -1); break;
    case Op::ExitLoopEnv:
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_name), 4, false, -1); break;
    case Op::DefineOwn:
        if (!reg_ok(code[in.pc + 1]) || u16(in.pc + 4) >= chunk_.feedback.size()) { fail("operand"); return; }
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_define_own), 0, false, -1); break;
    case Op::CreateObjectT:
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_create_object_t), 0, true, -1); break;
    case Op::Return: a_.jmp(exit_finished_); break;
    case Op::GetNamed:
        if (!reg_ok(code[in.pc + 1]) || u16(in.pc + 4) >= chunk_.feedback.size()) { fail("operand"); return; }
        emit_get_named(in, idx, false); break;
    case Op::GetNamedStar:
        if (!reg_ok(code[in.pc + 1]) || !reg_ok(code[in.pc + 6]) || u16(in.pc + 4) >= chunk_.feedback.size()) { fail("operand"); return; }
        emit_get_named(in, idx, true); break;
    case Op::Call: {
        const uint32_t argc = code[in.pc + 3], start = code[in.pc + 2];
        if (!reg_ok(code[in.pc + 1]) || start > chunk_.register_count || start + argc > chunk_.register_count + (argc ? 0u : start)) { fail("call operands"); return; }
        if (argc && start + argc > chunk_.register_count) { fail("call operands"); return; }
        if (u16(in.pc + 4) >= chunk_.names.size()) { fail("call name"); return; }
        emit_call(in, 0); break;
    }
    case Op::CallResolved: {
        const uint32_t argc = code[in.pc + 4], start = code[in.pc + 3];
        if (!reg_ok(code[in.pc + 1]) || !reg_ok(code[in.pc + 2]) || start > chunk_.register_count) { fail("call operands"); return; }
        if (argc && start + argc > chunk_.register_count) { fail("call operands"); return; }
        if (u16(in.pc + 5) >= chunk_.names.size()) { fail("call name"); return; }
        emit_call(in, 1); break;
    }
    case Op::GetKeyed:
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        emit_get_keyed(in, idx); break;
    case Op::SetKeyed:
        if (!reg_ok(code[in.pc + 1]) || !reg_ok(code[in.pc + 2])) { fail("register"); return; }
        emit_set_keyed(in, idx); break;
    case Op::Construct: {
        const uint32_t argc = code[in.pc + 3], start = code[in.pc + 2];
        if (!reg_ok(code[in.pc + 1]) || start > chunk_.register_count || (argc && start + argc > chunk_.register_count)) { fail("call operands"); return; }
        if (u16(in.pc + 4) >= chunk_.names.size()) { fail("call name"); return; }
        emit_call(in, 2); break;
    }
    case Op::TestInstanceOf: case Op::Exp: {
        if (!reg_ok(code[in.pc + 1])) { fail("register"); return; }
        Label& slow = new_label();
        a_.jmp(slow);
        emit_binary_cold(in, slow, binop_of(op));
        break;
    }
    case Op::LdaEnvSlot: case Op::LdaEnvSlotStar: {
        if (u16(in.pc + 2) >= chunk_.names.size() || (op == Op::LdaEnvSlotStar && !reg_ok(code[in.pc + 4]))) { fail("operand"); return; }
        if (code[in.pc + 1] < JitEnvLayout::kMaxSlots) emit_env_slot(in, idx, false, op == Op::LdaEnvSlotStar);
        else emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_slot), 0, true, op == Op::LdaEnvSlotStar ? code[in.pc + 4] : -1);
        break;
    }
    case Op::StaEnvSlot:
        if (u16(in.pc + 2) >= chunk_.names.size()) { fail("operand"); return; }
        if (code[in.pc + 1] < JitEnvLayout::kMaxSlots) emit_env_slot(in, idx, true, false);
        else emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_slot), 1, false, -1);
        break;
    case Op::LdaEnvSlotAt:
        if (u16(in.pc + 3) >= chunk_.names.size()) { fail("operand"); return; }
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_slot), 2, true, -1);
        break;
    case Op::StaEnvSlotAt:
        if (u16(in.pc + 3) >= chunk_.names.size()) { fail("operand"); return; }
        emit_fast_inline(in, reinterpret_cast<const void*>(&fast_env_slot), 3, false, -1);
        break;
    case Op::LdaLookup: case Op::LdaLookupStar:
        if (u16(in.pc + 1) >= chunk_.names.size() || (op == Op::LdaLookupStar && !reg_ok(code[in.pc + 3]))) { fail("operand"); return; }
        emit_lookup(in, idx, op == Op::LdaLookupStar); break;
    case Op::SetNamed:
        if (!reg_ok(code[in.pc + 1]) || u16(in.pc + 4) >= chunk_.feedback.size()) { fail("operand"); return; }
        emit_set_named(in, idx); break;
    default: {
        // Branching ops the JIT does not translate still need their target
        // stopped at.
        const int pos = branch_offset_pos(op);
        uint32_t target = kNoOperand;
        if (pos >= 0) target = in.pc + in.len + i16(in.pc + pos);
        emit_step(in, target);
        break;
    }
    }
}


#if defined(__linux__) && defined(__x86_64__)
// Generated code packed into large chunks, each mapped twice from one memfd: once read+execute, where the code runs, and once read+write, where it is
// written (by a compile thread) and patched (epoch_moved). A unit used to be a mapping of its own: an mmap, an mprotect and an munmap each, the kernel's
// zeroing of fresh pages, and a page (and an iTLB entry) for every few hundred bytes of code. Freed units' room is reused, coalesced with its neighbours.
// Off under valgrind (QUANTA_JIT_CODE_ARENA=0 too): its translations follow the executable view, and a write through the other one, or room reused, is
// nothing it sees.
namespace code_arena {
constexpr size_t kChunkBytes = size_t(8) << 20;
constexpr size_t kAlign = 64;
constexpr size_t kMaxChunks = 256;
struct Chunk { uint8_t* rx; uint8_t* rw; size_t size; };
inline std::mutex& mu() { static std::mutex m; return m; }
inline Chunk g_chunks[kMaxChunks];
inline std::atomic<size_t> g_nchunks{0};
inline std::multimap<size_t, uint8_t*>& free_by_size() { static std::multimap<size_t, uint8_t*> m; return m; }
inline std::map<uint8_t*, size_t>& free_by_addr() { static std::map<uint8_t*, size_t> m; return m; }
inline bool under_valgrind() {
    const char* p = std::getenv("LD_PRELOAD");
    return p && std::strstr(p, "vgpreload") != nullptr;
}
inline std::atomic<int> g_state{-1};    // -1 not asked yet, 0 off, 1 on
inline bool enabled() {
    int s = g_state.load(std::memory_order_acquire);
    if (s < 0) {
        const char* e = std::getenv("QUANTA_JIT_CODE_ARENA");
        s = (e && e[0] == '0') || under_valgrind() ? 0 : 1;
        g_state.store(s, std::memory_order_release);
    }
    return s == 1;
}
// The chunk that holds `p` (an address in an executable view), or null.
inline const Chunk* chunk_of(const void* p) {
    const size_t n = g_nchunks.load(std::memory_order_acquire);
    const uint8_t* q = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++)
        if (q >= g_chunks[i].rx && q < g_chunks[i].rx + g_chunks[i].size) return &g_chunks[i];
    return nullptr;
}
inline bool owns(const void* p) { return enabled() && chunk_of(p) != nullptr; }
inline uint8_t* writable(const void* rx) {
    const Chunk* c = chunk_of(rx);
    return c ? c->rw + (static_cast<const uint8_t*>(rx) - c->rx) : nullptr;
}
inline void put_free(uint8_t* at, size_t n) {
    auto& byaddr = free_by_addr();
    auto& bysize = free_by_size();
    auto drop = [&](uint8_t* a, size_t len) {
        auto [lo, hi] = bysize.equal_range(len);
        for (auto it = lo; it != hi; ++it) if (it->second == a) { bysize.erase(it); break; }
    };
    auto next = byaddr.lower_bound(at);
    if (next != byaddr.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == at && chunk_of(prev->first) == chunk_of(at)) {
            drop(prev->first, prev->second);
            at = prev->first;
            n += prev->second;
            byaddr.erase(prev);
        }
    }
    next = byaddr.lower_bound(at);
    if (next != byaddr.end() && at + n == next->first && chunk_of(next->first) == chunk_of(at)) {
        drop(next->first, next->second);
        n += next->second;
        byaddr.erase(next);
    }
    byaddr[at] = n;
    bysize.emplace(n, at);
}
inline bool add_chunk(size_t need) {
    const size_t idx = g_nchunks.load(std::memory_order_relaxed);
    if (idx >= kMaxChunks) return false;
    const size_t size = std::max(kChunkBytes, (need + kChunkBytes - 1) / kChunkBytes * kChunkBytes);
    const int fd = static_cast<int>(syscall(SYS_memfd_create, "quanta-jit", 1u /* MFD_CLOEXEC */));
    if (fd < 0) return false;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) { close(fd); return false; }
    void* rw = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void* rx = rw == MAP_FAILED ? MAP_FAILED : mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    close(fd);
    if (rw == MAP_FAILED || rx == MAP_FAILED) {
        if (rw != MAP_FAILED) munmap(rw, size);
        return false;
    }
    g_chunks[idx] = Chunk{static_cast<uint8_t*>(rx), static_cast<uint8_t*>(rw), size};
    g_nchunks.store(idx + 1, std::memory_order_release);
    put_free(static_cast<uint8_t*>(rx), size);
    return true;
}
// Room for `n` bytes of code (rounded to a cache line): its address in the executable view, or null (the arena is turned off for good when the first chunk
// cannot be made, and the caller maps the code on its own).
inline uint8_t* take(size_t& n) {
    n = (n + kAlign - 1) / kAlign * kAlign;
    std::lock_guard<std::mutex> lock(mu());
    auto& bysize = free_by_size();
    auto it = bysize.lower_bound(n);
    if (it == bysize.end()) {
        if (!add_chunk(n)) {
            if (g_nchunks.load(std::memory_order_relaxed) == 0) g_state.store(0, std::memory_order_release);
            return nullptr;
        }
        it = bysize.lower_bound(n);
        if (it == bysize.end()) return nullptr;
    }
    uint8_t* at = it->second;
    const size_t have = it->first;
    bysize.erase(it);
    free_by_addr().erase(at);
    if (have > n) put_free(at + n, have - n);
    return at;
}
inline void give(void* rx, size_t n) {
    std::lock_guard<std::mutex> lock(mu());
    put_free(static_cast<uint8_t*>(rx), n);
    // The whole pages of the free run this joined go back to the system (MADV_REMOVE on the memfd: out of both views, and out of the file). A unit given
    // up kept its pages resident, twice over in the resident size, until code was copied over them again.
    auto& byaddr = free_by_addr();
    auto it = byaddr.upper_bound(static_cast<uint8_t*>(rx));
    if (it == byaddr.begin()) return;
    --it;
    const uintptr_t page = 4096;
    const uintptr_t lo = (reinterpret_cast<uintptr_t>(it->first) + page - 1) & ~(page - 1);
    const uintptr_t hi = (reinterpret_cast<uintptr_t>(it->first) + it->second) & ~(page - 1);
    if (hi <= lo || hi - lo < 4 * page) return;
    if (uint8_t* w = writable(reinterpret_cast<const void*>(lo))) madvise(w, hi - lo, MADV_REMOVE);
}
// The writable view's pages are dropped from the page tables now and then (the code stays in the memfd): a page that is in both views is counted twice in
// the resident size, and the writable one is touched only while code is copied in or patched. (A copy under way when this runs only faults its page back.)
inline std::atomic<size_t> g_written{0};
inline void note_written(size_t n) {
    if (g_written.fetch_add(n, std::memory_order_relaxed) + n < (size_t(1) << 19)) return;
    g_written.store(0, std::memory_order_relaxed);
    const size_t k = g_nchunks.load(std::memory_order_acquire);
    for (size_t i = 0; i < k; i++) madvise(g_chunks[i].rw, g_chunks[i].size, MADV_DONTNEED);
}
}  // namespace code_arena
#endif

// Gives back what map_code mapped (alloc_exec, the units): to the arena, or the mapping of its own.
inline void release_code(void* mem, size_t size) {
#if defined(__linux__) && defined(__x86_64__)
    if (code_arena::owns(mem)) { code_arena::give(mem, size); return; }
#endif
    platform::unmap(mem, size);
}

// Maps `bytes` as read+execute memory of their own. The code starts at a
// different cache-line offset in each mapping, not always at the page's start:
// functions that each began on a page boundary would all compete for the same
// handful of L1 instruction-cache sets, and the hot head of every one of them
// would evict the others'.
// The two halves of alloc_exec. The first maps the pages writable and copies the code in: what it costs is mostly the kernel's, giving the fresh pages
// (zeroed) as the copy touches them, and the optimizing tier does it on its compile thread. The second, on the thread that runs the code, holds the
// mapping to the budget and makes it executable (never writable again while it can run).
bool map_code(const std::vector<uint8_t>& bytes, void*& mem, size_t& size, uint8_t*& start) {
#if defined(__linux__) && defined(__x86_64__)
    if (code_arena::enabled()) {
        size_t n = bytes.size() + 16;
        if (uint8_t* at = code_arena::take(n)) {
            std::memcpy(code_arena::writable(at), bytes.data(), bytes.size());
            code_arena::note_written(n);
            mem = at;
            size = n;
            start = at;
            return true;
        }
    }
#endif
    static std::atomic<uint32_t> counter{0};
    const size_t page = platform::page_size();
    const size_t lines = page / 64;
    const size_t offset = (static_cast<size_t>(counter.fetch_add(1, std::memory_order_relaxed)) * 7 % lines) * 64;
    // (Sixteen bytes past the code are mapped as well: a decoder that reads a whole instruction's window ahead, as valgrind's does, then does not run off
    // the mapping after a last instruction that ends on the page's end.)
    size = (offset + bytes.size() + 16 + page - 1) / page * page;
    void* p = platform::map_writable(size);
    if (!p) return false;
    std::memcpy(static_cast<uint8_t*>(p) + offset, bytes.data(), bytes.size());
    mem = p;
    start = static_cast<uint8_t*>(p) + offset;
    return true;
}
bool seal_code(void* mem, size_t size) {
#if defined(__linux__) && defined(__x86_64__)
    if (code_arena::owns(mem)) {
        if (g_cfg.mapped_bytes + size > g_cfg.max_mapped_bytes) { code_arena::give(mem, size); return false; }
        // (Written by another thread, in room that may have held code this one ran: a serializing instruction before it runs any of it. SERIALIZE where the
        // processor has it (CPUID.(7,0):EDX bit 14): CPUID serializes too, but under a hypervisor it leaves the guest, 7.6 us each on this one against 28 ns.)
        static const bool has_serialize = [] {
            unsigned a = 0, b = 0, c = 0, d = 0;
            __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
            if (a < 7) return false;      // (no leaf 7: what it would answer is another leaf's)
            a = 7; c = 0;
            __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
            return (d & (1u << 14)) != 0;
        }();
        if (has_serialize) {
            __asm__ __volatile__(".byte 0x0f, 0x01, 0xe8" : : : "memory");      // SERIALIZE
        } else {
            unsigned a = 0, b, c = 0, d;
            __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d) : : "memory");
        }
        g_cfg.mapped_bytes += size;
        prof::note_code(mem, size);
        return true;
    }
#endif
    if (g_cfg.mapped_bytes + size > g_cfg.max_mapped_bytes || !platform::make_executable(mem, size)) { platform::unmap(mem, size); return false; }
    g_cfg.mapped_bytes += size;
#if defined(__linux__) && defined(__x86_64__)
    prof::note_code(mem, size);
#endif
    return true;
}
bool alloc_exec(const std::vector<uint8_t>& bytes, void*& mem, size_t& size, uint8_t*& start) {
    // (The budget is asked first as well: a unit it turns down is not mapped at all.)
    if (g_cfg.mapped_bytes + bytes.size() > g_cfg.max_mapped_bytes) return false;
    if (!map_code(bytes, mem, size, start)) return false;
    if (!seal_code(mem, size)) { mem = nullptr; return false; }
    return true;
}

std::unique_ptr<JitCode, JitCodeDeleter> Compiler::compile(const char*& why) {
    why = "";
    if (!decode()) { why = fail_; return nullptr; }
    if (!build_stubs()) { why = "stubs"; return nullptr; }
    std::unique_ptr<JitCode, JitCodeDeleter> jc(new JitCode());
    jc_ = jc.get();

    uint32_t ic_sites = 0;
    for (const Insn& in : insns_) {
        const Op op = static_cast<Op>(in.op);
        if (op == Op::GetNamed || op == Op::GetNamedStar || op == Op::SetNamed) ic_sites++;
    }
    jc->ics.assign(static_cast<size_t>(ic_sites) * JitIC::kWays, JitIC{});
    jc->code_copy.assign(chunk_.code.data(), chunk_.code.data() + code_size_);
    jc->code_copy.push_back(kHaltOp);   // permanent stop one past the end
    jc->native_off.assign(code_size_, 0);
    jc->code_size = code_size_;
    jc->owner_thread = &g_thread_marker;
    jc->has_handlers = chunk_.handlers && !chunk_.handlers->empty();
    if (chunk_.handlers) {
        for (const HandlerEntry& h : *chunk_.handlers) {
            bool seen = false;
            for (uint32_t p : jc->handler_pcs) seen |= (p == h.handler_pc);
            if (!seen && jc->handler_pcs.size() < 8) jc->handler_pcs.push_back(h.handler_pc);
        }
    }

    lbl_.resize(insns_.size());
    for (auto& l : lbl_) l = &new_label();
    jc->resume_code.assign(chunk_.code.data(), chunk_.code.data() + code_size_);

    emit_prologue();
    for (size_t i = 0; i < insns_.size(); i++) {
        a_.bind(*lbl_[i]);
        fused_branch_ = false;
        emit_insn(i);
        if (fail_) { why = fail_; return nullptr; }
        if (fused_branch_) i++;   // its jump was folded in and lives on the cold side
    }
    // Falling off the end cannot happen in well-formed bytecode; if it does,
    // finish with whatever the accumulator holds rather than run into the
    // shared tails.
    a_.jmp(exit_finished_);
    emit_shared_tails();
    for (size_t i = 0; i < cold_.size(); i++) cold_[i]();   // cold stubs may queue more
    for (const Label& l : labels_) {
        if (!l.fixups.empty()) { why = "unbound label"; return nullptr; }
    }
    if (a_.size() > (8u << 20)) { why = "code too large"; return nullptr; }
    if (a_.failed()) { why = "branch out of range"; return nullptr; }

    for (size_t i = 0; i < insns_.size(); i++) {
        const int32_t pos = lbl_[i]->pos;
        if (pos <= 0) { why = "unbound instruction"; return nullptr; }
        jc->native_off[insns_[i].pc] = static_cast<uint32_t>(pos);
    }
    // A baseline JIT removes dispatch and nothing else, so it only pays for code
    // whose instructions it can do itself. Every instruction left as a bare step
    // still goes through the interpreter and adds the cost of getting there, which
    // is why a chunk that is mostly steps ran slower compiled and held several
    // times its size in code (a real-world bundle compiled dozens of them and grew
    // by 27 MB while running 5-8% slower). The winners measured -- Crypto and
    // NavierStokes, 2x -- are at or under 3% steps; this refuses what is well past
    // that before any memory is mapped for it.
    if (insns_.size() >= 8 && static_cast<uint64_t>(full_steps_) * 100 > static_cast<uint64_t>(g_cfg.max_step_percent) * insns_.size()) {
        why = "mostly steps";
        return nullptr;
    }
    uint32_t calls = 0;
    for (const Insn& in : insns_) {
        const Op op = static_cast<Op>(in.op);
        if (op == Op::Call || op == Op::CallResolved || op == Op::Construct) calls++;
    }
    if (g_cfg.log) std::fprintf(stderr, "[jit] calls=%u of %zu insns\n", calls, insns_.size());
    if (insns_.size() >= 8 && static_cast<uint64_t>(calls) * 100 > static_cast<uint64_t>(g_cfg.max_call_percent) * insns_.size()) {
        why = "mostly calls";
        return nullptr;
    }
    jc->code_bytes = a_.size();
    if (g_cfg.log) std::fprintf(stderr, "[jit] shape insns=%zu steps=%u bytes=%zu env_mode=%d\n", insns_.size(), full_steps_,
                                a_.size(), chunk_.env_mode ? 1 : 0);
    uint8_t* start = nullptr;
    if (!alloc_exec(a_.buf, jc->mem, jc->mem_size, start)) { why = "out of executable memory"; return nullptr; }
    perfmap::note(start, a_.size(), "baseline", nullptr, &chunk_, 0);
    jc->rt.sp_counter = g_cfg.safepoint_reload;
    jc->rt.ics = jc->ics.data();
    for (int i = 0; i < kStubCount; i++) jc->rt.stubs[i] = t_stubs.entry[i];
    jc->rt.table_len = code_size_;
    jc->rt.table = jc->native_off.data();
    jc->rt.base = start;
    jc->start_off = jc->native_off[0];
    jc->entry = reinterpret_cast<decltype(jc->entry)>(start);   // carries the ABI the prologue was written for

    if (g_cfg.dump_dir) {
        char path[512];
        std::snprintf(path, sizeof(path), "%s/jit_%p.bin", g_cfg.dump_dir, jc->mem);
        if (FILE* fp = std::fopen(path, "wb")) { std::fwrite(a_.buf.data(), 1, a_.buf.size(), fp); std::fclose(fp); }
    }
    return jc;
}

// Every JitCode of this thread that has optimizing-tier units, with its chunk: what the reclaim pass walks (free_code takes a JitCode out).
inline thread_local std::unordered_map<JitCode*, const BytecodeChunk*> g_opt_codes;

inline void epoch_sites_forget(void* mem);

void free_code(JitCode* c) noexcept {
    if (!c) return;
    g_opt_codes.erase(c);
    if (c->mem) {
        release_code(c->mem, c->mem_size);
        g_cfg.mapped_bytes -= c->mem_size;
    }
    for (auto& u : c->opt_units) {
        if (!u.mem) continue;      // (given back by the reclaim pass)
        epoch_sites_forget(u.mem);
        release_code(u.mem, u.mem_size);
        g_cfg.mapped_bytes -= u.mem_size;
        g_cfg.opt_live_bytes -= u.mem_size;
    }
    delete c;
}

// Compiles `chunk` now. Leaves jit_state at 1 (compiled) or 2 (never).
void compile_chunk(const BytecodeChunk& chunk) noexcept {
    prof_phase::Scope phase_scope(prof_phase::kBaseline);
    const char* why = "";
    std::unique_ptr<JitCode, JitCodeDeleter> compiled;
    const uint32_t ordinal = g_cfg.seen++;
    if (ordinal < g_cfg.skip || ordinal >= g_cfg.skip + g_cfg.limit) {
        chunk.jit_state = 2;
        return;
    }
    // Decoding and emitting a function's code takes memory proportional to it
    // (tens of megabytes for a bundle's multi-hundred-kilobyte top level) before
    // any verdict on it, and a function that large is run once or loops inside
    // callees the JIT compiles on their own -- so it is refused by size alone.
    if (chunk.code.size() > g_cfg.max_chunk_bytes) {
        chunk.jit_state = 2;
        g_cfg.refused++;
        if (g_cfg.log) std::fprintf(stderr, "[jit] refused (too large): %u bytes of bytecode\n",
                                    static_cast<unsigned>(chunk.code.size()));
        return;
    }
    try {
        Compiler c(chunk);
        compiled = c.compile(why);
    } catch (...) {
        why = "compiler threw";
    }
    if (compiled) {
        if (chunk.jit) {   // a step context the optimizing tier made: its units move to the real JitCode
            compiled->opt_units = std::move(chunk.jit->opt_units);
            compiled->opt_deopts = chunk.jit->opt_deopts;
            compiled->opt_state = chunk.jit->opt_state;
        }
        chunk.jit = std::move(compiled);
        if (!chunk.jit->opt_units.empty()) g_opt_codes[chunk.jit.get()] = &chunk;
        chunk.jit_state = 1;
        chunk.bl_compiled = true;
        chunk.inline_state &= kInlineKeepBits;          // (undecided: the verdict is made the next call, with the generated code in view, and a stackless frame of it runs there)
        g_cfg.compiled++;
        if (g_cfg.log) std::fprintf(stderr, "[jit] #%u compiled %u bytes of bytecode -> %zu bytes of code (%zu mapped)\n", ordinal,
                                    static_cast<unsigned>(chunk.code.size()), chunk.jit->code_bytes, chunk.jit->mem_size);
    } else {
        chunk.jit_state = 2;
        g_cfg.refused++;
        if (g_cfg.log) std::fprintf(stderr, "[jit] refused (%s): %u bytes of bytecode\n", why,
                                    static_cast<unsigned>(chunk.code.size()));
    }
}

// What a chunk's first call tells the JIT: whether it has a loop (a backward
// branch), which is where a baseline JIT earns its keep.
bool chunk_has_loop(const BytecodeChunk& chunk) noexcept {
    const uint8_t* code = chunk.code.data();
    const uint32_t size = static_cast<uint32_t>(chunk.code.size());
    for (uint32_t pc = 0; pc < size;) {
        const uint8_t raw = code[pc];
        if (raw >= static_cast<uint8_t>(Op::kCount)) return false;
        const Op op = static_cast<Op>(raw);
        const int pos = branch_offset_pos(op);
        if (pos >= 0 && pc + pos + 1 < size && read_i16(code, pc + pos) < 0) return true;
        pc += 1 + static_cast<uint32_t>(op_operand_bytes(op));
    }
    return false;
}

// jit_state: 0 unseen, 1 compiled, 2 never, 3 has a loop and is counting calls,
// 4 loop-free and counting calls.
//
// A function with a loop is compiled on its second call, or sooner by osr_try
// when a loop in it runs hot. A loop-free function is left to the interpreter by
// default: it is the loops that dispatch overhead multiplies in, while a short
// method that is mostly property accesses and calls spends its time in the
// runtime either way (QUANTA_JIT_MODE=0 compiles those too, after
// QUANTA_JIT_THRESHOLD calls).
[[gnu::noinline]] void consider(const BytecodeChunk& chunk) noexcept {
    init_once();
    if (!g_cfg.enabled) { chunk.jit_state = 2; return; }
    if (chunk.jit_state == 0) {
        const uint32_t size = static_cast<uint32_t>(chunk.code.size());
        if (size > (1u << 20) || chunk.code.size() == 0) { chunk.jit_state = 2; return; }
        const bool has_loop = chunk_has_loop(chunk);
        if (!has_loop && g_cfg.mode == 1) { chunk.jit_state = 2; return; }
        chunk.jit_state = has_loop ? 3 : 4;
        chunk.jit_hotness = 0;
    }
    // The optimizing tier gets the first look at a loop: the baseline JIT only has it when the tier
    // declines it (see osr_try).
    if (chunk.jit_state == 3 && g_cfg.opt) {
        // Once the function has been called a couple of times its loops are offered at their first back edge.
        if (chunk.jit_hotness < 0x80000000u && ++chunk.jit_hotness >= 2) chunk.inline_state |= kInlineHasOpt;
        return;
    }
    const uint32_t threshold = chunk.jit_state == 3 ? (g_cfg.threshold < 2 ? g_cfg.threshold : 2) : g_cfg.threshold;
    if (++chunk.jit_hotness < threshold) return;
    compile_chunk(chunk);
}

// How many times a native thunk whose guards failed is built again: QUANTA_THUNK_REBUILDS for one thunk (4), QUANTA_THUNK_REBUILD_TOTAL for the process (40). A rebuild gives Richards -5%,
// DeltaBlue -5.6%, RayTrace -1.6% (instructions a score), but a 3 MB bundled parser-and-printer script peaks at 246 MB instead of 208 with every rebuild it makes (67): the first ten cost
// nothing (206 MB), 12 cost 226, all of them 242, and the cause is not found (not the thunk's own memory: 3 MB over 99 builds; not the roots it holds, not the collector's cadence,
// not the safepoint count; a rebuilt unit's generic string `+` and the collector's phase are what it follows).
// Since then the collector's trigger has changed and the same script stays at 196 MB with 40, which takes 280M instructions (1.8%) off it: callees whose budget
// ran out were going through the generic call path, over 400k calls. 400 (Dec 26): GameBoy's opcode handlers are called from a dispatch table, and with 40 the
// budget ran out on them: those whose thunks went stale were called through the helper for the rest of the run (GameBoy -4.6% with 400); the script stays at
// 264-269 MB and 0.2% fewer instructions.
inline const uint32_t g_thunk_rebuild_total = [] { const char* e = std::getenv("QUANTA_THUNK_REBUILD_TOTAL"); return static_cast<uint32_t>(e ? std::atoi(e) : 400); }();
inline uint32_t g_thunk_rebuilt_total = 0;
inline const uint32_t g_thunk_big_min_runs = [] { const char* e = std::getenv("QUANTA_THUNK_BIG_MIN_RUNS"); return static_cast<uint32_t>(e ? std::atoi(e) : 256); }();
inline const uint32_t g_thunk_big_first_runs = [] { const char* e = std::getenv("QUANTA_THUNK_BIG_FIRST_RUNS"); return static_cast<uint32_t>(e ? std::atoi(e) : 4); }();
inline const uint8_t g_thunk_rebuild_limit = [] { const char* e = std::getenv("QUANTA_THUNK_REBUILDS"); return static_cast<uint8_t>(e ? std::atoi(e) : 4); }();
struct NativeThunk {
    // The functions the unit stands on (the callee, and the ones its runtime accesses learn into) stay alive as long as the thunk does: nothing else traces it.
    std::vector<Value> held;
    ValueVectorRoot root{&held};
    // How many of `held` are functions the call sites' caches name (at most 64). What the unit itself keeps alive is not among them: a unit with many functions
    // inlined into it holds more than that by itself, and its sites then bound nothing, every call going the helper's way past the whole list.
    uint32_t site_held = 0;
    // What a unit just made keeps alive, each once.
    template <class Made> void hold_unit(Function* fn, const Made& made) {
        std::unordered_set<uint64_t> have;
        for (const Value& h : held) have.insert(std::bit_cast<uint64_t>(h));
        auto hold = [&](const Value& v) { if (have.insert(std::bit_cast<uint64_t>(v)).second) held.push_back(v); };
        hold(Value(fn));
        for (const auto& d : made.rtdescs) if (d->owner) hold(Value(d->owner));
        for (Function* k : made.inl_keep) hold(Value(k));
        for (Object* o : made.obj_keep) hold(Value(o));
    }
    std::unique_ptr<BytecodeChunk> chunk;
    std::unique_ptr<Frame> tmpl;      // the frame of a call, but for what the call decides
    uint64_t (QUANTA_JIT_ABI *entry)(Frame*, uint64_t, uint64_t, const uint64_t*) noexcept = nullptr;      // for C++ (keeps every callee-saved register)
    void* slim = nullptr;                                                                                       // for generated code
    uint32_t argc = 0;
    bool ok = false;
    uint32_t deopts = 0;
    uint32_t runs_before_stale = 0;
    uint32_t stale_calls = 0;  // calls the helper made for the callee while the thunk was stale and the rebuild budget was spent
    bool closed = false;       // no more rebuilds
    bool cold = false;         // its unit was given back by the reclaim pass for not running: the rebuild it asks for is not charged to the rebuild budget
    bool building = false;     // its unit is being made on the compile thread (calls go the helper's way until it is taken, native_thunk_poll)
    bool build_rebuild = false;   // ... as a rebuild
    Function* build_fn = nullptr; // ... for this callee (the job keeps it alive)
    bool stale = false;        // its unit was found wrong (guards failing, learned from): its caches are cleared and the next call through the helper builds it again
    uint32_t ui = 0;           // the unit that is current, in its chunk's JitCode
    uint8_t rebuilds = 0;
    bool big = false;          // its unit inlines a callee larger than an inline (opt::g_last_thunk_big): a rebuild costs as much as a function's compile
    std::vector<std::pair<JitCallIC*, int>> ics;     // the cache ways that point at this entry
};
inline thread_local std::unordered_map<const BytecodeChunk*, NativeThunk*> g_native_by_chunk;
inline thread_local std::unordered_map<uint64_t, std::unique_ptr<NativeThunk>> g_native_thunks;
// A direct-mapped front for g_native_thunks (a call through the runtime asks it at every call of a callee no call-site cache holds): the entry's key and
// the thunk the map held for it. Emptied whenever the map changes (an entry added, replaced or erased), so it never names a thunk the map no longer has.
struct NativeThunkFront { uint64_t key; NativeThunk* nt; };
inline thread_local NativeThunkFront g_native_thunk_front[256] = {};
// The thunks that calls at sites with more callees than ways were last given (helper_call_fn), by site and function: emptied with the front whenever a
// thunk is made or let go, so no entry outlives its thunk.
struct MegaCall { const JitCallIC* ic; uint64_t fn_bits; NativeThunk* nt; uint64_t gen; uint64_t shape; };      // shape: the call's argument count and `new` bit
// (gen: the collection the entry was made after, or kMegaPinned for a function its thunk holds -- one that cannot have been freed while the thunk stands, so the entry
// holds across collections: a dispatch table's functions, which every collection otherwise sent back through the helper one call each.)
constexpr uint64_t kMegaPinned = ~0ull;
constexpr size_t kMegaCalls = 1024;
inline thread_local MegaCall g_mega_calls[kMegaCalls] = {};
// (mega false: a thunk was only made, which leaves every entry of the call table naming a thunk that stands.)
inline void native_thunk_front_clear(bool mega = true) noexcept {
    for (auto& e : g_native_thunk_front) e = {0, nullptr};
    if (mega) for (auto& e : g_mega_calls) e = {nullptr, 0, nullptr, 0, 0};
}
// A chunk whose closures stopped sharing their caches (shared_slot_refused): an entry the call sites found for its code is no longer every closure's, so the code ways that name it go.
void forget_code_ways(const BytecodeChunk* chunk) noexcept {
    for (auto& [key, nt] : g_native_thunks) {
        if (!nt) continue;
        std::erase_if(nt->ics, [chunk](const std::pair<JitCallIC*, int>& pr) {
            auto [ic, w] = pr;
            if (w < JitCallIC::kWays || ic->code_chunk[w - JitCallIC::kWays] != chunk) return false;
            ic->fn_bits[w] = 0;
            ic->entry[w] = nullptr;
            ic->code_chunk[w - JitCallIC::kWays] = nullptr;
            return true;
        });
    }
}
inline void forget_pending_thunk_compile(const BytecodeChunk* chunk);
inline NativeThunkFront& native_thunk_front_slot(uint64_t key) noexcept { return g_native_thunk_front[((key >> 4) ^ (key >> 12)) & 255]; }
inline NativeThunk* native_thunk_make(Frame& caller, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, bool construct);
// A thunk roots the functions it stands on. Those of a heap being retired are dead, and so is the thunk: nothing can call it again.
inline void forget_thunks_of(const Heap* heap) noexcept {
    for (auto it = g_native_thunks.begin(); it != g_native_thunks.end();) {
        NativeThunk* nt = it->second.get();
        bool dying = false;
        if (nt) for (const Value& v : nt->held) if (v.is_function() && HeapBlock::from_cell(static_cast<const Object*>(v.as_function()))->heap() == heap) { dying = true; break; }
        if (!dying) { ++it; continue; }
        for (auto& [ic, way] : nt->ics) ic->fn_bits[way] = 0;
        if (nt->building) forget_pending_thunk_compile(nt->chunk.get());
        std::erase_if(g_native_by_chunk, [nt](const auto& entry) { return entry.second == nt; });
        it = g_native_thunks.erase(it);
        native_thunk_front_clear();
    }
}
inline QUANTA_JIT_ABI uint64_t native_exit(Frame* f, uint64_t status, JitRt* rt) noexcept;
inline bool native_thunk_rebuild(Frame& caller, NativeThunk& t, Function* fn, const Value& this_value, const Value* argv, uint32_t argc);
inline void native_thunk_poll(Frame& caller, NativeThunk& t, const Value& this_value, const Value* argv, uint32_t argc);
bool opt_reclaim(bool give_up = true);
// ---- patched epoch checks (Emitter::EpochSite) ----
// Every unit's epoch check that was compiled to a five-byte no-op, with where its deoptimization is. When an epoch moves, each site expecting the old
// value becomes `jmp rel32` to it: the units go on running until they reach such a site and leave there, as a failed check would have left.
struct EpochSiteReg { uint8_t* at; uint8_t* target; void* mem; uint8_t kind; uint64_t expect; };
struct EpochSiteOut { uint32_t off; uint32_t target; uint8_t kind; uint64_t expect; };      // (a unit's, by offset: Emitter::epoch_sites)
inline void epoch_sites_add(void* mem, uint8_t* start, const std::vector<EpochSiteOut>& sites);
// One list per kind, so that a move of one epoch looks only at the sites on it; g_epoch_seen is each epoch's value at the last look, and a kind
// whose epoch still has it is skipped (a site is registered only while it holds, Opt.inc's install patches any that does not).
static thread_local std::vector<EpochSiteReg> g_epoch_sites[7];   // (static: an inline one left lld-link with ThinLTO on Windows an associative COMDAT whose symbol was gone)
static thread_local uint64_t g_epoch_seen[7] = {~uint64_t(0), ~uint64_t(0), ~uint64_t(0), ~uint64_t(0), ~uint64_t(0), ~uint64_t(0), ~uint64_t(0)};
// The jump written over the no-op at `at` (code at offset `off` of its unit) to the unit's offset `target`.
inline void epoch_site_jump(uint8_t* at, uint32_t off, uint32_t target) {
    const int32_t rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(off + 5));
#if defined(__linux__) && defined(__x86_64__)
    if (uint8_t* rw = code_arena::owns(at) ? code_arena::writable(at) : nullptr) at = rw;
#endif
    at[0] = 0xE9;
    std::memcpy(at + 1, &rel, 4);
}
void epoch_moved() noexcept;
inline uint64_t epoch_now(uint8_t kind) {
    return kind == 6 ? ArrayBuffer::detach_epoch() : kind == 4 ? Object::const_epoch() : kind == 3 ? Environment::binding_shadow_epoch() : kind ? Object::descriptor_epoch() : Object::proto_epoch();
}
// Whether a site still holds: kind 5 is a shape's facts (the shape in the word, the facts it needs off in its low bits: Shape::facts), the others an epoch's value.
inline bool epoch_site_holds(uint8_t kind, uint64_t expect) {
    if (kind == 5) return (reinterpret_cast<const Shape*>(expect & ~uint64_t(31))->facts() & (expect & 7)) == 0;
    return epoch_now(kind) == expect;
}
inline void fault_sites_forget(void* mem);
inline void fault_sites_forget_all(const std::vector<void*>& sorted_mems);
// While the reclaim pass frees units (opt_reclaim), the units' sites are collected here and taken off the lists in one pass at its end: each list walked once
// for every unit it frees was most of what the pass cost. Nothing makes or runs code between, so a site of a freed unit is never looked at meanwhile.
static thread_local std::vector<void*>* g_epoch_forget_batch = nullptr;
inline void epoch_sites_forget(void* mem) {
    if (g_epoch_forget_batch) { g_epoch_forget_batch->push_back(mem); return; }
    for (auto& v : g_epoch_sites)
        if (!v.empty()) std::erase_if(v, [mem](const EpochSiteReg& r) { return r.mem == mem; });
    fault_sites_forget(mem);
}
inline void epoch_sites_forget_all(std::vector<void*>& mems) {
    if (mems.empty()) return;
    std::sort(mems.begin(), mems.end());
    for (auto& v : g_epoch_sites)
        if (!v.empty()) std::erase_if(v, [&mems](const EpochSiteReg& r) { return std::binary_search(mems.begin(), mems.end(), r.mem); });
    fault_sites_forget_all(mems);
}
// ---- type checks left to a memory access (Emitter::fault_sites) ----
// Each unit's accesses that stand for a type check, by address: a fault at one of them (a value of another tag made an address the hardware refuses)
// continues at the check's deoptimization. Kept per unit (the units sorted by where their code is, each one's sites by offset) for the handler, which runs
// on the thread whose code faulted and only reads: one sorted list of every site had each new unit's sites inserted one at a time into the middle of it.
struct FaultSiteOut { uint32_t off; uint32_t target; };
struct FaultUnit { uintptr_t lo, hi; void* mem; std::vector<FaultSiteOut> sites; };    // [lo, hi): the unit's code; sites by off, from lo
inline constinit thread_local std::vector<FaultUnit>* g_fault_units = nullptr;
inline void fault_sites_add(void* mem, uint8_t* start, const std::vector<FaultSiteOut>& sites, size_t code_bytes);
inline void fault_sites_forget(void* mem) {
    if (g_fault_units && !g_fault_units->empty()) std::erase_if(*g_fault_units, [mem](const FaultUnit& u) { return u.mem == mem; });
}
inline void fault_sites_forget_all(const std::vector<void*>& sorted_mems) {
    if (g_fault_units && !g_fault_units->empty())
        std::erase_if(*g_fault_units, [&sorted_mems](const FaultUnit& u) { return std::binary_search(sorted_mems.begin(), sorted_mems.end(), u.mem); });
}
#include "Opt.inc"
#if defined(__linux__) && defined(__x86_64__)
inline void epoch_sites_add(void* mem, uint8_t* start, const std::vector<EpochSiteOut>& sites) {
    for (const auto& e : sites) g_epoch_sites[e.kind < 7 ? e.kind : 5].push_back({start + e.off, start + e.target, mem, e.kind, e.expect});
    if (!sites.empty()) Object::epoch_moved_hook_ = &epoch_moved;
}
void epoch_moved() noexcept {
    bool look[7];
    bool any = false;
    for (uint8_t k = 0; k < 7; ++k) {
        if (k == 5) continue;
        const uint64_t now = epoch_now(k);
        look[k] = now != g_epoch_seen[k] && !g_epoch_sites[k].empty();
        g_epoch_seen[k] = now;
        any |= look[k];
    }
    look[5] = Object::shape_facts_moved_ && !g_epoch_sites[5].empty();
    Object::shape_facts_moved_ = false;
    any |= look[5];
    if (!any) return;
    const size_t page = platform::page_size();
    std::vector<uintptr_t> pages;
    for (uint8_t k = 0; k < 7; ++k) {
        if (!look[k]) continue;
        for (const EpochSiteReg& r : g_epoch_sites[k]) {
            if (epoch_site_holds(r.kind, r.expect)) continue;
#if defined(__linux__) && defined(__x86_64__)
            if (code_arena::owns(r.at)) continue;      // (written through the arena's writable view)
#endif
            const uintptr_t p0 = reinterpret_cast<uintptr_t>(r.at) & ~(page - 1), p1 = (reinterpret_cast<uintptr_t>(r.at) + 4) & ~(page - 1);
            pages.push_back(p0);
            if (p1 != p0) pages.push_back(p1);
        }
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (uintptr_t pg : pages) mprotect(reinterpret_cast<void*>(pg), page, PROT_READ | PROT_WRITE);
    for (uint8_t k = 0; k < 7; ++k) {
        if (!look[k]) continue;
        std::erase_if(g_epoch_sites[k], [&](const EpochSiteReg& r) {
            if (epoch_site_holds(r.kind, r.expect)) return false;
            const int32_t rel = static_cast<int32_t>(r.target - (r.at + 5));
            uint8_t* w = r.at;
#if defined(__linux__) && defined(__x86_64__)
            if (uint8_t* rw = code_arena::owns(r.at) ? code_arena::writable(r.at) : nullptr) w = rw;
#endif
            uint8_t patch[5] = {0xE9};
            std::memcpy(patch + 1, &rel, 4);
            std::memcpy(w, patch, 5);
            return true;
        });
    }
    for (uintptr_t pg : pages) mprotect(reinterpret_cast<void*>(pg), page, PROT_READ | PROT_EXEC);
}
#else
inline void epoch_sites_add(void*, uint8_t*, const std::vector<EpochSiteOut>&) {}
void epoch_moved() noexcept {}
#endif
#if defined(__linux__) && defined(__x86_64__)
inline struct sigaction g_old_segv{}, g_old_bus{};
inline void fault_handler(int sig, siginfo_t* info, void* ucv) {
    auto* uc = static_cast<ucontext_t*>(ucv);
    const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    if (const std::vector<FaultUnit>* v = g_fault_units; v && !v->empty()) {
        size_t lo = 0, hi = v->size();          // the first unit that starts past pc
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if ((*v)[mid].lo <= pc) lo = mid + 1; else hi = mid;
        }
        if (lo > 0 && pc < (*v)[lo - 1].hi) {
            const FaultUnit& u = (*v)[lo - 1];
            const uint32_t off = static_cast<uint32_t>(pc - u.lo);
            size_t a = 0, b = u.sites.size();
            while (a < b) {
                const size_t mid = (a + b) / 2;
                if (u.sites[mid].off < off) a = mid + 1; else b = mid;
            }
            if (a < u.sites.size() && u.sites[a].off == off) {
                uc->uc_mcontext.gregs[REG_RIP] = static_cast<greg_t>(u.lo + u.sites[a].target);
                return;
            }
        }
    }
    // Not one of ours: what was there before.
    const struct sigaction& old = sig == SIGBUS ? g_old_bus : g_old_segv;
    if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction) { old.sa_sigaction(sig, info, ucv); return; }
    if (!(old.sa_flags & SA_SIGINFO) && old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) { old.sa_handler(sig); return; }
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);      // (the access runs again and the default action takes the process)
}
inline void fault_sites_add(void* mem, uint8_t* start, const std::vector<FaultSiteOut>& sites, size_t code_bytes) {
    if (sites.empty()) return;
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa{};
        sa.sa_sigaction = &fault_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &g_old_segv);
        sigaction(SIGBUS, &sa, &g_old_bus);      // (an address the hardware refuses through rbp or rsp is a stack-segment fault: SIGBUS, not SIGSEGV)
    });
    if (!g_fault_units) g_fault_units = new std::vector<FaultUnit>();
    FaultUnit u{reinterpret_cast<uintptr_t>(start), reinterpret_cast<uintptr_t>(start) + code_bytes, mem, sites};
    std::sort(u.sites.begin(), u.sites.end(), [](const FaultSiteOut& a, const FaultSiteOut& b) { return a.off < b.off; });
    auto at = std::lower_bound(g_fault_units->begin(), g_fault_units->end(), u.lo, [](const FaultUnit& x, uintptr_t lo) { return x.lo < lo; });
    g_fault_units->insert(at, std::move(u));
}
#else
inline void fault_sites_add(void*, uint8_t*, const std::vector<FaultSiteOut>&, size_t) {}
#endif
inline void forget_pending_thunk_compile(const BytecodeChunk* chunk) { opt::g_pending_compiles.erase({chunk, 0u, true}); }

// The interpreter's offer at a hot back edge (see osr_try in Interpreter.cpp).
int osr(Frame& f, uint32_t target, const Value& acc);

// Every 1024 entries: has this function earned its keep? A baseline JIT saves
// dispatch, and each stub miss or step costs more than the dispatch it saved, so
// a function that leaves its fast paths more than `max_slow_per_entry` times per
// call (megamorphic property sites are the usual cause) is faster in the
// interpreter. The code stays allocated -- frames may be running it -- and only
// stops being entered.
bool tally(JitCode* jc) noexcept {
    const uint64_t slow = jc->slow;
    if (g_cfg.log) std::fprintf(stderr, "[jit] tally entries=%u slow=%llu code=%zu\n", jc->entries,
                                static_cast<unsigned long long>(slow), jc->code_bytes);
    jc->slow = 0;
    if (slow > static_cast<uint64_t>(g_cfg.max_slow_per_entry) * 1024) jc->disabled = true;
    return jc->disabled;
}

// The slow half of run(): everything but "started at pc 0 and finished".
[[gnu::noinline]] Value run_resume(Frame& f, JitCode* jc, uint64_t status) {
    if (status == kExitRethrow) {
        std::exception_ptr ep = std::move(g_pending_exc);
        g_pending_exc = nullptr;
        if (ep) std::rethrow_exception(ep);
        return Value();
    }
    return run_dispatch(f);   // kExitBail: Frame::pc / Frame::acc say where
}

[[gnu::noinline]] Value run_from(Frame& f, JitCode* jc) {
    const uint32_t pc = f.pc;
    if (!jc->entry || pc >= jc->code_size || jc->native_off[pc] == 0) return run_dispatch(f);
    const uint64_t status = jc->entry(&f, jc, jc->rt.base + jc->native_off[pc]);
    if (status == kExitFinished) return f.acc;
    return run_resume(f, jc, status);
}

// Runs the frame in generated code from f.pc until it finishes or has to hand
// the rest to the interpreter.
[[gnu::always_inline]] inline Value run(Frame& f, JitCode* jc) {
    if (__builtin_expect(jc->disabled || !jc->entry, 0)) return run_dispatch(f);
    if (f.pc == 0 && f.code != f.chunk->code.data()) return run_dispatch(f);      // (the optimizing tier's entry stop comes first)
    if (__builtin_expect(((++jc->entries) & 1023) == 0, 0) && tally(jc)) return run_dispatch(f);
    if (__builtin_expect(f.pc == 0 && jc->owner_thread == &g_thread_marker, 1)) {
        const uint64_t status = jc->entry(&f, jc, jc->rt.base + jc->start_off);
        if (__builtin_expect(status == kExitFinished, 1)) return f.acc;
        return run_resume(f, jc, status);
    }
    if (jc->owner_thread != &g_thread_marker) return run_dispatch(f);
    return run_from(f, jc);
}

// Throws the exception generated code left pending (nothing to throw: returns).
[[gnu::noinline]] void rethrow_pending_exception() {
    std::exception_ptr ep = std::move(g_pending_exc);
    g_pending_exc = nullptr;
    if (ep) std::rethrow_exception(ep);
}

// A stackless frame the interpreter has just made for a chunk that has generated code (the callee of an interpreter call): its code runs on that frame, as it does on the
// one run() makes. Whatever the code leaves to the interpreter, the interpreter carries on with, since the frame is an ordinary stackless one: it returns to its caller
// through h_ReturnInline either way.
QUANTA_HANDLER Value run_compiled_frame(HANDLER_PARAMS);

// kJitResumeOp: a call generated code handed to the interpreter has returned, and the code takes the frame back.
QUANTA_HANDLER Value resume_compiled_frame(HANDLER_PARAMS) {
    JitCode* cj = f.chunk->jit.get();
    if (UNLIKELY(!cj || !cj->entry || cj->disabled || cj->owner_thread != &g_thread_marker || cj->native_off[pc] == 0))
        [[clang::musttail]] return kHandlers[f.chunk->code[pc]](f, pc, acc, regs, code);
    f.pc = pc;
    f.acc = acc;
    f.inline_ok = false;
    const uint64_t status = cj->entry(&f, cj, cj->rt.base + cj->native_off[pc]);
    f.inline_ok = true;
    if (LIKELY(status == kExitFinished)) {
        if (UNLIKELY(f.ctx->has_exception()) && f.caller) {
            Frame* const caller = f.caller;
            inline_frame_pop(f);
            [[clang::musttail]] return h_ExceptionAt(*caller, caller->instr_pc, Value(), caller->regs, caller->code);
        }
        [[clang::musttail]] return h_Return(f, 0, f.acc, f.regs, f.code);
    }
    if (status == kExitRethrow) {
        rethrow_pending_exception();
        [[clang::musttail]] return h_Return(f, 0, Value(), f.regs, f.code);
    }
    [[clang::musttail]] return kHandlers[f.code[f.pc]](f, f.pc, f.acc, f.regs, f.code);       // kExitBail
}

QUANTA_HANDLER Value run_compiled_frame(HANDLER_PARAMS) {
    JitCode* cj = f.chunk->jit.get();
    // (A frame whose code is not the chunk's own starts at the optimizing tier's entry stop: the tier is watching this function, or has a unit for it.)
    if (UNLIKELY(code != f.chunk->code.data() || !cj || !cj->entry || cj->disabled || cj->owner_thread != &g_thread_marker || ((++cj->entries) & 1023) == 0 && tally(cj)))
        [[clang::musttail]] return kHandlers[code[pc]](f, pc, acc, regs, code);
    f.pc = 0;
    f.acc = Value();
    f.inline_ok = false;                 // (a step of the generated code runs one instruction: a stackless call from it would never come back to it)
    const uint64_t status = cj->entry(&f, cj, cj->rt.base + cj->start_off);
    f.inline_ok = true;
    if (LIKELY(status == kExitFinished)) {
        // Generated code that leaves an exception no handler of its own takes finishes with it pending: the caller looks for a handler, as after any call.
        if (UNLIKELY(f.ctx->has_exception())) {
            Frame* const caller = f.caller;
            inline_frame_pop(f);
            [[clang::musttail]] return h_ExceptionAt(*caller, caller->instr_pc, Value(), caller->regs, caller->code);
        }
        [[clang::musttail]] return h_ReturnInline(f, 0, f.acc, f.regs, f.code);
    }
    if (status == kExitRethrow) {
        rethrow_pending_exception();
        [[clang::musttail]] return h_ReturnInline(f, 0, Value(), f.regs, f.code);
    }
    [[clang::musttail]] return kHandlers[f.code[f.pc]](f, f.pc, f.acc, f.regs, f.code);       // kExitBail: Frame::pc and Frame::acc say where
}

#ifdef QUANTA_OPT_BACKEND
// Whether the interpreter can rebuild the frames of the callees a unit has inlined, should a guard inside
// one of them fail: the arena and the call stack have room for the deepest chain, and the context is in the
// state those callees were checked against.
bool opt_can_materialize(const Frame& f, const JitCode::OptUnit& u) {
    if (u.inl.empty()) return true;
    Context& ctx = *f.ctx;
    if (ctx.is_strict_mode() != u.inl_strict || ctx.this_needs_super()) return false;
    if (!g_arena.values && !inline_arena_init()) return false;
    return g_arena.top + u.inl_words <= g_arena.limit &&
           CallStack::established().depth() + u.inl_depth + 1 < CallStack::MAX_STACK_DEPTH;
}

// A guard failed inside inlined code: builds the interpreter frames of the callees that were running (the
// root's registers have been written back already; the others' variables are in the unit's scratch buffer) and
// returns the innermost, positioned at the instruction the guard belongs to.
Frame* opt_materialize(Frame& root, const JitCode::OptUnit& u, const JitRt* rt, uint32_t state) {
    const JitCode::OptUnit::InlState& s = u.inl_states[state];
    int32_t chain[16];
    int n = 0;
    for (int32_t k = s.func; k > 0 && n < 16; k = u.inl[k].parent) chain[n++] = k;
    auto at = [&](uint32_t v) { Value r; std::memcpy(&r, &rt->inl_scratch[v - u.root_vars], sizeof r); return r; };
    Frame* parent = &root;
    for (int i = n - 1; i >= 0; i--) {
        const JitCode::OptUnit::InlFrame& fr = u.inl[chain[i]];
        const Value fnv = fr.body ? Value(fr.body) : at(fr.var_base + fr.nregs + 2);
        Frame* cf = nullptr;
        parent->instr_pc = fr.call_pc;
        Environment* made_env = fr.env ? reinterpret_cast<Environment*>(std::bit_cast<uint64_t>(at(fr.var_base + fr.nregs + 3))) : nullptr;
        // A frame that passes its own arguments on gets them back (put on the side stack under its registers, as inline_call_enter_copied puts an apply's).
        Value* kept = nullptr;
        uint32_t kept_words = 0;
        if (fr.args_var >= 0 && fr.argc) {
            InlineArena& arena = g_arena;
            if (UNLIKELY(!arena.values) && !inline_arena_init()) { std::fprintf(stderr, "quanta: the optimizing tier could not rebuild an inlined frame\n"); std::abort(); }
            kept_words = (fr.argc + 1) & ~1u;
            if (UNLIKELY(arena.top + kept_words > arena.limit)) { std::fprintf(stderr, "quanta: the optimizing tier could not rebuild an inlined frame\n"); std::abort(); }
            kept = arena.top;
            for (uint32_t a = 0; a < fr.argc; a++) kept[a] = at(static_cast<uint32_t>(fr.args_var) + a);
            if (fr.argc & 1) kept[fr.argc] = Value();
            arena.top += kept_words;
        }
        if (!fnv.is_function() || !inline_call_enter(*parent, fnv.as_function(), kept, kept ? fr.argc : 0, at(fr.var_base + fr.nregs + 1),
                                                     fr.call_pc + fr.call_len, cf, made_env, true)) {
            std::fprintf(stderr, "quanta: the optimizing tier could not rebuild an inlined frame\n");
            std::abort();
        }
        if (kept) cf->value_words += kept_words;
        if (fr.gctor) {
            // The frame of a `new` that the unit was running inline: what h_ConstructInlineGo puts on the context for a stackless construction, so the
            // frame's return picks between the value and `this`, and popping it puts the context back.
            Context& ctx = *cf->ctx;
            const Value self = at(fr.var_base + fr.nregs + 1);
            InlineConstructState& st = reinterpret_cast<InlineSlot*>(cf)->construct;
            st.derived = false;
            st.super_parent = false;
            st.saved_new_target = ctx.get_new_target();
            st.proto = self.is_object() ? self.as_object()->get_prototype() : nullptr;
            st.super_called = ctx.was_super_called();
            st.in_constructor_call = ctx.is_in_constructor_call();
            st.super_override = ctx.last_super_override();
            st.super_override_needs_reparent = ctx.last_super_override_needs_reparent();
            st.construct_explicit_return = ctx.last_construct_explicit_return();
            ctx.set_in_constructor_call(true);
            ctx.set_super_called(false);
            ctx.set_new_target(at(fr.var_base + fr.nregs + 2));
            ctx.set_last_super_override(nullptr);
            ctx.set_last_super_override_needs_reparent(false);
            cf->construct_call = true;
            cf->rare_pop = true;
        }
        if (fr.cur_env) cf->current_lexical_env = reinterpret_cast<Environment*>(std::bit_cast<uint64_t>(at(fr.var_base + fr.nregs + 4)));
        for (uint32_t v : s.vars)
            if (v >= fr.var_base && v < fr.var_base + fr.nregs) cf->regs[v - fr.var_base] = at(v);
        if (i == 0) {
            cf->pc = s.pc;
            for (uint32_t v : s.vars) if (v == fr.var_base + fr.nregs) cf->acc = at(v);
        }
        parent = cf;
    }
    return parent;
}

// The optimizing tier's offer: runs the loop at `target` in optimized code if there is some (compiling
// it on the first offer). False means "not taken"; the caller carries on as before. True means the
// activation has run to its end (or been handed back to the interpreter and finished there) and
// Frame::acc is the result.
std::set<std::pair<const BytecodeChunk*, uint32_t>>& opt_refused() {
    static thread_local std::set<std::pair<const BytecodeChunk*, uint32_t>> refused;
    return refused;
}

// ---- giving the optimizing tier's code back ----
// The code budget counts the units that are alive. When it is spent, the units that have not run for a while are given up (their entries go, nothing enters them any more) and
// the memory of every unit that nothing enters is freed, unless a word on a stack says that something is still running in it (a return address into its code: an activation
// that called out, a suspended fiber). A function whose unit was given up is offered to the tier again when it runs again.
void opt_unit_release(JitCode::OptUnit& u) {
    if (!u.call_ics.empty()) {
        // (The caches of this unit's call sites are named by the lists of the thunks they were bound to.)
        for (auto& [key, nt] : g_native_thunks)
            if (nt) std::erase_if(nt->ics, [&](const std::pair<JitCallIC*, int>& pr) {
                for (const auto& c : u.call_ics) if (c.get() == pr.first) return true;
                return false;
            });
    }
    epoch_sites_forget(u.mem);
    release_code(u.mem, u.mem_size);
    g_cfg.mapped_bytes -= u.mem_size;
    g_cfg.opt_live_bytes -= u.mem_size;
    auto rt = std::move(u.rt);
    u = JitCode::OptUnit{};
    u.rt = std::move(rt);
}

// Whether nothing enters unit `k` of `jc` any more.
bool opt_unit_dead(const BytecodeChunk* chunk, const JitCode::OptUnit& u, uint32_t k) {
    if (u.entries.empty()) return true;
    auto it = g_native_by_chunk.find(chunk);
    return it != g_native_by_chunk.end() && it->second->ui != k;      // (a thunk's unit that a rebuild replaced)
}

// give_up false: only the second half, which frees what nothing can enter any more (a unit a deoptimization or a newer unit retired, with its code and
// its tables); asked on every compile, so that they go even while the budget has room (PdfJS kept a hundred and forty of them to its end).
bool opt_reclaim(bool give_up) {
    static thread_local std::chrono::steady_clock::time_point last[2]{};
    const auto now = std::chrono::steady_clock::now();
    static const long interval_ms = [] { const char* e = std::getenv("QUANTA_OPT_RECLAIM_MS"); return e ? std::atol(e) : 250l; }();
    if (now - last[give_up] < std::chrono::milliseconds(interval_ms)) return false;
    last[give_up] = now;
    size_t freed = 0, killed = 0;
    // 1. Give up the units that did not run since the last pass but one.
    if (give_up) for (auto& [jc, chunk] : g_opt_codes) {
        if (jc->owner_thread != &g_thread_marker) continue;
        for (uint32_t k = 0; k < jc->opt_units.size(); k++) {
            JitCode::OptUnit& u = jc->opt_units[k];
            if (!u.mem || opt_unit_dead(chunk, u, k)) continue;
            const uint64_t runs = u.rt->opt_runs + u.rt->native_runs;
            if (runs != u.seen_runs) { u.seen_runs = runs; u.idle = 0; continue; }
            if (++u.idle < 2) continue;
            u.entries.clear();
            if (chunk->direct == u.direct.get()) chunk->direct = nullptr;
            auto nt = g_native_by_chunk.find(chunk);
            if (nt != g_native_by_chunk.end()) {
                NativeThunk& t = *nt->second;
                t.ok = false;
                t.stale = true;
                t.cold = true;
                t.runs_before_stale = u.rt->native_runs;
                for (auto& [ic, w] : t.ics) { ic->fn_bits[w] = 0; ic->entry[w] = nullptr; }
                t.ics.clear();
            }
            killed++;
        }
    }
    // 2. Free the units that nothing enters and nothing runs in.
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
    std::vector<std::pair<JitCode*, uint32_t>> who;
    for (auto& [jc, chunk] : g_opt_codes) {
        if (jc->owner_thread != &g_thread_marker) continue;
        for (uint32_t k = 0; k < jc->opt_units.size(); k++) {
            JitCode::OptUnit& u = jc->opt_units[k];
            if (!u.mem || !opt_unit_dead(chunk, u, k)) continue;
            u.entries.clear();
            if (chunk->direct == u.direct.get()) chunk->direct = nullptr;
            ranges.push_back({reinterpret_cast<uintptr_t>(u.mem), reinterpret_cast<uintptr_t>(u.mem) + u.mem_size});
            who.push_back({jc, k});
        }
    }
    if (!ranges.empty()) {
        std::unique_ptr<bool[]> hit(new bool[ranges.size()]());
        Collector::stack_words_hit(ranges.data(), ranges.size(), hit.get());
        std::vector<void*> forget;
        g_epoch_forget_batch = &forget;
        for (size_t i = 0; i < who.size(); i++) {
            if (hit[i]) continue;
            freed += who[i].first->opt_units[who[i].second].mem_size;
            opt_unit_release(who[i].first->opt_units[who[i].second]);
        }
        g_epoch_forget_batch = nullptr;
        epoch_sites_forget_all(forget);
    }
    if (opt::config().log) std::fprintf(stderr, "[opt] reclaim: %zu units given up, %zu bytes freed, %zu bytes alive\n", killed, freed, g_cfg.opt_live_bytes);
    return freed > 0;
}

[[gnu::always_inline]] inline int opt_run_unit(Frame& f, const BytecodeChunk& chunk, JitCode* jc, long ui, uint32_t target, uint32_t offset);

int opt_osr(Frame& f, uint32_t target, const Value& acc) {
    const BytecodeChunk& chunk = *f.chunk;
    opt::g_compile_pending = false;
    auto& refused = opt_refused();
    JitCode* jc = chunk.jit.get();
    if (jc && (jc->opt_state == 2 || jc->owner_thread != &g_thread_marker)) return 0;
    long ui = -1;
    uint32_t offset = 0;
    // A function's own entry (the unit the chunk's direct call enters) is found without walking the units: a function that was compiled again and again has many dead ones before it.
    if (target == 0 && jc) {
        if (const BytecodeChunk::DirectCall* d = chunk.direct; d && d->owner == &g_thread_marker && d->ix < jc->opt_units.size() && !jc->opt_units[d->ix].entries.empty()) {
            ui = static_cast<long>(d->ix);
            offset = d->off;
        }
    }
    if (jc && ui < 0) {
        for (size_t k = 0; k < jc->opt_units.size() && ui < 0; k++)
            for (auto& [pc, off] : jc->opt_units[k].entries) if (pc == target) { ui = static_cast<long>(k); offset = off; break; }
    }
    f.pc = target;
    f.acc = acc;
    if (ui < 0) {
        if (refused.count({&chunk, target})) return 0;
        init_once();
        // A compile of this entry still running on the compile thread: the interpreter goes on (asked before a unit is made to take the result: making
        // one allocates, and a hot loop or function asks again at every back edge or call until the compile is done).
        if (!opt::g_pending_compiles.empty() && opt::compile_running(chunk, target, false)) { opt::g_compile_pending = true; return 0; }
        JitCode::OptUnit made;
        bool compiled;
        // A finished compile of another of the function's loops, whose unit has an entry here too; else one of them still running, waited for.
        int polled = opt::g_pending_compiles.empty() ? -1 : opt::compile_take_other(chunk, target, &f, made);
        if (polled < 0 && !opt::g_pending_compiles.empty() && opt::compile_running_other(chunk, target)) { opt::g_compile_pending = true; return 0; }
        // A compile of this entry on the compile thread: taken when it is done, and the interpreter goes on until then.
        if (polled < 0) polled = opt::g_pending_compiles.empty() ? -1 : opt::compile_poll(chunk, target, false, &f, made);
        if (polled == 0 || polled == 3) return 0;
        if (polled >= 0) {
            compiled = polled == 1;
        } else {
            // The first offer only starts the profile phase: call sites note what they call, and the loop gets another
            // budget to run with them noting it.
            if (!(chunk.inline_state & kInlineRecordCalls) && opt::has_calls(chunk)) {
                chunk.inline_state |= kInlineRecordCalls;
                return 2;
            }
            if (chunk.ic_feedback && chunk.ic_feedback->deopt) {
                opt::Avoid& av = opt::deopt_feedback(chunk);
                if (av.wait) { av.wait--; return 2; }
            }
            if (opt::concurrent_compiles()) {
                compiled = false;
                const bool handed = opt::compile_submit(chunk, target, &f, nullptr);
                if (chunk.opt_entry != 1) chunk.inline_state &= ~kInlineRecordCalls;       // the profile has been used (a function-entry profile is still running)
                if (handed) return 0;
            } else {
                compiled = opt::compile(chunk, target, &f, made);
            }
        }
        if (chunk.opt_entry != 1) chunk.inline_state &= ~kInlineRecordCalls;       // the profile has been used (a function-entry profile is still running)
        if (!compiled && opt::g_budget_pending) return 0;       // (only the code budget: it is offered again, and the budget grows for a chunk that keeps being offered)
        if (!compiled) {
            refused.insert({&chunk, target});
            if (!jc || jc->opt_units.empty()) chunk.opt_loops = 1;
            // Nothing for this chunk's loops: stop offering them at the first back edge of every call.
            if ((!jc || jc->opt_units.empty()) && chunk.opt_entry == 2) { chunk.inline_state &= ~kInlineHasOpt; chunk.jit_hotness = 0x80000000u; }
            return 0;
        }
        // A chunk the baseline JIT has not compiled: stepping still needs its tables. If the baseline
        // compiles it later, compile_chunk carries the optimized units over to the new JitCode.
        if (!jc) jc = opt::ensure_jitcode(chunk);
        jc->opt_units.push_back(std::move(made));
        g_opt_codes[jc] = &chunk;
        // What the unit's property accesses learn at run time goes into the feedback of the functions they were compiled in, an inlined callee's included. The unit keeps those
        // functions alive (jit_trace), and the collector is told now that this chunk has more to trace than the last time it looked: without that, a minor collection that
        // does not look at this chunk again frees a function that a later trace is going to visit.
        if (f.owner) {
            Collector::write_barrier(f.owner);
            f.owner->get_executable()->mark_feedback_dirty();
        }
        chunk.inline_state |= kInlineHasOpt;
        chunk.opt_loops = 0;
        // The baseline JIT is not wanted for this chunk any more (and the stackless path may take it).
        if (chunk.jit_state != 1) chunk.jit_state = 2;
        ui = static_cast<long>(jc->opt_units.size() - 1);
        for (auto& [pc, off] : jc->opt_units[ui].entries) if (pc == target) { offset = off; break; }
    }
    return opt_run_unit(f, chunk, jc, ui, target, offset);
}

// Runs unit `ui` of `jc` on the frame, entering it at native offset `offset` (the unit's entry for `target`), and sees
// to what the unit did: finished, an exception to rethrow, or a guard that failed (learned from, and the interpreter
// takes the frame on from there). Same results as opt_osr.
int opt_unit_exit(Frame& f, const BytecodeChunk& chunk, JitCode* jc, long ui, uint32_t target, JitRt* rt, uint64_t status);

[[gnu::always_inline]] inline int opt_run_unit(Frame& f, const BytecodeChunk& chunk, JitCode* jc, long ui, uint32_t target, uint32_t offset) {
    JitCode::OptUnit& u = jc->opt_units[ui];
    if (target == 0 && ui < 0xFFFF) {
        if (!u.direct) {
            u.direct = std::make_unique<BytecodeChunk::DirectCall>();
            u.direct->entry = reinterpret_cast<void*>(u.entry);
            u.direct->rt = u.rt.get();
            u.direct->target = u.base + offset;
            u.direct->owner = jc->owner_thread;
            u.direct->ix = static_cast<uint32_t>(ui);
            u.direct->off = offset;
            u.direct->plain = u.inl.empty();
            u.direct->leaf = u.leaf && u.direct->plain;
            u.direct->leaf_regs = u.leaf_regs;
        }
        chunk.direct = u.direct.get();
    }
    if (__builtin_expect(!u.inl.empty() && !opt_can_materialize(f, u), 0)) return 0;
    // Steps inside the optimized code must not start stackless calls; the frame gets its permission back
    // when control returns to the interpreter.
    const bool was_inline_ok = f.inline_ok;
    f.inline_ok = false;
    JitRt* rt = u.rt.get();
    rt->opt_runs++;
    const uint64_t status = u.entry(&f, rt, u.base + offset);
    // The baseline JIT may have replaced the chunk's JitCode while this ran (a nested call compiled it).
    f.inline_ok = was_inline_ok;
    if (__builtin_expect(status == opt::kStatusFinished, 1)) return 1;
    return opt_unit_exit(f, chunk, chunk.jit.get(), ui, target, rt, status);
}

// (1: finished, with the exception pending if nothing here handles it. 2: the interpreter carries on at the handler.)
[[gnu::noinline]] static int opt_unit_catch(Frame& f, uint64_t status) {
    Context& ctx = *f.ctx;
    if (status == opt::kStatusRethrow) {
        std::exception_ptr ep = std::move(g_pending_exc);
        g_pending_exc = nullptr;
        try {
            if (ep) std::rethrow_exception(ep);
        } catch (const YieldException&) {
            throw;
        } catch (const GeneratorReturnException&) {
            throw;
        } catch (const std::exception& e) {
            if (!ctx.has_exception()) ctx.throw_exception(Value(std::string(e.what())));
        } catch (...) {
            if (!ctx.has_exception()) ctx.throw_exception(Value(std::string("Error: Unknown error")));
        }
    }
    if (!ctx.has_exception()) return 1;
    const int32_t handler_pc = find_handler(*f.chunk, f.instr_pc);
    if (handler_pc < 0) { f.acc = Value(); return 1; }
    f.acc = ctx.get_exception();
    ctx.clear_exception();
    f.pc = static_cast<uint32_t>(handler_pc);
    return 2;
}

// What is left to do when a unit did not simply finish: an exception to rethrow, or a guard that failed (learned from; the
// interpreter takes the frame on from there). Same results as opt_osr.
int opt_unit_exit(Frame& f, const BytecodeChunk& chunk, JitCode* jc, long ui, uint32_t target, JitRt* rt, uint64_t status) {
    auto& refused = opt_refused();
    // An exception that left the unit of a chunk with try regions goes to the frame's handlers, as one thrown under run() would: a unit entered straight from
    // another unit has no run() around it to do that.
    if (UNLIKELY((status == opt::kStatusThrew || status == opt::kStatusRethrow) && chunk.handlers && !chunk.handlers->empty())) return opt_unit_catch(f, status);
    if (status == opt::kStatusFinished || status == opt::kStatusThrew) return 1;
    if (status == opt::kStatusRethrow) {
        std::exception_ptr ep = std::move(g_pending_exc);
        g_pending_exc = nullptr;
        if (ep) std::rethrow_exception(ep);
        return 1;
    }
    rt->opt_exits++;
    if (opt::config().log) { auto& m = opt::exit_tally(); m[{&chunk, static_cast<uint32_t>(status), static_cast<uint32_t>(f.pc)}]++; }
    if (status == opt::kStatusResume && rt->bail_exit) {
        rt->bail_exit = 0;
        // A loop's unit left at an exit: a frame that came in at the loop goes on in the interpreter. Past a few of those, the chunk's loop units are made
        // again with the rest of the function in them.
        if (target != 0 && opt::config().osr_rest == 1 && ui >= 0 && static_cast<size_t>(ui) < jc->opt_units.size() &&
            ++jc->opt_units[ui].bails >= opt::config().osr_rest_after && !jc->opt_units[ui].entries.empty()) {
            opt::Avoid& av = opt::deopt_feedback(chunk);
            if (!av.osr_rest) {
                av.osr_rest = true;
                if (opt::config().log) std::fprintf(stderr, "[opt] the loop at pc %u of chunk %p is left at its exit: its units take in the rest of the function\n", target, static_cast<const void*>(&chunk));
                for (size_t k = 0; k < jc->opt_units.size(); k++) {
                    auto& u = jc->opt_units[k];
                    if (u.entries.empty() || (u.entries.size() == 1 && u.entries[0].first == 0)) continue;     // (the function's own entry unit stays)
                    u.entries.clear();
                    if (chunk.direct && chunk.direct->ix == k) chunk.direct = nullptr;
                }
                for (auto it = refused.begin(); it != refused.end();) {       // (a loop entry refused before may be made now)
                    if (it->first == &chunk && it->second != 0) it = refused.erase(it); else ++it;
                }
            }
        }
    }
    if (status == opt::kStatusDeopt) {
        ++jc->opt_deopts;
        auto& gs = jc->opt_units[ui].guards;
        const uint32_t st = rt->last_deopt;
        const JitCode::OptUnit& cu = jc->opt_units[ui];
        const bool inlined = st < cu.inl_states.size() && cu.inl_states[st].func != 0;
        const bool known = st < gs.size() && std::get<1>(gs[st]);
        const uint32_t lg = rt->last_guard;
        rt->last_guard = ~0u;
        const uint32_t lo = rt->last_origin;
        rt->last_origin = 0;
        // The guard that failed (the state's recorded kind is the first of those that share it).
        const char* gkind = known ? (lg != ~0u ? opt::kname(static_cast<opt::K>(lg)) : std::get<1>(gs[st])) : nullptr;
        uint32_t gpc = known ? std::get<0>(gs[st]) : f.pc;
        const uint32_t raw_pc = gpc;     // (the state's own pc: for an inlined callee's state, a pc of the callee)
        int32_t evar = known ? std::get<2>(gs[st]) : -1;
        const int32_t evar0 = evar;
        uint32_t site_pc = 0;
        const bool hoisted_fail = evar == -3;
        if (inlined && !hoisted_fail) {
            // Names the call in the root that the failing callee is (part of): the site to stop inlining.
            int32_t k = cu.inl_states[st].func;
            while (cu.inl[k].parent > 0) k = cu.inl[k].parent;
            site_pc = cu.inl[k].call_pc;
            gpc = site_pc;
            if (evar != -2 && evar != -4) evar = -1;       // (a moved epoch is no reason to stop inlining the callee: the next build reads the new one)
        }
        if (opt::config().log)
            std::fprintf(stderr, "[opt] deoptimized at pc %u [%s] (entered at %u, chunk %p): %s%s\n", gpc, gpc < chunk.code.size() ? op_name(static_cast<Op>(chunk.code[gpc])) : "?", target, static_cast<const void*>(&chunk),
                         gkind ? gkind : "?", evar >= 0 ? " (loop-carried value)" : evar == -3 ? " (check taken out of a loop)" : "");
        if (opt::config().log && gkind && !inlined && (!std::strcmp(gkind, "CheckFn") || !std::strcmp(gkind, "CallNative")) && raw_pc < chunk.code.size()) {
            // What the call's operands held when the guard failed.
            const uint8_t* cc = chunk.code.data();
            const Op o = static_cast<Op>(cc[raw_pc]);
            if (o == Op::Call || o == Op::CallResolved) {
                const Value cv = f.regs[cc[raw_pc + 1]];
                std::fprintf(stderr, "[opt]   %s: callee is %s (native=%d)\n", gkind, cv.is_function() ? (cv.as_function()->get_name().empty() ? "(anonymous)" : cv.as_function()->get_name().c_str()) : "not a function", cv.is_function() ? cv.as_function()->is_native() : -1);
            }
        }
        // Learn from it: what did not hold is written to the chunk's feedback, and the unit is made again only if that told the next build something it did not know.
        opt::Avoid& av = opt::deopt_feedback(chunk);
        const char* kind = gkind ? gkind : "";
        // An integer speculation that failed (a sum or a product that left the int32 range, a loop variable that was not an integer): the next build keeps that
        // operation (or the variables entering that loop) as doubles instead of leaving the instruction to the interpreter.
        const bool int_guard = !std::strcmp(kind, "AddI") || !std::strcmp(kind, "SubI") || !std::strcmp(kind, "MulI") || !std::strcmp(kind, "CheckI32") || !std::strcmp(kind, "ModI");
        // A callee that none of the inlined ones matched: the site stays inlined for those and calls the rest through the runtime (the next build).
        const bool call_guard = !std::strcmp(kind, "CheckFn") || !std::strcmp(kind, "CallNative");
        const bool trap = !std::strcmp(kind, "Trap");
        const BytecodeChunk* sc = inlined ? cu.inl[cu.inl_states[st].func].chunk : &chunk;
        uint32_t site_in_sc = inlined ? cu.inl_states[st].pc : (known ? std::get<0>(gs[st]) : f.pc);
        // In a callee, what is learned is about the instruction the failed guard was emitted for: the state it shares can be an earlier instruction's (one that
        // cannot be made generic, so the next build would fail the same guard again). A cold block's Trap is about the block, which its state names.
        if (inlined && lo && lo <= cu.guard_origins.size() && std::strcmp(gkind ? gkind : "", "Trap") != 0) {
            const auto [ofn, opc] = cu.guard_origins[lo - 1];
            if (ofn > 0 && static_cast<size_t>(ofn) < cu.inl.size()) { sc = cu.inl[ofn].chunk; site_in_sc = opc; }
        }
        if (opt::config().log && inlined && site_in_sc < sc->code.size())
            std::fprintf(stderr, "[opt]   in the callee: pc %u [%s] (state pc %u, origin %u of %zu)\n", site_in_sc, op_name(static_cast<Op>(sc->code[site_in_sc])), raw_pc, lo, cu.guard_origins.size());
        static const bool dis_callee = std::getenv("QUANTA_OPT_LOG_DISASM") != nullptr;
        if (opt::config().log && inlined && dis_callee) { static std::set<const BytecodeChunk*> shown; if (shown.insert(sc).second) std::fprintf(stderr, "%s", disassemble_chunk(*sc, "callee").c_str()); }
        // A big unit (an obfuscated program's dispatcher, a whole function with dozens of callees inlined) costs a lot to make again: what a failure there
        // teaches is taken wide (all of a loop's variables, caution about numbers at the first such failure), so that it is made again fewer times.
        const bool big_unit = opt::config().wide_learn_bytes && ui >= 0 && static_cast<size_t>(ui) < jc->opt_units.size() &&
                              jc->opt_units[ui].code_bytes >= opt::config().wide_learn_bytes;
        bool learned = false;
        if (opt::config().stress) {
            // (Forced failures say nothing.)
        } else if (hoisted_fail) {
            learned = av.nohoist.insert(raw_pc).second;        // a check taken out of a loop failed before the loop was entered
        } else if (evar == -4) {
            // A guard of a split global read failed (a global was added, or a binding came to shadow one): globals are read through their entries from now on.
            // The guard holds a shape or an epoch that has moved on and never comes back, so the unit is made again even when the chunk already knew: one built
            // before the lesson (another loop's unit, an activation still on the stack) would otherwise fail the same guard on every entry.
            // A global added while the program warms up moves the global object's shape once and then it stays: the first such failure gets the split read
            // again (against the shape there is now), and only a second one gives it up for good.
            learned = !av.no_global_split || !jc->opt_units[ui].entries.empty();
            if (++av.global_split_fails >= opt::config().split_retries + 1) av.no_global_split = true;
        } else if (evar == -2) {
            learned = av.epoch_rebuilds++ < opt::config().max_epoch_rebuilds;      // a global epoch moved: the next build reads the new one
        } else if ((!std::strcmp(kind, "CheckShape") || !std::strcmp(kind, "StoreTrans")) && site_in_sc < sc->code.size() &&
                   static_cast<Op>(sc->code[site_in_sc]) == Op::SetNamed && av.fresh_failed.insert({sc, site_in_sc}).second) {
            learned = true;      // (a store to an object made in the unit met another shape than it was taken to have: what the site has met decides from now on)
        } else if (!std::strcmp(kind, "Rt")) {
            learned = av.prim_failed.insert({sc, site_in_sc}).second;      // (a generic operation met an object: the next build lets it run script)
        } else if ((!std::strcmp(kind, "EqTag") || !std::strcmp(kind, "NeTag")) && site_in_sc < sc->code.size() &&
                   (static_cast<Op>(sc->code[site_in_sc]) == Op::TestEq || static_cast<Op>(sc->code[site_in_sc]) == Op::TestNe)) {
            learned = av.loose_failed.insert({sc, site_in_sc}).second;      // (`==` of objects met something else: that site takes the generic operation)
        } else if (!std::strcmp(kind, "CheckPlainElems")) {
            // The site's own feedback is what chose that road: it is told there.
            const uint8_t* code = sc->code.data();
            const uint32_t at = site_in_sc + (static_cast<Op>(code[site_in_sc]) == Op::GetKeyed ? 2 : 3);
            BytecodeChunk::IcFeedback* ic = sc->ic_feedback.get();
            if (ic && at + 1 < sc->code.size() && read_u16(code, at) < ic->keyed_feedback.size()) {
                KeyedFeedback* kf = ic->keyed(read_u16(code, at));
                learned = !kf->plain_failed;
                kf->plain_failed = true;
            }
        } else if ((!std::strcmp(kind, "LoadProtoPoly") || !std::strcmp(kind, "LoadPoly") || !std::strcmp(kind, "StorePoly")) &&
                   av.poly_retry[{sc, site_in_sc}]++ < (!std::strcmp(kind, "StorePoly") && inlined ? opt::config().store_poly_retries : opt::config().poly_retries)) {
            learned = true;          // (a new receiver shape: the site's feedback now holds it, and the next build speculates on it too)
        } else if (call_guard && opt::config().fallback) {
            learned = av.fallback.insert({sc, site_in_sc}).second || !av.fallback_all;
            av.fallback_all = true;
        } else if (inlined && evar0 >= 0 && !std::strcmp(kind, "CheckNum")) {
            // A loop of the callee took a number phi in on an edge that was not one: its phis stay tagged (the state is the loop header's).
            learned = av.phis_in.insert({cu.inl[cu.inl_states[st].func].chunk, raw_pc}).second;
        } else if (inlined && g_native_by_chunk.count(&chunk) && gkind && !call_guard) {
            // A thunk: its callee is the point of it. The instruction that failed is made through the interpreter's generic operation the next time (a cold block that
            // was entered is built as code), so the unit does not leave there again.
            learned = trap ? av.warm_in.insert({sc, site_in_sc}).second : !av.no_generic.count({sc, site_in_sc}) && av.generic_in.insert({sc, site_in_sc}).second;
        } else if (inlined && int_guard) learned = av.nonarrow_in.insert({sc, site_in_sc}).second;      // (the callee is no worse to inline for it)
        else if (inlined && (!std::strcmp(kind, "EqTag") || !std::strcmp(kind, "NeTag")) && !av.no_generic.count({sc, site_in_sc}))
            learned = av.generic_in.insert({sc, site_in_sc}).second;      // (two strings met by `===`: that comparison takes the generic operation, the callee stays inlined)
        // A cold block of an inlined callee was entered (a branch the feedback never saw taken): the next build makes that block code, as for a thunk, and keeps
        // the callee inlined (dropping it would turn every call there back into a call, for a branch taken once in a while).
        else if (inlined && trap && opt::config().warm_inlined && av.warm_in.insert({sc, site_in_sc}).second) learned = true;
        else if (inlined) learned = av.no_inline.insert({&chunk, site_pc}).second;
        else if (int_guard) learned = av.nonarrow.insert(gpc).second;
        else if (evar >= 0) {
            learned = av.phis.insert({gpc, static_cast<uint32_t>(evar)}).second;
            if (learned && big_unit) av.phis_all.insert(gpc);
            // A second variable of the same loop that was not a number (a dispatch loop whose registers hold anything): the next build takes none of that
            // loop's variables for numbers, instead of a rebuild of the whole unit for each.
            if (learned && opt::config().wide_phis) {
                const auto first = av.phis.lower_bound({gpc, 0u});
                if (first != av.phis.end() && first->first == gpc && std::next(first) != av.phis.end() && std::next(first)->first == gpc) av.phis_all.insert(gpc);
            }
        } else {
            // (A typed array's own guard: the site is not made for a typed array again, see translate_fast's typed_site.)
            if (!std::strcmp(kind, "CheckTyped") || !std::strcmp(kind, "LoadTyped") || !std::strcmp(kind, "StoreTyped")) av.typed_failed.insert(gpc);
            learned = av.pcs.insert(gpc).second;
        }
        // A product that left the int32 range is a function's hashing or mixing, and its other products are too: all of that function's multiplications
        // are made doubles at once, instead of one rebuild of the whole unit for each of them.
        if (learned && !std::strcmp(kind, "MulI") && opt::config().wide_mul) {
            const BytecodeChunk* mc = inlined ? sc : &chunk;
            for (uint32_t at = 0; at < mc->code.size(); at += 1 + static_cast<uint32_t>(op_operand_bytes(static_cast<Op>(mc->code[at])))) {
                if (static_cast<Op>(mc->code[at]) != Op::Mul) continue;
                if (inlined) av.nonarrow_in.insert({mc, at});
                else av.nonarrow.insert(at);
            }
        }
        // A chunk that keeps being wrong about numbers is made cautious. (Only failures a cautious unit would not have had count: a shape or a callee that changed says nothing of numbers.)
        if (learned && (int_guard || !std::strcmp(kind, "CheckNum") || !std::strcmp(kind, "LoadLookup") || !std::strcmp(kind, "CheckDense")) &&
            ++av.soft_fails >= (big_unit && opt::config().wide_soft ? 1u : opt::config().soft_after) && chunk.code.size() >= opt::config().soft_bytes) av.soft = true;
        if (learned && (int_guard || !std::strcmp(kind, "CheckNum")) &&
            ++av.soft_num_fails >= (big_unit && opt::config().wide_soft ? 1u : opt::config().soft_after) && chunk.code.size() >= opt::config().soft_bytes) av.soft_num = true;
        // A unit whose graph was built before the chunk learned something (a compile on the compile thread while another unit of the chunk failed and taught it) fails
        // on what the chunk already knows: it is built again, with the lesson, rather than left to fail at every entry.
        if (!learned && !opt::config().stress && opt::config().stale_units && ui >= 0 && static_cast<size_t>(ui) < jc->opt_units.size() &&
            jc->opt_units[ui].built_deaths < av.deaths) {
            learned = true;
            if (opt::config().log) std::fprintf(stderr, "[opt]   the unit was built before the chunk's latest lesson: built again\n");
        }
        if (opt::config().log) std::fprintf(stderr, "[opt]   learning: kind %s gpc %u: %s, epoch rebuilds %u, evar %d\n", gkind ? gkind : "?", gpc, learned ? "new" : "already known", av.epoch_rebuilds, evar);
        if (learned) {
            // (The wait grows faster than the count of deaths once there have been a few: a big function with hundreds of sites learns one of them per death, and a
            // build of it that waits longer has met more of them; a compiler's run spent tens of megabytes of code rebuilding a handful of such functions.)
            // Only for a chunk whose units have come to megabytes of code between them: rebuilding a unit of a few kilobytes as soon as it has learned is what pays.
            if (ui >= 0 && static_cast<size_t>(ui) < jc->opt_units.size()) av.dead_bytes += jc->opt_units[ui].code_bytes;
            av.wait = av.dead_bytes < opt::config().death_wait_bytes ? av.deaths : std::min<uint32_t>(std::max<uint32_t>(av.deaths, 1) << std::min<uint32_t>(av.dead_bytes / opt::config().death_wait_bytes, 12), opt::config().death_wait_max);
            av.deaths++;
            jc->opt_units[ui].entries.clear();         // the unit is dead; a later offer compiles it again
            chunk.direct = nullptr;
            refused.erase({&chunk, target});
            // A whole function's unit is not made again at the next call: the function goes back to being watched, so that the interpreter has met more
            // of what the unit guessed at (a large one has many paths that had never run) and one build reads it all.
            if (target == 0 && chunk.opt_entry == 3) {
                chunk.opt_entry = 1;
                chunk.opt_calls = 0;
            }
        } else if (jc->opt_units[ui].entries.empty()) {
            // A unit that was given up on or replaced while it still ran (a recursive function has many activations of it on the stack, and each one deoptimizes when it
            // reaches its guard): what it does now says nothing of the unit that is built next.
        } else if (++jc->opt_units[ui].deopts > opt::config().max_deopts && static_cast<uint64_t>(jc->opt_units[ui].deopts) * opt::config().deopt_ratio > rt->opt_runs) {
            // A unit whose guards keep failing costs more than it saves: stop entering it (a unit that has run a million times and left forty is not that one).
            if (opt::config().log) std::fprintf(stderr, "[opt] giving up on the loop at pc %u\n", target);
            jc->opt_units[ui].entries.clear();
            chunk.direct = nullptr;
            refused.insert({&chunk, target});
            chunk.opt_loops = 1;
        }
    }
    if (status == opt::kStatusDeopt && jc->opt_units.size() > static_cast<size_t>(ui) && ui >= 0 &&
        rt->last_deopt < jc->opt_units[ui].inl_states.size() && jc->opt_units[ui].inl_states[rt->last_deopt].func != 0) {
        g_osr_target = opt_materialize(f, jc->opt_units[ui], rt, rt->last_deopt);
        return 3;   // the callees' frames are built: the interpreter carries on in the innermost
    }
    return 2;   // the frame is consistent at f.pc: the interpreter carries on from there
}
#endif


#ifdef QUANTA_OPT_BACKEND
// A unit calling a function that has a unit of its own (K::CallFn): the callee gets a stackless frame in the arena, the
// way the interpreter's call handler gives it one, and its unit runs on that frame directly -- no nested dispatch, no
// entry stop, no search for the unit. Where the unit does not finish the call (a guard failed, or it had steps the
// interpreter has to carry on with), the interpreter finishes it here, on the frame, before this returns: the frame is
// made the bottom of its own run by cutting its link to the caller for the duration. False, with nothing done, for
// anything this does not take -- the caller makes the call the ordinary way.
// A call of a function whose unit only reads (DirectCall::leaf) needs no frame in the arena, no entry on the call stack and no environment: nothing it
// does can be seen, so the unit runs on a frame of the thread's own and registers on the native stack. The conditions are the ones a stackless call
// makes (inline_call_enter); anything else, and a guard that fails, is left to the ordinary call with nothing done.
[[gnu::always_inline]] inline bool unit_leaf_call(Frame& caller, Function* fn, const FunctionExecutable& exe, uint8_t verdict, const BytecodeChunk::DirectCall& d,
                                                  const Value& this_value, const Value* argv, uint32_t argc, Value& out) {
    Context& ctx = *caller.ctx;
    if (UNLIKELY(d.owner != &g_thread_marker || fn->is_arrow() || ctx.this_needs_super() || ctx.has_pending_construct_call() ||
                 ctx.is_strict_mode() != ((verdict & kInlineStrict) != 0) ||
                 ((verdict & (kInlineWantsThis | kInlineStrict)) == kInlineWantsThis && !this_value.is_object() && !this_value.is_function()) ||
                 exe.owner_realm() != g_current_realm))
        return false;
    const BytecodeChunk& chunk = *exe.bytecode_chunk;
    static thread_local Frame* lf = nullptr;
    if (UNLIKELY(!lf)) {
        static thread_local InlineSlot slot;
        inline_slot_frame_init(slot);
        lf = &slot.frame();
        lf->this_resolved = true;
    }
    Frame& f = *lf;
    Value regs[16];
    const unsigned n = d.leaf_regs;
    const Value undef;
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
    for (unsigned i = 0; i < n; i++) {
        regs[i] = undef;
        __asm__ volatile("" ::: "memory");
    }
    const uint32_t copy = std::min<uint32_t>(chunk.parameter_count, argc);
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
    for (uint32_t i = 0; i < copy; i++) {
        regs[i] = argv[i];
        __asm__ volatile("" ::: "memory");
    }
    f.chunk = &chunk;
    f.ctx = &ctx;
    f.regs = regs;
    f.code = chunk.code.data();
    f.constants = chunk.constants.data();
    f.this_value = this_value;
    f.acc = Value();
    f.pc = 0;
    f.inline_ok = false;
    const uint64_t status = reinterpret_cast<uint64_t (QUANTA_JIT_ABI *)(void*, JitRt*, const void*)>(d.entry)(&f, static_cast<JitRt*>(d.rt), d.target);
    if (LIKELY(status == opt::kStatusFinished)) {
        out = f.acc;
        return true;
    }
    // (A unit that keeps failing here is no leaf: the ordinary call learns from it.)
    if (++const_cast<BytecodeChunk::DirectCall&>(d).leaf_fails >= 8) const_cast<BytecodeChunk::DirectCall&>(d).leaf = false;
    return false;
}

[[gnu::always_inline]] inline bool unit_run_entered(Frame& caller, Frame* cf, const BytecodeChunk& chunk, const BytecodeChunk::DirectCall* d, Value& out) {
    cf->code = chunk.code.data();
    int r;
    try {
        if (d && !d->plain && !d->fast && d->owner == &g_thread_marker && chunk.jit && chunk.jit->owner_thread == &g_thread_marker && d->ix < chunk.jit->opt_units.size()) {
            // A unit with inlined callees: opt_run_unit checks that their frames can be rebuilt.
            cf->pc = 0;
            cf->acc = Value();
            r = opt_run_unit(*cf, chunk, chunk.jit.get(), d->ix, 0, d->off);
        } else if (__builtin_expect(d && (d->plain || d->fast) && d->owner == &g_thread_marker, 1)) {
            cf->pc = 0;
            cf->acc = Value();
            const bool was_inline_ok = cf->inline_ok;
            cf->inline_ok = false;
            JitRt* rt = static_cast<JitRt*>(d->rt);
            rt->opt_runs++;
            const uint64_t status = reinterpret_cast<uint64_t (QUANTA_JIT_ABI *)(void*, JitRt*, const void*)>(d->entry)(cf, rt, d->target);
            cf->inline_ok = was_inline_ok;
            r = __builtin_expect(status == opt::kStatusFinished, 1) ? 1 : opt_unit_exit(*cf, chunk, chunk.jit.get(), d->ix, 0, rt, status);
        } else {
            r = opt_osr(*cf, 0, Value());
        }
    } catch (...) {
        inline_frame_pop(*cf);
        throw;
    }
    if (r == 1) {
        out = cf->acc;
        inline_frame_pop(*cf);
        return true;
    }
    Frame* t = cf;
    if (r == 3) t = g_osr_target;
    else if (r == 0) { cf->pc = 0; cf->code = chunk.code.data(); t = cf; }
    Frame* const saved_caller = cf->caller;
    cf->caller = nullptr;
    Value v;
    try {
        v = run_entered_frame(*cf, t);
    } catch (...) {
        cf->caller = saved_caller;
        inline_frame_pop(*cf);
        throw;
    }
    cf->caller = saved_caller;
    out = v;
    inline_frame_pop(*cf);
    return true;
}

// Whether the generated call may enter an environment-mode callee of this chunk (compiled_env_enter makes the environment): one seeded by index that wants no
// `arguments` object. The answer is the declaration site's, asked once.
inline bool env_stub_ok(const BytecodeChunk& chunk) {
    if (!chunk.env || !chunk.env->env_seed_ok || chunk.needs_arguments || !chunk.env->env_keys_ready) return false;
    Environment* probe = Environment::create(Environment::Type::Function, nullptr, chunk.env->env_slot_total, 4);
    const bool fits = probe->fresh_with_room(chunk.env->env_seed_plan.size());
    Collector::release_env(probe);
    return fits;
}

[[gnu::always_inline]] inline bool unit_call_direct(Frame& caller, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out) {
    const FunctionExecutable* exe = fn->get_executable().get();
    if (UNLIKELY(!exe || !exe->bytecode_chunk)) return false;
    // A caller that is constructing: the call needs a new.target of its own, which the gates bring (a unit entered directly would read the caller's).
    if (UNLIKELY(!caller.ctx->call_state().new_target.is_undefined())) return false;
    const BytecodeChunk& chunk = *exe->bytecode_chunk;
    const BytecodeChunk::DirectCall* d = chunk.direct;
    Frame* cf;
    if (LIKELY(d && d->fast && chunk.opt_entry == 3 && d->owner == &g_thread_marker)) {
        // Decided once for the declaration site (below): nothing of the chunk is asked again.
        if (d->leaf && unit_leaf_call(caller, fn, *exe, d->verdict, *d, this_value, argv, argc, out)) return true;
        if (!entry_depth_ok()) return false;
        if (!inline_call_enter<false>(caller, fn, argv, argc, this_value, 0, cf)) return false;
    } else {
        if (chunk.opt_entry != 3) return false;
        const uint8_t verdict = chunk.inline_state;
        if (!(verdict & kInlineOk)) return false;
        // A function that runs in an environment of its own (and nothing of it can be captured, or what captures it is released with the frame) is entered the way the interpreter's
        // stackless call enters it: the frame has the call environment, and the unit runs in it.
        if (verdict & kInlineEnv) { if (!opt::config().env_direct || !fn->fast_env_callable()) return false; }
        else if (!fn->fast_callable()) return false;
        // What a later call of this chunk need not ask again: a unit of a function that is not an arrow (an arrow reads the `this` it was created with), on this
        // thread, in an ordinary frame. The same for every closure of the declaration site.
        if (d && d->owner == &g_thread_marker && (!(verdict & kInlineEnv) || (!fn->is_arrow() && env_stub_ok(chunk))) && chunk.jit && chunk.jit->owner_thread == &g_thread_marker &&
            d->ix < chunk.jit->opt_units.size() && opt::config().fast_enter) {
            auto& m = const_cast<BytecodeChunk::DirectCall&>(*d);
            const JitCode::OptUnit& u = chunk.jit->opt_units[d->ix];
            m.verdict = verdict;
            m.strict = (verdict & kInlineStrict) != 0;
            m.arrow = fn->is_arrow();
            m.sloppy_this = !m.arrow && (verdict & (kInlineWantsThis | kInlineStrict)) == kInlineWantsThis;
            m.no_closures = exe->fast_no_closures;
            m.uses_lookup = chunk.uses_lookup_cache;
            m.names = static_cast<uint32_t>(chunk.names.size());
            m.uses_private = chunk.ic_feedback && !chunk.ic_feedback->private_feedback.empty();
            m.uses_caches = chunk.uses_lookup_cache || m.uses_private;
            m.nregs = std::max<uint32_t>(chunk.register_count, chunk.parameter_count);
            m.words = inline_frame_words(m.nregs);
            m.realm = exe->owner_realm();
            m.inl_words = u.inl.empty() ? 0 : u.inl_words;
            m.inl_depth = u.inl.empty() ? 0 : u.inl_depth;
            m.inl_strict = u.inl_strict;
            m.code = chunk.code.data();
            m.constants = chunk.constants.data();
            m.lookup = const_cast<BytecodeChunk&>(chunk).lookup_cache.data();
            m.nparams = chunk.parameter_count;
            m.osr_one = (verdict & kInlineHasOpt) && !chunk.opt_loops;
            m.env = (verdict & kInlineEnv) != 0;
            m.fast = true;
        }
        if (d && d->leaf && unit_leaf_call(caller, fn, *exe, verdict, *d, this_value, argv, argc, out)) return true;
        if (!entry_depth_ok()) return false;
        if (!inline_call_enter<false>(caller, fn, argv, argc, this_value, 0, cf)) return false;
    }
    return unit_run_entered(caller, cf, chunk, d, out);
}

// `new` from a unit of a constructor that has a unit: the frame the interpreter's stackless construction makes (h_ConstructInlineGo) with the unit entered on it.
// False, with nothing done, for what it does not take.
bool compiled_construct(Frame& caller, Function* fn, const Value* argv, uint32_t argc, Value& out) {
    if (!fn->stackless_constructible()) {
        // A derived class constructor runs on a frame of its own, with `this` out of reach until its super().
        if (!fn->is_class_constructor() || !fn->class_frame_constructible()) return false;
        Context& ctx = *caller.ctx;
        const Value proto_value = fn->constructor_prototype();
        Object* proto = proto_value.is_function() ? static_cast<Object*>(proto_value.as_function()) : proto_value.is_object() ? proto_value.as_object() : nullptr;
        if (!proto) return false;
        Object* self = fn->new_construct_object(proto);
        const Value self_value(self);
        CallStateScope construction(ctx);
        ctx.set_new_target(Value(static_cast<Object*>(fn)));
        const bool was_super_called = ctx.was_super_called();
        const bool ran = construct_derived_stackless(ctx, fn, self_value, argv, argc, out);
        ctx.set_super_called(was_super_called);
        if (ran && !ctx.has_exception() && out.is_object() && out.as_object() == self) fn->learn_construct_slot_hint(self);
        return ran;
    }
    const BytecodeChunk& chunk = *fn->get_executable()->bytecode_chunk;
    const BytecodeChunk::DirectCall* d = chunk.direct;
    if (chunk.opt_entry != 3 || !d || d->owner != &g_thread_marker || !entry_depth_ok()) return false;
    Context& ctx = *caller.ctx;
    const Value proto_value = fn->constructor_prototype();
    Object* proto = proto_value.is_function() ? static_cast<Object*>(proto_value.as_function()) : proto_value.is_object() ? proto_value.as_object() : nullptr;
    if (!proto) return false;
    Object* self = fn->new_construct_object(proto);
    const Value self_value(self);
    Frame* callee;
    if (!inline_call_enter(caller, fn, argv, argc, self_value, 0, callee)) return false;
    fn->initialize_base_instance(ctx, self);
    if (UNLIKELY(ctx.has_exception())) {
        inline_frame_pop(*callee);
        out = Value();
        return true;
    }
    inline_construct_begin(ctx, *callee, fn, proto, Value(static_cast<Object*>(fn)));
    Value result;
    unit_run_entered(caller, callee, chunk, d, result);       // (popping the frame puts the construction's flags back)
    if (ctx.has_exception()) { out = Value(); return true; }
    if ((result.is_object() || result.is_function()) && result.as_object() != self) {
        if (!result.as_object()->get_prototype_raw()) result.as_object()->set_prototype(proto);
        out = result;
    } else {
        fn->learn_construct_slot_hint(self);
        out = self_value;
    }
    return true;
}

// ---- the compiled call ----
// One entry for a call from a unit to a function that has a unit: the stackless frame the interpreter would make is made here by generated code and the callee's unit
// is entered on it, with no C++ on the way. It has helper_call_fn's signature and results; whatever it does not take it hands to helper_call_fn with the arguments as
// they came, so a call site only needs the address.

// A callee that left its unit before finishing, or whose frame needs more than a plain pop.
static uint64_t compiled_call_finish(Frame* cf, uint64_t status, JitRt* rt, uint32_t ix) noexcept {
    constexpr uint64_t kThrew = ~0ull, kRethrow = ~0ull - 1, kNotFn = ~0ull - 2;
    Context& ctx = *cf->ctx;
    Frame* const caller = cf->caller;
    const BytecodeChunk& chunk = *cf->chunk;
    cf->inline_ok = true;
    Value out;
    try {
        const int r = status == opt::kStatusFinished ? 1 : opt_unit_exit(*cf, chunk, chunk.jit.get(), ix, 0, rt, status);
        if (r == 1) {
            out = cf->acc;
        } else {
            Frame* t = cf;
            if (r == 3) t = g_osr_target;
            else if (r == 0) { cf->pc = 0; cf->code = chunk.code.data(); }
            cf->caller = nullptr;
            out = run_entered_frame(*cf, t);
            cf->caller = caller;
        }
        inline_frame_pop(*cf);
    } catch (...) {
        cf->caller = caller;
        inline_frame_pop(*cf);
        g_pending_exc = std::current_exception();
        return kRethrow;
    }
    if (ctx.has_exception()) { caller->acc = Value(); return kThrew; }
    Collector::safepoint();
    const uint64_t bits = std::bit_cast<uint64_t>(out);
    return bits >= kNotFn ? kNotFn - 1 : bits;
}

// The names a closure reads are cached on the instance.
static BytecodeChunk::LookupCacheEntry* compiled_call_lookup(Function* fn, const BytecodeChunk::DirectCall* d) noexcept {
    auto& ic = fn->instance_lookup_cache();
    if (ic.size() < d->names) ic.resize(d->names);
    return ic.data();
}

// What the stub cannot settle from the chunk alone for an environment-mode callee, asked before anything is built: the closure's own kind, and a receiver that
// would have to be boxed. False is the helper's.
static uint64_t compiled_env_check(Function* fn, Context* ctx, const BytecodeChunk::DirectCall* d, uint64_t this_bits) noexcept {
    if (!fn->fast_env_callable()) return 0;
    if (!d->no_closures && ctx->is_in_class_field_init()) return 0;
    if (d->strict) return 1;
    const Value th = std::bit_cast<Value>(this_bits);
    if (th.is_undefined() || th.is_null()) return ctx->get_global_this() != nullptr;
    return th.is_object() || th.is_function();
}

// The part of inline_call_enter_env that makes the call's environment and puts it in the frame the stub has built; inline_env_release undoes it.
static void compiled_env_enter(Frame* callee, Function* fn, const BytecodeChunk::DirectCall* d) noexcept {
    InlineSlot& slot = *reinterpret_cast<InlineSlot*>(callee);
    Context& ctx = *callee->ctx;
    const BytecodeChunk& chunk = *callee->chunk;
    Environment* outer = fn->get_closure_environment();
    if (!d->no_closures) outer->mark_escaped();
    Environment* call_env = Environment::create(Environment::Type::Function, outer, chunk.env->env_slot_total, 4);
    seed_call_env(call_env, chunk.env->env_seed_plan, callee->args.data(), static_cast<uint32_t>(callee->args.size()), chunk.env->layout_id);
    if (!d->strict && (callee->this_value.is_undefined() || callee->this_value.is_null())) {
        callee->this_value = Value(ctx.get_global_this());
        callee->regs[-2] = callee->this_value;
    }
    slot.call_info.lexical_environment_ = call_env;
    slot.call_info.variable_environment_ = call_env;
    callee->entry_env = call_env;
    callee->current_lexical_env = call_env;
    callee->current_variable_env = call_env;
    callee->env_call = true;
    callee->rare_pop = true;
    InlineEnvState& st = slot.env;
    st.call_env = call_env;
    st.saved_this = ctx.get_this_value();
    st.saved_strict = ctx.is_strict_mode();
    st.prev_context = Object::current_context_;
    ctx.set_strict_mode(d->strict);
    ctx.set_this_value(callee->this_value);
    Object::current_context_ = &ctx;
    if (!call_env->is_cell()) {
        new (st.roots[0]) EnvironmentRoot(&callee->current_lexical_env);
        new (st.roots[1]) EnvironmentRoot(&callee->current_variable_env);
    }
}

// The `this` an arrow runs with, as inline_call_enter_p takes it: the one it was made with, else the receiver. Nothing (0) for an arrow that captured a new.target
// or sits in a constructor still waiting for super(): those are the helper's. The value goes to *out.
static uint64_t compiled_arrow_this(Function* fn, uint64_t this_bits, uint64_t* out) noexcept {
    static const std::string kNt = "__arrow_new_target__";
    if (fn->has_internal_slot(kNt)) return 0;
    if (fn->get_closure_context() && fn->get_closure_context()->this_needs_super()) return 0;
    *out = fn->has_arrow_this() ? std::bit_cast<uint64_t>(fn->arrow_this()) : this_bits;
    return 1;
}

static constinit thread_local int32_t t_compiled_poll = 1;
static void compiled_call_poll() noexcept {
    t_compiled_poll = 256;
    Collector::safepoint();
}

static const void* build_compiled_call() {
    if (!build_stubs() || !g_cfg.ctx_bits_ok) return nullptr;
    if (!g_arena.values && !inline_arena_init()) return nullptr;
    Assembler a;
    Label miss, inl_ok, this_ok, env_ok, static_lookup, have_lookup, filled, fill_loop, args_loop, args_done, slow, threw, done, no_poll;
    const int32_t shadow = abi::kShadow;
#if defined(QUANTA_JIT_ARCH_A64)
    constexpr int32_t kLookup = 0, kEnv = 8, kRt = 16, kIx = 24, kResult = 32, kThis = 40, kLocals = 48;   // (sp stays 16-aligned)
#else
    constexpr int32_t kLookup = 0, kEnv = 8, kRt = 16, kIx = 24, kResult = 32, kThis = 40, kLocals = 56;   // (kLocals keeps the stack aligned for the calls)
#endif
    auto L = [&](int32_t off) { return mem(RSP, shadow + off); };
    auto D = [](size_t off) { return mem(R15, static_cast<int32_t>(off)); };
    using DC = BytecodeChunk::DirectCall;
    CallStack& cstack = CallStack::established();
    const uint64_t cs_addr = reinterpret_cast<uint64_t>(&cstack);
    const uint64_t arena_addr = reinterpret_cast<uint64_t>(&g_arena);
    auto restore = [&] {
        a.add_imm(RSP, kLocals + shadow);
#if defined(QUANTA_JIT_ARCH_A64)
        a.pop_frame();          // x19-x24, fp and lr
#else
        if (abi::kPreservesRdiRsi) { a.pop(RSI); a.pop(RDI); }
        a.pop(R15); a.pop(R14); a.pop(R13); a.pop(R12); a.pop(RBP); a.pop(RBX);
#endif
    };

#if defined(QUANTA_JIT_ARCH_A64)
    a.enter_frame();            // fp, lr and x19-x24 (RBX, R12-R15, RBP)
#else
    a.push(RBX); a.push(RBP); a.push(R12); a.push(R13); a.push(R14); a.push(R15);
    if (abi::kPreservesRdiRsi) { a.push(RDI); a.push(RSI); }
#endif
    a.sub_imm(RSP, kLocals + shadow);
    a.mov(RBX, abi::A0);        // the caller's frame
    a.mov(R12, abi::A1);        // the callee's bits, later the Function
    a.mov(R13, abi::A2);        // the receiver
    a.mov(R14, abi::A3);        // the arguments, and the count, flags and pc in their slot
    a.mov(RBP, R12);            // (the bits, for the way back to the helper)

    // `new` and `fn.call` are the helper's.
    a.test8_mem_imm(mem(R14, 8 * opt::kCallFnMetaSlot), 0x30);
    a.jcc(CC_NE, miss);
    a.mov(RAX, R12);
    a.shr_imm(RAX, 48);
    a.cmp32_imm(RAX, kTopFunction);
    a.jcc(CC_NE, miss);
    a.shl_imm(R12, 16);
    a.shr_imm(R12, 16);
    a.mov_load(RAX, mem(R12, static_cast<int32_t>(JitObjectLayout::function_executable())));
    a.test(RAX, RAX);
    a.jcc(CC_E, miss);
    a.mov_load(RAX, mem(RAX, static_cast<int32_t>(offsetof(FunctionExecutable, bytecode_chunk))));
    a.test(RAX, RAX);
    a.jcc(CC_E, miss);
    a.mov_load(R15, mem(RAX, static_cast<int32_t>(offsetof(BytecodeChunk, direct))));
    a.test(R15, R15);
    a.jcc(CC_E, miss);
    a.cmp8_mem_imm(D(offsetof(DC, fast)), 1);
    a.jcc(CC_NE, miss);
    a.cmp8_mem_imm(D(offsetof(DC, no_thunk)), 0);   // (a thunk inlines the callee: it is asked for first)
    a.jcc(CC_E, miss);
    a.cmp8_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(BytecodeChunk, opt_entry))), 3);
    a.jcc(CC_NE, miss);
    a.mov_imm64(RAX, reinterpret_cast<uint64_t>(&g_thread_marker));
    a.cmp_load(RAX, D(offsetof(DC, owner)));
    a.jcc(CC_NE, miss);
    a.cmp8_mem_imm(D(offsetof(DC, uses_private)), 0);
    a.jcc(CC_NE, miss);
    // What the caller is: strictness, no pending super(), no new.target, no construction, this realm, the only one.
    a.mov_load(R10, mem(RBX, static_cast<int32_t>(kOffCtx)));
    a.mov_load(R11, mem(R10, static_cast<int32_t>(JitCallLayout::ctx_call_state())));
    a.cmp8_mem_imm(mem(R11, static_cast<int32_t>(offsetof(CallState, this_needs_super))), 0);
    a.jcc(CC_NE, miss);
    a.movzx8_load(RAX, mem(R11, static_cast<int32_t>(offsetof(CallState, strict))));
    a.movzx8_load(RCX, D(offsetof(DC, strict)));
    a.cmp32(RAX, RCX);
    a.jcc(CC_NE, miss);
    a.mov_imm64(RAX, kUndefinedBits);
    a.cmp_load(RAX, mem(R11, static_cast<int32_t>(offsetof(CallState, new_target))));
    a.jcc(CC_NE, miss);
    a.test8_mem_imm(mem(R10, static_cast<int32_t>(g_cfg.pending_off)), g_cfg.pending_mask);
    a.jcc(CC_NE, miss);
    a.mov_imm64(RAX, reinterpret_cast<uint64_t>(&g_current_realm));
    a.mov_load(RAX, mem(RAX, 0));
    a.cmp_load(RAX, D(offsetof(DC, realm)));
    a.jcc(CC_NE, miss);
    a.mov_imm64(RAX, reinterpret_cast<uint64_t>(&Engine::live_heaps_));
    a.cmp_mem_imm(mem(RAX, 0), 1);
    a.jcc(CC_A, miss);
    // A sloppy callee that reads `this` takes objects only (the helper boxes and substitutes).
    a.cmp8_mem_imm(D(offsetof(DC, sloppy_this)), 0);
    a.jcc(CC_E, this_ok);
    a.mov(RAX, R13);
    a.shr_imm(RAX, 48);
    a.cmp32_imm(RAX, kTopObject);
    a.jcc(CC_E, this_ok);
    a.cmp32_imm(RAX, kTopFunction);
    a.jcc(CC_NE, miss);
    a.bind(this_ok);
    // An arrow's `this` is its own (asked of C++; the receiver register then holds it, for the helper as well if a later check declines).
    {
        Label not_arrow;
        a.cmp8_mem_imm(D(offsetof(DC, arrow)), 0);
        a.jcc(CC_E, not_arrow);
        a.mov(abi::A0, R12);
        a.mov(abi::A1, R13);
        a.lea(abi::A2, L(kThis));
        a.call_abs(reinterpret_cast<const void*>(&compiled_arrow_this));
        a.test(RAX, RAX);
        a.jcc(CC_E, miss);
        a.mov_load(R13, L(kThis));
        a.mov_load(R10, mem(RBX, static_cast<int32_t>(kOffCtx)));
        a.mov_load(R11, mem(R10, static_cast<int32_t>(JitCallLayout::ctx_call_state())));
        a.bind(not_arrow);
    }
    // The outer environment is the closure's own, already marked escaped if a closure made in the callee can keep it.
    a.mov_load(RAX, mem(R12, static_cast<int32_t>(JitObjectLayout::function_closure_environment())));
    a.test(RAX, RAX);
    a.jcc(CC_E, miss);
    a.mov_store(L(kEnv), RAX);
    a.cmp8_mem_imm(D(offsetof(DC, no_closures)), 0);
    a.jcc(CC_NE, env_ok);
    a.cmp8_mem_imm(mem(RAX, static_cast<int32_t>(JitEnvLayout::escaped())), 0);
    a.jcc(CC_E, miss);
    a.bind(env_ok);
    // Room: nesting on the native stack, the side stack, a prepared slot, and what rebuilding inlined callees would need.
    a.mov_imm64(RAX, cs_addr);
    a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitCallLayout::stack_depth())));
    a.cmp_imm(RCX, static_cast<int32_t>(kEntryMaxDepth));
    a.jcc(CC_A, miss);
    a.mov_imm64(RAX, arena_addr);
    a.mov_load32(RDX, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, depth))));
    a.cmp32_load(RDX, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, ready))));
    a.jcc(CC_AE, miss);
    a.mov_load32(R9, D(offsetof(DC, words)));
    a.cmp32_mem_imm(D(offsetof(DC, inl_words)), 0);
    a.jcc(CC_E, inl_ok);
    a.movzx8_load(R8, mem(R11, static_cast<int32_t>(offsetof(CallState, strict))));
    a.movzx8_load(RDX, D(offsetof(DC, inl_strict)));
    a.cmp32(R8, RDX);
    a.jcc(CC_NE, miss);
    a.mov_load32(RDX, D(offsetof(DC, inl_depth)));
    a.add(RDX, RCX);
    a.cmp_imm(RDX, static_cast<int32_t>(CallStack::MAX_STACK_DEPTH) - 2);
    a.jcc(CC_AE, miss);
    a.mov_load32(RDX, D(offsetof(DC, inl_words)));
    a.add(R9, RDX);
    a.bind(inl_ok);
    a.shl_imm(R9, 3);
    a.mov_load(R8, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, top))));
    a.add(R9, R8);
    a.cmp_load(R9, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, limit))));
    a.jcc(CC_A, miss);
    // An environment-mode callee has a question only C++ answers.
    Label not_env;
    a.cmp8_mem_imm(D(offsetof(DC, env)), 0);
    a.jcc(CC_E, not_env);
    a.mov(abi::A0, R12);
    a.mov_load(abi::A1, mem(RBX, static_cast<int32_t>(kOffCtx)));
    a.mov(abi::A2, R15);
    a.mov(abi::A3, R13);
    a.call_abs(reinterpret_cast<const void*>(&compiled_env_check));
    a.test(RAX, RAX);
    a.jcc(CC_E, miss);
    a.bind(not_env);
    // The name caches (a C++ call, so the last thing that can decline).
    a.cmp8_mem_imm(D(offsetof(DC, uses_lookup)), 0);
    a.jcc(CC_E, static_lookup);
    {
        // Already made and big enough (every call after the first): read here, not asked of C++.
        Label lookup_call;
        a.mov_load(RAX, mem(R12, static_cast<int32_t>(JitObjectLayout::function_instance_data())));
        a.test(RAX, RAX);
        a.jcc(CC_E, lookup_call);
        a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitObjectLayout::instance_lookup_cache() + 8)));
        a.mov_load(RAX, mem(RAX, static_cast<int32_t>(JitObjectLayout::instance_lookup_cache())));
        a.sub(RCX, RAX);
        a.mov_load32(RDX, D(offsetof(DC, names)));
        static_assert(sizeof(BytecodeChunk::LookupCacheEntry) % 8 == 0, "a lookup entry is whole words");
        a.mov_imm32(R8, static_cast<uint32_t>(sizeof(BytecodeChunk::LookupCacheEntry)));
        a.imul64(RDX, R8);
        a.cmp(RCX, RDX);
        a.jcc(CC_B, lookup_call);
        a.mov_store(L(kLookup), RAX);
        a.jmp(have_lookup);
        a.bind(lookup_call);
    }
    a.mov(abi::A0, R12);
    a.mov(abi::A1, R15);
    a.call_abs(reinterpret_cast<const void*>(&compiled_call_lookup));
    a.mov_store(L(kLookup), RAX);
    a.jmp(have_lookup);
    a.bind(static_lookup);
    a.mov_load(RAX, D(offsetof(DC, lookup)));
    a.mov_store(L(kLookup), RAX);
    a.bind(have_lookup);

    // ---- nothing declines past here ----
    // The registers: `this`, the alignment word, undefined up to the frame's size, then the arguments.
    a.mov_imm64(RAX, arena_addr);
    a.mov_load(R8, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, top))));
    a.mov_load32(R9, D(offsetof(DC, words)));
    a.mov_store(mem(R8, 0), R13);
    a.mov_imm64(RCX, kUndefinedBits);
    a.mov_store(mem(R8, 8), RCX);
    a.lea(RDI, mem(R8, 16));
    a.mov(RCX, R9);
    a.sub32_imm(RCX, 2);
    a.jcc(CC_E, filled);
#if defined(QUANTA_JIT_ARCH_A64)
    a.mov_imm64(RDX, kUndefinedBits);
    a.bind(fill_loop);
    for (int32_t w = 0; w < 32; w += 8) a.mov_store(mem(RDI, w), RDX);
#else
    a.mov_imm64(RDX, reinterpret_cast<uint64_t>(&g_undefined_pair[0]));
    a.movups_load(XMM0, mem(RDX, 0));
    a.bind(fill_loop);
    a.movups_store(mem(RDI, 0), XMM0);
    a.movups_store(mem(RDI, 16), XMM0);
#endif
    a.add_imm(RDI, 32);
    a.sub32_imm(RCX, 4);
    a.jcc(CC_G, fill_loop);
    a.bind(filled);
    a.mov_load32(RDX, mem(R14, 8 * opt::kCallFnMetaSlot));
    a.and32_imm(RDX, 0x0F);             // argc
    a.mov_load32(RCX, D(offsetof(DC, nparams)));
    a.cmp32(RDX, RCX);
    a.cmov(CC_B, RCX, RDX);
    a.lea(RDI, mem(R8, 16));
    a.mov(RSI, R14);
    a.test32(RCX, RCX);
    a.jcc(CC_E, args_done);
    a.bind(args_loop);
    a.mov_load(RAX, mem(RSI, 0));
    a.mov_store(mem(RDI, 0), RAX);
    a.add_imm(RSI, 8);
    a.add_imm(RDI, 8);
    a.sub32_imm(RCX, 1);
    a.jcc(CC_NE, args_loop);
    a.bind(args_done);
    // The arena's top and the slot.
    a.mov_imm64(RAX, arena_addr);
    a.mov(RCX, R9);
    a.shl_imm(RCX, 3);
    a.add(RCX, R8);
    a.mov_store(mem(RAX, static_cast<int32_t>(offsetof(InlineArena, top))), RCX);
    a.mov_load32(RBP, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, depth))));
    a.mov_imm64(RCX, sizeof(InlineSlot));
    a.imul64(RCX, RBP);
    a.add32_imm(RBP, 1);
    a.mov_store32(mem(RAX, static_cast<int32_t>(offsetof(InlineArena, depth))), RBP);
    a.mov_load(RBP, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, slots))));
    a.add(RBP, RCX);            // the slot, whose first member is the frame
    // The frame. (The slot's own side stacks and call_info pointer were set when the slot was prepared.)
    auto F = [](size_t off) { return mem(RBP, static_cast<int32_t>(off)); };
    constexpr size_t kCi = offsetof(InlineSlot, call_info);
    a.mov_load(RAX, L(kEnv));
    a.mov_store(F(kCi + offsetof(CallInfo, lexical_environment_)), RAX);
    a.mov_store(F(kCi + offsetof(CallInfo, variable_environment_)), RAX);
    a.mov_store(F(offsetof(Frame, entry_env)), RAX);
    a.mov_store(F(offsetof(Frame, current_lexical_env)), RAX);
    a.mov_store(F(offsetof(Frame, current_variable_env)), RAX);
    a.mov_load(RAX, D(offsetof(DC, code)));
    a.mov_store(F(offsetof(Frame, code)), RAX);
    a.mov_load(RCX, mem(R12, static_cast<int32_t>(JitObjectLayout::function_executable())));
    a.mov_load(RCX, mem(RCX, static_cast<int32_t>(offsetof(FunctionExecutable, bytecode_chunk))));
    a.mov_store(F(offsetof(Frame, chunk)), RCX);
    a.mov_load(RAX, D(offsetof(DC, constants)));
    a.mov_store(F(offsetof(Frame, constants)), RAX);
    a.mov_load(RCX, mem(RBX, static_cast<int32_t>(kOffCtx)));
    a.mov_store(F(offsetof(Frame, ctx)), RCX);
    a.mov_store(F(offsetof(Frame, args)), R14);
    a.mov_load32(RAX, mem(R14, 8 * opt::kCallFnMetaSlot));
    a.and32_imm(RAX, 0x0F);
    a.mov_store(F(offsetof(Frame, args) + sizeof(void*)), RAX);
    a.mov_store(F(offsetof(Frame, owner)), R12);
    a.lea(RAX, mem(R8, 16));
    a.mov_store(F(offsetof(Frame, regs)), RAX);
    a.mov_load(RAX, L(kLookup));
    a.mov_store(F(offsetof(Frame, lookup_cache_data)), RAX);
    a.xor_(RAX, RAX);
    a.mov_store(F(offsetof(Frame, private_feedback_data)), RAX);
    a.mov_store(F(offsetof(Frame, active)), RAX);
    a.mov_store32(F(offsetof(Frame, return_pc)), RAX);
    a.mov_store32(F(offsetof(Frame, pc)), RAX);
    a.mov_store8_imm(F(offsetof(Frame, env_save_top)), 0);
    a.mov_store8_imm(F(offsetof(Frame, this_resolved)), 1);
    a.mov_store8_imm(F(offsetof(Frame, jit_halted)), 0);
    // inline_ok off for a unit's frame, and no rare pop.
    static_assert(offsetof(Frame, env_call) == offsetof(Frame, inline_ok) + 1 && sizeof(Frame) >= offsetof(Frame, inline_ok) + 8, "the frame's flag bytes are stored with one write");
    a.mov_store(F(offsetof(Frame, inline_ok)), RAX);
    a.mov_store(F(offsetof(Frame, this_value)), R13);
    a.mov_imm64(RAX, kUndefinedBits);
    a.mov_store(F(offsetof(Frame, acc)), RAX);
    a.mov_store32(F(offsetof(Frame, value_words)), R9);
    Label no_osr;
    a.cmp8_mem_imm(D(offsetof(DC, osr_one)), 0);
    a.jcc(CC_E, no_osr);
    a.mov_store32_imm(F(offsetof(Frame, osr_budget)), 1);
    a.bind(no_osr);
    a.mov_store(F(offsetof(Frame, caller)), RBX);
    a.mov_load(RAX, mem(RBX, static_cast<int32_t>(offsetof(Frame, base))));
    a.test(RAX, RAX);
    a.cmov(CC_E, RAX, RBX);
    a.mov_store(F(offsetof(Frame, base)), RAX);
    a.mov_store(mem(RAX, static_cast<int32_t>(offsetof(Frame, active))), RBP);
    // The call stack's entry.
    a.mov_imm64(RAX, cs_addr);
    a.mov_load(RCX, mem(RAX, static_cast<int32_t>(JitCallLayout::stack_depth())));
    a.mov_load(RDX, mem(RAX, static_cast<int32_t>(JitCallLayout::stack_frames())));
    a.mov(R8, RCX);
    a.shl_imm(R8, 4);
    a.add(RDX, R8);
    a.mov_load(R8, mem(RBX, static_cast<int32_t>(kOffCtx)));
    a.mov_load(R8, mem(R8, static_cast<int32_t>(JitCallLayout::ctx_filename())));
    a.mov_store(mem(RDX, 0), R8);
    a.mov_store(mem(RDX, 8), R12);
    a.add_imm(RCX, 1);
    a.mov_store(mem(RAX, static_cast<int32_t>(JitCallLayout::stack_depth())), RCX);
    // Where a stack trace names the call, and the unit's own count of runs.
    a.mov_load32(RAX, mem(R14, 8 * opt::kCallFnMetaSlot));
    a.shr_imm(RAX, 8);
    a.mov_store32(mem(RBX, static_cast<int32_t>(offsetof(Frame, instr_pc))), RAX);
    a.mov_load(RCX, D(offsetof(DC, rt)));
    a.mov_store(L(kRt), RCX);
    a.mov_load32(RAX, D(offsetof(DC, ix)));
    a.mov_store(L(kIx), RAX);
    a.mov_load(RAX, mem(RCX, static_cast<int32_t>(offsetof(JitRt, opt_runs))));
    a.add_imm(RAX, 1);
    a.mov_store(mem(RCX, static_cast<int32_t>(offsetof(JitRt, opt_runs))), RAX);
    Label no_env;
    a.cmp8_mem_imm(D(offsetof(DC, env)), 0);
    a.jcc(CC_E, no_env);
    a.mov(abi::A0, RBP);
    a.mov(abi::A1, R12);
    a.mov(abi::A2, R15);
    a.call_abs(reinterpret_cast<const void*>(&compiled_env_enter));
    a.bind(no_env);
    a.mov_load(abi::A2, D(offsetof(DC, target)));
    a.mov_load(RAX, D(offsetof(DC, entry)));
    a.mov(abi::A0, RBP);
    a.mov_load(abi::A1, L(kRt));
    a.call_reg(RAX);

    a.test(RAX, RAX);                   // kStatusFinished
    a.jcc(CC_NE, slow);
    a.cmp8_mem_imm(mem(RBP, static_cast<int32_t>(offsetof(Frame, rare_pop))), 0);
    a.jcc(CC_NE, slow);
    a.mov_load(RAX, F(offsetof(Frame, acc)));
    a.mov_store(L(kResult), RAX);
    a.mov_load(RCX, F(offsetof(Frame, caller)));
    a.mov_load(RDX, F(offsetof(Frame, base)));
    a.xor_(RAX, RAX);
    a.cmp(RCX, RDX);
    a.cmov(CC_NE, RAX, RCX);
    a.mov_store(mem(RDX, static_cast<int32_t>(offsetof(Frame, active))), RAX);
    a.mov_imm64(RAX, arena_addr);
    a.mov_load32(RCX, F(offsetof(Frame, value_words)));
    a.shl_imm(RCX, 3);
    a.mov_load(RDX, mem(RAX, static_cast<int32_t>(offsetof(InlineArena, top))));
    a.sub(RDX, RCX);
    a.mov_store(mem(RAX, static_cast<int32_t>(offsetof(InlineArena, top))), RDX);
    a.sub32_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(InlineArena, depth))), 1);
    a.mov_imm64(RAX, cs_addr);
    a.sub32_mem_imm(mem(RAX, static_cast<int32_t>(JitCallLayout::stack_depth())), 1);
    a.mov_load(RCX, F(offsetof(Frame, ctx)));
    a.test8_mem_imm(mem(RCX, static_cast<int32_t>(g_cfg.exc_off)), g_cfg.exc_mask);
    a.jcc(CC_NE, threw);
    a.mov_imm64(RAX, reinterpret_cast<uint64_t>(&t_compiled_poll));
    a.sub32_mem_imm(mem(RAX, 0), 1);
    a.jcc(CC_G, no_poll);
    a.call_abs(reinterpret_cast<const void*>(&compiled_call_poll));
    a.bind(no_poll);
    a.mov_load(RAX, L(kResult));
    a.cmp_imm(RAX, -3);                 // (helper_call_fn's sentinels are no Value)
    a.jcc(CC_B, done);
    a.mov_imm64(RAX, ~0ull - 3);
    a.bind(done);
#if defined(QUANTA_JIT_ARCH_A64)
    a.mov(abi::A0, RAX);        // (the C result register)
#endif
    restore();
    a.ret();

    a.bind(threw);
    a.mov_imm64(RAX, kUndefinedBits);
    a.mov_store(mem(RBX, static_cast<int32_t>(kOffAcc)), RAX);
    a.mov_imm64(RAX, ~0ull);
    a.jmp(done);

    a.bind(slow);
    a.mov(abi::A1, RAX);
    a.mov_load(abi::A2, L(kRt));
    a.mov_load32(abi::A3, L(kIx));
    a.mov(abi::A0, RBP);
    a.call_abs(reinterpret_cast<const void*>(&compiled_call_finish));
    a.jmp(done);

    a.bind(miss);
    a.mov(abi::A0, RBX);
    a.mov(abi::A1, RBP);
    a.mov(abi::A2, R13);
    a.mov(abi::A3, R14);
    restore();
    a.mov_imm64(RAX, reinterpret_cast<uint64_t>(&opt::helper_call_fn));
    a.jmp_reg(RAX);

    if (a.failed()) return nullptr;
    static thread_local void* mem_block = nullptr;
    static thread_local size_t mem_size = 0;
    uint8_t* start = nullptr;
    if (!alloc_exec(a.buf, mem_block, mem_size, start)) return nullptr;
    perfmap::note(start, a.buf.size(), "stub", "compiled_call", nullptr, 0);
    return start;
}

const void* compiled_call_entry() {
    static thread_local const void* entry = nullptr;
    if (UNLIKELY(!entry)) {
        if (!std::getenv("QUANTA_NO_CALL_STUB")) entry = build_compiled_call();
        if (!entry) entry = reinterpret_cast<const void*>(&opt::helper_call_fn);
    }
    return entry;
}

// The cold side of a unit's call whose callee is not its site cache's first way (K::CallFn), shared by every call of the thread's units instead of written out
// at each: the cache's other ways (by code first, then by function), entered directly when one holds the callee; else the call goes to compiled_call_entry()
// with the cache and the call's count, flags and pc in their slots. In: the call's arguments as the helper takes them (A0 the frame, A1 the callee's bits, A2 the
// receiver, A3 the argument area), RAX the site's cache, R11 the call's count, flags and pc. Entered by a call: what it calls returns to the unit.
static const void* build_call_scan() {
    const void* generic = compiled_call_entry();
    if (!generic) return nullptr;
    Assembler a;
    Label generic_l, fn_ways, enter;
    Label chit[JitCallIC::kCodeWays], hit[JitCallIC::kWays];
    const int32_t fn_bits = static_cast<int32_t>(offsetof(JitCallIC, fn_bits));
    const int32_t entries = static_cast<int32_t>(offsetof(JitCallIC, entry));
    a.cmp32_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, any))), 0);
    a.jcc(CC_E, generic_l);
    if (opt::config().code_ways) {
        a.cmp32_mem_imm(mem(RAX, static_cast<int32_t>(offsetof(JitCallIC, code_any))), 0);
        a.jcc(CC_E, fn_ways);
        a.mov(R10, abi::A1);
        a.shr_imm(R10, 48);
        a.cmp32_imm(R10, 0x7FF9);
        a.jcc(CC_NE, generic_l);
        a.mov(R10, abi::A1);
        a.shl_imm(R10, 16);
        a.shr_imm(R10, 16);
        a.mov_load(R10, mem(R10, static_cast<int32_t>(JitObjectLayout::function_executable())));
        a.test(R10, R10);
        a.jcc(CC_E, fn_ways);
        for (int w = 0; w < JitCallIC::kCodeWays; w++) {
            a.cmp_load(R10, mem(RAX, fn_bits + 8 * (JitCallIC::kWays + w)));
            a.jcc(CC_E, chit[w]);
        }
    }
    a.bind(fn_ways);
    for (int w = 1; w < JitCallIC::kWays; w++) {
        a.cmp_load(abi::A1, mem(RAX, fn_bits + 8 * w));
        a.jcc(CC_E, hit[w]);
    }
    a.jmp(generic_l);
    for (int w = 1; w < JitCallIC::kWays; w++) {
        a.bind(hit[w]);
        a.mov_load(RAX, mem(RAX, entries + 8 * w));
        a.jmp(enter);
    }
    if (opt::config().code_ways)
        for (int w = 0; w < JitCallIC::kCodeWays; w++) {
            a.bind(chit[w]);
            a.mov_load(RAX, mem(RAX, entries + 8 * (JitCallIC::kWays + w)));
            a.jmp(enter);
        }
    a.bind(enter);
    a.mov(R10, R11);
    a.shr_imm(R10, 8);
    a.mov_store32(mem(RBX, static_cast<int32_t>(opt::FrameOff::instr_pc)), R10);      // (where a stack trace names the call)
    a.jmp_reg(RAX);
    a.bind(generic_l);
#if !defined(QUANTA_JIT_ARCH_A64) && !defined(QUANTA_JIT_WIN64)
    if (opt::config().mega_calls && opt::config().mega_scan) {
        // A site with more callees than ways: the thunk the helper's front would find for this site and function (g_mega_calls, the thread's own), entered from
        // here as a way's would be. The same questions helper_call_fn asks: the site, the function, the count and `new` bit, no collection since, a thunk that stands.
        Label mega_miss;
        static_assert(sizeof(MegaCall) == 40, "the stub indexes MegaCall by 40 bytes");
        a.mov(R10, RAX);
        a.shr_imm(R10, 4);
        a.mov(R8, abi::A1);
        a.shr_imm(R8, 4);
        a.xor_(R10, R8);
        a.mov(R8, abi::A1);
        a.shr_imm(R8, 13);
        a.xor_(R10, R8);
        a.and_imm(R10, static_cast<int32_t>(kMegaCalls - 1));
        a.lea(R10, mem_idx(R10, R10, 4, 0));                    // x5
        a.mov_imm64(R8, reinterpret_cast<uint64_t>(&g_mega_calls[0]));
        a.lea(R10, mem_idx(R8, R10, 8, 0));                     // the entry: base + index * 40
        a.cmp_load(RAX, mem(R10, static_cast<int32_t>(offsetof(MegaCall, ic))));
        a.jcc(CC_NE, mega_miss);
        a.cmp_load(abi::A1, mem(R10, static_cast<int32_t>(offsetof(MegaCall, fn_bits))));
        a.jcc(CC_NE, mega_miss);
        a.mov(R8, R11);
        a.and_imm(R8, 0x3F);
        a.cmp_load(R8, mem(R10, static_cast<int32_t>(offsetof(MegaCall, shape))));
        a.jcc(CC_NE, mega_miss);
        Label gen_ok;
        if (opt::config().mega_pinned) {
            a.cmp_mem_imm(mem(R10, static_cast<int32_t>(offsetof(MegaCall, gen))), -1);      // kMegaPinned
            a.jcc(CC_E, gen_ok);
        }
        a.mov_imm64(R8, reinterpret_cast<uint64_t>(&Collector::sweep_generation_));
        a.mov_load(R8, mem(R8, 0));
        a.cmp_load(R8, mem(R10, static_cast<int32_t>(offsetof(MegaCall, gen))));
        a.jcc(CC_NE, mega_miss);
        a.bind(gen_ok);
        a.mov_load(R10, mem(R10, static_cast<int32_t>(offsetof(MegaCall, nt))));
        a.cmp8_mem_imm(mem(R10, static_cast<int32_t>(offsetof(NativeThunk, ok))), 1);
        a.jcc(CC_NE, mega_miss);
        a.cmp8_mem_imm(mem(R10, static_cast<int32_t>(offsetof(NativeThunk, building))), 0);
        a.jcc(CC_NE, mega_miss);
        a.cmp8_mem_imm(mem(R10, static_cast<int32_t>(offsetof(NativeThunk, stale))), 0);
        a.jcc(CC_NE, mega_miss);
        a.cmp8_mem_imm(mem(R10, static_cast<int32_t>(offsetof(NativeThunk, closed))), 0);
        a.jcc(CC_NE, mega_miss);
        a.mov_load(R10, mem(R10, static_cast<int32_t>(offsetof(NativeThunk, slim))));
        a.test(R10, R10);
        a.jcc(CC_E, mega_miss);
        a.mov(RAX, R10);
        a.jmp(enter);
        a.bind(mega_miss);
    }
#endif
    a.mov_store(mem(abi::A3, static_cast<int32_t>(8 * opt::kCallFnIcSlot)), RAX);       // (the helper learns which cache it is for)
    a.mov_store(mem(abi::A3, static_cast<int32_t>(8 * opt::kCallFnMetaSlot)), R11);     // (and the call's count of arguments, flags and pc)
    a.mov_imm64(RAX, reinterpret_cast<uint64_t>(generic));
    a.jmp_reg(RAX);
    if (a.failed()) return nullptr;
    static thread_local void* mem_block = nullptr;
    static thread_local size_t mem_size = 0;
    uint8_t* start = nullptr;
    if (!alloc_exec(a.buf, mem_block, mem_size, start)) return nullptr;
    perfmap::note(start, a.buf.size(), "stub", "call_scan", nullptr, 0);
    return start;
}

const void* compiled_call_scan() {
    static thread_local const void* entry = nullptr;
    static thread_local bool tried = false;
    if (UNLIKELY(!tried)) {
        tried = true;
        if (opt::config().shared_call_scan) entry = build_call_scan();
    }
    return entry;
}

// ---- native units (F3) ----
// A function called from a unit without being inlined is given a unit of its own that is entered without a frame of the interpreter's making: the "thunk" is a
// chunk of two instructions, `CallResolved r0(this r1, args r2..)` and `Return`, whose call the tier inlines (the callee is seeded as the site's only target),
// so the unit is the callee's body with the call's arguments as its registers. Whatever the inlined body cannot do, the interpreter does by resuming the thunk.

// What a thunk's compile is made with (and put back after it).
struct ThunkCompileConfig {
    bool inl, sta;
    decltype(opt::config().max_helper_calls) calls;
    ThunkCompileConfig() : inl(opt::config().inl), sta(opt::config().sta_lookup), calls(opt::config().max_helper_calls) {
        opt::config().max_helper_calls = ~0u;      // (the calls out of a thunk's unit go to other thunks' native entries: the limit is for dispatchers that call through the helper)
        opt::config().sta_lookup = true;       // (a callee that assigns a global stays in the thunk's unit: as a step it would refuse the inline, and every call would take the helper's way)
        opt::config().inl = true;       // (the thunk exists to have its callee inlined, whatever the call sites around it were allowed)
    }
    ~ThunkCompileConfig() { opt::config().inl = inl; opt::config().sta_lookup = sta; opt::config().max_helper_calls = calls; }
};

// The callee a thunk's unit is being built for (build_fn) is kept alive by the thunk itself, not only by the compile job: a job the compile thread asks to have
// built again without an inline (kRetry), or one a refused rebuild starts again, is let go before its successor's roots exist, and the builder in between may collect.
inline void native_thunk_hold(NativeThunk& t, Function* fn) {
    if (!fn) return;
    const uint64_t bits = std::bit_cast<uint64_t>(Value(fn));
    for (const Value& h : t.held) if (std::bit_cast<uint64_t>(h) == bits) return;
    t.held.push_back(Value(fn));
}

// A unit made for a thunk becomes its current one.
inline void native_thunk_take(NativeThunk& t, Function* fn, JitCode* jc, JitCode::OptUnit& made, bool rebuild) {
    t.hold_unit(fn, made);
    t.entry = reinterpret_cast<decltype(t.entry)>(made.base + made.native_off);
    t.slim = made.base + made.native_slim_off;
    jc->opt_units.push_back(std::move(made));
    t.ui = static_cast<uint32_t>(jc->opt_units.size() - 1);
    t.ok = true;
    t.big = opt::g_last_thunk_big;
    if (!rebuild) return;
    t.deopts = 0;
    t.stale = false;
    t.rebuilds++;
    g_thunk_rebuilt_total++;
    if (t.cold) { t.cold = false; t.rebuilds--; g_thunk_rebuilt_total--; }
}

inline NativeThunk* native_thunk_make(Frame& caller, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, bool construct) {
    const FunctionExecutable* exe = fn->get_executable().get();
    if (!exe || !exe->bytecode_chunk || argc > opt::kCallFnMaxArgs) return nullptr;
    auto t = std::make_unique<NativeThunk>();
    t->argc = argc;
    auto ch = std::make_unique<BytecodeChunk>();
    // (A construction: the callee in r0, the arguments from r2 as for a call, the result in the accumulator.)
    std::vector<uint8_t> code = construct
        ? std::vector<uint8_t>{static_cast<uint8_t>(Op::Construct), 0, 2, static_cast<uint8_t>(argc), 0, 0, static_cast<uint8_t>(Op::Return)}
        : std::vector<uint8_t>{static_cast<uint8_t>(Op::CallResolved), 0, 1, 2, static_cast<uint8_t>(argc), 0, 0, static_cast<uint8_t>(Op::Return)};
    ch->code = FixedArray<uint8_t>::from(std::move(code));
    ch->register_count = static_cast<uint16_t>(2 + argc);
    ch->parameter_count = static_cast<uint8_t>(2 + argc);
    { std::vector<FeedbackSlot> fv(1); ch->feedback = FixedArray<FeedbackSlot>::from(std::move(fv)); }
    auto& fb = ch->ensure_ic_feedback();
    BytecodeChunk::IcFeedback::CallSite cs;
    cs.pc = 0;
    cs.n = 1;
    cs.fns[0] = fn;
    cs.ids[0] = exe;
    fb.call_sites.push_back(cs);
    // What the unit is built against: the registers the thunk would have at its call.
    Value bank[2 + opt::kCallFnMaxArgs];
    bank[0] = Value(fn);
    bank[1] = this_value;
    for (uint32_t i = 0; i < argc; i++) bank[2 + i] = argv[i];
    Frame peek{nullptr, nullptr, std::span<const Value>(), nullptr, true, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, Value(), Value(), 0, 0, 0, true};
    peek.chunk = ch.get();
    peek.ctx = caller.ctx;
    peek.regs = bank;
    peek.code = ch->code.data();
    peek.constants = ch->constants.data();
    peek.this_value = this_value;
    // The template of the frames the native entry makes.
    t->tmpl.reset(new Frame{
        nullptr, nullptr, std::span<const Value>(), nullptr, true, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, Value(), Value(), 0, 0, 0, true});
    t->tmpl->chunk = ch.get();
    t->tmpl->code = ch->code.data();
    t->tmpl->constants = ch->constants.data();
    t->tmpl->lookup_cache_data = ch->lookup_cache.data();
    t->tmpl->osr_budget = INT32_MAX;
    t->tmpl->inline_ok = false;
    t->tmpl->this_value = Value();
    JitCode::OptUnit made;
    JitCode* jc = opt::ensure_jitcode(*ch);
    opt::Emitter::NativeInfo ninfo;
    ninfo.tmpl = t->tmpl.get();
    ninfo.rt = made.rt.get();
    ninfo.argc = argc;
    ninfo.nregs = 2 + argc;
    bool compiled = false;
    {
        ThunkCompileConfig cfg;
        if (opt::concurrent_compiles()) {
            if (opt::compile_submit(*ch, 0, &peek, &ninfo)) { t->building = true; t->build_rebuild = false; t->build_fn = fn; native_thunk_hold(*t, fn); }
        } else {
            compiled = opt::compile(*ch, 0, &peek, made, &ninfo);
        }
    }
    if (opt::config().log) std::fprintf(stderr, "[native] thunk for \"%s\" argc %u: %s\n", fn->get_name().c_str(), argc, t->building ? "handed to the compile thread" : compiled ? "compiled" : "refused");
    if (compiled && made.native_off) {
        t->hold_unit(fn, made);

        t->entry = reinterpret_cast<decltype(t->entry)>(made.base + made.native_off);
        t->slim = made.base + made.native_slim_off;
        jc->opt_units.push_back(std::move(made));
        t->ui = static_cast<uint32_t>(jc->opt_units.size() - 1);
        g_opt_codes[jc] = ch.get();
        t->ok = true;
        t->big = opt::g_last_thunk_big;
    }
    const BytecodeChunk* chp = ch.get();
    t->chunk = std::move(ch);
    NativeThunk* raw = t.release();
    g_native_by_chunk[chp] = raw;
    return raw;
}

// The unit of a thunk again, built from the same chunk (what the failed guards taught is in the chunk's Avoid entry, and the compile reads it).
inline bool native_thunk_rebuild(Frame& caller, NativeThunk& t, Function* fn, const Value& this_value, const Value* argv, uint32_t argc) {
    BytecodeChunk& ch = *t.chunk;
    Value bank[2 + opt::kCallFnMaxArgs];
    bank[0] = Value(fn);
    bank[1] = this_value;
    for (uint32_t i = 0; i < argc && i < opt::kCallFnMaxArgs; i++) bank[2 + i] = argv[i];
    Frame peek{nullptr, nullptr, std::span<const Value>(), nullptr, true, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, Value(), Value(), 0, 0, 0, true};
    peek.chunk = &ch;
    peek.ctx = caller.ctx;
    peek.regs = bank;
    peek.code = ch.code.data();
    peek.constants = ch.constants.data();
    peek.this_value = this_value;
    // The call site it is for is the one it was made for, with the callee the call has now.
    if (ch.ic_feedback && !ch.ic_feedback->call_sites.empty()) {
        auto& cs = ch.ic_feedback->call_sites[0];
        cs.fns[0] = fn;
        cs.ids[0] = fn->get_executable().get();
    }
    JitCode::OptUnit made;
    JitCode* jc = opt::ensure_jitcode(ch);
    opt::Emitter::NativeInfo ninfo;
    ninfo.tmpl = t.tmpl.get();
    ninfo.rt = made.rt.get();
    ninfo.argc = t.argc;
    ninfo.nregs = 2 + t.argc;
    ThunkCompileConfig cfg;
    if (opt::concurrent_compiles()) {
        // (the stale unit's calls go the helper's way until the new one is taken: native_thunk_poll)
        if (!opt::compile_submit(ch, 0, &peek, &ninfo)) return false;
        t.building = true;
        t.build_rebuild = true;
        t.build_fn = fn;
        native_thunk_hold(t, fn);
        return true;
    }
    bool compiled = opt::compile(ch, 0, &peek, made, &ninfo);
    if (!compiled) {
        // An instruction that the interpreter's generic operations cannot do for it (the callee would need a step) stays as the feedback now says: the unit is built without what was
        // made generic.
        auto& av = opt::deopt_feedback(ch);
        if (!av.generic_in.empty()) {
            av.no_generic.insert(av.generic_in.begin(), av.generic_in.end());
            av.generic_in.clear();
            made = JitCode::OptUnit();
            ninfo.rt = made.rt.get();
            compiled = opt::compile(ch, 0, &peek, made, &ninfo);
        }
    }
    if (opt::config().log) std::fprintf(stderr, "[native] thunk for \"%s\" rebuilt (%u): %s\n", fn->get_name().c_str(), static_cast<unsigned>(t.rebuilds) + 1, compiled ? "compiled" : "refused");
    if (!compiled || !made.native_off) return false;
    native_thunk_take(t, fn, jc, made, true);
    return true;
}

// The compile of a thunk's unit that the compile thread was given, taken if it is done (with the call now made as the peek a build started again would need).
inline void native_thunk_poll(Frame& caller, NativeThunk& t, const Value& this_value, const Value* argv, uint32_t argc) {
    BytecodeChunk& ch = *t.chunk;
    if (opt::compile_running(ch, 0, true)) return;     // (still building: nothing to set up a take for)
    Value bank[2 + opt::kCallFnMaxArgs];
    bank[0] = Value(t.build_fn);
    bank[1] = this_value;
    for (uint32_t i = 0; i < argc && i < opt::kCallFnMaxArgs; i++) bank[2 + i] = argv[i];
    Frame peek{nullptr, nullptr, std::span<const Value>(), nullptr, true, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, Value(), Value(), 0, 0, 0, true};
    peek.chunk = &ch;
    peek.ctx = caller.ctx;
    peek.regs = bank;
    peek.code = ch.code.data();
    peek.constants = ch.constants.data();
    peek.this_value = this_value;
    opt::Emitter::NativeInfo ninfo;
    ninfo.tmpl = t.tmpl.get();
    ninfo.argc = t.argc;
    ninfo.nregs = 2 + t.argc;
    JitCode::OptUnit made;
    ThunkCompileConfig cfg;
    const int r = opt::compile_poll(ch, 0, true, &peek, made, &ninfo);
    if (r == 0 || r == 3) return;
    t.building = false;
    Function* fn = t.build_fn;
    t.build_fn = nullptr;
    const bool rebuild = t.build_rebuild;
    if (r == 1 && made.native_off) {
        JitCode* jc = opt::ensure_jitcode(ch);
        if (opt::config().log) std::fprintf(stderr, "[native] thunk for \"%s\" %s: compiled\n", fn->get_name().c_str(), rebuild ? "rebuilt" : "made");
        native_thunk_take(t, fn, jc, made, rebuild);
        if (!rebuild) g_opt_codes[jc] = &ch;
        return;
    }
    if (rebuild) {
        // As native_thunk_rebuild does: an instruction the interpreter's generic operations cannot do for it is built as the feedback now says.
        auto& av = opt::deopt_feedback(ch);
        if (r == 2 && !av.generic_in.empty()) {
            av.no_generic.insert(av.generic_in.begin(), av.generic_in.end());
            av.generic_in.clear();
            if (opt::compile_submit(ch, 0, &peek, &ninfo)) { t.building = true; t.build_fn = fn; native_thunk_hold(t, fn); return; }
        }
    }
    if (opt::config().log) std::fprintf(stderr, "[native] thunk for \"%s\" %s: refused\n", fn ? fn->get_name().c_str() : "?", rebuild ? "rebuilt" : "made");
    t.closed = true;        // (as a refused make or rebuild: the callee is the helper's from now on)
}

#endif


// What is left of a call made through a thunk's native entry when its unit did not simply finish: the frame is complete (the entry made all of it), so the
// unit's exit is handled as the one of a frame in the arena is (the guard learned from, the frames of an inlined chain rebuilt), and the interpreter finishes what
// is left, nested. The value (or helper_call_fn's sentinels) is what the native caller gets; the frame is unlinked here.
// The fields of the frame of a native entry that it did not store (the entry stores what generated code and its helpers read).
inline void native_frame_complete(Frame* f) {
    static thread_local Environment* dummy_saves[64];
    static thread_local Environment* dummy_resolved[8];
    const BytecodeChunk& chunk = *f->chunk;
    Environment* env = f->ctx->get_lexical_environment();
    f->owner = nullptr;
    f->args = std::span<const Value>(f->regs + 2, chunk.parameter_count >= 2 ? chunk.parameter_count - 2 : 0);      // (the arguments are the bank's after the callee and the receiver)
    f->env_saves = dummy_saves;
    f->resolved_envs = dummy_resolved;
    f->lookup_cache_data = chunk.lookup_cache.data();
    f->private_feedback_data = nullptr;
    f->code = chunk.code.data();
    f->constants = chunk.constants.data();
    f->entry_env = env;
    f->this_value = Value();
    f->env_save_top = 0;
    f->this_resolved = true;
    f->current_lexical_env = env;
    f->current_variable_env = env;
    f->jit_halted = false;
    f->osr_budget = INT32_MAX;
    f->return_pc = 0;
    f->value_words = 0;
    f->inline_ok = true;        // (what an arena frame's is once its unit has stopped running: the interpreter may start stackless calls from it)
    f->env_call = false;
    f->construct_call = false;
    f->rare_pop = false;
}

inline QUANTA_JIT_ABI uint64_t native_exit(Frame* f, uint64_t status, JitRt* exit_rt) noexcept {
    constexpr uint64_t kThrew = ~0ull, kRethrow = ~0ull - 1, kNotFn = ~0ull - 2;
    native_frame_complete(f);
    NativeThunk* nt = nullptr;
    {
        auto it = g_native_by_chunk.find(f->chunk);
        if (it != g_native_by_chunk.end()) nt = it->second;
    }
    uint32_t nui = nt ? nt->ui : 0;
    if (nt) {
        // The unit this activation is of (not necessarily the current one).
        JitCode* j = f->chunk->jit.get();
        for (uint32_t k = 0; k < j->opt_units.size(); k++) if (j->opt_units[k].rt.get() == exit_rt) { nui = k; break; }
    }
    if (opt::config().log) { JitCode* j = f->chunk->jit.get(); JitRt* r = j->opt_units[nui].rt.get(); std::fprintf(stderr, "[native] exit status %lu last_deopt %u func %d pc %u\n", (unsigned long)status, r->last_deopt, r->last_deopt < j->opt_units[nui].inl_states.size() ? j->opt_units[nui].inl_states[r->last_deopt].func : -9, f->pc); }
    Frame* cf = f;
    BytecodeChunk& chunk = const_cast<BytecodeChunk&>(*f->chunk);
    Context& ctx = *f->ctx;
    Value result;
    bool rethrow = false;
    try {
        JitCode* jc = chunk.jit.get();
        JitRt* rt = jc->opt_units[nui].rt.get();
        const int r = opt_unit_exit(*cf, chunk, jc, static_cast<long>(nui), 0, rt, status);
        // The guard that failed taught the chunk something: the unit is dead (opt_unit_exit emptied its entries), or fails too often: it is built again, from what was learned.
        if (nt && !nt->stale && nui == nt->ui && (status == opt::kStatusDeopt || status == opt::kStatusResume) &&
            (jc->opt_units[nui].entries.empty() || ++nt->deopts > 24)) {
            nt->ok = false;
            nt->stale = true;
            nt->runs_before_stale = rt->native_runs;
            for (auto& [ic, w] : nt->ics) { ic->fn_bits[w] = 0; ic->entry[w] = nullptr; }
            nt->ics.clear();
            if (nt->rebuilds >= g_thunk_rebuild_limit) nt->closed = true;
            // (A big unit that went wrong again, rebuilt, before it had run much is not built a third time: its calls cost little beside its body, and its compile costs as
            // much as the function's own. The first build's failures are mostly the warm-up's: only one that failed at once is given up on.)
            if (nt->big && rt->native_runs < (nt->rebuilds >= 1 ? g_thunk_big_min_runs : g_thunk_big_first_runs)) nt->closed = true;
            if (opt::config().log) std::fprintf(stderr, "[native] thunk stale \"%s\" (rebuilds so far %u, runs %u)\n", nt->chunk->ic_feedback->call_sites[0].fns[0]->get_name().c_str(), static_cast<unsigned>(nt->rebuilds), static_cast<unsigned>(rt->native_runs));
        }
        if (r == 1) {
            result = cf->acc;
        } else {
            Frame* t = cf;
            if (r == 3) t = g_osr_target;
            else if (r == 0) { cf->pc = 0; cf->code = chunk.code.data(); t = cf; }
            if (opt::config().log) std::fprintf(stderr, "[native] resume r=%d t=%p chunk=%p pc=%u code=%p consts=%p op=%u regs=%p\n", r, (void*)t, (const void*)t->chunk, t->pc, (const void*)t->code, (const void*)t->constants, t->code ? t->code[t->pc] : 999u, (void*)t->regs);
            Frame* const saved_caller = cf->caller;
            cf->caller = nullptr;
            try {
                result = run_entered_frame(*cf, t);
            } catch (...) {
                cf->caller = saved_caller;
                throw;
            }
            cf->caller = saved_caller;
        }
    } catch (...) {
        g_pending_exc = std::current_exception();
        rethrow = true;
        // The frames the interpreter had running above this one (an exception does not pop them: the run loop of the activation does that, and none owns this frame).
        while (cf->base->active && cf->base->active != cf) inline_frame_pop(*cf->base->active);
    }
    cf->active = nullptr;
    if (rethrow) return kRethrow;
    if (__builtin_expect(ctx.has_exception(), 0)) { cf->acc = Value(); return kThrew; }
    const uint64_t bits = std::bit_cast<uint64_t>(result);
    return bits >= kNotFn ? kNotFn - 1 : bits;
}

// ---- function-entry units ----
// A function that has run hot -- not only its loops -- gets a unit of its own, entered at its first instruction.
// Calls count themselves (opt_note_call, from the stackless call path and the base-frame path); at kEntryArmAt
// the chunk is armed: its call sites start recording what they call, and frames start from a copy of the bytes
// whose first instruction is the entry stop (h_OptEntry). The stop counts kEntryCompileAt more calls -- the
// profile -- and then offers the frame to the tier like a loop's back edge does.
// The calls a unit does not inline run through a step, on the native stack; a deep chain of them stays with the interpreter.

#ifdef QUANTA_OPT_BACKEND
// The count after one more call: a call of a big function counts for more than one (it is that much more of the interpreter's time, as a back edge counts
// for its loop), so that a function called a few hundred times rather than thousands, a compression routine of 6 KB of bytecode, still gets a body of its own.
inline uint16_t entry_call_weight(const BytecodeChunk& chunk, uint16_t calls) {
    const uint32_t div = opt::config().entry_div;
    const uint32_t w = 1 + (div ? static_cast<uint32_t>(chunk.code.size()) / div : 0);
    return static_cast<uint16_t>(std::min<uint32_t>(calls + w, 0xFFFF));
}
void opt_note_call(const BytecodeChunk& chunk, Frame& callee) {
    if (chunk.opt_entry == 2) return;
    if (g_opt_hold > 0) return;  // (not counted, not entered: see g_opt_hold)
    if (chunk.opt_entry == 0) {
        if ((chunk.opt_calls = entry_call_weight(chunk, chunk.opt_calls)) < opt::config().entry_arm_at) return;
        init_once();
        if (!g_cfg.opt || !opt::config().enabled || !opt::config().entry || chunk.code.size() == 0 ||
            chunk.code.size() > opt::config().max_insns * 8u) {
            chunk.opt_entry = 2;
            if (opt::config().log) std::fprintf(stderr, "[opt] not armed chunk %p (%zu bytes): %s\n", static_cast<const void*>(&chunk), chunk.code.size(), chunk.code.size() > opt::config().max_insns * 8u ? "too big" : "tier off");
            if (!chunk_has_loop(chunk)) chunk.inline_state &= ~kInlineHasOpt;
            return;
        }
        const size_t n = chunk.code.size();
        auto& entry_code = const_cast<BytecodeChunk&>(chunk).ensure_ic_feedback().entry_code;
        entry_code.reset(new uint8_t[n]);
        std::memcpy(entry_code.get(), chunk.code.data(), n);
        entry_code[0] = kOptEntryOp;
        chunk.opt_entry = 1;
        chunk.opt_calls = 0;
        if (opt::config().log) std::fprintf(stderr, "[opt] armed chunk %p (%zu bytes)\n", static_cast<const void*>(&chunk), n);
        if (opt::has_calls(chunk)) chunk.inline_state |= kInlineRecordCalls;
        if (opt::config().log) std::fprintf(stderr, "[opt]   has_calls=%d verdict now %u\n", opt::has_calls(chunk), chunk.inline_state);
    }
    callee.code = chunk.ic_feedback->entry_code.get();
}

// The chunk has settled: no more profiling, and nothing left to watch for in a function without loops.
static void opt_entry_settled(const BytecodeChunk& chunk, uint8_t state) {
    chunk.opt_entry = state;
    chunk.inline_state &= ~kInlineRecordCalls;
    if (state == 2 && !chunk_has_loop(chunk)) chunk.inline_state &= ~kInlineHasOpt;
}

// A unit has called this chunk through the interpreter. If the tier turned it down only for being short, it gets another
// look: from a unit the call is a nested interpreter loop, which a body of its own would avoid.
void note_unit_callee(const BytecodeChunk& chunk) {
    chunk.unit_callee = true;
    if (!opt::config().small_callee || !chunk.entry_too_small || chunk.opt_entry != 2) return;
    opt_refused().erase({&chunk, 0});
    chunk.opt_entry = 0;
    chunk.opt_calls = 0;
    chunk.inline_state |= kInlineHasOpt;
}

int opt_fn_enter(Frame& f) {
    const BytecodeChunk& chunk = *f.chunk;
    if (chunk.opt_entry == 3) {
        if (!entry_depth_ok()) return 0;
        const int r = opt_osr(f, 0, f.acc);
        if (r == 0 && opt_refused().count({&chunk, 0})) { opt_entry_settled(chunk, 2); return r; }
        // The unit this chunk was entered by is gone (thrown away after its guards failed, or reclaimed) and none was entered now: the chunk goes back to counting
        // its calls, which costs a call next to nothing, instead of asking the tier at every call until a new unit is made (a compiler's run of a few hundred
        // such functions spent more on the asking than on the calls).
        if (r != 1 && r != 3 && opt::config().entry_rearm) {
            bool live = false;
            if (JitCode* jc = chunk.jit.get())
                for (auto& u : jc->opt_units) { for (auto& e : u.entries) if (e.first == 0) { live = true; break; } if (live) break; }
            if (!live) { chunk.opt_entry = 1; chunk.opt_calls = 0; }
        }
        return r;
    }
    if (chunk.opt_entry != 1) return 0;
    if (chunk.opt_calls < opt::config().entry_compile_at) { chunk.opt_calls = entry_call_weight(chunk, chunk.opt_calls); return 0; }
    if (opt_refused().count({&chunk, 0})) { opt_entry_settled(chunk, 2); return 0; }
    if (!entry_depth_ok()) return 0;
    const int r = opt_osr(f, 0, f.acc);
    if (JitCode* jc = chunk.jit.get()) {
        for (auto& u : jc->opt_units)
            for (auto& e : u.entries) if (e.first == 0) { opt_entry_settled(chunk, 3); return r; }
    }
    if (opt_refused().count({&chunk, 0})) opt_entry_settled(chunk, 2);
    return r;
}
#else
void opt_note_call(const BytecodeChunk& chunk, Frame&) { chunk.opt_entry = 2; }
int opt_fn_enter(Frame&) { return 0; }
#endif

int osr(Frame& f, uint32_t target, const Value& acc) {
    // One offer per activation unless it is taken: if compiling is refused, asking again
    // at every back edge would cost more than the loop saves.
    // Returns 0 declined, 1 the generated code finished the activation (its value in Frame::acc), 2 the generated code left the rest to the interpreter (Frame::pc and
    // Frame::acc say where): the caller carries on in its own dispatch loop, so a loop that keeps leaving generated code does not nest one interpreter loop in another
    // at every iteration.
    const BytecodeChunk& chunk = *f.chunk;
    if (__builtin_expect(opt::config().dump, 0) && f.base == nullptr) opt::dump_chunk(chunk, target);
    if (chunk.jit_state == 2) return 0;
    if (chunk.jit_state != 1) {
        init_once();
        if (!g_cfg.enabled) { chunk.jit_state = 2; return 0; }
        compile_chunk(chunk);
        if (chunk.jit_state != 1) return 0;
    }
    JitCode* jc = chunk.jit.get();
    if (jc->owner_thread != &g_thread_marker || target >= jc->code_size || jc->native_off[target] == 0) return 0;
    if (jc->disabled || !jc->entry || (((++jc->entries) & 1023) == 0 && tally(jc))) return 0;
    f.pc = target;
    f.acc = acc;
    // From here the generated code drives this activation, and its steps must not start
    // stackless calls (see "Stackless calls" in Interpreter.cpp).
    f.inline_ok = false;
    const uint64_t status = jc->entry(&f, jc, jc->rt.base + jc->native_off[target]);
    if (status == kExitFinished) return 1;
    if (status == kExitRethrow) {
        rethrow_pending_exception();
        return 1;
    }
    return 2;
}

}  // namespace jit

void opt_note_call(const BytecodeChunk& chunk, Frame& callee) { jit::opt_note_call(chunk, callee); }
int opt_fn_enter(Frame& f) { return jit::opt_fn_enter(f); }

int osr_try(Frame& f, uint32_t target_pc, const Value& acc) {
#ifdef QUANTA_OPT_BACKEND
    // (Held back: the loop goes on in the interpreter and is offered again after a while, to the tier that would have had it. The baseline JIT is not asked in its
    // place: a loop it took would not be offered to the optimizing tier after.)
    if (g_opt_hold > 0 && jit::g_cfg.opt && jit::opt::config().enabled) { f.osr_budget = g_osr_budget_init; return 0; }
    if (jit::g_cfg.opt && jit::opt::config().enabled) {
        Collector::clean_dead_stack();      // (before the frame that will stand under the loop is made: it has slots it does not write either)
        const int r = jit::opt_osr(f, target_pc, acc);
        if (r == 1) return 1;
        if (r == 2) { f.osr_budget = g_osr_budget_init; return 2; }
        if (r == 3) { f.osr_budget = g_osr_budget_init; return 3; }
        // Turned down for the code budget only: asked again later. A loop that runs for seconds in one activation has no other chance.
        if (r == 0 && jit::opt::g_budget_pending) { jit::opt::g_budget_pending = false; f.osr_budget = g_osr_budget_init * 16; return 0; }
        // Its compile is running on the compile thread: offered again soon, the interpreter running the loop until then.
        if (r == 0 && jit::opt::g_compile_pending) { jit::opt::g_compile_pending = false; f.osr_budget = g_osr_budget_init; return 0; }
    }
#endif
    if (const int r = jit::osr(f, target_pc, acc)) {
        if (r == 2) f.osr_budget = g_osr_budget_init;       // (the interpreter goes on from here; the loop is offered again after a while)
        return r;
    }
    // Declined: the offer is made once per activation. Leaving the budget below
    // zero would make every later back edge of this loop pay for another call
    // that gets the same answer. A stackless frame outlives its activation (the slot is reused by
    // the next call at that depth), so it asks again after a long while rather than never.
    f.osr_budget = f.base != nullptr && g_stackless_osr_budget != INT32_MAX ? (1 << 20) : INT32_MAX;
    return 0;
}

#endif  // QUANTA_JIT_ENABLED
