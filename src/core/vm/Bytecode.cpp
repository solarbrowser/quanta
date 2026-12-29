/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/gc/Collector.h"
#include "quanta/core/vm/Bytecode.h"
#include "JitLayout.h"
#include "quanta/parser/AST.h"
#include "quanta/core/gc/Visitor.h"
#include "quanta/parser/FunctionExecutable.h"
#include "quanta/parser/ScriptUnit.h"
#include <sstream>
#include <cstdio>
#include <cstdlib>

namespace Quanta {

// closures and ast_nodes are deliberately two vectors, not one: closures
// carries prebuilt ClosureTemplates, while ast_nodes holds the nodes
// Op::DefineClass reads as a description of itself.
#if defined(__GLIBCXX__)
// 128 plus the position table (a FixedArray: pointer and count) plus the
// baseline JIT's code pointer and its two small counters, plus the sixteen bytes
// that say whether the function is a bare `return <constant | this | this.name>`,
// plus the stackless-call verdict (padded to a word).
static_assert(sizeof(BytecodeChunk) == 192);
#else
static_assert(sizeof(BytecodeChunk) <= 192);
#endif

BytecodeChunk::BytecodeChunk() = default;
// A build of the optimizing tier running on its own thread reads the chunks of the code it compiles (their bytecode, feedback and environment plans): one that
// is going away -- a script's top-level code once it has run, an executable the collector frees, everything at the end -- waits for it to end. (Nothing to
// wait for in the common case: an atomic load. The collector's own entry waits the same way, so a chunk freed by a sweep never waits here.)
BytecodeChunk::~BytecodeChunk() {
    if (Collector::quiesce_hook_) Collector::quiesce_hook_();
    jit_forget_chunk(this);
}

std::vector<ClosureTemplate>& BytecodeChunk::ensure_closures() {
    if (!closures) closures = std::make_unique<std::vector<ClosureTemplate>>();
    return *closures;
}

bool BytecodeChunk::shares_caller_context() const {
    if (needs_own_context) return false;
    if (!closures) return true;
    for (const ClosureTemplate& tpl : *closures) {
        if (tpl.needs_own_context()) return false;
    }
    return true;
}

const FeedbackBody FeedbackSlot::kEmpty;

void BytecodeChunk::drop_feedback() const {
    // The baseline JIT's caches hold cells of their own (a prototype, a holder, a
    // cached value) and are keyed by their addresses. They outlive the realm that
    // learned them exactly as the interpreter's feedback does, and a realm created
    // later can be handed the same addresses: a stale entry would then hit and
    // return the old realm's object. Forgetting them is what keeps the two in step.
    if (jit) jit_forget_cells(jit.get());
    for (const auto& slot : feedback) const_cast<FeedbackSlot&>(slot).reset();
    // An entry keeps its environment alive, and through it the realm's closures.
    for (const auto& e : lookup_cache) const_cast<LookupCacheEntry&>(e) = LookupCacheEntry{};
    if (ic_feedback) {
        for (auto& kfb : ic_feedback->keyed_feedback) kfb.reset();
        for (auto& t : ic_feedback->literal_templates) { t.shape = nullptr; t.runs = 0; t.refused = false; }
        // The functions a call site has seen are cells of the realm that ran it; left in place they keep that
        // realm's closures, its global object and everything the host stored there alive past its teardown.
        for (auto& cs : ic_feedback->call_sites) {
            cs.n = 0;
            for (auto& fn : cs.fns) fn = nullptr;
            for (auto& id : cs.ids) id = nullptr;
        }
    }
}

ClosureTemplate closure_template_for(const ASTNode* literal);

bool BytecodeChunk::copyable() const {
    for (const Value& c : constants) {
        if (c.is_object() || c.is_function()) return false;
    }
    if (closures) {
        for (const ClosureTemplate& t : *closures) {
            if (t.remake == ClosureTemplate::Remake::None) return false;
        }
    }
    if (side_tables && !side_tables->exports.empty()) return false;
    return true;
}

std::unique_ptr<BytecodeChunk> BytecodeChunk::copy_unrun(bool lookup_cache_at_compile, bool make_executables) const {
    if (!copyable()) return nullptr;
    auto c = std::make_unique<BytecodeChunk>();
    auto copy_array = [](const auto& from, auto& to) {
        using T = std::remove_cv_t<std::remove_reference_t<decltype(from[0])>>;
        std::vector<T> v(from.begin(), from.end());
        to = std::remove_reference_t<decltype(to)>::from(std::move(v));
    };
    copy_array(positions, c->positions);
    copy_array(names, c->names);
    copy_array(code, c->code);
    copy_array(constants, c->constants);
    if (feedback.size()) {
        std::vector<FeedbackSlot> fb(feedback.size());
        c->feedback = FixedArray<FeedbackSlot>::from(std::move(fb));
    }
    if (lookup_cache.size()) c->lookup_cache = FixedArray<LookupCacheEntry>::filled(lookup_cache.size(), LookupCacheEntry{});
    if (ic_feedback) {
        auto& ic = c->ensure_ic_feedback();
        ic.literal_templates.resize(ic_feedback->literal_templates.size());
        for (size_t i = 0; i < ic.literal_templates.size(); i++) {
            ic.literal_templates[i].count = ic_feedback->literal_templates[i].count;
            ic.literal_templates[i].sites = ic_feedback->literal_templates[i].sites;
        }
        ic.private_feedback.resize(ic_feedback->private_feedback.size());
        ic.keyed_feedback.resize(ic_feedback->keyed_feedback.size());
    }
    c->register_count = register_count;
    c->parameter_count = parameter_count;
    c->uses_lookup_cache = lookup_cache_at_compile;
    c->shared_lookups = shared_lookups;
    c->dynamic_scope = dynamic_scope;
    c->env_mode = env_mode;
    c->env_params_tdz = env_params_tdz;
    c->lex_scope_split = lex_scope_split;
    c->script_mode = script_mode;
    c->needs_arguments = needs_arguments;
    c->has_nested_closures = has_nested_closures;
    c->needs_own_context = needs_own_context;
    c->uses_this = uses_this;
    c->uses_super = uses_super;
    c->super_via_ctx = super_via_ctx;
    c->has_await = has_await;
    if (side_tables) c->ensure_side_tables().ast_nodes = side_tables->ast_nodes;
    if (handlers) c->ensure_handlers() = *handlers;
    if (env) {
        auto& e = c->ensure_env();
        e.env_params = env->env_params;
        e.env_late_params = env->env_late_params;
        e.env_locals = env->env_locals;
        e.loop_envs = env->loop_envs;
        e.env_slot_total = env->env_slot_total;
    }
    if (closures) {
        auto& out = c->ensure_closures();
        out.reserve(closures->size());
        for (const ClosureTemplate& t : *closures) {
            // Made again from the literal, as a compile would make it in this realm: the executable is this realm's, the rest is the
            // literal's own and comes out the same.
            ClosureTemplate n;
            const auto* cls = static_cast<const ClassDeclaration*>(t.klass);
            switch (make_executables ? t.remake : ClosureTemplate::Remake::None) {
                case ClosureTemplate::Remake::Literal:
                case ClosureTemplate::Remake::ClassConstructor: {
                    n.executable = closure_template_for(t.literal).executable;
                    if (n.executable && t.remake == ClosureTemplate::Remake::ClassConstructor && cls->has_source_range()) {
                        n.executable->set_source_range(cls->source_start(), cls->source_end());
                    }
                    break;
                }
                case ClosureTemplate::Remake::DefaultConstructor:
                    n.executable = make_default_class_constructor_executable();
                    n.executable->set_source_text(cls->get_source_text());
                    break;
                case ClosureTemplate::Remake::OwnedBody: {
                    auto exe = make_executable_ref();
                    ExecutableRef<ScriptUnit> unit(cls->source_unit());
                    {
                        ast_detail::CloneSourceScope keep_source;
                        exe->adopt_body_from(t.literal->clone(), unit);
                    }
                    n.executable = std::move(exe);
                    break;
                }
                case ClosureTemplate::Remake::None:
                    break;
            }
            if (make_executables && !n.executable) return nullptr;
            n.name = t.name;
            n.form = t.form;
            n.is_async = t.is_async;
            n.is_generator = t.is_generator;
            n.is_arrow = t.is_arrow;
            n.is_method_shorthand = t.is_method_shorthand;
            n.needs_self_binding = t.needs_self_binding;
            n.is_class_element = t.is_class_element;
            n.capture_free = t.capture_free;
            n.needs_outer_env = t.needs_outer_env;
            n.body_is_strict = t.body_is_strict;
            n.annexb = t.annexb;
            n.has_direct_eval = t.has_direct_eval;
            n.declared_length = t.declared_length;
            n.outer_scope_chain = t.outer_scope_chain;
            n.remake = t.remake;
            n.literal = t.literal;
            n.klass = t.klass;
            out.push_back(std::move(n));
        }
    }
    return c;
}

namespace {

bool read_varint(const uint8_t*& p, const uint8_t* end, uint32_t& out) {
    uint32_t value = 0;
    int shift = 0;
    while (p < end) {
        uint8_t byte = *p++;
        value |= static_cast<uint32_t>(byte & 0x7F) << shift;
        if (!(byte & 0x80)) { out = value; return true; }
        shift += 7;
        if (shift > 28) return false;
    }
    return false;
}

}

bool BytecodeChunk::position_at(uint32_t pc, uint32_t& line, uint32_t& column) const {
    const uint8_t* p = positions.data();
    const uint8_t* end = p + positions.size();
    uint32_t entry_pc = 0, entry_line = 0;
    bool found = false;
    while (p < end) {
        uint32_t pc_step, line_step, col;
        if (!read_varint(p, end, pc_step) || !read_varint(p, end, line_step) || !read_varint(p, end, col)) break;
        entry_pc += pc_step;
        // zigzag: the line may step back (a loop's update clause is compiled after its body)
        entry_line = static_cast<uint32_t>(static_cast<int64_t>(entry_line) +
                     ((line_step & 1) ? -static_cast<int64_t>((line_step + 1) >> 1) : static_cast<int64_t>(line_step >> 1)));
        if (entry_pc > pc) break;
        found = true;
        line = entry_line;
        column = col;
    }
    return found;
}

size_t BytecodeChunk::approx_bytes(size_t parts[8]) const {
    size_t b = sizeof(BytecodeChunk);
    const size_t p_code = code.size() + positions.size();
    const size_t p_const = constants.size() * sizeof(Value) + names.size() * sizeof(void*);
    size_t p_fb = feedback.size() * sizeof(FeedbackSlot);
    for (const auto& slot : feedback) if (slot.peek()) p_fb += sizeof(FeedbackBody);
    size_t p_ic = lookup_cache.size() * sizeof(LookupCacheEntry);
    if (ic_feedback) p_ic += ic_feedback->call_sites.size() * sizeof(IcFeedback::CallSite) + ic_feedback->keyed_feedback.size() * sizeof(void*);
    size_t p_jit = 0;
    if (jit) p_jit = jit->mem_size + jit->code_copy.size() + jit->native_off.size() * 4 + jit->ics.size() * sizeof(JitIC) + sizeof(JitCode);
    parts[0] += p_code; parts[1] += p_const; parts[2] += p_fb; parts[3] += p_ic; parts[4] += p_jit;
    return b + p_code + p_const + p_fb + p_ic + p_jit;
}

namespace {
// Every Object* a feedback body's entries hold is a real cell (its Shape* fields are not: immortal, not a GC cell).
void trace_feedback_body(const FeedbackBody& fb, Visitor& v) {
    for (uint8_t i = 0; i < fb.proto_count; i++) {
        v.visit_object(fb.proto_entries[i].holder);
        v.visit_object(fb.proto_entries[i].prototype);
        // A descriptor-backed entry caches the value itself rather than
        // pointing at a shape slot, so it is a reference of its own.
        v.visit(fb.proto_entries[i].cached_value);
    }
    for (uint8_t i = 0; i < fb.transition_count; i++) {
        v.visit_object(fb.transitions[i].prototype);
    }
    // The primitive-prototype entry holds no Value, but its descriptor
    // lives inside the prototype's own map, so the prototype has to stay
    // alive for the pointer to mean anything.
    v.visit_object(fb.prim_proto());
    v.visit(fb.prim_value());
    // The own-descriptor entry names the receiver it was learned from and
    // caches the value out of that receiver's map, so both are references.
    v.visit_object(fb.own_desc_receiver());
    v.visit(fb.own_desc_value());
    // The own-accessor and dictionary entries name their receiver (and the first its getter), which they hold as cells.
    v.visit_object(fb.own_acc_receiver());
    v.visit_object(fb.own_acc_getter());
    v.visit_object(fb.dict_receiver());
}
}  // namespace

void BytecodeChunk::trace(Visitor& v) const {
    for (const auto& c : constants) {
        v.visit(c);
    }
    for (const auto& e : lookup_cache) v.visit_environment(e.env);
    // feedback's Shape* fields need no tracing (immortal, not a GC cell), but
    // every Object* in a cache entry is a real cell.
    for (const auto& slot : feedback) {
        // A site that never learned holds nothing to trace, which on a real
        // script is most of them.
        if (const FeedbackBody* body = slot.peek()) trace_feedback_body(*body, v);
    }
    if (ic_feedback) {
        for (const auto& cs : ic_feedback->call_sites)
            for (uint8_t k = 0; k < cs.n; k++) v.visit_object(reinterpret_cast<Object*>(cs.fns[k]));
        for (const auto& kfb : ic_feedback->keyed_feedback) {
            if (!kfb) continue;
            for (uint8_t i = 0; i < kfb->transition_count; i++) {
                v.visit_object(kfb->transitions[i].prototype);
            }
            for (const auto& r : kfb->named_reads)
                if (const FeedbackBody* body = r->slot.peek()) trace_feedback_body(*body, v);
        }
    }
    // The baseline JIT's own inline caches keep their prototypes, holders and
    // cached values alive for the same reason the feedback above does.
    if (jit) jit_trace(jit.get(), v);
}

namespace {

struct OpInfo {
    const char* name;
    int operand_bytes;
    char kind;  // '-' none, 'r' register(s), 'k' constant, 'o' jump offset, 'i' i8 immediate
};

const OpInfo& op_info(Op op) {
    static const OpInfo table[] = {
        {"LdaConst", 2, 'k'}, {"LdaZero", 0, '-'}, {"LdaSmi", 1, 'i'},
        {"LdaUndefined", 0, '-'}, {"LdaNull", 0, '-'}, {"LdaTrue", 0, '-'}, {"LdaFalse", 0, '-'},
        {"LdaThis", 0, '-'},
        {"Ldar", 1, 'r'}, {"Star", 1, 'r'}, {"Mov", 2, 'r'},
        {"LdaTdz", 0, '-'}, {"LdarChecked", 3, 'l'}, {"StarChecked", 3, 'l'},
        {"Add", 1, 'r'}, {"Sub", 1, 'r'}, {"Mul", 1, 'r'}, {"Div", 1, 'r'},
        {"Mod", 1, 'r'}, {"Exp", 1, 'r'},
        {"BitAnd", 1, 'r'}, {"BitOr", 1, 'r'}, {"BitXor", 1, 'r'},
        {"Shl", 1, 'r'}, {"Shr", 1, 'r'}, {"Sar", 1, 'r'},
        {"TestEq", 1, 'r'}, {"TestNe", 1, 'r'}, {"TestStrictEq", 1, 'r'}, {"TestStrictNe", 1, 'r'},
        {"TestLt", 1, 'r'}, {"TestGt", 1, 'r'}, {"TestLe", 1, 'r'}, {"TestGe", 1, 'r'},
        {"TestInstanceOf", 1, 'r'}, {"TestIn", 1, 'r'},
        {"Neg", 0, '-'}, {"LogicalNot", 0, '-'}, {"BitNot", 0, '-'}, {"TypeOf", 0, '-'},
        {"ToNumber", 0, '-'}, {"ToNumeric", 0, '-'}, {"Inc", 0, '-'}, {"ToTemplateString", 0, '-'},
        {"BuildTemplateString", 2, 'S'},
        {"ToPropertyKey", 0, '-'}, {"CheckObjectCoercible", 0, '-'}, {"Dec", 0, '-'},
        {"LdaLookup", 2, 'n'}, {"LdaLookupTypeof", 2, 'n'}, {"StaLookup", 2, 'n'},
        {"CheckLookupResolvable", 2, 'n'}, {"StaLookupChecked", 3, 'l'},
        {"LdaEnv", 2, 'n'}, {"StaEnv", 2, 'n'}, {"StaEnvInit", 2, 'n'},
        {"LdaEnvSlot", 3, 'e'}, {"StaEnvSlot", 3, 'e'}, {"StaEnvSlotInit", 3, 'e'},
        {"BindEnvLocals", 1, 'i'},
        {"EnterLoopEnv", 2, 'z'}, {"AdvanceLoopEnv", 2, 'z'}, {"ExitLoopEnv", 0, '-'},
        {"SaveEnv", 0, '-'}, {"RestoreEnv", 0, '-'}, {"PopEnvSave", 0, '-'},
        {"GetIterator", 1, 'r'}, {"IteratorNextOrJump", 4, 'j'}, {"IteratorClose", 2, 'C'},
        {"CreateForInKeys", 1, 'r'},
        {"TryCollectRestArray", 5, 'R'},
        {"JumpIfNotNullish", 2, 'o'}, {"JumpIfNullish", 2, 'o'}, {"JumpIfNotUndefined", 2, 'o'},
        {"JumpIfNotNumber", 2, 'o'}, {"JumpIfNotString", 2, 'o'},
        {"CreateClosure", 2, 'z'},
        {"DeclareFunction", 2, 'z'},
        {"CopyRestProperties", 2, 'r'},
        {"CreateRestArray", 1, 'A'},
        {"Call", 5, 'c'}, {"CallResolved", 6, 'v'}, {"CallViaFunctionCall", 5, 'y'},
        {"CallViaFunctionApply", 4, 'Z'}, {"Construct", 5, 'c'},
        {"CallSpread", 5, 'w'}, {"ConstructSpread", 4, 'W'}, {"SpreadInto", 2, 'r'}, {"ObjectSpreadInto", 1, 'r'}, {"HasPrivate", 2, 'n'},
        {"LdaEngineHelper", 1, 'E'},
        {"CreateRegExp", 4, 'X'},
        {"GetSuper", 2, 'n'}, {"ResolveSuperBase", 1, 'r'}, {"SetSuper", 3, 'l'},
        {"GetSuperKeyed", 1, 'r'}, {"SetSuperKeyed", 2, 'r'}, {"SuperCall", 2, 'S'},
        {"GetNamed", 5, 'g'}, {"SetNamed", 5, 'g'},
        {"GetPrivate", 5, 'g'}, {"SetPrivate", 5, 'g'},
        {"GetKeyed", 3, 'f'}, {"SetKeyed", 4, 'x'},
        {"DeleteNamed", 3, 'l'}, {"DeleteKeyed", 1, 'r'},
        {"DefineOwn", 5, 'g'}, {"DefineElement", 2, 'r'},
        {"ToPropertyKeyStrict", 0, '-'}, {"DefineOwnKeyed", 2, 'r'},
        {"FinalizeStaticProperty", 8, 's'}, {"FinalizeComputedProperty", 4, 'p'},
        {"SetFunctionNameIfUnnamed", 2, 'n'},
        {"CreateObject", 2, 'h'}, {"CreateArray", 2, 'h'},
        {"Jump", 2, 'o'}, {"JumpIfTrue", 2, 'o'}, {"JumpIfFalse", 2, 'o'},
        {"Return", 0, '-'}, {"Throw", 0, '-'}, {"ReraiseGeneratorReturn", 0, '-'},
        {"LdarStar", 2, 'r'}, {"LdaSmiStar", 2, 'I'},
        {"LdaConstStar", 3, 'K'}, {"LdaZeroStar", 1, 'r'},
        {"LdaThisStar", 1, 'r'}, {"LdaEnvStar", 3, 'N'}, {"LdaLookupStar", 3, 'N'},
        {"LdaEnvSlotStar", 4, 'F'}, {"GetNamedStar", 6, 'G'}, {"LdaTdzStar", 1, 'r'},
        {"Yield", 0, '-'}, {"Await", 1, 'i'},
        {"LdaNewTarget", 0, '-'}, {"LdaImportMeta", 0, '-'},
        {"SettleReturn", 1, 'i'}, {"YieldStar", 0, '-'},
        {"GetAsyncIterator", 2, 'r'}, {"AsyncIteratorNextOrJump", 5, 'J'},
        {"AsyncIteratorClose", 2, 'C'}, {"FinalizeComputedAccessor", 4, 'p'},
        {"SetLiteralProto", 1, 'r'}, {"DeleteLookup", 3, 'n'},
        {"PushDisposeScope", 0, '-'}, {"RegisterDisposable", 1, 'i'}, {"DisposeScope", 1, 'i'}, {"PushWithEnv", 0, '-'},
        {"LdaWith", 3, 'n'}, {"ResolveWithTarget", 2, 'n'}, {"LdaWithResolved", 3, 'l'},
        {"StaWithResolved", 3, 'l'},
        {"LdaConstWide", 4, 'q'},
        {"GetNamedWide", 7, 'a'}, {"SetNamedWide", 7, 'a'},
        {"GetPrivateWide", 7, 'a'}, {"SetPrivateWide", 7, 'a'},
        {"DefineOwnWide", 7, 'a'},
        {"GetKeyedWide", 5, 'u'}, {"SetKeyedWide", 6, 'b'},
        {"FinalizeStaticPropertyWide", 10, 'L'},
        {"CallViaFunctionCallWide", 7, 'M'}, {"CallViaFunctionApplyWide", 6, 'O'},
        {"CreateClosureWide", 4, 'U'}, {"DeclareFunctionWide", 4, 'V'},
        {"LdaLookupWide", 4, 'H'}, {"StaLookupWide", 4, 'T'},
        {"CallDirectEval", 5, 'c'},
        {"ResolveBindingEnv", 3, 'n'},
        {"LdaResolvedEnv", 3, 'i'}, {"StaResolvedEnv", 3, 'i'},
        {"EnterParamEval", 1, 'i'}, {"SetDirectEval", 1, 'i'},
        {"DefineClass", 2, 'z'},
        {"BuildClass", 3, 'B'},
        {"LinkClassHeritage", 2, 'r'},
        {"AddFieldInitializer", 4, 'Y'},
        {"RunStaticElement", 1, 'r'},
        {"AddFieldInitializerKeyed", 3, 'B'},
        {"DeclarePrivateName", 5, 'P'},
        {"DefinePrivateMember", 4, 'Q'},
        {"LinkPrivateBrands", 2, 'r'},
        {"DefinePrivateStatic", 3, 'Y'},
        {"BindClassName", 2, 'n'},
        {"SuperCallSpread", 1, 'r'},
        {"ThrowSuperDelete", 0, '-'},
        {"LinkExports", 2, 'z'},
        {"LdaEnvSlotAt", 4, 'D'}, {"StaEnvSlotAt", 4, 'D'},
        {"ForInKeyPresent", 3, 'r'},
        {"LdaArgLength", 0, '-'}, {"LdaArgAt", 0, '-'}, {"LdaFrameArgsMarker", 0, '-'}, {"CreateArguments", 0, '-'}, {"TestArrayMethod", 3, '-'},
        {"CreateObjectT", 2, 'h'},
        {"JumpLong", 4, 'd'},
        {"CreateArrayConst", 4, 't'},
        {"JumpIfNotInt32", 2, 'o'}
    };
    static_assert(sizeof(table) / sizeof(table[0]) == static_cast<size_t>(Op::kCount),
                  "op_info table out of sync with Op enum");
    return table[static_cast<uint8_t>(op)];
}

}

int op_operand_bytes(Op op) { return op_info(op).operand_bytes; }
char op_operand_kind(Op op) { return op_info(op).kind; }
const char* op_name(Op op) { return op_info(op).name; }

#ifdef QUANTA_VALIDATE_BYTECODE
void validate_chunk_registers(const BytecodeChunk& chunk, const std::string& name) {
    const uint32_t limit = chunk.register_count;
    auto bad = [&](size_t pc, const char* op, const char* what, unsigned reg) {
        std::fprintf(stderr,
            "[bytecode] %s at pc %zu in '%s': %s r%u but the chunk declares %u registers\n",
            op, pc, name.empty() ? "<anonymous>" : name.c_str(), what, reg, limit);
        std::abort();
    };

    size_t pc = 0;
    while (pc < chunk.code.size()) {
        Op op = static_cast<Op>(chunk.code[pc]);
        if (op >= Op::kCount) {
            std::fprintf(stderr, "[bytecode] invalid opcode %d at pc %zu in '%s'\n",
                         static_cast<int>(chunk.code[pc]), pc,
                         name.empty() ? "<anonymous>" : name.c_str());
            std::abort();
        }
        const OpInfo& info = op_info(op);
        const size_t operand_pc = pc + 1;
        // Which operand bytes name a register, per kind -- the same decoding
        // disassemble_chunk does below, kept beside it so the two stay in step.
        auto reg_at = [&](size_t i) { return static_cast<unsigned>(chunk.code[operand_pc + i]); };
        auto check = [&](size_t i, const char* what) {
            if (reg_at(i) >= limit) bad(pc, info.name, what, reg_at(i));
        };
        // An argument list occupies a run of registers starting at `first`.
        // An empty list names the register the run would have started at and
        // never reads it, so that operand may sit one past the end.
        auto check_run = [&](size_t first_i, size_t count_i) {
            const unsigned count = reg_at(count_i);
            if (count == 0) return;
            const unsigned first = reg_at(first_i);
            if (first + count > limit)
                bad(pc, info.name, "argument list ends past", first + count - 1);
        };

        switch (info.kind) {
            case 'r': for (int i = 0; i < info.operand_bytes; i++) check(i, "reads"); break;
            // Two registers and a flags byte.
            case 'B': check(0, "reads"); check(1, "reads"); break;
            case 'S': check_run(0, 1); break;
            case 'c': check(0, "calls"); check_run(1, 2); break;
            case 'y': case 'M': check(0, "calls"); check_run(1, 2); break;
            // Fixed 2-register run (thisArg, argsArray) with no separate
            // count operand -- args_start is always followed by exactly
            // one more register, unlike check_run's variable-length list.
            case 'Z': case 'O': {
                check(0, "calls");
                const unsigned first = reg_at(1);
                if (first + 2 > limit) bad(pc, info.name, "argument list ends past", first + 1);
                break;
            }
            case 'v': check(0, "calls"); check(1, "receiver"); check_run(2, 3); break;
            case 'w': check(0, "calls"); check(1, "receiver"); check(2, "spread array"); break;
            case 'W': check(0, "constructs"); check(1, "spread array"); break;
            // g/f/l/m/s and their Wide counterparts (a: GetNamed/SetNamed/
            // GetPrivate/SetPrivate/DefineOwnWide's shared shape, u: GetKeyedWide,
            // L: FinalizeStaticPropertyWide) all check only the receiver at byte
            // 0 -- the feedback index that widens between narrow and wide never
            // holds a register.
            case 'g': case 'f': case 'l': case 'm': case 's':
            case 'a': case 'u': case 'L':
                check(0, "receiver"); break;
            // A register and a name.
            case 'Y': case 'Q': check(0, "reads"); break;
            case 'P': check(0, "reads"); check(1, "reads"); break;
            case 'C': check(0, "closes the iterator in"); break;
            // x/j and SetKeyedWide (b) all check two registers at bytes 0,1.
            case 'x': case 'j': case 'b': check(0, "reads"); check(1, "reads"); break;
            case 'J': case 'R': check(0, "reads"); check(1, "reads"); check(2, "reads"); break;
            case 'I': check(1, "stores into"); break;
            case 'K': check(2, "stores into"); break;
            case 'N': check(2, "stores into"); break;
            case 'F': check(3, "stores into"); break;
            case 'G': check(0, "receiver"); check(5, "stores into"); break;
            case 'p': check(0, "reads"); check(1, "key"); check(2, "raw key"); break;
            default: break;  // no register operands
        }
        pc = operand_pc + info.operand_bytes;
    }
}
#endif

std::string disassemble_chunk(const BytecodeChunk& chunk, const std::string& name) {
    std::ostringstream out;
    out << "== " << (name.empty() ? "<anonymous>" : name) << " ==  "
        << chunk.code.size() << " bytes, " << chunk.register_count << " registers ("
        << static_cast<int>(chunk.parameter_count) << " params), "
        << chunk.constants.size() << " constants";
    // Whether the frame gets an Environment of its own is what decides which
    // of the two call paths every call to this chunk takes (Function::call's
    // register-mode gate), so it belongs in the header rather than having to
    // be inferred from the presence of an Op::LdaEnv further down.
    if (chunk.env_mode) {
        out << ", env_mode";
        if (const auto* e = chunk.env.get()) {
            if (!e->env_params.empty() || !e->env_locals.empty())
                out << " (" << e->env_params.size() << " env params, "
                    << e->env_locals.size() << " env locals)";
        }
    }
    out << "\n";

    size_t pc = 0;
    while (pc < chunk.code.size()) {
        Op op = static_cast<Op>(chunk.code[pc]);
        if (op >= Op::kCount) {
            out << "  " << pc << ": <invalid " << static_cast<int>(chunk.code[pc]) << ">\n";
            break;
        }
        const OpInfo& info = op_info(op);
        out << "  " << pc << ": " << info.name;
        size_t operand_pc = pc + 1;
        switch (info.kind) {
            case 'r':
                for (int i = 0; i < info.operand_bytes; i++) {
                    out << " r" << static_cast<int>(chunk.code[operand_pc + i]);
                }
                break;
            case 'B':
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " flags=" << static_cast<int>(chunk.code[operand_pc + 2]);
                break;
            case 'k': {
                uint16_t idx = static_cast<uint16_t>(chunk.code[operand_pc]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                out << " [" << idx << "] ; " << chunk.constants[idx].to_string();
                break;
            }
            case 'q': {
                uint32_t idx = static_cast<uint32_t>(chunk.code[operand_pc]) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 1]) << 8) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 2]) << 16) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 24);
                out << " [" << idx << "] ; " << chunk.constants[idx].to_string();
                break;
            }
            case 'd': {
                const int32_t off = static_cast<int32_t>(static_cast<uint32_t>(chunk.code[operand_pc]) |
                                                         (static_cast<uint32_t>(chunk.code[operand_pc + 1]) << 8) |
                                                         (static_cast<uint32_t>(chunk.code[operand_pc + 2]) << 16) |
                                                         (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 24));
                out << " -> " << (static_cast<int64_t>(operand_pc) + 4 + off);
                break;
            }
            case 'o': {
                uint16_t raw = static_cast<uint16_t>(chunk.code[operand_pc]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                int16_t off = static_cast<int16_t>(raw);
                out << " -> " << (operand_pc + 2 + off);
                break;
            }
            case 'i':
                out << " #" << static_cast<int>(static_cast<int8_t>(chunk.code[operand_pc]));
                break;
            case 'I':
                out << " #" << static_cast<int>(static_cast<int8_t>(chunk.code[operand_pc]))
                    << " -> r" << static_cast<int>(chunk.code[operand_pc + 1]);
                break;
            case 'K': {
                uint16_t idx = static_cast<uint16_t>(chunk.code[operand_pc]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                out << " [" << idx << "] -> r" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " ; " << chunk.constants[idx].to_string();
                break;
            }
            case 'S':
                out << " args=r" << static_cast<int>(chunk.code[operand_pc])
                    << " argc=" << static_cast<int>(chunk.code[operand_pc + 1]);
                break;
            case 'n': {
                uint16_t idx = static_cast<uint16_t>(chunk.code[operand_pc]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                out << " '" << chunk.name_at(idx) << "'";
                break;
            }
            // Wide counterpart of 'n' (LdaLookupWide/StaLookupWide only):
            // same single-index shape, k32 instead of k16.
            case 'H': case 'T': {
                uint32_t idx = static_cast<uint32_t>(chunk.code[operand_pc]) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 1]) << 8) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 2]) << 16) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 24);
                out << " '" << chunk.name_at(idx) << "'";
                break;
            }
            case 'E':
                out << " " << EngineHelper::slot_name(
                    static_cast<EngineHelper::Kind>(chunk.code[operand_pc]));
                break;
            case 'c': {
                uint16_t idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " args=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " argc=" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " '" << chunk.name_at(idx) << "'";
                break;
            }
            case 'y': {
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                   (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " args=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " argc=" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " fb=" << fb_idx;
                break;
            }
            // Wide counterpart of 'y' (CallViaFunctionCallWide): same shape, fb32.
            case 'M': {
                uint32_t fb_idx = static_cast<uint32_t>(chunk.code[operand_pc + 3]) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 4]) << 8) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 5]) << 16) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 6]) << 24);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " args=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " argc=" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " fb=" << fb_idx;
                break;
            }
            case 'v': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 4]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 5]) << 8);
                out << " func=r" << static_cast<int>(chunk.code[operand_pc])
                    << " this=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " args=r" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " argc=" << static_cast<int>(chunk.code[operand_pc + 3])
                    << " '" << chunk.name_at(name_idx) << "'";
                break;
            }
            case 'w': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                out << " func=r" << static_cast<int>(chunk.code[operand_pc])
                    << " this=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " args[]=r" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " '" << chunk.name_at(name_idx) << "'";
                break;
            }
            case 'Z': {
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                                   (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                int args_start = static_cast<int>(chunk.code[operand_pc + 1]);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " this=r" << args_start
                    << " argsArray=r" << (args_start + 1)
                    << " fb=" << fb_idx;
                break;
            }
            // Wide counterpart of 'Z' (CallViaFunctionApplyWide): same shape, fb32.
            case 'O': {
                uint32_t fb_idx = static_cast<uint32_t>(chunk.code[operand_pc + 2]) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 8) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 4]) << 16) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 5]) << 24);
                int args_start2 = static_cast<int>(chunk.code[operand_pc + 1]);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " this=r" << args_start2
                    << " argsArray=r" << (args_start2 + 1)
                    << " fb=" << fb_idx;
                break;
            }
            case 'W': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " args[]=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " '" << chunk.name_at(name_idx) << "'";
                break;
            }
            case 'g': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                  (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(name_idx) << "'"
                    << " fb=" << fb_idx;
                break;
            }
            // Wide counterpart of 'g': same r_obj,n,fb shape, just fb32
            // instead of fb16 (used by GetNamed/SetNamed/GetPrivate/
            // SetPrivate/DefineOwnWide).
            case 'a': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                uint32_t fb_idx = static_cast<uint32_t>(chunk.code[operand_pc + 3]) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 4]) << 8) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 5]) << 16) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 6]) << 24);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(name_idx) << "'"
                    << " fb=" << fb_idx;
                break;
            }
            case 't': {
                const uint16_t start = static_cast<uint16_t>(chunk.code[operand_pc]) | (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                const uint16_t count = static_cast<uint16_t>(chunk.code[operand_pc + 2]) | (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                out << " constants[" << start << ".." << (start + count) << ")";
                break;
            }
            case 'h': {
                uint16_t n = static_cast<uint16_t>(chunk.code[operand_pc]) |
                             (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                out << " n=" << n;
                break;
            }
            case 'f': {
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                   (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " fb=" << fb_idx;
                break;
            }
            // Wide counterpart of 'f' (GetKeyedWide): same r_obj,fb shape, fb32.
            case 'u': {
                uint32_t fb_idx = static_cast<uint32_t>(chunk.code[operand_pc + 1]) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 2]) << 8) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 16) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 4]) << 24);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " fb=" << fb_idx;
                break;
            }
            case 'x': {
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                                   (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " fb=" << fb_idx;
                break;
            }
            // Wide counterpart of 'x' (SetKeyedWide): same r_obj,r_key,fb shape, fb32.
            case 'b': {
                uint32_t fb_idx = static_cast<uint32_t>(chunk.code[operand_pc + 2]) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 8) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 4]) << 16) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 5]) << 24);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " fb=" << fb_idx;
                break;
            }
            case 'X': {
                uint16_t p_idx = static_cast<uint16_t>(chunk.code[operand_pc]) |
                                 (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                uint16_t f_idx = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                                 (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                out << " /" << chunk.name_at(p_idx) << "/" << chunk.name_at(f_idx);
                break;
            }
            case 'l': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(name_idx) << "'";
                break;
            }
            case 'N': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                out << " '" << chunk.name_at(name_idx) << "'"
                    << " -> r" << static_cast<int>(chunk.code[operand_pc + 2]);
                break;
            }
            case 'F': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                out << " slot" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(name_idx) << "'"
                    << " -> r" << static_cast<int>(chunk.code[operand_pc + 3]);
                break;
            }
            case 'G': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                  (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(name_idx) << "'"
                    << " fb=" << fb_idx
                    << " -> r" << static_cast<int>(chunk.code[operand_pc + 5]);
                break;
            }
            case 'e': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                out << " slot" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(name_idx) << "'";
                break;
            }
            case 'D': {
                uint16_t name_idx = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                out << " +" << static_cast<int>(chunk.code[operand_pc])
                    << " slot" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " '" << chunk.name_at(name_idx) << "'";
                break;
            }
            case 'z': {
                uint16_t idx = static_cast<uint16_t>(chunk.code[operand_pc]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 1]) << 8);
                out << " [" << idx << "]";
                break;
            }
            // Wide counterpart of 'z' (CreateClosureWide/DeclareFunctionWide):
            // same single-index shape, k32 instead of k16.
            case 'U': case 'V': {
                uint32_t idx = static_cast<uint32_t>(chunk.code[operand_pc]) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 1]) << 8) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 2]) << 16) |
                               (static_cast<uint32_t>(chunk.code[operand_pc + 3]) << 24);
                out << " [" << idx << "]";
                break;
            }
            case 'P': {
                uint16_t nidx = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                                 (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " '" << chunk.name_at(nidx) << "'"
                    << " flags=" << static_cast<int>(chunk.code[operand_pc + 4]);
                break;
            }
            case 'Q': {
                uint16_t nidx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                 (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(nidx) << "'"
                    << " kind=" << static_cast<int>(chunk.code[operand_pc + 3]);
                break;
            }
            case 'Y': {
                uint16_t key_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(key_idx) << "'";
                break;
            }
            case 'm': {
                uint16_t key_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                uint16_t disp_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                     (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(key_idx) << "'"
                    << " '" << chunk.name_at(disp_idx) << "'"
                    << " kind=" << static_cast<int>(chunk.code[operand_pc + 5]);
                break;
            }
            case 's': {
                uint16_t key_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                uint16_t disp_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                     (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                uint16_t fb_idx = static_cast<uint16_t>(chunk.code[operand_pc + 6]) |
                                   (static_cast<uint16_t>(chunk.code[operand_pc + 7]) << 8);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(key_idx) << "'"
                    << " '" << chunk.name_at(disp_idx) << "'"
                    << " kind=" << static_cast<int>(chunk.code[operand_pc + 5])
                    << " fb=" << fb_idx;
                break;
            }
            // Wide counterpart of 's' (FinalizeStaticPropertyWide): same
            // shape, fb32 instead of fb16.
            case 'L': {
                uint16_t key_idx = static_cast<uint16_t>(chunk.code[operand_pc + 1]) |
                                    (static_cast<uint16_t>(chunk.code[operand_pc + 2]) << 8);
                uint16_t disp_idx = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                                     (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                uint32_t fb_idx = static_cast<uint32_t>(chunk.code[operand_pc + 6]) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 7]) << 8) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 8]) << 16) |
                                  (static_cast<uint32_t>(chunk.code[operand_pc + 9]) << 24);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " '" << chunk.name_at(key_idx) << "'"
                    << " '" << chunk.name_at(disp_idx) << "'"
                    << " kind=" << static_cast<int>(chunk.code[operand_pc + 5])
                    << " fb=" << fb_idx;
                break;
            }
            case 'p': {
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " key=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " raw=r" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " kind=" << static_cast<int>(chunk.code[operand_pc + 3]);
                break;
            }
            case 'C':
                // Second operand is a close mode, not a register.
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " mode=" << static_cast<int>(chunk.code[operand_pc + 1]);
                break;
            case 'A':
                // Operand indexes the incoming argument list, not the registers.
                out << " args[" << static_cast<int>(chunk.code[operand_pc]) << "..]";
                break;
            case 'j': {
                uint16_t raw = static_cast<uint16_t>(chunk.code[operand_pc + 2]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 3]) << 8);
                int16_t off = static_cast<int16_t>(raw);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " -> " << (operand_pc + 4 + off);
                break;
            }
            case 'J': {
                uint16_t raw = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                int16_t off = static_cast<int16_t>(raw);
                out << " r" << static_cast<int>(chunk.code[operand_pc])
                    << " r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " sync=r" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " -> " << (operand_pc + 5 + off);
                break;
            }
            case 'R': {
                uint16_t raw = static_cast<uint16_t>(chunk.code[operand_pc + 3]) |
                               (static_cast<uint16_t>(chunk.code[operand_pc + 4]) << 8);
                int16_t off = static_cast<int16_t>(raw);
                out << " dst=r" << static_cast<int>(chunk.code[operand_pc])
                    << " iter=r" << static_cast<int>(chunk.code[operand_pc + 1])
                    << " next=r" << static_cast<int>(chunk.code[operand_pc + 2])
                    << " -> " << (operand_pc + 5 + off);
                break;
            }
            default:
                break;
        }
        out << "\n";
        pc = operand_pc + info.operand_bytes;
    }
    return out.str();
}

}
