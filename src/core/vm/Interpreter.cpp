/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <mimalloc.h>
#include "quanta/core/vm/ProfPhase.h"
#include "quanta/core/runtime/ShapeCaches.h"
#include "quanta/core/runtime/MapSet.h"
#include "quanta/core/engine/HostHooks.h"
#include "JitLayout.h"
// The baseline JIT (Jit.inc, included further down) needs these at file scope.
#ifdef QUANTA_JIT_PLATFORM_OK
#ifdef QUANTA_JIT_ARCH_A64
#include "A64Asm.h"
#else
#include "X64Asm.h"
#endif
#include <deque>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <thread>
#include <functional>
#include <unordered_map>
#include "JitPlatform.h"
#endif
#include <array>
#ifdef _WIN32
#include <malloc.h>   // _aligned_malloc
#endif
#include "quanta/core/vm/Interpreter.h"
#include "quanta/core/runtime/DOMObject.h"
#include "quanta/core/vm/BytecodeCompiler.h"
#include "quanta/core/engine/CallStack.h"
#include "quanta/core/runtime/StackFloor.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Heap.h"
#include "quanta/core/gc/HeapBlock.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/runtime/BigInt.h"
#include "quanta/core/runtime/Generator.h"
#include "quanta/core/runtime/ProxyReflect.h"
#include "quanta/core/runtime/String.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/TypedArray.h"
#include "quanta/parser/AST.h"
#include "quanta/core/engine/builtins/RegExpBuiltin.h"
#include <climits>
#include <cmath>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <bit>
#include <algorithm>
#include <set>
#include <chrono>
#include <map>
#include <tuple>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
// The sampling profiler (Jit.inc, QUANTA_PROF) needs these, and only builds where they exist.
#if defined(__linux__) && defined(__x86_64__)
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <ucontext.h>
#endif
#include <optional>
#include <variant>

#ifndef LIKELY
#ifdef __GNUC__
#define LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define LIKELY(x) (x)
#endif
#endif
#ifndef UNLIKELY
#ifdef __GNUC__
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define UNLIKELY(x) (x)
#endif
#endif

namespace Quanta::prof_phase { thread_local volatile int g_current = 0; }

namespace Quanta {


// Defined in the tree-walker's call.cpp: one shared definition of what a
// spread expands to, so Op::SpreadInto and the tree-walker cannot drift.
void append_spread_values(Context& ctx, const Value& spread_value, std::vector<Value>& out);
// Defined in literals.cpp: the single definition of what an object spread
// copies, shared with the tree-walker (see Op::ObjectSpreadInto).
bool object_spread_into(Context&, Object*, const Value&);
// From language.cpp, backing Op::Yield: the fiber switch a plain `yield` is,
// shared with YieldExpression::evaluate so the two cannot drift.
Value perform_yield(Context& ctx, Value yield_value);
// And backing Op::YieldStar.
Value perform_yield_delegate(Context& ctx, Value iterable);
// From statements.cpp, backing the three `for await...of` opcodes.
Value get_async_iterator(Context& ctx, const Value& iterable, Value& next_fn_out, bool& from_sync_out);
bool async_iterator_step(Context& ctx, const Value& iterator, Value& next_fn,
                         bool from_sync, Value& value_out);
void async_iterator_close(Context& ctx, const Value& iterator);
// And backing Op::RegisterDisposable.
bool register_disposable_resource(Context& ctx, const Value& val, bool is_await);
// And backing Op::PushWithEnv.
bool perform_with_push(Context& ctx, const Value& obj_value);
// From statements.cpp, backing Op::SettleReturn.
Value perform_return_completion(Context& ctx, Value return_value, bool has_argument, bool do_record);
// Likewise from language.cpp, backing Op::Await.
Value perform_await(Context& ctx, Value awaited, bool has_argument);
// From the tree-walker's misc.cpp, backing Op::CreateRegExp.
Value create_regexp_literal(Context& ctx, const std::string& pattern, const std::string& flags);
// Likewise from binary.cpp, backing Op::HasPrivate.
Value private_name_in(Context& ctx, const std::string& private_name, const Value& target);
// And from assignment.cpp, backing Op::CopyRestProperties.
Value build_rest_object(Context& ctx, const Value& source_value, Object* source_obj,
                        const std::vector<std::string>& assigned_keys);
// And from language.cpp, backing Op::CreateClosure / Op::DeclareFunction.
Value instantiate_closure(Context& ctx, const ClosureTemplate& tpl, bool ctx_is_borrowed = false);
Value link_export_record(Context& ctx, const BytecodeChunk::ExportRecord& rec,
                         const Value& default_value);
Function* resolve_construct_target(Object* obj);
Value declare_function(Context& ctx, const ClosureTemplate& tpl, bool ctx_is_borrowed = false);
// And from call.cpp, backing Op::SuperCall.
Value perform_super_call(Context& ctx, std::span<const Value> arg_values, bool super_already_called);
// And from member.cpp, backing the Op::GetSuper family.
Object* resolve_super_base(Context& ctx, Function* owner, Environment* lex_env = nullptr);
Value super_get(Context& ctx, const std::string& prop_name, Function* owner, Environment* lex_env = nullptr, const Value* receiver = nullptr);
Value super_get_on(Context& ctx, Object* base, const std::string& prop_name, const Value* receiver = nullptr);
void super_set(Context& ctx, const std::string& prop_name, const Value& value, Function* owner);
void super_set_on(Context& ctx, Object* base, const std::string& prop_name, const Value& value);

namespace VM {

namespace {

// What V8 says when a strict-mode store is refused: which of the three
// reasons it was (a getter with no setter, a read-only data property, a
// closed object), and what the object is called ("#<Foo>").
std::string object_label(Object* obj) {
    // Read without running anything: a getter, a proxy trap or a module
    // namespace (whose lookups can evaluate the module) must not be woken up
    // by the building of an error message.
    std::string who = "#<Object>";
    for (Object* o = obj; o; o = o->get_prototype()) {
        const auto t = o->get_type();
        if (t == Object::ObjectType::Proxy || t == Object::ObjectType::Custom) break;
        if (!o->has_own_property("constructor")) continue;
        PropertyDescriptor d = o->get_property_descriptor("constructor");
        if (d.is_data_descriptor() && d.get_value().is_function()) {
            const std::string& n = d.get_value().as_function()->get_name();
            if (!n.empty()) who = "#<" + n + ">";
        }
        break;
    }
    return who;
}

std::string strict_store_failure(Object* obj, const std::string& name) {
    const std::string who = object_label(obj);
    for (Object* o = obj; o; o = o->get_prototype()) {
        const auto ot = o->get_type();
        if (ot == Object::ObjectType::Proxy || ot == Object::ObjectType::Custom) break;
        if (!o->has_own_property(name)) continue;
        PropertyDescriptor d = o->get_property_descriptor(name);
        if (d.is_accessor_descriptor())
            return "Cannot set property " + name + " of " + who + " which has only a getter";
        return "Cannot assign to read only property '" + name + "' of object '" + who + "'";
    }
    return "Cannot add property " + name + ", object is not extensible";
}

std::string set_on_nullish_message(const Value& recv, const std::string& key) {
    return std::string("Cannot set properties of ") + (recv.is_null() ? "null" : "undefined") +
           " (setting '" + key + "')";
}

using BinOp = BinaryExpression::Operator;

// Operands are stored little-endian, one byte after another. On a little-endian host a
// two- or four-byte operand is then just a load: assembled a byte at a time (shift, or,
// sign-extend) it was five instructions for what is one, on every operand of every
// instruction that has a name, a feedback slot or a jump offset. memcpy is the
// alignment-safe way to say "load these bytes"; it compiles to a plain mov.
inline int16_t read_i16(const uint8_t* code, uint32_t pc) {
    if constexpr (std::endian::native == std::endian::little) {
        int16_t v;
        std::memcpy(&v, code + pc, sizeof v);
        return v;
    } else {
        uint16_t raw = static_cast<uint16_t>(code[pc]) | (static_cast<uint16_t>(code[pc + 1]) << 8);
        return static_cast<int16_t>(raw);
    }
}

inline uint16_t read_u16(const uint8_t* code, uint32_t pc) {
    if constexpr (std::endian::native == std::endian::little) {
        uint16_t v;
        std::memcpy(&v, code + pc, sizeof v);
        return v;
    } else {
        return static_cast<uint16_t>(code[pc]) | (static_cast<uint16_t>(code[pc + 1]) << 8);
    }
}

// For the *Wide feedback-slot opcodes' u32 index operand -- same idea as read_u16,
// widened. h_LdaConstWide hand-rolled this once for its own u32 constant-pool index;
// with ten more handlers needing the identical unpack, a shared helper is the right call.
inline uint32_t read_u32(const uint8_t* code, uint32_t pc) {
    if constexpr (std::endian::native == std::endian::little) {
        uint32_t v;
        std::memcpy(&v, code + pc, sizeof v);
        return v;
    } else {
        return static_cast<uint32_t>(code[pc]) | (static_cast<uint32_t>(code[pc + 1]) << 8) |
               (static_cast<uint32_t>(code[pc + 2]) << 16) | (static_cast<uint32_t>(code[pc + 3]) << 24);
    }
}

// Whether `a === b` is settled by the values' own bits: 0 false, 1 true, 2 not
// settled (two strings, two BigInts or two symbols, whose equality is a matter of
// content). Mirrors Value::strict_equals, which asks the same questions one kind at
// a time -- about a hundred instructions through apply_operator for an answer that
// is a compare, and `===` on non-numbers (an object against null, a tag against a
// tag) is most of what a symbolic interpreter like EarleyBoyer does.
inline int strict_equal_quick(const Value& a, const Value& b) {
    if (a.is_finite_double()) return b.is_finite_double() && a.as_finite_double() == b.as_finite_double();
    if (b.is_finite_double()) return 0;   // a finite number is equal to no other kind, nor to Infinity/NaN
    if (std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b)) return !a.is_nan();   // NaN is the one value unequal to itself
    // Different bits, neither a finite double: only a pair of the same content-compared
    // kind can still be equal. Different objects, a different tag, true against false,
    // Infinity against NaN -- all false.
    if (a.is_string() && b.is_string()) {
        // (Two atoms -- string literals among them -- are the same text only as the same cell, and these bits differ.)
        return a.as_string()->interned() && b.as_string()->interned() && !Engine::multi_heap() ? 0 : 2;
    }
    if ((a.is_bigint() && b.is_bigint()) || (a.is_symbol() && b.is_symbol())) return 2;
    return 0;
}

// Whether `a == b` is settled by the values' own bits when the pair is not two finite
// numbers (those are compared as doubles): 0 false, 1 true, 2 not settled. A nullish value
// equals only another nullish one -- an object against null or undefined is simply not
// equal, and `x != null` must never run x's valueOf -- two objects are equal when they are
// the same object (no coercion happens between two objects), and two booleans compare by
// their bits. Everything that needs a conversion (a number against a string, a boolean
// against anything else, an object against a primitive) and the content-compared kinds are
// apply_operator's. Mirrors its EQUAL/NOT_EQUAL cases.
[[gnu::always_inline]] inline int loose_equal_quick(const Value& a, const Value& b) {
    const bool a_nullish = a.is_nullish();
    const bool b_nullish = b.is_nullish();
    if (a_nullish || b_nullish) return a_nullish && b_nullish;
    if ((a.is_object() || a.is_function()) && (b.is_object() || b.is_function())) {
        return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
    }
    if (a.is_boolean() && b.is_boolean()) return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
    return 2;
}

// `object instanceof Function` for the case the loop in OrdinaryHasInstance is the
// whole answer: nothing anywhere has its own Symbol.hasInstance, the right side is
// an unbound function with an object-valued prototype, and no Proxy (whose
// getPrototypeOf trap can run code) is on the left or in its chain. Anything else
// is left to apply_operator, which also owns every error. Settles `out` and returns
// true when it answered.
inline bool instanceof_quick(const Value& l, const Value& r, bool& out) {
    if (!r.is_function() || !l.is_object() || !Object::has_instance_protector_intact()) return false;
    static const std::string kBoundTarget = "__bound_target__";
    Function* ctor = r.as_function();
    // Only a native can be a bound function (bind() makes one), and a function with a
    // compiled body is asked nothing: the internal-slot lookup is a map probe.
    if (ctor->is_native() && ctor->has_internal_slot(kBoundTarget)) return false;
    const Object* target = ctor->get_function_prototype();
    if (!target) {
        // (A native's `prototype` may be anything a script defined on it, a getter too: that is the general path's to run, once.)
        if (ctor->is_native()) return false;
        const Value prototype = ctor->constructor_prototype();
        if (!prototype.is_object()) return false;
        target = prototype.as_object();
    }
    const Object* o = l.as_object();
    if (o->get_type() == Object::ObjectType::Proxy) return false;
    for (const Object* p = o->get_prototype_raw(); p; p = p->get_prototype_raw()) {
        if (p->get_type() == Object::ObjectType::Proxy) return false;
        if (p == target) { out = true; return true; }
    }
    out = false;
    return true;
}

// `string + string`, `string + integer` and `integer + string`: the concatenation and nothing else, without the
// generic operator's conversions. The integer is written as its decimal digits, which is what ToString gives an integral
// double of this size; anything else (a fraction, an infinity, a big magnitude) is left to the general path.
inline bool add_strings_fast(const Value& l, const Value& r, Value& out) {
    auto digits = [](const Value& v, char* buf) -> size_t {
        if (!v.is_finite_double()) return 0;
        const double d = v.as_finite_double();
        if (d != std::floor(d) || d > 1e15 || d < -1e15 || (d == 0 && std::signbit(d))) return 0;
        const auto res = std::to_chars(buf, buf + 24, static_cast<long long>(d));
        return static_cast<size_t>(res.ptr - buf);
    };
    char buf[24];
    if (l.is_string()) {
        String* rs;
        if (r.is_string()) rs = r.as_string();
        else if (const size_t n = digits(r, buf)) rs = String::make_flat_string(std::string(buf, n));
        else return false;
        out = Value(String::make_concat(l.as_string(), rs));
        return true;
    }
    if (r.is_string()) {
        if (const size_t n = digits(l, buf)) {
            out = Value(String::make_concat(String::make_flat_string(std::string(buf, n)), r.as_string()));
            return true;
        }
    }
    return false;
}

// The operand pairs that need no conversion able to run script or throw, answered without apply_operator: two strings compared
// for equality, and numbers mixed with booleans, null and undefined in arithmetic and ordering.
[[gnu::always_inline]] inline bool binary_primitive_quick(BinOp op, const Value& l, const Value& r, Value& out) {
    switch (op) {
    case BinOp::STRICT_EQUAL: case BinOp::STRICT_NOT_EQUAL: case BinOp::EQUAL: case BinOp::NOT_EQUAL: {
        // `==` of two of undefined, null, a boolean and a number (IsLooselyEqual with no object, string, symbol or bigint): undefined and null equal only each other,
        // and anything else is compared as a number (a boolean is 0 or 1).
        if ((op == BinOp::EQUAL || op == BinOp::NOT_EQUAL) && !l.is_string() && !r.is_string()) {
            auto nullish = [](const Value& v) { return v.is_undefined() || v.is_null(); };
            auto numeric = [](const Value& v, double& n) {
                if (v.is_number()) n = v.as_number();
                else if (v.is_boolean()) n = v.as_boolean() ? 1.0 : 0.0;
                else return false;
                return true;
            };
            double a, b;
            bool equal;
            if (nullish(l) || nullish(r)) {
                if (!(nullish(l) || numeric(l, a)) || !(nullish(r) || numeric(r, b))) return false;
                equal = nullish(l) && nullish(r);
            } else if (numeric(l, a) && numeric(r, b)) {
                equal = a == b;
            } else {
                return false;
            }
            out = Value(equal == (op == BinOp::EQUAL));
            return true;
        }
        if (!l.is_string() || !r.is_string()) return false;
        const String* ls = l.as_string();
        const String* rs = r.as_string();
        const bool equal = ls == rs || (!(ls->interned() && rs->interned() && !Engine::multi_heap()) && ls->str() == rs->str());
        out = Value(equal == (op == BinOp::STRICT_EQUAL || op == BinOp::EQUAL));
        return true;
    }
    case BinOp::ADD: case BinOp::SUBTRACT: case BinOp::MULTIPLY:
    case BinOp::LESS_THAN: case BinOp::GREATER_THAN: case BinOp::LESS_EQUAL: case BinOp::GREATER_EQUAL: {
        // A string and a number joined: the number's text made in place (nothing to observe; far from the length limit, nothing to throw).
        if (op == BinOp::ADD && l.is_string() && r.is_number() && l.as_string()->byte_size() < String::kMaxBytes - Value::kNumberCharsMax) {
            out = Value(String::concat_number(l.as_string(), r.as_number(), false));
            return true;
        }
        if (op == BinOp::ADD && l.is_number() && r.is_string() && r.as_string()->byte_size() < String::kMaxBytes - Value::kNumberCharsMax) {
            out = Value(String::concat_number(r.as_string(), l.as_number(), true));
            return true;
        }
        // Two strings compared (`ch < 'a'`, a sort's comparator): by their code units, which for two ASCII strings is the order of their bytes.
        if (op != BinOp::ADD && op != BinOp::SUBTRACT && op != BinOp::MULTIPLY && l.is_string() && r.is_string()) {
            const String* ls = l.as_string();
            const String* rs = r.as_string();
            if (ls->is_link() || rs->is_link() || !ls->is_ascii() || !rs->is_ascii()) return false;
            const std::string& a = ls->str();
            const std::string& b = rs->str();
            const int c = a.compare(b);
            switch (op) {
            case BinOp::LESS_THAN: out = Value(c < 0); return true;
            case BinOp::GREATER_THAN: out = Value(c > 0); return true;
            case BinOp::LESS_EQUAL: out = Value(c <= 0); return true;
            default: out = Value(c >= 0); return true;
            }
        }
        auto number = [](const Value& v, double& n) {
            if (v.is_number()) n = v.as_number();
            else if (v.is_boolean()) n = v.as_boolean() ? 1.0 : 0.0;
            else if (v.is_null()) n = 0.0;
            else if (v.is_undefined()) n = std::numeric_limits<double>::quiet_NaN();
            else return false;
            return true;
        };
        double a, b;
        if (!number(l, a) || !number(r, b)) return false;
        double result;
        switch (op) {
        case BinOp::ADD: result = a + b; break;
        case BinOp::SUBTRACT: result = a - b; break;
        case BinOp::MULTIPLY: result = a * b; break;
        case BinOp::LESS_THAN: out = Value(a < b); return true;
        case BinOp::GREATER_THAN: out = Value(a > b); return true;
        case BinOp::LESS_EQUAL: out = Value(a <= b); return true;
        default: out = Value(a >= b); return true;
        }
        out = std::isnan(result) ? Value::nan() : std::isinf(result) ? (result > 0 ? Value::positive_infinity() : Value::negative_infinity()) : Value(result);
        return true;
    }
    case BinOp::BITWISE_AND: case BinOp::BITWISE_OR: case BinOp::BITWISE_XOR:
    case BinOp::LEFT_SHIFT: case BinOp::RIGHT_SHIFT: case BinOp::UNSIGNED_RIGHT_SHIFT: {
        // ToInt32 of a number, a boolean, null or undefined observes nothing.
        auto int32 = [](const Value& v, int32_t& n) {
            if (v.is_number()) n = js_to_int32(v.as_number());
            else if (v.is_boolean()) n = v.as_boolean() ? 1 : 0;
            else if (v.is_null() || v.is_undefined()) n = 0;
            else return false;
            return true;
        };
        int32_t a, b;
        if (!int32(l, a) || !int32(r, b)) return false;
        switch (op) {
        case BinOp::BITWISE_AND: out = Value(static_cast<double>(a & b)); break;
        case BinOp::BITWISE_OR: out = Value(static_cast<double>(a | b)); break;
        case BinOp::BITWISE_XOR: out = Value(static_cast<double>(a ^ b)); break;
        case BinOp::LEFT_SHIFT: out = Value(static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(a) << (b & 31)))); break;
        case BinOp::RIGHT_SHIFT: out = Value(static_cast<double>(a >> (b & 31))); break;
        default: out = Value(static_cast<double>(static_cast<uint32_t>(a) >> (b & 31))); break;
        }
        return true;
    }
    default:
        return false;
    }
}

// Routes through the shared apply_operator so VM and tree-walker semantics can't drift.
// A plain object's ToPrimitive for the number and default hints, where the realm's own Object.prototype.valueOf and toString answer it with no
// @@toPrimitive and no @@toStringTag on the way: "[object Object]", with no lookup by name and no call (Box2D compares objects with `<` in its broad
// phase, and each such compare cost some twelve thousand instructions). Learned per (shape, prototype) by looking at the chain's own properties, which
// runs nothing, and then only checked: the same shape (the object's own keys) and prototype, no sweep since (the pointers it keeps), the prototype epoch
// (a key added to or removed from a prototype, a prototype changed or a method in a prototype's slot written over) and the descriptor epoch (an accessor
// anywhere) as they were, and the two methods' values where they were found still the intrinsics. Anything else is the general path's.
struct DefaultPrimMemo {
    Shape* shape = nullptr;
    Object* proto = nullptr;
    uint64_t gen = ~0ull, pepoch = 0, depoch = 0;
    bool ok = false;
    const Value* vo_slot = nullptr;              // where valueOf was found: a shape slot or a descriptor
    const PropertyDescriptor* vo_desc = nullptr;
    const Value* ts_slot = nullptr;
    const PropertyDescriptor* ts_desc = nullptr;
    uint64_t vo_bits = 0, ts_bits = 0;
};
constexpr size_t kPrimMemo = 64;
constinit thread_local DefaultPrimMemo g_prim_memo[kPrimMemo];
const bool g_prim_memo_on = [] { const char* e = std::getenv("QUANTA_PRIM_MEMO"); return !(e && e[0] == '0'); }();
constexpr uint8_t kIntrinsicObjectToString = 5, kIntrinsicObjectValueOf = 6;

inline uint64_t prim_memo_read(const Value* slot, const PropertyDescriptor* desc) {
    return std::bit_cast<uint64_t>(slot ? *slot : desc->get_value());
}

[[gnu::noinline]] bool prim_memo_learn(Object* o, DefaultPrimMemo& m) {
    m.ok = false;
    Symbol* tp = Symbol::get_well_known(Symbol::TO_PRIMITIVE);
    Symbol* tag = Symbol::get_well_known(Symbol::TO_STRING_TAG);
    if (!tp || !tag) return false;
    const std::string tp_key = tp->to_property_key(), tag_key = tag->to_property_key();
    static const std::string kValueOf = "valueOf", kToString = "toString";
    bool have_vo = false, have_ts = false;
    int depth = 0;
    for (Object* p = o; p; p = p->get_prototype_raw()) {
        if (++depth > 16 || p->get_type() != Object::ObjectType::Ordinary) return false;
        auto own = [&](const std::string& key, const Value*& slot, const PropertyDescriptor*& desc) -> int {   // 0 absent, 1 data, -1 anything else
            slot = nullptr;
            desc = nullptr;
            if (const PropertyDescriptor* pd = p->find_descriptor_override(key)) {
                if (!pd->is_data_descriptor()) return -1;
                desc = pd;
                return 1;
            }
            if (const Value* v = p->find_slot_value(key)) { slot = v; return 1; }
            return 0;
        };
        const Value* sv;
        const PropertyDescriptor* sd;
        if (own(tp_key, sv, sd) != 0 || own(tag_key, sv, sd) != 0) return false;
        if (!have_vo) {
            const int r = own(kValueOf, sv, sd);
            if (r < 0) return false;
            if (r) { have_vo = true; m.vo_slot = sv; m.vo_desc = sd; }
        }
        if (!have_ts) {
            const int r = own(kToString, sv, sd);
            if (r < 0) return false;
            if (r) { have_ts = true; m.ts_slot = sv; m.ts_desc = sd; }
        }
    }
    if (!have_vo || !have_ts) return false;
    const Value vo = std::bit_cast<Value>(prim_memo_read(m.vo_slot, m.vo_desc)), ts = std::bit_cast<Value>(prim_memo_read(m.ts_slot, m.ts_desc));
    if (!vo.is_function() || vo.as_function()->intrinsic() != kIntrinsicObjectValueOf) return false;
    if (!ts.is_function() || ts.as_function()->intrinsic() != kIntrinsicObjectToString) return false;
    m.vo_bits = std::bit_cast<uint64_t>(vo);
    m.ts_bits = std::bit_cast<uint64_t>(ts);
    m.ok = true;
    return true;
}

inline bool default_primitive_quick(const Value& v, Value& out) {
    if (!g_prim_memo_on || !v.is_object()) return false;
    Object* o = v.as_object();
    if (o->get_type() != Object::ObjectType::Ordinary || o->has_any_descriptor_override()) return false;
    Shape* sh = o->get_shape();
    if (!sh) return false;
    Object* proto = o->get_prototype_raw();
    DefaultPrimMemo& m = g_prim_memo[static_cast<size_t>(((reinterpret_cast<uintptr_t>(sh) >> 5) * 0x9E3779B97F4A7C15ull + (reinterpret_cast<uintptr_t>(proto) >> 5) * 0x165667B19E3779F9ull) >> 40) & (kPrimMemo - 1)];
    const uint64_t gen = Collector::sweep_generation(), pe = Object::proto_epoch(), de = Object::descriptor_epoch();
    if (m.shape != sh || m.proto != proto || m.gen != gen || m.pepoch != pe || m.depoch != de) {
        m.shape = sh;
        m.proto = proto;
        m.gen = gen;
        m.pepoch = pe;
        m.depoch = de;
        prim_memo_learn(o, m);
    }
    if (!m.ok || prim_memo_read(m.vo_slot, m.vo_desc) != m.vo_bits || prim_memo_read(m.ts_slot, m.ts_desc) != m.ts_bits) return false;
    String* s = String::make_flat_ascii("[object Object]", 15);
    if (!s) return false;
    out = Value(s);
    return true;
}

inline Value binary_slow(Context& ctx, BinOp op, const Value& l, const Value& r) {
    // (An operation that takes the primitive of each object it is given: an object both sides of whose conversion the memo answers is its string.)
    const bool converts = (op >= BinOp::ADD && op <= BinOp::EXPONENT) || (op >= BinOp::LESS_THAN && op <= BinOp::GREATER_EQUAL) ||
                          (op >= BinOp::BITWISE_AND && op <= BinOp::UNSIGNED_RIGHT_SHIFT);
    if (converts && (l.is_object() || r.is_object())) {
        Value lp = l, rp = r;
        if ((!l.is_object() || default_primitive_quick(l, lp)) && (!r.is_object() || default_primitive_quick(r, rp))) return binary_slow(ctx, op, lp, rp);
    }
    if (op == BinOp::ADD) {
        Value sum;
        if (add_strings_fast(l, r, sum)) return sum;
    }
    if (Value quick; binary_primitive_quick(op, l, r, quick)) return quick;
    if (op == BinOp::STRICT_EQUAL || op == BinOp::STRICT_NOT_EQUAL) {
        const int q = strict_equal_quick(l, r);
        if (q != 2) return Value((q == 1) == (op == BinOp::STRICT_EQUAL));
    } else if (op == BinOp::INSTANCEOF) {
        bool result;
        if (instanceof_quick(l, r, result)) return Value(result);
    }
    return BinaryExpression::apply_operator(ctx, op, l, r);
}

inline Object* as_object_like(const Value& v) {
    if (v.is_function()) return static_cast<Object*>(v.as_function());
    if (v.is_object()) return v.as_object();
    return nullptr;
}

// Mirrors append_spread_values' own fast-path condition (a plain Array
// while the iterator protector holds, see call.cpp): when the spread
// source is that shape and no longer than `max`, fills buf directly with
// get_element and returns true, so a caller with a stack array can skip
// the heap vector append_spread_values' general path needs for anything
// else. False leaves buf untouched -- every other shape (a real iterable,
// an array past max, or one the protector no longer covers) is exactly
// what that general path is for.
inline bool try_spread_small_array(const Value& source, Value* buf, uint32_t max, uint32_t& out_count) {
    if (!source.is_object() && !source.is_function()) return false;
    Object* obj = source.is_function() ? static_cast<Object*>(source.as_function()) : source.as_object();
    if (!Object::array_iterates_plainly(obj)) return false;
    const uint32_t length = obj->get_length();
    if (length > max) return false;
    for (uint32_t i = 0; i < length; i++) buf[i] = obj->get_element(i);
    out_count = length;
    return true;
}

// A canonical array-index string per spec 6.1.7 (CanonicalNumericIndexString-ish
// for strings): no leading zero (except "0" itself), digits only, round-trips.
bool key_is_canonical_index(const std::string& s, size_t& out_index) {
    if (s.empty()) return false;
    if (s == "0") { out_index = 0; return true; }
    if (s[0] < '1' || s[0] > '9') return false;
    // (Read here rather than by strtoul, as strtoul reads it: a value past the largest unsigned long is that largest one.)
    unsigned long v = 0;
    bool over = false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const unsigned long d = static_cast<unsigned long>(c - '0');
        if (!over && v > (std::numeric_limits<unsigned long>::max() - d) / 10) over = true;
        if (!over) v = v * 10 + d;
    }
    out_index = over ? static_cast<size_t>(std::numeric_limits<unsigned long>::max()) : static_cast<size_t>(v);
    return true;
}

// Forward decl: defined below, needed here since get_primitive_named's new
// prototype-property cache reuses the same (shape, slot_index) learn helper
// GetNamed's own receiver-shape cache uses.
inline bool shape_fast_path_ok(Object::ObjectType t);
void learn_feedback(FeedbackSlot* fb_slot, Shape* shape, uint32_t slot_index,
                     bool is_accessor = false, const Object* receiver = nullptr);

// write_barrier(owner) (see below) only re-remembers the one calling Function
// instance, so its own trace() re-visits the shared chunk next cycle -- it
// says nothing to FunctionExecutable::gc_trace_roots's separate, unconditional
// walk (BytecodeChunk/FunctionExecutable are plain C++ objects, not GC cells,
// so they cannot be write-barriered directly). This is the signal that lets
// that walk skip a chunk whose feedback hasn't changed since it was last
// traced -- called alongside every existing write_barrier(owner) that stores
// a new GC-cell reference into a chunk-shared (not per-instance) feedback
// entry. owner may be null (an ownerless top-level/run_expression chunk,
// already covered separately by ChunkFeedbackRoot/chunk_roots()).
inline void mark_owner_feedback_dirty(Function* owner) {
    if (owner) owner->get_executable()->mark_feedback_dirty();
}

// Mirrors MemberExpression::evaluate's primitive-receiver branch.
Value get_primitive_named(Context& ctx, const Value& prim, const std::string& name,
                           FeedbackSlot* fb_slot, Function* owner, bool rooted) {
    // A miss and a site that has never learned are the same answer, so the
    // reads below work off whatever body there is, if any.
    FeedbackBody* fb = fb_slot ? fb_slot->peek() : nullptr;
    if (prim.is_string()) {
        // Straight off the String, not through to_string(): that returns by
        // value, so every `.length` read used to copy the whole buffer before
        // scanning it, and both halves are O(length).
        if (name == "length") {
            if (fb_slot && rooted && !(fb && fb->str_length)) fb_slot->ensure().str_length = true;
            return Value(static_cast<double>(prim.as_string()->utf16_length()));
        }
        size_t idx;
        if (key_is_canonical_index(name, idx)) {
            int32_t unit = prim.as_string()->code_unit_at(idx);
            if (unit < 0) return Value();  // out of range: no such own property
            return Value(encode_utf16_unit(static_cast<uint32_t>(unit)));
        }
    }
    using PK = Context::PrimitiveKind;
    PK kind = prim.is_string() ? PK::String
        : prim.is_number() ? PK::Number
        : prim.is_bigint() ? PK::BigInt
        : prim.is_boolean() ? PK::Boolean
        : prim.is_symbol() ? PK::Symbol
        : PK::Count;
    if (kind == PK::Count) return Value();
    // The realm intrinsic, not `globalThis.String.prototype`: reassigning the
    // global binding must not change what a string's methods resolve to, and
    // going through it cost a scope lookup and a property read every time.
    Object* proto_obj = Context::primitive_prototype(kind);
    if (!proto_obj) return Value();

    // Mono/poly cache keyed on proto_obj's OWN shape (every string shares the
    // same String.prototype, etc.) -- not the receiver's shape, which is why
    // this is a separate check from GetNamed's own receiver-shape cache even
    // though it shares the same fb/kMaxEntries budget (proto_obj's Shape* is
    // always distinct from any real receiver's shape, so entries from each
    // never collide/alias, they just compete for the same 4 slots).
    // A builtin prototype method lives in the descriptor map, so the two
    // lookups below are what every `"str".method` in the program pays. The
    // descriptor's address is stable while the epoch holds -- insert, attribute
    // change and erase all move it -- so the site can point straight at it.
    // Only the lookups are skipped, not the prototype resolution above: nothing
    // guards `String.prototype` itself being reassigned.
    if (fb && fb->prim_valid() && fb->prim_proto() == proto_obj &&
        fb->prim_desc_epoch() == Object::descriptor_epoch()) {
        if (!fb->prim_is_getter()) return fb->prim_value();
        Function* getter = as_function(as_object_like(fb->prim_value()));
        return getter ? getter->call_register_args(ctx, {}, prim) : Value();
    }

    // One descriptors_ lookup, reused for the descriptor below: asking
    // has_descriptor_override() and then get_property_descriptor() scanned the
    // same map for the same key with no mutation in between, and a builtin
    // prototype's methods all live in that map, so this ran on every
    // `"str".method` in the program. Same consolidation get_named already made.
    PropertyDescriptor* override_desc = proto_obj->find_descriptor_override(name);
    Shape* proto_shape = proto_obj->get_shape();
    const bool ordinary_proto = proto_obj->get_type() == Object::ObjectType::Ordinary &&
                                !override_desc &&
                                !(proto_shape && proto_shape->is_accessor_slot(name));
    bool cacheable = fb && !fb->mega && ordinary_proto;
    if (cacheable) {
        Shape* shape = proto_obj->get_shape();
        for (uint8_t i = 0; i < fb->count; i++) {
            if (fb->entries[i].shape() == shape) {
                if (!fb->entries[i].is_accessor) {
                    const Value* slot = proto_obj->get_shape_slot_unchecked(fb->entries[i].slot_index);
                    if (slot) return *slot;
                }
                break;
            }
        }
    }
    PropertyDescriptor desc = proto_obj->get_property_descriptor(name);
    // Learn from what that call produced, rather than from the descriptor it
    // read: only this value has been through whatever the call does on the way.
    if (fb_slot && rooted && (desc.is_accessor_descriptor() || desc.has_value())) {
        fb = &fb_slot->ensure();
        Collector::write_barrier(owner);
        mark_owner_feedback_dirty(owner);
        if (desc.is_accessor_descriptor() || proto_obj->note_descriptor_value_cached(name)) {
            fb->rare().prim_proto = proto_obj;
            fb->rare().prim_is_getter = desc.is_accessor_descriptor();
            fb->rare().prim_value = fb->prim_is_getter() ? Value(desc.get_getter()) : desc.get_value();
            fb->rare().prim_desc_epoch = Object::descriptor_epoch();
            fb->rare().prim_valid = true;
        }
    }
    if (desc.is_accessor_descriptor()) {
        if (!desc.has_getter()) return Value();
        Function* getter = as_function(desc.get_getter());
        return getter ? getter->call_register_args(ctx, {}, prim) : Value();
    }
    if (fb_slot && !(fb && fb->mega) && ordinary_proto && desc.has_value()) {
        Shape* s = proto_shape;
        int32_t idx = s ? s->find_slot(name) : -1;
        if (idx >= 0) learn_feedback(fb_slot, s, static_cast<uint32_t>(idx));
    }
    return desc.has_value() ? desc.get_value() : proto_obj->get_property(name);
}

// Same shape as the tree-walker's primitive assignment fallback.
void set_primitive_named(Context& ctx, const Value& prim, const std::string& name, const Value& value) {
    const char* ctor_name = prim.is_string() ? "String"
        : prim.is_number() ? "Number"
        : prim.is_bigint() ? "BigInt"
        : prim.is_boolean() ? "Boolean"
        : prim.is_symbol() ? "Symbol"
        : nullptr;
    if (ctor_name) {
        Value ctor = ctx.get_binding(ctor_name);
        if (!ctx.has_exception() && ctor.is_function()) {
            Value proto = ctor.as_function()->get_property("prototype");
            Object* level = (!ctx.has_exception() && proto.is_object()) ? proto.as_object() : nullptr;
            while (level) {
                if (level->get_type() == Object::ObjectType::Proxy) {
                    static_cast<Proxy*>(level)->set_trap(Value(name), value, prim);
                    return;
                }
                PropertyDescriptor desc = level->get_property_descriptor(name);
                if (desc.is_accessor_descriptor()) {
                    if (desc.has_setter()) {
                        Function* setter = as_function(desc.get_setter());
                        if (setter) setter->call(ctx, {value}, prim);
                    }
                    return;
                }
                if (desc.has_value()) break;
                level = level->get_prototype();
            }
        }
    }
    if (ctx.has_exception()) return;
    if (ctx.is_strict_mode()) {
        ctx.throw_type_error("Cannot create property on primitive value");
    }
}

// Records a newly-observed (shape, slot) pair for a call site. Dedups
// against entries already present: SetNamed in particular can re-derive the
// same shape it already has cached (e.g. many objects from one constructor
// converging on one shape after their last field is added), and inserting a
// duplicate would burn through the fixed budget without ever caching an
// actually-distinct shape, tripping mega early for no benefit.
void learn_feedback(FeedbackSlot* fb_slot, Shape* shape, uint32_t slot_index, bool is_accessor,
                    const Object* receiver) {
    // Reaching here is the site learning something, so the body exists
    // from this point on.
    FeedbackBody& fb = fb_slot->ensure();
    // A site that gave up stays given up, which is what lets going mega empty
    // the table below.
    if (fb.mega) return;
    // What the own-property fast path may serve: a plain data slot on a type it is allowed for.
    // Everything else is stored with the slow mark and found by the general handler's scan.
    // (A function's word too: the callers admit one only for a name Function::get_property does not answer itself, and the word carries the type.)
    const uint64_t fast_word = (receiver && !is_accessor && (shape_fast_path_ok(receiver->get_type()) || receiver->get_type() == Object::ObjectType::Function))
                                   ? receiver->raw_shape_word() : 0;
    for (uint8_t i = 0; i < fb.count; i++) {
        if (fb.entries[i].shape() == shape) {
            fb.entries[i].is_accessor = is_accessor;
            if (fast_word && ((fb.entries[i].word ^ fast_word) & ~FeedbackBody::Entry::kApart) == 0) fb.entries[i].met(fast_word);
            else fb.entries[i].set(shape, fast_word);
            return;
        }
    }
    if (fb.count < FeedbackSlot::kMaxEntries) {
        fb.entries.ensure(fb.count);
        FeedbackBody::Entry& e = fb.entries[fb.count++];
        e.slot_index = slot_index;
        e.is_accessor = is_accessor;
        e.set(shape, fast_word);
    } else {
        // Emptied as well as marked, so a live first entry is by itself proof
        // that the site is still caching: the read path then asks one question
        // where it asked three. Every other reader already tests mega before
        // it looks at the table.
        fb.mega = true;
        fb.count = 0;
        fb.entries[0].clear();
    }
}

// GetNamed/SetNamed's shape-slot fast paths below all gate on
// ObjectType::Ordinary before trusting get_shape_slot_unchecked -- sound for
// Ordinary since nothing else touches its property storage, but needlessly
// narrow: Object::get_property/set_property/has_own_property/
// get_own_property_keys/get_property_descriptor/set_property_descriptor/
// has_property/delete_property (Object.cpp, one switch each) never carry a
// case for Date, RegExp, Error or Promise either -- none of the four
// classes backing them (Error.h, RegExp.h, Promise.h; Date is a plain
// Object with no subclass at all) overrides any of the eight -- so a shape
// slot answers a read or write on one of them exactly as soundly as it
// already does for Ordinary. Every other non-Ordinary tag names a real
// override somewhere in that list (Array's own length/dense-element path
// already has its own fast path ahead of this check at every site that
// needs it, so it stays out of this list on purpose) and must stay off
// this path.
inline bool shape_fast_path_ok(Object::ObjectType t) {
    using OT = Object::ObjectType;
    // One bit test against a constant mask rather than five compares: this runs
    // on every property read and write, ahead of the cache lookup.
    constexpr uint32_t kMask = (1u << static_cast<unsigned>(OT::Ordinary)) |
                               (1u << static_cast<unsigned>(OT::Date)) |
                               (1u << static_cast<unsigned>(OT::RegExp)) |
                               (1u << static_cast<unsigned>(OT::Error)) |
                               (1u << static_cast<unsigned>(OT::Promise));
    return (kMask >> (static_cast<unsigned>(t) & 31u)) & 1u;
}

// The receivers whose own properties are the plain object's: the types above, and an embedder's object whose type has no hooks (a DOM node), whose own properties are kept in
// shape slots as any object's. (A page keeps its state on its elements: every such read and write was the general one.)
inline bool plain_receiver(const Object* o) {
    if (shape_fast_path_ok(o->get_type())) return true;
    if (o->get_type() != Object::ObjectType::Custom) return false;
    const CustomObjectBase* custom = static_cast<const CustomObjectBase*>(o);
    return custom->get_custom_kind() == CustomObjectBase::CustomKind::Host &&
           !static_cast<const DOMObject*>(custom)->answers_with_hooks();
}

// Function::get_property intercepts exactly these five names before an
// own-or-prototype lookup would ever run (arguments/caller: poison-pilled
// or legacy-undefined on a strict/non-native function; name/length:
// live-computed, not a stable descriptor; prototype: lazily materialized).
// Every other name -- every builtin on Function.prototype (call/apply/
// bind/toString/constructor/Symbol.hasInstance) and any user-added one --
// falls through Function::get_property exactly like Object::get_property
// would, so a read of it is as cacheable as an Ordinary receiver's. Shared
// by get_named's exotic_proto_ok/holder_ok and h_GetNamedRest's own inline
// copy of the same check, so the one list stays the one source of truth.
inline bool function_proto_read_cacheable(const std::string& name) {
    return name != "arguments" && name != "caller" && name != "name" &&
           name != "length" && name != "prototype";
}

// Like learn_feedback, but a duplicate from_shape REFRESHES the entry rather
// than no-opping: to_shape/slot_index are deterministic for (from_shape, key),
// but proto_epoch goes stale and a re-hit needs the current value to trust it.
//
// `prototype` is recorded only by SetNamed, whose cached fact ("no [[Set]]
// blocker on the chain") depends on which chain the receiver has. It is a real
// GC cell, so recording one needs it kept traced -- gated on `rooted`, not
// `owner`, for the same reason learn_proto's own callers gate on `rooted`:
// an ownerless top-level script chunk is traced anyway for the run via
// ChunkFeedbackRoot (see VM::run_script), so it needs no owner to barrier
// against. write_barrier(owner) is still called unconditionally when
// rooted -- it already no-ops safely on a null owner (Collector::
// write_barrier bails on `!cell` first), so this costs nothing when an
// owner-based chunk is the one actually being kept alive here instead.
void learn_transition(FeedbackSlot* fb_slot, Shape* from_shape, Shape* to_shape,
                       Object* prototype, uint32_t slot_index, uint64_t epoch,
                       Function* owner, bool rooted) {
    // Reaching here is the site learning something, so the body exists
    // from this point on.
    FeedbackBody& fb = fb_slot->ensure();
    if (prototype) {
        if (!rooted) return;
        Collector::write_barrier(owner);
        mark_owner_feedback_dirty(owner);
    }
    // Same shape AND same prototype: a constructor shared by several "classes" sees
    // the same shapes under different prototypes, and replacing on the shape alone
    // had each of them evict the last one on every write.
    for (uint8_t i = 0; i < fb.transition_count; i++) {
        if (fb.transitions[i].from_shape == from_shape && fb.transitions[i].prototype == prototype) {
            fb.transitions[i] = {from_shape, to_shape, prototype, slot_index, epoch};
            return;
        }
    }
    if (FeedbackSlot::TransitionEntry* entry = fb.next_transition()) {
        *entry = {from_shape, to_shape, prototype, slot_index, epoch};
    } else {
        fb.transition_mega = true;
    }
}

// GetNamed's inherited-property read cache. Dedups on {receiver_shape,
// prototype} (both must match -- see FeedbackSlot::ProtoEntry): a duplicate
// refreshes epoch/holder/slot in place, same reasoning as learn_transition.
// write_barrier(owner) covers holder/prototype being real GC cells stored
// into owner's (possibly already-old) BytecodeChunk.
void learn_proto(FeedbackSlot* fb_slot, const Object* receiver, Shape* receiver_shape, Object* prototype,
                  Object* holder, uint32_t slot_index, uint64_t epoch, Function* owner,
                  bool from_descriptor = false, const Value& cached = Value(),
                  uint64_t desc_epoch = 0, bool absent = false, bool is_getter = false,
                  bool is_setter = false) {
    // A dictionary-mode receiver has no shape, so its word would be the bare
    // type bits and match every other such object whatever it owns.
    if (!receiver_shape) return;
    // Reaching here is the site learning something, so the body exists
    // from this point on.
    FeedbackBody& fb = fb_slot->ensure();
    FeedbackSlot::ProtoEntry fresh;
    fresh.receiver_shape = receiver_shape;
    // receiver_shape is not always the receiver's current one (SetNamed learns
    // the shape from before the call), so the word is rebuilt from it rather
    // than read off the object.
    fresh.receiver_word = reinterpret_cast<uint64_t>(receiver_shape) |
                          (receiver->raw_shape_word() & (FeedbackBody::Entry::kTypeBits | FeedbackBody::Entry::kApart));
    fresh.prototype = prototype;
    fresh.proto_epoch = epoch;
    fresh.holder = holder;
    fresh.slot_index = slot_index;
    fresh.from_descriptor = from_descriptor;
    fresh.absent = absent;
    fresh.is_getter = is_getter;
    fresh.is_setter = is_setter;
    fresh.desc_epoch = desc_epoch;
    fresh.cached_value = cached;
    for (uint8_t i = 0; i < fb.proto_count; i++) {
        auto& pe = fb.proto_entries[i];
        if (pe.receiver_word == fresh.receiver_word && pe.prototype == prototype) {
            Collector::write_barrier(owner);
            mark_owner_feedback_dirty(owner);
            pe = fresh;
            return;
        }
    }
    if (FeedbackSlot::ProtoEntry* entry = fb.next_proto()) {
        Collector::write_barrier(owner);
        mark_owner_feedback_dirty(owner);
        *entry = fresh;
    } else {
        fb.proto_mega = true;
    }
}

// The remembered set records an old-to-young EDGE, and Collector::write_barrier
// opens with a heap probe to find out whether the container is an old cell at
// all. A number, a boolean or a nullish value creates no edge whatever the
// container turns out to be, so that probe can only ever conclude "nothing to
// record" for them. Only those four are waived -- a tag not named here,
// including any added later, still takes the barrier. Removing an edge never
// needs one: the collector's insertion barrier is Dijkstra-style.
inline void write_barrier_for(Object* obj, const Value& value) {
    if (value.is_number() || value.is_boolean() || value.is_undefined() || value.is_null()) return;
    Collector::write_barrier(obj);
}

// The getter behind %TypedArray%.prototype.length, answered without a call.
inline bool typed_length_getter(Function* getter, const Value& receiver, Value& out) {
    if (getter->intrinsic() != 2 || !receiver.is_object() || !receiver.as_object()->is_typed_array()) return false;
    out = Value(static_cast<double>(static_cast<TypedArrayBase*>(receiver.as_object())->length()));
    return true;
}

// Whether `length` read from this typed array is the original getter's answer: the array has nothing of its own that could
// shadow it and the chain above it still resolves `length` to that getter. The second is worked out once per receiver
// shape and prototype, and good while no prototype and no descriptor anywhere has changed.
// (A few of them: a program that reads the lengths of typed arrays of more than one kind -- each kind its own prototype -- went round one entry.)
struct TypedLengthCache { Shape* shape = nullptr; Object* proto = nullptr; uint64_t proto_epoch = 0, desc_epoch = 0; bool ok = false; };
constexpr int kTypedLengthWays = 4;
constinit thread_local TypedLengthCache g_typed_length[kTypedLengthWays];
constinit thread_local uint32_t g_typed_length_next = 0;

inline bool typed_length_ok(Object* obj) {
    if (obj->has_any_descriptor_override()) return false;
    Shape* shape = obj->get_shape();
    Object* proto = obj->get_prototype_raw();
    static thread_local const bool registered = ShapeCaches::on_forget([] { for (auto& e : g_typed_length) e = TypedLengthCache{}; });
    (void)registered;
    const uint64_t pe = Object::proto_epoch(), de = Object::descriptor_epoch();
    for (const TypedLengthCache& e : g_typed_length)
        if (e.shape == shape && e.proto == proto && e.proto_epoch == pe && e.desc_epoch == de) return e.ok;
    TypedLengthCache& c = g_typed_length[g_typed_length_next++ % kTypedLengthWays];
    bool ok = false;
    if (shape && shape->find_slot(std::string("length")) < 0) {
        for (Object* p = proto; p && p->get_type() == Object::ObjectType::Ordinary; p = p->get_prototype_raw()) {
            const PropertyDescriptor d = p->get_property_descriptor("length");
            if (d.is_accessor_descriptor()) {
                Function* g = d.has_getter() ? as_function(d.get_getter()) : nullptr;
                ok = g && g->intrinsic() == 2;
                break;
            }
            Shape* ps = p->get_shape();
            if (d.has_value() || !ps || ps->find_slot(std::string("length")) >= 0) break;   // shadowed by a data property, or not readable
        }
    }
    c = {shape, proto, Object::proto_epoch(), Object::descriptor_epoch(), ok};
    return ok;
}

// An embedder's object (a DOM node, a collection of them).
inline bool is_host_object(const Object* o) {
    return o->get_type() == Object::ObjectType::Custom &&
           static_cast<const CustomObjectBase*>(o)->get_custom_kind() == CustomObjectBase::CustomKind::Host;
}

// Custom objects whose named reads are the plain object ones (a generator, an iterator, a host object with no hooks): their methods sit on the prototype and
// nothing about the names is theirs, so a cached prototype entry is as good for them as for an ordinary object.
inline bool plain_custom_named(const Object* o) {
    if (o->get_type() != Object::ObjectType::Custom) return false;
    switch (static_cast<const CustomObjectBase*>(o)->get_custom_kind()) {
        case CustomObjectBase::CustomKind::Generator: case CustomObjectBase::CustomKind::AsyncGenerator:
        case CustomObjectBase::CustomKind::AsyncIterator: case CustomObjectBase::CustomKind::ArrayIterator:
        case CustomObjectBase::CustomKind::StringIterator: case CustomObjectBase::CustomKind::MapIterator:
        case CustomObjectBase::CustomKind::SetIterator:
            return true;
        // An embedder's object (a DOM node) whose type has no legacy or exotic hooks: its reads are the plain object's too (its getters and methods
        // sit on the prototype chain), so a cached prototype entry is as good for it as for any other receiver. The entry already holds the receiver's
        // shape and prototype (a Text and an Element do not share an entry) and is retired by the same epochs.
        case CustomObjectBase::CustomKind::Host:
            return !static_cast<const DOMObject*>(static_cast<const CustomObjectBase*>(o))->answers_with_hooks();
        default:
            return false;
    }
}

// A host object whose hooks answer indices only (a NodeList): a name that is not an index is read as the plain object reads it.
// A host object whose named properties a prototype's property hides (an HTMLCollection): a name found on its prototype chain, and not an index, is
// read as the plain object reads it. (One found nowhere is not: the named getter may answer it.)
inline bool host_prototype_names_plain(const Object* o) {
    return o->get_type() == Object::ObjectType::Custom &&
           static_cast<const CustomObjectBase*>(o)->get_custom_kind() == CustomObjectBase::CustomKind::Host &&
           static_cast<const DOMObject*>(static_cast<const CustomObjectBase*>(o))->legacy_prototype_names_plain();
}
inline bool host_names_plain(const Object* o) {
    return o->get_type() == Object::ObjectType::Custom &&
           static_cast<const CustomObjectBase*>(o)->get_custom_kind() == CustomObjectBase::CustomKind::Host &&
           static_cast<const DOMObject*>(static_cast<const CustomObjectBase*>(o))->legacy_names_plain();
}

// The property cache a megamorphic site falls back to. A site learns at most a few
// shapes (see FeedbackSlot::kMaxEntries); past that it used to resolve every read
// from scratch -- two hash lookups per object on the chain, about four hundred
// cycles. That is what a function shared by many classes does, and
// `this.initialize.apply(this, arguments)` in a "class" factory (the Prototype.js
// idiom) is exactly that: one function, every class's instances. This cache is
// shared by all sites, keyed on (receiver shape, interned name), so a read
// that any site has resolved before costs a few compares.
//
// What it holds is deliberately narrow: an Ordinary receiver with no descriptor
// overrides, and a plain data property in a shape slot, either its own or on
// the prototype chain with nothing between that could shadow it.
// Accessors, descriptor-map properties (class methods), absent keys and every
// exotic type stay with the general path. A "tried, not cacheable" entry stops a
// site that can never hit from re-deriving that on every read.
//
// Safety, since the entries keep raw pointers without keeping the cells alive:
//  - shapes are immortal (the transition tree owns them) and names are interned, so
//    comparing them by address is sound;
//  - the prototype and holder are not, and an address freed and reused would
//    otherwise match an entry that no longer describes it -- so every entry carries
//    the collector's sweep generation and is empty once any cell may have been freed;
//  - a prototype chain that changes in any way moves Object::proto_epoch(), and an
//    entry is valid for one epoch only, the rule FeedbackSlot::ProtoEntry follows.
struct MegaEntry {
    Shape* shape = nullptr;
    const std::string* name = nullptr;
    Object* proto = nullptr;    // the receiver's [[Prototype]] when learned (prototype entries)
    Object* holder = nullptr;   // the object whose slot holds the value
    uint64_t epoch = 0;
    uint64_t generation = ~0ull;
    uint32_t slot = 0;
    enum Kind : uint8_t { Unusable = 0, Own = 1, ProtoSlot = 2, Absent = 3 } kind = Unusable;
};
constexpr size_t kMegaEntries = 2048;
constinit thread_local MegaEntry g_mega[kMegaEntries];

// The receiver's prototype is part of the index. Instances of every "class" a shared
// constructor makes start from the same empty shape, so (shape, name) alone is one
// entry that twelve prototypes take turns evicting; with the prototype in the hash
// each of them keeps its own.
// Objects are allocated at a fixed stride, so neighbouring prototypes differ only in low
// bits that a shift-and-xor folds onto each other; each pointer is multiplied by an odd
// constant first and the table index is taken from the high bits of the sum.
inline size_t mega_hash(const void* a, const void* b, const void* c, size_t mask) {
    const uint64_t h = (reinterpret_cast<uintptr_t>(a) >> 5) * 0x9E3779B97F4A7C15ull +
                       (reinterpret_cast<uintptr_t>(b) >> 4) * 0xC2B2AE3D27D4EB4Full +
                       (reinterpret_cast<uintptr_t>(c) >> 5) * 0x165667B19E3779F9ull;
    return static_cast<size_t>(h >> 40) & mask;
}

inline MegaEntry& mega_entry(const Shape* shape, const std::string* name, const Object* proto) {
    static thread_local const bool registered = ShapeCaches::on_forget([] { for (MegaEntry& e : g_mega) e = MegaEntry{}; });
    return g_mega[mega_hash(shape, name, proto, kMegaEntries - 1)];
}

// A key the general path might answer from somewhere a shape slot does not show: an
// element, a private name, the legacy accessor.
inline bool mega_name_ok(const std::string& name) {
    return !name.empty() && !(name[0] >= '0' && name[0] <= '9') && name[0] != '#' && name != "__proto__";
}

inline bool mega_probe(const Object* obj, const std::string* name, Value& out) {
    if (obj->get_type() != Object::ObjectType::Ordinary) return false;
    Shape* shape = obj->get_shape();
    if (!shape || obj->has_any_descriptor_override()) return false;
    const MegaEntry& e = mega_entry(shape, name, obj->get_prototype_raw());
    if (e.shape != shape || e.name != name || e.generation != Collector::sweep_generation()) return false;
    if (e.kind == MegaEntry::Own) {
        const Value* slot = obj->get_shape_slot_unchecked(e.slot);
        if (!slot) return false;
        out = *slot;
        return true;
    }
    if (e.kind == MegaEntry::ProtoSlot && e.proto == obj->get_prototype_raw() && e.epoch == Object::proto_epoch()) {
        const Value* slot = e.holder->get_shape_slot_unchecked(e.slot);
        if (!slot) return false;
        out = *slot;
        return true;
    }
    if (e.kind == MegaEntry::Absent && e.proto == obj->get_prototype_raw() && e.epoch == Object::proto_epoch()) {
        out = Value();
        return true;
    }
    return false;
}

// mega_probe for a receiver already known to be an object, the Own and ProtoSlot cases only, for the optimized read's front (helper_rt_getnamed): small
// enough to be inlined there with nothing to save. (No entry is ever learned before mega_entry has registered the table's reset, so reading the table directly
// finds only entries made under it.)
[[gnu::always_inline]] inline bool mega_probe_quick(const Object* obj, const std::string* name, uint64_t& out) {
    if (obj->get_type() != Object::ObjectType::Ordinary || obj->has_any_descriptor_override()) return false;
    Shape* shape = obj->get_shape();
    Object* const proto = obj->get_prototype_raw();
    const MegaEntry& e = g_mega[mega_hash(shape, name, proto, kMegaEntries - 1)];
    if (e.shape != shape || e.name != name || e.generation != Collector::sweep_generation() || !shape) return false;
    const Object* holder;
    if (e.kind == MegaEntry::Own) holder = obj;
    else if (e.kind == MegaEntry::ProtoSlot && e.proto == proto && e.epoch == Object::proto_epoch()) holder = e.holder;
    else return false;
    const Value* slot = holder->get_shape_slot_unchecked(e.slot);
    if (!slot) return false;
    out = std::bit_cast<uint64_t>(*slot);
    return true;
}

// What a read that has no site to learn into (a computed key, `visitor["visit" + name]`) resolves to on the
// prototype chain, kept by (receiver shape, interned name, prototype). The shared cache above keeps shape
// slots only; every method of a class lives in its prototype's descriptor map, so a read of one through a key
// that is not a constant walked the chain with a descriptor built at each step. An entry is good for one
// proto_epoch (nothing on the chain changed) and, for a descriptor-map value, one descriptor_epoch (it was not
// redefined), and is empty once the collector has swept (it keeps a raw cell pointer, like MegaEntry).
struct ChainEntry {
    Shape* shape = nullptr;
    const std::string* name = nullptr;
    Object* proto = nullptr;
    Object* holder = nullptr;
    uint64_t value_bits = 0;
    uint64_t epoch = 0;
    uint64_t desc_epoch = 0;
    uint64_t generation = ~0ull;
    uint32_t slot = 0;
    uint32_t name_hash = 0;     // (the low half of the name's string hash, String::hash(): the entry is found by it, and the name compared)
    enum Kind : uint8_t { None = 0, Slot = 1, Desc = 2, Absent = 3 } kind = None;
};
constexpr size_t kChainEntries = 4096;
// (Found by the name's string hash, which a string cell keeps, rather than by its interned copy: a read through a computed key asked the intern
// table, hashing the key again, before it could look -- QUANTA_CHAIN_BY_HASH=0 goes back to that.)
inline bool chain_by_hash() { static const bool on = [] { const char* e = std::getenv("QUANTA_CHAIN_BY_HASH"); return !e || e[0] != '0'; }(); return on; }
inline size_t chain_index(const Shape* shape, size_t h, const Object* proto) {
    return mega_hash(shape, reinterpret_cast<const void*>(static_cast<uintptr_t>(h) << 4), proto, kChainEntries - 1);
}
constinit thread_local ChainEntry g_chain[kChainEntries];

inline bool chain_probe(const Object* obj, const std::string& name, Value& out, size_t name_hash = 0) {
    if (obj->get_type() != Object::ObjectType::Ordinary) return false;
    Shape* shape = obj->get_shape();
    if (!shape || obj->has_any_descriptor_override() || !mega_name_ok(name)) return false;
    Object* const proto = obj->get_prototype_raw();
    const ChainEntry* ep;
    if (chain_by_hash()) {
        const size_t h = name_hash ? name_hash : std::hash<std::string>{}(name);
        const ChainEntry& e = g_chain[chain_index(shape, h, proto)];
        if (e.kind == ChainEntry::None || e.shape != shape || e.name_hash != static_cast<uint32_t>(h) || e.proto != proto || !e.name || *e.name != name) return false;
        ep = &e;
    } else {
        const std::string* interned = Shape::intern_existing(name);
        if (!interned) return false;
        const ChainEntry& e = g_chain[mega_hash(shape, interned, proto, kChainEntries - 1)];
        if (e.kind == ChainEntry::None || e.shape != shape || e.name != interned || e.proto != proto) return false;
        ep = &e;
    }
    const ChainEntry& e = *ep;
    if (e.generation != Collector::sweep_generation() || e.epoch != Object::proto_epoch()) return false;
    switch (e.kind) {
        case ChainEntry::Slot: {
            const Value* slot = e.holder->get_shape_slot_unchecked(e.slot);
            if (!slot) return false;
            out = *slot;
            return true;
        }
        case ChainEntry::Desc:
            if (e.desc_epoch != Object::descriptor_epoch()) return false;
            out = std::bit_cast<Value>(e.value_bits);
            return true;
        case ChainEntry::Absent:
            out = Value();
            return true;
        default: return false;
    }
}

inline void chain_learn(const Object* obj, const std::string& name, ChainEntry::Kind kind, Object* holder, uint32_t slot, const Value& value) {
    if (obj->get_type() != Object::ObjectType::Ordinary || !mega_name_ok(name)) return;
    Shape* shape = obj->get_shape();
    if (!shape || obj->has_any_descriptor_override()) return;
    const std::string* interned = Shape::intern(name);
    Object* const proto = obj->get_prototype_raw();
    const size_t h = std::hash<std::string>{}(name);
    ChainEntry& e = g_chain[chain_by_hash() ? chain_index(shape, h, proto) : mega_hash(shape, interned, proto, kChainEntries - 1)];
    e.shape = shape;
    e.name = interned;
    e.name_hash = static_cast<uint32_t>(h);
    e.proto = proto;
    e.holder = holder;
    e.value_bits = std::bit_cast<uint64_t>(value);
    e.epoch = Object::proto_epoch();
    e.desc_epoch = Object::descriptor_epoch();
    e.generation = Collector::sweep_generation();
    e.slot = slot;
    e.kind = kind;
}

// Works out what a read of `name` on `obj` resolves to and records it, if it is a
// shape slot. Called after the general path has answered, so a miss costs a second
// walk once per (shape, name) per sweep generation, never per read.
inline void mega_learn(Object* obj, const std::string* name) {
    if (obj->get_type() != Object::ObjectType::Ordinary || !mega_name_ok(*name)) return;
    Shape* shape = obj->get_shape();
    if (!shape || obj->has_any_descriptor_override()) return;
    Object* const proto0 = obj->get_prototype_raw();
    MegaEntry& e = mega_entry(shape, name, proto0);
    // Already decided -- for an own property that is the end of it, but anything that was
    // answered from the prototype chain (a prototype slot, or "not cacheable") is only true
    // for this prototype in this epoch: an entry left from before the chain last changed
    // used to stop the site relearning, so it missed on every read until the next sweep.
    if (e.shape == shape && e.name == name && e.generation == Collector::sweep_generation() &&
        (e.kind == MegaEntry::Own || (e.proto == proto0 && e.epoch == Object::proto_epoch()))) return;
    MegaEntry fresh;
    fresh.shape = shape;
    fresh.name = name;
    fresh.proto = proto0;
    fresh.epoch = Object::proto_epoch();
    fresh.generation = Collector::sweep_generation();
    const int32_t own = shape->find_slot(*name);
    if (own >= 0) {
        if (shape->find_data_slot(*name) >= 0) { fresh.kind = MegaEntry::Own; fresh.slot = static_cast<uint32_t>(own); }
    } else {
        // The first holder of the name along the chain, or the end of the chain: a read that finds nothing is as
        // cacheable as one that finds a slot, for as long as the chain is as it was (proto_epoch).
        Object* p = proto0;
        int depth = 0;
        for (; p && depth < 16; depth++, p = p->get_prototype_raw()) {
            if (p->get_type() != Object::ObjectType::Ordinary) break;
            Shape* ps = p->get_shape();
            if (!ps) break;
            const int32_t at = ps->find_slot(*name);
            if (at < 0) {
                if (p->has_any_descriptor_override() && p->find_descriptor_override(*name)) break;   // the name lives in its map
                continue;                                                                           // not here: look further up
            }
            if (!p->has_any_descriptor_override() && ps->find_data_slot(*name) >= 0) {   // a data property; an accessor ends the search
                fresh.kind = MegaEntry::ProtoSlot;
                fresh.proto = proto0;
                fresh.holder = p;
                fresh.epoch = Object::proto_epoch();
                fresh.slot = static_cast<uint32_t>(at);
            }
            break;
        }
        if (!p && depth <= 16) {
            fresh.kind = MegaEntry::Absent;
            fresh.proto = proto0;
            fresh.epoch = Object::proto_epoch();
        }
    }
    e = fresh;
}

// The write-side counterpart: the shape a store that adds `name` moves an object to, for
// the sites that have seen more (shape, prototype) pairs than a site can hold (a constructor
// shared by a dozen "classes"). Keyed on the receiver's shape, the name and its
// prototype; valid for one proto_epoch and one sweep generation, for the reasons the
// read cache above gives. Only an Ordinary extensible receiver with no descriptor map
// at all is served, so nothing but the shape decides where the property goes.
struct MegaTransition {
    Shape* from = nullptr;
    Shape* to = nullptr;
    const std::string* name = nullptr;
    const Object* proto = nullptr;
    uint64_t epoch = 0;
    uint64_t generation = ~0ull;
};
constexpr size_t kMegaTransitions = 4096;
constinit thread_local MegaTransition g_mega_trans[kMegaTransitions];

inline MegaTransition& mega_transition_entry(const Shape* from, const std::string* name, const Object* proto) {
    return g_mega_trans[mega_hash(from, name, proto, kMegaTransitions - 1)];
}

inline Shape* mega_transition_probe(const Object* obj, const std::string* name) {
    if (obj->get_type() != Object::ObjectType::Ordinary || !obj->is_extensible()) return nullptr;
    Shape* from = obj->get_shape();
    if (!from || obj->has_any_descriptor_override()) return nullptr;
    const Object* proto = obj->get_prototype_raw();
    const MegaTransition& e = mega_transition_entry(from, name, proto);
    if (e.from != from || e.name != name || e.proto != proto || e.epoch != Object::proto_epoch() ||
        e.generation != Collector::sweep_generation()) return nullptr;
    return e.to;
}

inline void mega_transition_learn(Shape* from, Shape* to, const std::string& name, const Object* obj) {
    if (!from || !to || to == from || obj->get_type() != Object::ObjectType::Ordinary || !mega_name_ok(name)) return;
    // The shape must be `from` plus exactly this property: a store that ran an inherited
    // setter moves the object too, to a shape that has some other property the setter's
    // body added, and replaying that for a plain store would skip the setter.
    const int32_t at = to->find_slot(name);
    if (at < 0 || to->slot_count() != from->slot_count() + 1 ||
        static_cast<uint32_t>(at) != from->slot_count() || to->is_accessor_slot(name)) return;
    const std::string* key = Shape::intern_existing(name);
    if (!key) return;
    const Object* proto = obj->get_prototype_raw();
    MegaTransition& e = mega_transition_entry(from, key, proto);
    e = {from, to, key, proto, Object::proto_epoch(), Collector::sweep_generation()};
}

// A shape match alone doesn't prove "plain data slot, no override" -- both
// the hit check and the miss-path refill re-verify has_descriptor_override.
// has_descriptor_override is a fact about (obj, name), independent of which
// entry matches, so it's checked once per call (in `cacheable`) rather than
// once per scanned entry.
Value get_named(Context& ctx, const Value& receiver, const std::string& name,
                 FeedbackSlot* fb_slot, Function* owner, bool rooted) {
    // A site that has learned nothing has no body, and every read below
    // already reads a missing cache as a miss. Learning is gated on the slot
    // instead, since that is what brings a body into being.
    FeedbackBody* fb = fb_slot ? fb_slot->peek() : nullptr;
    if (receiver.is_null() || receiver.is_undefined()) {
        ctx.throw_type_error(std::string("Cannot read properties of ") + (receiver.is_null() ? "null" : "undefined") +
                             " (reading '" + name + "')");
        return Value();
    }
    Object* obj = as_object_like(receiver);
    if (!obj) return get_primitive_named(ctx, receiver, name, fb_slot, owner, rooted);

    // An arguments object's own `length`, read where it is instead of up the chain of general lookups.
    if (obj->get_type() == Object::ObjectType::Arguments && name.size() == 6 && name == "length") {
        if (const PropertyDescriptor* d = obj->find_descriptor_override(name); d && d->is_data_descriptor()) return d->get_value();
    }

    // A typed array's `length` is an accessor on the prototype chain; while that is still the original getter the length is
    // read straight off the array.
    if (obj->get_type() == Object::ObjectType::TypedArray && name.size() == 6 && name == "length" && typed_length_ok(obj)) {
        if (fb_slot && rooted && !(fb && fb->ta_length && !fb->ta_mixed && fb->ta_word == obj->raw_shape_word())) {
            FeedbackBody& b = fb_slot->ensure();
            b.ta_length = true;
            b.note_ta_view(obj->raw_shape_word(), static_cast<uint8_t>(static_cast<TypedArrayBase*>(obj)->get_array_type()));
        }
        return Value(static_cast<double>(static_cast<TypedArrayBase*>(obj)->length()));
    }

    // Array.length is always live-computed from elements_ (never reliably
    // mirrored in a shape slot -- push/index-growth never syncs one, only
    // an explicit `arr.length = N` assignment does), so it can never be
    // cached as a shape-slot value. Skip the whole descriptor dance below
    // and go straight to it, same as Object::get_property's own Array
    // branch -- but a defineProperty override (e.g. non-writable length)
    // still must win, so that rare case still falls through.
    // A dense array's length is its element count, and `length` can never be
    // an accessor -- defineProperty refuses to turn a non-configurable data
    // property into one -- so the count answers the read exactly. A length
    // moved away from the storage fails the check and takes the path below.
    if (obj->get_type() == Object::ObjectType::Array && name == "length" &&
        obj->has_only_dense_elements()) {
        if (fb_slot) fb_slot->ensure().array_length = true;
        return Value(static_cast<double>(obj->element_count()));
    }

    // An exotic host object answers for every property itself: not even an own accessor is read around it.
    if (obj->get_type() == Object::ObjectType::Custom && DOMObject::exotic_of(obj)) {
        return obj->get_property(name);
    }

    // An own data property of a dictionary-mode ordinary object, read where it is (the store's counterpart in set_named).
    if (obj->get_type() == Object::ObjectType::Ordinary && !obj->get_shape() && !name.empty() && !(name[0] >= '0' && name[0] <= '9') && name[0] != '#') {
        const PropertyDescriptor* pd = obj->find_descriptor_override(name);
        if (pd && pd->is_data_descriptor()) return pd->get_value();
        // Not an own property of a dictionary (one of the map's own keys, a descriptor map always exists there): with
        // an ordinary chain that does not name it either, the read is undefined -- `(counts[w] | 0) + 1` on a new word.
        if (!pd && obj->has_any_descriptor_override()) {
            bool absent = true;
            for (Object* p = obj->get_prototype(); p; p = p->get_prototype()) {
                if (p->get_type() != Object::ObjectType::Ordinary || p->has_own_property(name)) { absent = false; break; }
            }
            if (absent) return Value();
        }
    }
    if (!fb_slot) {
        Value remembered;
        if (chain_probe(obj, name, remembered)) return remembered;
    }
    Shape* obj_shape = obj->get_shape();
    // A function's own data properties (statics, `F.superConstructor`) live in shape slots like an ordinary object's: every name but the five
    // Function::get_property answers itself is as cacheable as on an ordinary receiver.
    bool fast_type_ok = plain_receiver(obj) ||
                        (obj->get_type() == Object::ObjectType::Function && function_proto_read_cacheable(name)) ||
                        (obj->get_type() == Object::ObjectType::Array && !name.empty() && !(name[0] >= '0' && name[0] <= '9') && name != "length");
    uint64_t cur_epoch = Object::descriptor_epoch();

    // An own property answered out of the receiver's descriptor map, learned
    // below. Keyed on the receiver itself because that map is its own; the
    // epoch is what says the value in it has not moved since.
    if (fb && obj == fb->own_desc_receiver() && fb->own_desc_epoch() == cur_epoch) {
        return fb->own_desc_value();
    }
    if (fb) {
        // An own accessor of the receiver's descriptor map: its getter is called without the map being asked for it (every read of what a bundler exports from a module).
        if (obj == fb->own_acc_receiver() && fb->own_acc_epoch() == cur_epoch) {
            Function* getter_fn = as_function(fb->own_acc_getter());
            return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
        }
        // An own data property of a dictionary-mode object, read where it is.
        if (obj == fb->dict_receiver() && fb->dict_epoch() == cur_epoch) return fb->dict_desc()->get_value();
    }

    // Asked before the receiver's own descriptor is built, not after: that
    // query walks own properties and, on an Array, recomputes length -- all of
    // it wasted once this hits. The gate is what makes the order safe: the
    // shape fixes which own properties exist, has_descriptor_override covers
    // the ones a shape cannot show, and an Array receiver is admitted only for
    // a key that is neither length nor an index, so elements cannot answer it
    // either. Which is the same thing the descriptor query would have
    // established, only without doing it.
    // Which non-ordinary receivers may still be cached against, and under
    // which names. The question each answers is the same: can anything other
    // than this object's shape and its descriptor map produce an own property
    // under this name? For an Array that is `length` and the indices, and for
    // a Map or a Set it is `size`; RegExp/Date/Error/Promise have none, since
    // neither get_property nor get_own_property (nor any of the other six
    // Object.cpp dispatch switches -- has_property, has_own_property,
    // set_property, delete_property, get_own_property_keys,
    // get_property_descriptor, set_property_descriptor) carries a case for
    // any of the four (see shape_fast_path_ok's own comment, which lists the
    // same four for the same reason on GetNamed/SetNamed's shape-slot fast
    // path). The types left out -- TypedArray, ArrayBuffer, DataView, Proxy,
    // Custom, the primitive wrappers -- each answer names of their own and
    // belong on the general path until someone lists theirs too.
    //
    // Function is listed below for every name except the five
    // Function::get_property intercepts before ever reaching an own-or-
    // prototype lookup (arguments/caller: poison-pilled or legacy-undefined
    // on a strict/non-native function; name/length: live-computed, not a
    // stable descriptor; prototype: lazily materialized). Every other name
    // -- call/apply/bind/toString/constructor/Symbol.hasInstance and any
    // user-added one -- falls through Function::get_property exactly like
    // Object::get_property would, so it is as cacheable as any Ordinary
    // receiver's. This is what a plain function's `.call`/`.apply` (inherited
    // from Function.prototype, never an own property) needs to stop paying a
    // fresh, uncached prototype-chain walk on every single invocation.
    //
    // Date was excluded here once, measured, and found not to pay -- but
    // that measurement predates fixing an unconditional proto_epoch bump on
    // every `new Date(...)` (DateBuiltin.cpp's own constructor used to
    // reach for set_prototype instead of initialize_prototype), which
    // invalidated this exact cache -- every ProtoEntry anywhere, not just
    // Date's own -- on every single construction. A loop creating many
    // Date instances, which is the common shape for a receiver this
    // exotic, could never have measured a warm cache under that bug.
    //
    // Array leads because it is far and away the most common receiver here,
    // and a chain of compares beats the jump table a switch would build.
    const Object::ObjectType recv_type = obj->get_type();
    const bool exotic_proto_ok =
        recv_type == Object::ObjectType::Array
            ? (name != "length" &&
               !(!name.empty() && name[0] >= '0' && name[0] <= '9'))
        : (recv_type == Object::ObjectType::Map ||
           recv_type == Object::ObjectType::Set)
            ? name != "size"
        : recv_type == Object::ObjectType::Function
            ? function_proto_read_cacheable(name)
            : recv_type == Object::ObjectType::RegExp ||
              recv_type == Object::ObjectType::Date ||
              recv_type == Object::ObjectType::Error ||
              recv_type == Object::ObjectType::Promise ||
              (recv_type == Object::ObjectType::Custom &&
               (plain_custom_named(obj) || (host_names_plain(obj) && !(!name.empty() && name[0] >= '0' && name[0] <= '9'))));
    // (Entries a host object of this kind learned are of names found on its chain: see the learning below.)
    const bool host_found_ok = recv_type == Object::ObjectType::Custom && !exotic_proto_ok && host_prototype_names_plain(obj) &&
                               !(!name.empty() && name[0] >= '0' && name[0] <= '9');
    if (rooted && fb && !fb->proto_mega &&
        (obj->get_type() == Object::ObjectType::Ordinary || exotic_proto_ok || host_found_ok) &&
        !obj->has_descriptor_override(name)) {
        Shape* shape = obj->get_shape();
        Object* proto0 = obj->get_prototype();
        uint64_t epoch = Object::proto_epoch();
        for (uint8_t i = 0; i < fb->proto_count; i++) {
            const auto& pe = fb->proto_entries[i];
            if (pe.receiver_shape == shape && pe.prototype == proto0 && pe.proto_epoch == epoch) {
                // Nothing on the chain carries this key, so the read is
                // undefined. The gate above has already re-established the
                // receiver's own side (its shape is the entry's key, and the
                // descriptor map its shape cannot show has just been asked).
                if (pe.absent) {
                    if (host_found_ok) break;
                    return Value();
                }
                if (pe.is_getter) {
                    if (pe.desc_epoch == cur_epoch) {
                        Function* getter_fn = as_function(as_object_like(pe.cached_value));
                        Value quick;
                        if (getter_fn && typed_length_getter(getter_fn, receiver, quick)) return quick;
                        return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
                    }
                    break;
                }
                if (pe.from_descriptor) {
                    if (pe.desc_epoch == cur_epoch) return pe.cached_value;
                    break;
                }
                const Value* slot = pe.holder->get_shape_slot_unchecked(pe.slot_index);
                if (slot) return *slot;
                break;
            }
        }
    }


    // Fast path: a previously-learned entry for this exact shape already
    // confirmed "no descriptors_ override for this key" -- if the global
    // descriptor epoch hasn't moved since, trust that without rescanning
    // descriptors_ at all (skip find_descriptor_override entirely). Safe
    // even though descriptors_ is per-object, not per-shape: ANY object
    // anywhere gaining a new override bumps the epoch, invalidating this
    // for every shape, not just the one that changed -- see
    // Object::descriptor_epoch_'s doc comment.
    // An object with no descriptor map at all cannot hold an override for any
    // key, so the entry is good for THIS receiver whatever the epoch says.
    // That matters because the epoch is global: one defineProperty anywhere
    // retires every entry, and nothing ever revives them -- measured on a real
    // workload, this gate went stale and stayed stale, and the fast path then
    // missed on the overwhelming majority of reads. Note the two facts are not
    // interchangeable: the stamp says "no object had an override when this was
    // learned", the map says "this object has none now", and only the second
    // is safe to re-establish from a single receiver.
    if (fb && !fb->mega && fast_type_ok && obj_shape) {
        for (uint8_t i = 0; i < fb->count; i++) {
            if (fb->entries[i].shape() == obj_shape) {
                fb->entries[i].met(obj->raw_shape_word());
                if (!obj->has_any_descriptor_override()) {
                    const Value* slot = obj->get_shape_slot_unchecked(fb->entries[i].slot_index);
                    if (slot) {
                        if (!fb->entries[i].is_accessor) return *slot;
                        // An accessor slot holds the getter; a setter-only one
                        // holds nothing callable and the property reads as
                        // undefined, which is what the uncached path returns too.
                        Function* getter_fn = as_function(as_object_like(*slot));
                        return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
                    }
                }
                break;
            }
        }
    }

    // Single descriptors_ lookup, reused below for both the cacheable-gate
    // and the accessor branch -- has_descriptor_override()+
    // get_property_descriptor() back to back would otherwise re-scan the
    // same map for the same key with no mutation in between.
    PropertyDescriptor* override_desc = obj->find_descriptor_override(name);
    const bool own_descriptor = override_desc != nullptr;
    bool cacheable = fb_slot && !(fb && fb->mega) && fast_type_ok && !override_desc;
    if (cacheable && fb) {
        Shape* shape = obj_shape;
        for (uint8_t i = 0; i < fb->count; i++) {
            if (fb->entries[i].shape() == shape) {
                if (!fb->entries[i].is_accessor) {
                    const Value* slot = obj->get_shape_slot_unchecked(fb->entries[i].slot_index);
                    if (slot) return *slot;
                }
                break;
            }
        }
    }
    // Own data property, nothing shadowing it: the common case for an
    // Ordinary receiver, cacheable or not. get_property_descriptor() below
    // answers the same question by building a whole PropertyDescriptor first
    // -- attributes nobody asked for, on top of the very shape lookup this
    // does directly -- which a megamorphic site (cacheable false, so it never
    // reaches the entries loop above) paid on every single read with no cache
    // to show for it. Checked ahead of the accessor branch below for the same
    // reason that branch runs before get_property()'s own shortcuts: this can
    // only be right for a receiver defineProperty has not touched, which
    // !override_desc already established.
    if (!override_desc) {
        Value fast_value;
        if (obj->try_read_own_data_slot(name, fast_value)) {
            if (cacheable) {
                int32_t idx = obj_shape ? obj_shape->find_slot(name) : -1;
                if (idx >= 0) learn_feedback(fb_slot, obj_shape, static_cast<uint32_t>(idx), false, obj);
            }
            return fast_value;
        }
    }
    // An own accessor must run before get_property()'s type-specific
    // shortcuts, which don't know about one installed via defineProperty.
    if (obj->get_type() != Object::ObjectType::Proxy) {
        PropertyDescriptor desc = override_desc ? *override_desc : obj->get_property_descriptor(name);
        // A copy taken from the map is behind the slot when writes have gone
        // through a cached store, which does not refresh it.
        // An accessor-kind slot holds the getter, not a value: a data descriptor
        // defined over an accessor still has its own value, and the slot is
        // nothing to read it from.
        if (override_desc && desc.is_data_descriptor() && !(obj_shape && obj_shape->is_accessor_slot(name))) {
            if (const Value* slot_value = obj->find_slot_value(name)) desc.set_value(*slot_value);
        }
        if (desc.is_accessor_descriptor()) {
            // Cacheable on exactly the same terms as a data property: an own
            // accessor-kind shape slot with nothing in descriptors_ shadowing
            // it. Without this every read rebuilt a whole descriptor first,
            // which cost more than the getter call it was preparing.
            if (cacheable && obj_shape && obj_shape->is_accessor_slot(name)) {
                int32_t idx = obj_shape->find_slot(name);
                if (idx >= 0) {
                    learn_feedback(fb_slot, obj_shape, static_cast<uint32_t>(idx),
                                   /*is_accessor=*/true);
                }
            }
            if (!desc.has_getter()) return Value();
            Function* getter_fn = as_function(desc.get_getter());
            // An own accessor that is in the descriptor map (not a shape slot) is remembered by the receiver and its getter: defining one is rare, and the epoch moves when
            // it is.
            if (override_desc && fb_slot && rooted && getter_fn &&
                (obj->get_type() == Object::ObjectType::Ordinary || obj->get_type() == Object::ObjectType::Function)) {
                Collector::write_barrier(owner);
                mark_owner_feedback_dirty(owner);
                FeedbackBody& learned = fb_slot->ensure();
                learned.rare().own_acc_receiver = obj;
                learned.rare().own_acc_getter = getter_fn;
                learned.rare().own_acc_epoch = Object::descriptor_epoch();
            }
            return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
        }
        // `desc` already fully answers "is this an own property, and if so
        // what's its value" (get_property_descriptor's own miss-path already
        // did has_own_property+get_own_property internally) -- for the
        // common Ordinary-object case, skip the redundant has_own_property
        // below AND the final get_property() call, both of which would only
        // re-derive this same answer. Gated on shape_fast_path_ok rather than
        // Ordinary alone because Array/TypedArray/etc. have type-specific
        // logic in get_property() (e.g. Array.length is computed live, not
        // from a descriptor) that this shortcut must not bypass -- Date/
        // RegExp/Error/Promise have none, same reasoning as everywhere else
        // this helper is used.
        // (Asking get_property for a legacy platform object ran its hooks and its walk a second time: style.color was two named getter calls.)
        const bool legacy_plain = obj->get_type() == Object::ObjectType::Custom &&
            static_cast<const CustomObjectBase*>(obj)->get_custom_kind() == CustomObjectBase::CustomKind::Host &&
            static_cast<const DOMObject*>(static_cast<const CustomObjectBase*>(obj))->answers_with_legacy_hooks_only();
        if (legacy_plain && desc.has_value()) return desc.get_value();
        if (desc.has_value() && fast_type_ok) {
            if (cacheable) {
                Shape* s = obj->get_shape();
                int32_t idx = s ? s->find_slot(name) : -1;
                if (idx >= 0) learn_feedback(fb_slot, s, static_cast<uint32_t>(idx), false, obj);
            }
            // Learn only what the descriptor map itself answered. A shape-slot
            // value belongs to the entries above, which track it through shape
            // changes this entry knows nothing about.
            else if (override_desc && fb_slot && rooted && !obj_shape && obj->get_type() == Object::ObjectType::Ordinary &&
                     obj->cacheable_dictionary_data(name, nullptr) == override_desc) {
                // A dictionary-mode object keeps the value in the descriptor and nowhere else, so the descriptor is what is read, in place: no copy is held, and a write has
                // no cache to retire.
                Collector::write_barrier(owner);
                mark_owner_feedback_dirty(owner);
                FeedbackBody& learned = fb_slot->ensure();
                learned.rare().dict_receiver = obj;
                learned.rare().dict_desc = override_desc;
                learned.rare().dict_epoch = Object::descriptor_epoch();
            }
            else if (override_desc && fb_slot && rooted) {
                Collector::write_barrier(owner);
                mark_owner_feedback_dirty(owner);
                FeedbackBody& learned = fb_slot->ensure();
                // The copy is about to be cached, so writes to it have to be
                // heard: this marks the descriptor (and refreshes its copy from
                // the slot, which the store paths skip) before the value is read.
                if (obj->note_descriptor_value_cached(name)) {
                    learned.rare().own_desc_receiver = obj;
                    learned.rare().own_desc_value = obj->find_descriptor_override(name)->get_value();
                    learned.rare().own_desc_epoch = Object::descriptor_epoch();
                }
            }
            return desc.get_value();
        }
        // A prototype-only accessor (e.g. byteOffset) isn't own, but a
        // TypedArray's own numeric index (9.4.5.4) never checks the prototype.
        double numeric_index;
        bool is_integer_indexed_key = obj->is_typed_array() &&
            TypedArrayBase::canonical_numeric_index(name, numeric_index);
        if (!is_integer_indexed_key && !desc.has_value()) {
            // Prototype-chain read cache: skips this walk AND the
            // obj->get_property(name) call below entirely on a hit. Gated on
            // owner != nullptr -- run_script's ownerless chunk (see
            // VM::run_script) never populates or trusts this cache, since
            // its holder/prototype fields would have no GC root otherwise.
            // An exotic receiver may use this cache too, for a key it answers
            // ordinarily. The restriction to Ordinary belongs to the
            // receiver-side cache above, where an array's length and its
            // indices come from type-specific logic rather than a shape slot;
            // by the time control reaches here the receiver has been shown to
            // have no own property for this key, so what is left is the plain
            // prototype walk. Those two keys are excluded outright.
            bool walked_to_end = true;
            for (Object* proto = obj->get_prototype(); proto; proto = proto->get_prototype()) {
                // A Proxy answers a read through its "get" trap, which a
                // descriptor query does not run -- the walk cannot conclude
                // anything about a chain containing one.
                if (proto->get_type() == Object::ObjectType::Proxy) { walked_to_end = false; break; }
                PropertyDescriptor proto_desc = proto->get_property_descriptor(name);
                if (proto_desc.is_accessor_descriptor()) {
                    if (!proto_desc.has_getter()) return Value();
                    Function* getter_fn = as_function(proto_desc.get_getter());
                    // Learn the getter itself. `get x()` on a class puts the
                    // accessor in the prototype's descriptor map, so finding it
                    // again costs a rebuilt descriptor on the receiver, the walk
                    // and a second rebuilt descriptor on the holder -- all
                    // before the call that does the actual work. The entry
                    // caches what the walk arrived at, on the same terms a
                    // from_descriptor entry does: the receiver is Ordinary with
                    // no own override for the key (established above), and
                    // desc_epoch retires the entry if the accessor is
                    // redefined.
                    if (rooted && fb_slot && !(fb && fb->proto_mega) && getter_fn && obj->get_shape() &&
                        (fast_type_ok || (recv_type == Object::ObjectType::Custom && (exotic_proto_ok || host_found_ok))) &&
                        shape_fast_path_ok(proto->get_type()) &&
                        !(!name.empty() && name[0] >= '0' && name[0] <= '9')) {
                        learn_proto(fb_slot, obj, obj->get_shape(), obj->get_prototype(), proto, 0,
                                    Object::proto_epoch(), owner, /*from_descriptor=*/false,
                                    Value(getter_fn), Object::descriptor_epoch(),
                                    /*absent=*/false, /*is_getter=*/true);
                    }
                    return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
                }
                if (proto_desc.has_value()) {
                    // Learn: proto is the holder. Only cacheable as a plain
                    // shape slot (Ordinary, no descriptor override) -- same
                    // trust rule as the receiver-side cache.
                    // The holder may be exotic too. Array.prototype is itself an
                    // array, as the spec requires, so insisting on an Ordinary
                    // holder ruled out every array method there is. What the
                    // cache needs from the holder is only that the value it
                    // hands back is the one a read would produce, which the
                    // descriptor and shape-slot branches below each establish
                    // on their own terms.
                    const bool holder_ok =
                        shape_fast_path_ok(proto->get_type()) ||
                        (proto->get_type() == Object::ObjectType::Array &&
                         name != "length" &&
                         !(!name.empty() && name[0] >= '0' && name[0] <= '9')) ||
                        (proto->get_type() == Object::ObjectType::Function &&
                         function_proto_read_cacheable(name));
                    if (!fb_slot && shape_fast_path_ok(proto->get_type()) && !proto->has_descriptor_override(name)) {
                        Shape* chs = proto->get_shape();
                        const int32_t chidx = chs ? chs->find_slot(name) : -1;
                        if (chidx >= 0) chain_learn(obj, name, ChainEntry::Slot, proto, static_cast<uint32_t>(chidx), Value());
                    } else if (!fb_slot && shape_fast_path_ok(proto->get_type()) && !proto_desc.is_accessor_descriptor() &&
                               proto->note_descriptor_value_cached(name)) {
                        chain_learn(obj, name, ChainEntry::Desc, proto, 0, proto_desc.get_value());
                    }
                    if (rooted && fb_slot && !(fb && fb->proto_mega) &&
                        (fast_type_ok || exotic_proto_ok || host_found_ok) &&
                        holder_ok) {
                        Shape* hs = proto->get_shape();
                        int32_t hidx = proto->has_descriptor_override(name)
                                           ? -1
                                           : (hs ? hs->find_slot(name) : -1);
                        if (hidx >= 0) {
                            learn_proto(fb_slot, obj, obj->get_shape(), obj->get_prototype(), proto,
                                        static_cast<uint32_t>(hidx), Object::proto_epoch(), owner);
                        } else if (!proto_desc.is_accessor_descriptor() && proto_desc.has_value()) {
                            // The holder keeps it in its descriptor map, which is
                            // where every builtin prototype method lives. Cache
                            // the value and let the descriptor epoch invalidate
                            // (unless it is a value that moves: nothing holds a copy of that).
                            if (proto->note_descriptor_value_cached(name)) {
                                learn_proto(fb_slot, obj, obj->get_shape(), obj->get_prototype(), proto,
                                            0, Object::proto_epoch(), owner,
                                            /*from_descriptor=*/true, proto_desc.get_value(),
                                            Object::descriptor_epoch());
                            }
                        }
                    }
                    // The walk already has the value. Falling through to
                    // get_property below would start the same walk over from
                    // the receiver and arrive at this descriptor again.
                    // Ordinary/exotic_proto_ok only: any OTHER exotic receiver
                    // reaches its prototype through logic of its own, and
                    // this shortcut must not stand in for it.
                    if (obj->get_type() == Object::ObjectType::Ordinary || exotic_proto_ok || legacy_plain) {
                        return proto_desc.get_value();
                    }
                    walked_to_end = false;
                    break;
                }
            }
            // Same shortcut for the other outcome: the walk ran to the end of
            // the chain, so the key is on neither the receiver nor any
            // prototype, and get_property below would redo the walk to reach
            // that same answer. Any '#' key is handed over instead of decided
            // here -- private storage is deliberately not reported as an own
            // property (Object::has_own_property_default), so an absence
            // observed for one of those keys is not an absence.
            if (walked_to_end && legacy_plain && (name.empty() || name[0] != '#')) return Value();
            if (walked_to_end && (obj->get_type() == Object::ObjectType::Ordinary || exotic_proto_ok) &&
                (name.empty() || name[0] != '#')) {
                // Record the absence, so the next read of this key on this
                // shape answers without walking. What the walk just proved --
                // no own property, no Proxy anywhere, nothing on the chain --
                // is exactly what a ProtoEntry's key already validates, so the
                // absence rides in the cache the hit paths already scan.
                // Beyond what the walk established:
                //  - a shapeless (dictionary-mode) receiver is refused, since a
                //    null receiver_shape would match every other shapeless
                //    object rather than identifying this one;
                //  - a digit-leading key is refused, because an exotic object
                //    on the chain can answer one out of its elements, and an
                //    element write does not move proto_epoch.
                if (!fb_slot) chain_learn(obj, name, ChainEntry::Absent, nullptr, 0, Value());
                if (rooted && fb_slot && !(fb && fb->proto_mega) && obj->get_shape() &&
                    !(!name.empty() && name[0] >= '0' && name[0] <= '9')) {
                    learn_proto(fb_slot, obj, obj->get_shape(), obj->get_prototype(), nullptr, 0,
                                Object::proto_epoch(), owner, /*from_descriptor=*/false,
                                Value(), /*desc_epoch=*/0, /*absent=*/true);
                }
                return Value();
            }
        }
    }
    Value result = obj->get_property(name);
    if (ctx.has_exception()) return Value();
    if (cacheable) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(name) : -1;
        if (idx >= 0) learn_feedback(fb_slot, s, static_cast<uint32_t>(idx), false, obj);
    }
    // A function object holding the key in its own descriptor map: every
    // constructor-namespace builtin is one -- Number.isInteger, Object.keys,
    // Date.now -- and none of them reaches a cache above, since the shape-slot
    // entries want an Ordinary receiver and the prototype entries want the key
    // to be absent from the receiver. For the answer to keep coming out of
    // that map, Function::get_property must not answer the key from somewhere
    // else first, and there are exactly two it does: `name`, which it takes
    // from the function's own name field, and `length`, which falls back to
    // the arity. Those two are refused rather than tracked.
    if (own_descriptor && fb_slot && rooted &&
        obj->get_type() == Object::ObjectType::Function &&
        name != "name" && name != "length") {
        Collector::write_barrier(owner);
        mark_owner_feedback_dirty(owner);
        FeedbackBody& learned = fb_slot->ensure();
        if (obj->note_descriptor_value_cached(name)) {
            learned.rare().own_desc_receiver = obj;
            learned.rare().own_desc_value = result;
            learned.rare().own_desc_epoch = Object::descriptor_epoch();
        }
    }
    return result;
}

void set_named(Context& ctx, const Value& receiver, const std::string& name,
               const Value& value, FeedbackSlot* fb_slot, Function* owner, bool rooted) {
    FeedbackBody* fb = fb_slot ? fb_slot->peek() : nullptr;
    if (receiver.is_null() || receiver.is_undefined()) {
        ctx.throw_type_error(set_on_nullish_message(receiver, name));
        return;
    }
    Object* obj = as_object_like(receiver);
    if (!obj) { set_primitive_named(ctx, receiver, name, value); return; }

    write_barrier_for(obj, value);
    if (obj->get_type() == Object::ObjectType::Custom && DOMObject::exotic_of(obj)) {
        bool ok = obj->set_property(name, value);
        if (ctx.has_exception()) return;
        if (!ok && ctx.is_strict_mode()) ctx.throw_type_error(strict_store_failure(obj, name));
        return;
    }
    // An own writable data property of a dictionary-mode ordinary object (one used as a hash map: `counts[word] = ...`): the
    // value is written where it lives. The general path asked the descriptor map for the same key five times on the way.
    // A descriptor some cache holds the value of (value_cached) and an index name are left to it.
    if (obj->get_type() == Object::ObjectType::Ordinary && !obj->get_shape() && !name.empty() && !(name[0] >= '0' && name[0] <= '9') && name[0] != '#') {
        PropertyDescriptor* pd = obj->find_descriptor_override(name);
        if (pd && pd->is_data_descriptor() && pd->is_writable() && !pd->value_cached()) {
            pd->set_value(value);
            return;
        }
        if (!pd && obj->try_add_dictionary_data(name, value)) return;
    }
    bool ordinary_recv = plain_receiver(obj);
    // Same epoch-trusting fast path as get_named's own -- skips
    // has_descriptor_override entirely on a hit. See Object::
    // descriptor_epoch_'s doc comment for why a global epoch is safe here
    // even though descriptors_ is per-object.
    if (fb && !fb->mega && ordinary_recv) {
        Shape* shape = obj->get_shape();
        for (uint8_t i = 0; i < fb->count; i++) {
            if (fb->entries[i].shape() == shape) {
                fb->entries[i].met(obj->raw_shape_word());
                // See get_named's own guard: a receiver with no descriptor map
                // cannot shadow the slot, whatever the global stamp says.
                if (!obj->has_any_descriptor_override()) {
                    Value* slot = obj->get_shape_slot_unchecked(fb->entries[i].slot_index);
                    if (fb->entries[i].is_accessor) {
                        // An own accessor pair: the setter sits in the slot
                        // after the getter. One that is not callable (a
                        // getter-only property) is for the general path, which
                        // knows whether the write is silent or a TypeError.
                        Value* setter_slot = slot ? obj->get_shape_slot_unchecked(fb->entries[i].slot_index + 1)
                                                  : nullptr;
                        Function* setter_fn = setter_slot ? as_function(as_object_like(*setter_slot)) : nullptr;
                        if (setter_fn) {
                            const Value setter_args[1] = { value };
                            setter_fn->call_register_args(ctx, std::span<const Value>(setter_args, 1), receiver);
                            return;
                        }
                    } else if (slot) {
                        obj->note_slot_store(slot, value);
                        *slot = value;
                        return;
                    }
                }
                break;
            }
        }
    }
    if (fb && !fb->mega && ordinary_recv &&
        !obj->has_descriptor_override(name)) {
        Shape* shape = obj->get_shape();
        for (uint8_t i = 0; i < fb->count; i++) {
            if (fb->entries[i].shape() == shape) {
                fb->entries[i].met(obj->raw_shape_word());
                if (fb->entries[i].is_accessor) break;
                Value* slot = obj->get_shape_slot_unchecked(fb->entries[i].slot_index);
                if (slot) { obj->note_slot_store(slot, value); *slot = value; return; }
                break;
            }
        }
    }

    // A megamorphic site (too many distinct shapes for the two loops above to
    // have a cache entry for this one) still owns `name` as a plain own data
    // slot on most of them. No descriptor map at all means the shape's
    // default attributes apply -- writable among them, same as get_named's
    // own equivalent reasons about the read side -- so the shape alone
    // answers where the write goes: one lookup, instead of falling to
    // ordinary_set's own has_own_property probe and then set_property's full
    // re-derivation of the very same slot. Learned exactly as the post-call
    // path below would for a shape this site has not cached yet, so a
    // growing (not yet mega) site warms up here too, not just a saturated one.
    if (ordinary_recv && !obj->has_any_descriptor_override()) {
        Shape* shape = obj->get_shape();
        int32_t idx = shape ? shape->find_data_slot(name) : -1;
        if (idx >= 0) {
            obj->note_slot_store(obj->get_shape_slot_unchecked(idx), value);
            *obj->get_shape_slot_unchecked(idx) = value;
            if (fb_slot && !(fb && fb->mega)) {
                learn_feedback(fb_slot, shape, static_cast<uint32_t>(idx), false, obj);
            } else if (obj->get_type() == Object::ObjectType::Ordinary && mega_name_ok(name)) {
                // A spent site: the shared cache the optimized store asks next time (keyed on the interned name).
                if (const std::string* key = Shape::intern_existing(name)) mega_learn(obj, key);
            }
            return;
        }
    }
    // A spent site adding a property: the transition some site learned for this shape, name and prototype in this epoch.
    if (fb && fb->transition_mega && ordinary_recv && mega_name_ok(name)) {
        if (const std::string* key = Shape::intern_existing(name)) {
            if (Shape* to = mega_transition_probe(obj, key)) {
                obj->add_shape_property_cached(name, value, to);
                return;
            }
        }
    }

    // Transition-cache: adding a brand-new own property. A hit skips both
    // Shape::transition(key)'s hash lookup and ordinary_set's prototype-chain
    // walk below -- safe only while proto_epoch() still matches what it was
    // when learned. is_extensible() is checked fresh, not folded into the
    // epoch: a non-extensible object just stops hitting this path.
    if (fb && !fb->transition_mega && ordinary_recv &&
        !obj->has_descriptor_override(name) && obj->is_extensible()) {
        Shape* shape = obj->get_shape();
        Object* proto0 = obj->get_prototype_raw();
        uint64_t epoch = Object::proto_epoch();
        for (uint8_t i = 0; i < fb->transition_count; i++) {
            const auto& te = fb->transitions[i];
            if (te.from_shape == shape && te.prototype == proto0 && te.proto_epoch == epoch) {
                obj->add_shape_property_cached(name, value, te.to_shape);
                return;
            }
        }
    }

    // Inherited-accessor-setter cache: SetNamed's mirror of GetNamed's own
    // is_getter ProtoEntry (see get_named). Without it, `b.value = x` where
    // "value" is a setter inherited from up the chain (the ordinary case
    // for any class declaring `set x(v) {}`) walks the WHOLE chain via
    // ordinary_set below -- has_own_property then get_property_descriptor
    // at every link -- on every single write, with no way to ever warm up;
    // GetNamed's own cache only ever covered reads. has_descriptor_override
    // is re-checked fresh here (not folded into proto_epoch) for the same
    // reason get_named's own hit gate does: an own descriptor added to
    // `obj` itself (e.g. via defineProperty, which need not touch its
    // shape) can shadow the inherited setter without moving `shape` at all.
    if (rooted && fb && !fb->proto_mega && ordinary_recv &&
        !obj->has_descriptor_override(name)) {
        Shape* shape = obj->get_shape();
        Object* proto0 = obj->get_prototype_raw();
        uint64_t epoch = Object::proto_epoch();
        for (uint8_t i = 0; i < fb->proto_count; i++) {
            const auto& pe = fb->proto_entries[i];
            if (pe.receiver_shape == shape && pe.prototype == proto0 && pe.proto_epoch == epoch) {
                if (pe.is_setter && pe.desc_epoch == Object::descriptor_epoch()) {
                    Function* setter_fn = as_function(as_object_like(pe.cached_value));
                    if (setter_fn) {
                        const Value setter_args[1] = { value };
                        setter_fn->call_register_args(ctx, std::span<const Value>(setter_args, 1), receiver);
                    }
                    return;
                }
                break;
            }
        }
    }

    Shape* shape_before = obj->get_shape();
    Object* proto_before = obj->get_prototype_raw();
    uint64_t proto_epoch_before = Object::proto_epoch();
    bool was_new = fb_slot && ordinary_recv &&
                    !obj->has_descriptor_override(name) &&
                    shape_before && shape_before->find_slot(name) < 0;

    // ordinary_set (not set_property): checks inherited non-writable/Proxy
    // targets first, unlike set_property which would just shadow them.
    Object* learned_holder = nullptr;
    Function* learned_setter = nullptr;
    bool ok = obj->ordinary_set(name, value, &learned_holder, &learned_setter);
    if (ctx.has_exception()) return;
    if (!ok && ctx.is_strict_mode()) {
        ctx.throw_type_error(strict_store_failure(obj, name));
        return;
    }
    // Learn the inherited setter this call actually used, so the next write
    // at this (receiver shape, prototype) pair skips ordinary_set's walk
    // entirely. shape_before/proto_before/proto_epoch_before describe the
    // state that led ordinary_set to find this setter, captured before the
    // call rather than after: the setter's own body is arbitrary JS and may
    // have mutated obj's prototype, which the fact just learned does not
    // depend on. descriptor_epoch is read after, deliberately -- it folds
    // in anything the setter's own body just changed.
    if (learned_setter && rooted && fb_slot && !(fb && fb->proto_mega) &&
        ordinary_recv && shape_fast_path_ok(learned_holder->get_type()) &&
        !(!name.empty() && name[0] >= '0' && name[0] <= '9')) {
        learn_proto(fb_slot, obj, shape_before, proto_before, learned_holder, 0,
                    proto_epoch_before, owner, /*from_descriptor=*/false,
                    Value(learned_setter), Object::descriptor_epoch(),
                    /*absent=*/false, /*is_getter=*/false, /*is_setter=*/true);
    }
    // Re-checked fresh, not reusing a pre-call flag: ordinary_set can migrate
    // obj to dictionary mode (shape transition cap hit while adding a new
    // property), which changes has_descriptor_override's answer for `name`.
    if (fb_slot && !(fb && fb->mega) &&
        (plain_receiver(obj) || (obj->get_type() == Object::ObjectType::Function && function_proto_read_cacheable(name))) &&
        !obj->has_descriptor_override(name)) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(name) : -1;
        if (idx >= 0) learn_feedback(fb_slot, s, static_cast<uint32_t>(idx), false, obj);
    } else if (fb_slot && !(fb && fb->mega) && plain_receiver(obj) &&
               !obj->find_descriptor_override(name)) {
        // has_descriptor_override is also true for an accessor-kind shape slot,
        // which is what a write to an own `set x()` finds. With no descriptor of
        // its own shadowing it, the pair is as cacheable as a data slot.
        Shape* s = obj->get_shape();
        if (s && s->is_accessor_slot(name)) {
            int32_t idx = s->find_slot(name);
            if (idx >= 0) learn_feedback(fb_slot, s, static_cast<uint32_t>(idx), /*is_accessor=*/true);
        }
    }
    // Transition learn: has_descriptor_override re-checked post-call (not the
    // pre-call value) so a no-trap Proxy's set forward -- which can transition
    // obj's shape via set_property_descriptor, always leaving a descriptors_
    // entry behind -- is naturally excluded from being learned here.
    if (was_new && ok && fb_slot && !(fb && fb->transition_mega) &&
        plain_receiver(obj) && !obj->has_descriptor_override(name)) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(name) : -1;
        if (idx >= 0) {
            learn_transition(fb_slot, shape_before, s, obj->get_prototype_raw(),
                              static_cast<uint32_t>(idx), Object::proto_epoch(), owner, rooted);
        }
    }
    // A site whose own cache is spent still records what it learned where every site
    // can see it (see MegaTransition).
    else if (was_new && ok && fb_slot && fb && fb->transition_mega &&
             plain_receiver(obj) && !obj->has_descriptor_override(name)) {
        mega_transition_learn(shape_before, obj->get_shape(), name, obj);
    }
}

// CreateDataProperty shape-transition cache, shared by Op::DefineOwn and
// Op::FinalizeStaticProperty's Method case -- both always install a STATIC
// (compile-time-constant) key, exactly like SetNamed's own transition-cache
// assumes (TransitionEntry has no key field). Op::FinalizeComputedProperty
// is deliberately NOT covered -- its key varies per execution of the same
// site, which the key-less TransitionEntry cannot safely validate (same
// hazard KeyedFeedback solves for GetKeyed/SetKeyed).
void define_own_cached(Object* obj, const std::string& key, const Value& value, FeedbackSlot* fb_slot) {
    FeedbackBody* fb = fb_slot ? fb_slot->peek() : nullptr;
    if (!obj) return;
    write_barrier_for(obj, value);
    bool plain = shape_fast_path_ok(obj->get_type()) && obj->is_extensible();
    // from_shape alone is the whole shape-side guard, unlike SetNamed's
    // version: CreateDataProperty never consults the prototype chain, and a
    // matching from_shape already proves the key has no slot there at all --
    // accessor slots included, since a transition is only ever learned for a
    // key the shape lacked. That leaves descriptors_, which is per-object and
    // usually absent outright, as the one override still worth asking about.
    if (plain && fb && !fb->transition_mega && !obj->find_descriptor_override(key)) {
        Shape* shape = obj->get_shape();
        for (uint8_t i = 0; i < fb->transition_count; i++) {
            const auto& te = fb->transitions[i];
            if (te.from_shape == shape) {
                obj->add_shape_property_cached(key, value, te.to_shape);
                return;
            }
        }
    }
    // Anything not plain has to go through [[DefineOwnProperty]] proper, which
    // can run a Proxy trap, evaluate a deferred module, or fail -- and a failure
    // throws. An object literal is always plain; `this` in a class field
    // initialiser is whatever the base constructor returned.
    if (!plain || obj->has_descriptor_override(key)) {
        PropertyDescriptor fdesc(value, static_cast<PropertyAttributes>(
            PropertyAttributes::Writable | PropertyAttributes::Enumerable |
            PropertyAttributes::Configurable));
        if (!obj->set_property_descriptor(key, fdesc) &&
            Object::current_context_ && !Object::current_context_->has_exception()) {
            Object::current_context_->throw_type_error("Cannot define field '" + key + "'");
        }
        return;
    }
    Shape* shape_before = obj->get_shape();
    bool was_new = fb_slot && shape_before && shape_before->find_slot(key) < 0;
    obj->create_own_data_property(key, value);
    if (was_new && fb_slot && !(fb && fb->transition_mega) && !obj->has_descriptor_override(key)) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(key) : -1;
        if (idx >= 0) {
            learn_transition(fb_slot, shape_before, s, nullptr, static_cast<uint32_t>(idx), 0, nullptr, false);
        }
    }
}

// FinalizeStaticProperty's Getter/Setter shape-transition cache, mirroring
// define_own_cached above. Only offered to a genuinely new own key (a
// getter+setter pair sharing a key routes its second accessor through the
// slow-path merge below instead, same as before). Unlike the old design,
// a brand-new single accessor (getter XOR setter, default attrs, not an
// array index) now lives entirely in a pair of shape_slots_ entries via
// Shape::transition_accessor -- descriptors_ is never touched for this
// case at all (see Object::add_accessor_shape_property_cached and
// Object::has_descriptor_override's shape-accessor-slot check). A cache
// hit skips transition_accessor's own hash lookup; a cache miss still
// calls it directly (not the general/slow path) since it's the same O(1)
// memoized operation transition() already is for plain data properties.
void define_accessor_cached(Object* obj, const std::string& key, Function* fn, bool is_getter, FeedbackSlot* fb_slot) {
    FeedbackBody* fb = fb_slot ? fb_slot->peek() : nullptr;
    if (!obj) return;
    Collector::write_barrier(obj);

    // A getter+setter pair sharing a key reaches here twice: the class/
    // literal's second accessor for the same name lands on a key that
    // already owns an accessor-kind shape slot pair from the first (see
    // is_accessor_slot's doc comment -- getter at find_slot(key), setter at
    // find_slot(key)+1). Writing directly into the half this call supplies
    // updates the pair in place, same as set_shape_slot does for a plain
    // data property. Without this, the second accessor fell to the merge
    // path below, which calls set_property_descriptor -- and since the
    // pair already lives in the shape with no descriptors_ entry of its
    // own, that unconditionally created one (ensure_descriptors +
    // descs[key] = merged), permanently taking `key` off the shape-slot
    // fast path for every future get AND set, on every instance sharing
    // this shape -- for a class declaring both `get x()` and `set x()`,
    // among the most ordinary patterns there is.
    // has_descriptor_override() answers true for an accessor-kind shape slot as
    // well, which is the very case this is looking for; only a descriptor of
    // its own shadows the pair.
    if (shape_fast_path_ok(obj->get_type()) && !obj->find_descriptor_override(key)) {
        Shape* shape = obj->get_shape();
        int32_t idx = shape ? shape->find_slot(key) : -1;
        if (idx >= 0 && shape->is_accessor_slot(key)) {
            Value* getter_slot = obj->get_shape_slot_unchecked(static_cast<uint32_t>(idx));
            Value* setter_slot = obj->get_shape_slot_unchecked(static_cast<uint32_t>(idx) + 1);
            if (getter_slot && setter_slot) {
                if (is_getter) *getter_slot = Value(fn); else *setter_slot = Value(fn);
                return;
            }
        }
    }

    size_t unused_idx;
    bool fast_path_eligible = shape_fast_path_ok(obj->get_type()) &&
        obj->is_extensible() && !obj->has_own_property(key) && !key_is_canonical_index(key, unused_idx);

    if (fast_path_eligible) {
        Value getter_v = is_getter ? Value(fn) : Value();
        Value setter_v = is_getter ? Value() : Value(fn);
        // from_shape alone, same reasoning as define_own_cached's.
        if (fb && !fb->transition_mega) {
            Shape* shape = obj->get_shape();
            for (uint8_t i = 0; i < fb->transition_count; i++) {
                const auto& te = fb->transitions[i];
                if (te.from_shape == shape) {
                    obj->add_accessor_shape_property_cached(key, getter_v, setter_v, te.to_shape);
                    return;
                }
            }
        }
        Shape* shape_before = obj->get_shape();
        Shape* to_shape = shape_before ? shape_before->transition_accessor(key) : nullptr;
        if (to_shape) {
            obj->add_accessor_shape_property_cached(key, getter_v, setter_v, to_shape);
            if (fb_slot && !(fb && fb->transition_mega)) {
                learn_transition(fb_slot, shape_before, to_shape, nullptr, 0, 0, nullptr, false);
            }
            return;
        }
        // transition_accessor refused (kMaxSlots/kMaxTransitions exceeded)
        // -- fall through to the general path below.
    }

    // Merging is what makes a getter and a setter written for one key end up
    // in a single descriptor. It is only right when what is already there is
    // an accessor: turning a data property into one discards its value and
    // writable rather than keeping them alongside (spec 10.1.6.3 step 6.b).
    PropertyDescriptor existing = obj->has_own_property(key)
        ? obj->get_property_descriptor(key) : PropertyDescriptor();
    PropertyDescriptor desc = existing.is_accessor_descriptor() ? existing : PropertyDescriptor();
    if (is_getter) desc.set_getter(fn); else desc.set_setter(fn);
    desc.set_enumerable(true);
    desc.set_configurable(true);
    obj->set_property_descriptor(key, desc);
}

// The entry a keyed site has learned for (shape, key), if any. A site that walks
// one object's keys in order (`for (k in o) o[k]`) learns them in that order and
// meets them in it again, so the scan starts just past the last hit instead of at
// the front: from the front every access compared the strings of all the keys
// before its own, which at 32 keys was most of the access.
KeyedFeedback::Entry* find_keyed_entry(KeyedFeedback* fb, Shape* shape, const std::string& key) {
    const uint8_t count = fb->count;
    if (count == 0) return nullptr;
    // hint stays below count: it is only ever set to the slot after a hit,
    // wrapped, and count only grows.
    for (uint8_t i = fb->hint;;) {
        KeyedFeedback::Entry& e = fb->entries[i];
        if (e.shape == shape && e.key == key) {
            fb->hint = (i + 1 == count) ? 0 : static_cast<uint8_t>(i + 1);
            return &e;
        }
        if (++i == count) i = 0;
        if (i == fb->hint) return nullptr;
    }
}

// The same, for a caller that has the key's hash at hand (a String caches it): an entry of another key is passed over on its hash, without comparing text.
KeyedFeedback::Entry* find_keyed_entry_hashed(KeyedFeedback* fb, Shape* shape, const std::string& key, size_t hash) {
    if (fb->count == 0) return nullptr;
    KeyedFeedback::Entry* entries = fb->entries.get();
    for (uint32_t s = KeyedFeedback::index_slot(hash, shape);; s = (s + 1) & (KeyedFeedback::kIndexSlots - 1)) {
        const uint8_t n = fb->index[s];
        if (n == 0) return nullptr;
        KeyedFeedback::Entry& e = entries[n - 1];
        if (e.shape == shape && e.hash == hash && e.key == key) return &e;
    }
}

// Dedups on (shape, key): unlike learn_feedback (FeedbackSlot, one fixed
// name per site), the same GetKeyed/SetKeyed site can legitimately learn
// several different keys against the same shape (e.g. `obj[k]` in a loop
// where k varies over a small bounded set) -- each (shape, key) pair is a
// separate slot in the fixed budget.
void learn_keyed(KeyedFeedback* fb, Shape* shape, const std::string& key, uint32_t slot_index, uint8_t type = 0xFF) {
    if (find_keyed_entry(fb, shape, key)) return;
    if (KeyedFeedback::Entry* entry = fb->next_entry()) {
        *entry = {shape, key, slot_index, std::hash<std::string>{}(key), type};
        uint32_t s = KeyedFeedback::index_slot(entry->hash, shape);
        while (fb->index[s] != 0) s = (s + 1) & (KeyedFeedback::kIndexSlots - 1);   // (at most 32 entries in 64 slots: there is always room)
        fb->index[s] = fb->count;     // (the entry's number plus one: next_entry has counted it)
    } else {
        fb->mega = true;
    }
}

// SetKeyed's transition-cache learner, mirroring learn_transition (see its
// own comment for why `prototype` needs `owner` barriered and why a real
// GC cell here is safe only when the site's chunk is rooted). Dedups on
// (from_shape, key), same reasoning as learn_keyed above: a duplicate
// refreshes proto_epoch/to_shape in place rather than no-opping, since
// those can go stale between calls to the same (shape, key) pair.
void learn_keyed_transition(KeyedFeedback* fb, Shape* from_shape, const std::string& key,
                             Shape* to_shape, Object* prototype, uint32_t slot_index,
                             uint64_t epoch, Function* owner) {
    if (prototype) {
        if (!owner) return;
        Collector::write_barrier(owner);
        mark_owner_feedback_dirty(owner);
    }
    for (uint8_t i = 0; i < fb->transition_count; i++) {
        if (fb->transitions[i].from_shape == from_shape && fb->transitions[i].key == key) {
            fb->transitions[i] = {from_shape, key, to_shape, prototype, slot_index, epoch};
            return;
        }
    }
    if (KeyedFeedback::TransitionEntry* entry = fb->next_transition()) {
        *entry = {from_shape, key, to_shape, prototype, slot_index, epoch};
    } else {
        fb->transition_mega = true;
    }
}

// A key that is already a number and is exactly a canonical array index.
// Everything else, including fractions, negatives and the out-of-range
// doubles, falls through to ToPropertyKey. -0 lands on 0, which is what
// ToPropertyKey produces for it as well.
inline bool array_index_key(const Value& v, uint32_t& out) {
    // NaN and the infinities are never an index, and is_finite_double() is one
    // test where is_number() is four.
    if (!v.is_finite_double()) return false;
    double d = v.as_finite_double();
    // Bound first: casting a double outside the uint32 range is undefined.
    if (!(d >= 0.0 && d < 4294967295.0)) return false;
    uint32_t i = static_cast<uint32_t>(d);
    if (static_cast<double>(i) != d) return false;
    out = i;
    return true;
}

// Whether an indexed read or write may go straight to the dense element
// vector, skipping the key's string form entirely. has_only_dense_elements
// already rules out holes, per-index attributes, sparse storage and every
// receiver that is not a plain Array, so an in-bounds index here is an own
// data property: the read cannot owe anything to the prototype chain, and
// the write shadows it.
inline bool dense_element_slot(const Value& receiver, uint32_t index, Object*& out) {
    Object* obj = as_object_like(receiver);
    if (!obj || !obj->has_only_dense_elements() || index >= obj->element_count()) return false;
    out = obj;
    return true;
}

// An ordinary object -- or an array that is not dense just now: it has holes, the digits of a BigInteger being filled from the top -- that keeps indexed properties as elements (a BigInteger's digits, a jQuery set, a list a library builds on `{}` or a function's prototype):
// the element is there as the object holds it when no index has a descriptor of its own and no hole is recorded, which is all get_element looks at before it
// reads the storage. The generic handler turns the index into a string and asks the property map, a hundred times the cost.
// Whether nothing on obj's prototype chain can answer an index: every object on it ordinary, an array or a function (no string wrapper, typed array or
// proxy, whose indices are their own), with no elements, no index descriptor and no element kept by number. Asked once for each chain head while the
// prototype epoch stands (a prototype set, an element or property added to a prototype moves it).
inline bool chain_plain_no_indices(const Object* obj) {
    static constinit thread_local const Object* memo_head = nullptr;
    static constinit thread_local uint64_t memo_epoch = ~0ull;
    static constinit thread_local uint64_t memo_gen = ~0ull;
    static constinit thread_local bool memo_answer = false;
    const Object* head = obj->get_prototype_raw();
    const uint64_t epoch = Object::proto_epoch(), gen = Collector::sweep_generation();
    if (head == memo_head && epoch == memo_epoch && gen == memo_gen) return memo_answer;
    bool answer = true;
    int depth = 0;
    for (const Object* p = head; p; p = p->get_prototype_raw()) {
        const auto t = p->get_type();
        if ((t != Object::ObjectType::Ordinary && t != Object::ObjectType::Array && t != Object::ObjectType::Function) || ++depth > 32 || p->element_count() != 0 ||
            p->has_index_descriptor()) { answer = false; break; }
        if (p->has_sparse_elements()) { answer = false; break; }
    }
    memo_head = head;
    memo_epoch = epoch;
    memo_gen = gen;
    memo_answer = answer;
    return answer;
}

inline bool plain_element_slot(const Value& receiver, uint32_t index, Object*& out) {
    if (!receiver.is_object()) return false;
    Object* obj = receiver.as_object();
    // (An arguments object with no parameter mapped onto an index holds its arguments as plain elements too.)
    if ((obj->get_type() != Object::ObjectType::Ordinary && obj->get_type() != Object::ObjectType::Array && obj->get_type() != Object::ObjectType::Arguments) ||
        obj->has_index_descriptor() || index >= obj->element_count()) return false;
    if (obj->element_is_hole(index)) return false;
    out = obj;
    return true;
}

// The write: an element the object holds is overwritten, and an index that is new (the next one, or a few past it, which leaves holes the digits of a
// number being built from the top fill in) is added when the object takes new properties and nothing it inherits has an index (so no setter and no read-only
// value can intervene) -- set_element does the rest (the collector's barrier, the growth, the holes).
inline bool plain_element_store(const Value& receiver, uint32_t index, const Value& value) {
    if (!receiver.is_object()) return false;
    Object* obj = receiver.as_object();
    if ((obj->get_type() != Object::ObjectType::Ordinary && obj->get_type() != Object::ObjectType::Array) || obj->has_index_descriptor()) return false;
    const uint32_t count = obj->element_count();
    if (index > count + 64) return false;
    if ((index >= count || obj->element_is_hole(index)) && (!obj->is_extensible() || !obj->proto_chain_has_no_indices())) return false;
    return obj->set_element(index, value);
}

// The same question for a WRITE, which may also extend the array by one.
// A read at the element count is out of bounds and answers undefined, which is
// why the two cannot share a bound -- but a write there appends, and appending
// through the dense vector is what push does.
//
// Overwriting and appending are not the same question, though. An index the
// array already owns shadows whatever the prototype chain holds, so nothing
// there can intervene. Creating one does not: [[Set]] walks the chain looking
// for a setter to run or a non-writable data property to refuse on, and the
// array has to be willing to take a new property at all. Both are asked here
// and only for the appending case.
inline bool dense_element_store_slot(const Value& receiver, uint32_t index, Object*& out) {
    Object* obj = as_object_like(receiver);
    if (!obj) return false;
    if (!obj->has_only_dense_elements() && !obj->is_dense_with_trailing_holes()) return false;
    const uint32_t count = obj->element_count();
    if (index > count) return false;  // past the end: a hole, for the general path to place
    if (index == count &&
        (!obj->is_extensible() || !obj->proto_chain_has_no_indices())) {
        return false;
    }
    out = obj;
    return true;
}

// The same question for a typed array. current_length() is the spec-current
// length, and already answers 0 for a detached buffer and for a view whose
// window no longer fits its resizable buffer, so one bound test covers those.
// Fractional, negative and out-of-range keys deliberately stay on the generic
// path: there a canonical numeric index reads as undefined and writes as a
// silent no-op without ever consulting the prototype, which is not something
// this shortcut should be trying to reproduce.
inline bool typed_element_slot(const Value& receiver, uint32_t index, TypedArrayBase*& out) {
    Object* obj = as_object_like(receiver);
    if (!obj || obj->get_type() != Object::ObjectType::TypedArray) return false;
    auto* ta = static_cast<TypedArrayBase*>(obj);
    if (index >= ta->current_length()) return false;
    out = ta;
    return true;
}

// GetKeyed's own cache: get_named()'s FeedbackSlot-based cache can't be
// reused directly here because GetNamed's `name` is a compile-time constant
// per bytecode site, while GetKeyed's key comes from a register and can
// differ on every execution of the SAME instruction -- a shape-only hit
// would return the wrong property's value for a different key on an object
// of the same shape. Entries validate both. Falls through to the ordinary,
// unmodified get_named() slow path (fb=nullptr) on any miss -- own-property
// only, no inherited-property (proto) cache here.
const bool g_keyed_mega = [] { const char* e = std::getenv("QUANTA_KEYED_MEGA"); return !(e && e[0] == '0'); }();
Value get_keyed(Context& ctx, const Value& receiver, const std::string& key, KeyedFeedback* fb, Function* owner = nullptr, bool rooted = false) {
    Object* obj = as_object_like(receiver);
    if (obj && fb && !fb->mega && shape_fast_path_ok(obj->get_type()) &&
        !obj->has_descriptor_override(key)) {
        Shape* shape = obj->get_shape();
        if (KeyedFeedback::Entry* e = find_keyed_entry(fb, shape, key)) {
            const Value* slot = obj->get_shape_slot_unchecked(e->slot_index);
            if (slot) return *slot;
        }
    }
    // A site past its own entries (a symbol table read with many keys): the cache every named read shares, under the interned name (a key no shape has
    // ever held is not interned, and goes the general way). It learns from what the general way finds.
    const std::string* shared_key = nullptr;
    if (obj && fb && fb->mega && g_keyed_mega && obj->get_type() == Object::ObjectType::Ordinary && mega_name_ok(key) && !obj->has_any_descriptor_override()) {
        if ((shared_key = Shape::intern_existing(key))) {
            Value v;
            if (mega_probe(obj, shared_key, v)) return v;
        }
    }
    // What the entries cannot answer (an inherited property, a primitive's), from a GetNamed cache this site keeps for the key: get_named reads it the way
    // a site with that name would, its prototype and descriptor entries included. Not for an index-like key, which no GetNamed site is ever asked.
    FeedbackSlot* named = (fb && rooted && owner && !key.empty() && !(key[0] >= '0' && key[0] <= '9')) ? fb->named_read_slot(key) : nullptr;
    Value result = get_named(ctx, receiver, key, named, named ? owner : nullptr, named != nullptr);
    if (shared_key && !ctx.has_exception()) mega_learn(obj, shared_key);
    if (!ctx.has_exception() && obj && fb && !fb->mega &&
        shape_fast_path_ok(obj->get_type()) && !obj->has_descriptor_override(key)) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(key) : -1;
        if (idx >= 0) learn_keyed(fb, s, key, static_cast<uint32_t>(idx), static_cast<uint8_t>(obj->get_type()));
    }
    return result;
}

// SetKeyed's own cache, symmetric to get_keyed above. Falls through to the
// ordinary, unmodified set_named() slow path (fb=nullptr) on any miss.
// `owner` is passed through to the transition-cache learner below on
// exactly the same terms as SetNamed's own (see learn_transition) -- null
// for an ownerless chunk (e.g. the top-level script), which simply means
// that particular site does not learn a transition, not that anything
// unsafe happens.
void set_keyed(Context& ctx, const Value& receiver, const std::string& key,
                const Value& value, KeyedFeedback* fb, Function* owner) {
    Object* obj = as_object_like(receiver);
    if (obj && fb && !fb->mega && shape_fast_path_ok(obj->get_type()) &&
        !obj->has_descriptor_override(key)) {
        Shape* shape = obj->get_shape();
        if (KeyedFeedback::Entry* e = find_keyed_entry(fb, shape, key)) {
            Value* slot = obj->get_shape_slot_unchecked(e->slot_index);
            if (slot) { write_barrier_for(obj, value); obj->note_slot_store(slot, value); *slot = value; return; }
        }
    }
    // New-property transition cache: mirrors SetNamed's own (see the
    // transition-cache block in set_named), keyed additionally on `key`
    // since a keyed site reads its key from a register instead of carrying
    // a compile-time-constant name. Without this, `const o = {}; o[k] = v;`
    // -- a fresh object every time, so `entries` above can never hit --
    // paid Shape::transition(key)'s hash lookup on every single call.
    if (obj && fb && !fb->transition_mega && shape_fast_path_ok(obj->get_type()) &&
        !obj->has_descriptor_override(key) && obj->is_extensible()) {
        Shape* shape = obj->get_shape();
        Object* proto0 = obj->get_prototype_raw();
        uint64_t epoch = Object::proto_epoch();
        for (uint8_t i = 0; i < fb->transition_count; i++) {
            const auto& te = fb->transitions[i];
            if (te.from_shape == shape && te.key == key && te.prototype == proto0 &&
                te.proto_epoch == epoch) {
                write_barrier_for(obj, value);
                obj->add_shape_property_cached(key, value, te.to_shape);
                return;
            }
        }
    }
    // Once the transition cache has gone mega, computing was_new below buys
    // nothing (the post-write learn is gated on the same !transition_mega
    // and would just skip it) but still costs a find_slot hash lookup on
    // every call -- guarded out here so a site with more distinct (shape,
    // key) transitions than the cache holds settles back to exactly the
    // pre-cache cost instead of paying for a lookup no one uses.
    Shape* shape_before = (obj && fb && !fb->transition_mega) ? obj->get_shape() : nullptr;
    bool was_new = shape_before && shape_fast_path_ok(obj->get_type()) &&
                    !obj->has_descriptor_override(key) &&
                    shape_before->find_slot(key) < 0;
    // rooted is meaningless with fb_slot=nullptr (every rooted-gated branch
    // in set_named is already unreachable without a FeedbackSlot to learn
    // into), so false costs nothing here.
    set_named(ctx, receiver, key, value, nullptr, nullptr, false);
    if (!ctx.has_exception() && obj && fb && !fb->mega &&
        shape_fast_path_ok(obj->get_type()) && !obj->has_descriptor_override(key)) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(key) : -1;
        if (idx >= 0) learn_keyed(fb, s, key, static_cast<uint32_t>(idx), static_cast<uint8_t>(obj->get_type()));
    }
    // Re-checked fresh, not the pre-call `was_new`'s own type/override
    // reads: set_named's slow path can migrate obj to dictionary mode,
    // same reasoning as SetNamed's own post-write transition learn.
    if (was_new && !ctx.has_exception() && fb && !fb->transition_mega &&
        shape_fast_path_ok(obj->get_type()) && !obj->has_descriptor_override(key)) {
        Shape* s = obj->get_shape();
        int32_t idx = s ? s->find_slot(key) : -1;
        if (idx >= 0) {
            learn_keyed_transition(fb, shape_before, key, s, obj->get_prototype_raw(),
                                    static_cast<uint32_t>(idx), Object::proto_epoch(), owner);
        }
    }
}

// Literal `.#name` access, mirroring the tree-walker's private member paths
// (MemberExpression::evaluate / AssignmentExpression's private branch).
// The IC caches the site's resolved private key: private fields live in a small
// array of their own (not shape slots), and a present key IS the brand proof,
// so the fast path is a hinted index into that array with no brand walk.
Value get_private(Context& ctx, const Value& receiver, const std::string& name, PrivateFeedback* pf, Function* owner) {
    Object* obj = as_object_like(receiver);
    if (!obj) {
        ctx.throw_type_error("Cannot read private member " + name + " from an object whose class did not declare it");
        return Value();
    }
    if (pf && pf->key.valid()) {
        if (Value* slot = obj->private_field_slot(pf->key, pf->hint)) return *slot;
    }
    if (!private_brand_check(ctx, obj, name)) {
        if (!ctx.has_exception()) {
            ctx.throw_type_error("Cannot read private member " + name + " from an object whose class did not declare it");
        }
        return Value();
    }
    std::string qualified = resolve_private_storage_key(name, obj);
    if (obj->has_private_slot(qualified)) {
        PropertyDescriptor own_d;
        if (obj->get_private_slot_descriptor(qualified, own_d) && own_d.is_accessor_descriptor()) {
            if (!own_d.has_getter()) {
                ctx.throw_type_error("'" + name + "' accessor has no getter");
                return Value();
            }
            Function* getter_fn = as_function(own_d.get_getter());
            return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
        }
        if (pf) {
            const PrivateKey key = Object::private_key_from_string(qualified);
            uint32_t hint = 0;
            if (Value* slot = obj->private_field_slot(key, hint)) {
                pf->key = key;
                pf->hint = hint;
                return *slot;
            }
        }
        return obj->get_private_slot_value(qualified);
    }
    // Methods/accessors live under the qualified key on the declaring
    // prototype/constructor.
    if (Object* owner = resolve_private_accessor_owner(name)) {
        PropertyDescriptor d = owner->get_property_descriptor(qualified);
        bool use_qualified = d.is_accessor_descriptor() || d.has_value();
        if (!use_qualified) d = owner->get_property_descriptor(name);
        const std::string& used = use_qualified ? qualified : name;
        if (d.is_accessor_descriptor()) {
            if (!d.has_getter()) {
                ctx.throw_type_error("'" + used + "' accessor has no getter");
                return Value();
            }
            Function* getter_fn = as_function(d.get_getter());
            return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
        }
        if (d.has_value()) return owner->get_property(used);
        return Value();
    }
    // No declaring frame (e.g. resumed past an await/yield): scan the chain.
    for (Object* lookup = obj; lookup; lookup = lookup->get_prototype()) {
        PropertyDescriptor d = lookup->get_property_descriptor(qualified);
        bool use_qualified = d.is_accessor_descriptor() || d.has_value();
        if (!use_qualified) d = lookup->get_property_descriptor(name);
        const std::string& used = use_qualified ? qualified : name;
        if (d.is_accessor_descriptor()) {
            if (!d.has_getter()) {
                ctx.throw_type_error("'" + used + "' accessor has no getter");
                return Value();
            }
            Function* getter_fn = as_function(d.get_getter());
            return getter_fn ? getter_fn->call_register_args(ctx, {}, receiver) : Value();
        }
        if (d.has_value()) return lookup->get_property(used);
    }
    return Value();
}

void set_private(Context& ctx, const Value& receiver, const std::string& name,
                 const Value& value, PrivateFeedback* pf, Function* owner) {
    Object* obj = as_object_like(receiver);
    if (!obj) {
        ctx.throw_type_error("Cannot write private member " + name + " to an object whose class did not declare it");
        return;
    }
    write_barrier_for(obj, value);
    if (pf && pf->key.valid()) {
        if (Value* slot = obj->private_field_slot(pf->key, pf->hint)) { *slot = value; return; }
    }
    if (!private_brand_check(ctx, obj, name, /*require_exists=*/false)) {
        if (!ctx.has_exception()) {
            ctx.throw_type_error("Cannot write private member " + name + " to an object whose class did not declare it");
        }
        return;
    }
    std::string qualified = resolve_private_storage_key(name, obj);
    if (obj->has_private_slot(qualified)) {
        PropertyDescriptor own_pd;
        if (obj->get_private_slot_descriptor(qualified, own_pd) && own_pd.is_accessor_descriptor()) {
            if (!own_pd.has_setter()) {
                ctx.throw_type_error("'" + qualified + "' was defined without a setter");
                return;
            }
            Function* setter_fn = as_function(own_pd.get_setter());
            if (setter_fn) setter_fn->call(ctx, {value}, receiver);
            return;
        }
        if (own_pd.has_value() && own_pd.get_value().is_function()) {
            Function* mfn = own_pd.get_value().as_function();
            if (mfn && mfn->has_internal_slot("__private_class_brand__")) {
                ctx.throw_type_error("'" + qualified + "' is a private method and cannot be assigned to");
                return;
            }
        }
        if (pf) {
            const PrivateKey key = Object::private_key_from_string(qualified);
            uint32_t hint = 0;
            if (Value* slot = obj->private_field_slot(key, hint)) {
                pf->key = key;
                pf->hint = hint;
                *slot = value;
                return;
            }
        }
        obj->set_private_slot_value(qualified, value);
        return;
    }
    // Method/accessor on the declaring prototype/constructor.
    PropertyDescriptor pd;
    bool found = false;
    std::string used = qualified;
    if (Object* owner = resolve_private_accessor_owner(name)) {
        pd = owner->get_property_descriptor(qualified);
        found = pd.has_value() || pd.is_accessor_descriptor();
        if (!found) {
            pd = owner->get_property_descriptor(name);
            found = pd.has_value() || pd.is_accessor_descriptor();
            if (found) used = name;
        }
    }
    if (!found) {
        for (Object* proto = obj->get_prototype(); proto; proto = proto->get_prototype()) {
            pd = proto->get_property_descriptor(qualified);
            if (pd.has_value() || pd.is_accessor_descriptor()) { found = true; break; }
            pd = proto->get_property_descriptor(name);
            if (pd.has_value() || pd.is_accessor_descriptor()) { found = true; used = name; break; }
        }
    }
    if (!found) {
        ctx.throw_type_error("Cannot set private field " + name + " on an object that has not been initialized");
        return;
    }
    if (pd.is_accessor_descriptor()) {
        if (!pd.has_setter()) {
            ctx.throw_type_error("'" + used + "' was defined without a setter");
            return;
        }
        Function* setter_fn = as_function(pd.get_setter());
        if (setter_fn) setter_fn->call(ctx, {value}, receiver);
        return;
    }
    if (pd.has_value() && pd.get_value().is_function()) {
        ctx.throw_type_error("'" + used + "' is a private method and cannot be assigned to");
        return;
    }
    obj->ordinary_set(used, value);
}

}

// Everything the dispatch loop reads or writes, so the loop can live in a
// function of its own with no exception-handling region in it. run() keeps
// the try/catch, the register bank and the env side-stack; this only hands
// the loop pointers to them.
// CallInfo itself is declared in Interpreter.h (Function.cpp needs the
// complete type too, to hold one as a stack local -- a forward declaration
// isn't enough there).

// Back edges before a loop is offered to the JIT tiers; QUANTA_OSR_BUDGET lowers it for testing.
inline const int32_t g_osr_budget_init = [] {
    const char* e = std::getenv("QUANTA_OSR_BUDGET");
    return e && *e ? std::atoi(e) : 300;
}();
// A stackless frame never offers its loops to the baseline JIT (the callee is one the JIT declined), so
// its budget is out of reach -- unless the optimizing tier is on, which runs loops in stackless frames too.
inline const int32_t g_stackless_osr_budget = [] {
    // On unless QUANTA_OPT=0 (and only where the tier has a code generator).
    const char* e = std::getenv("QUANTA_OPT");
#if defined(QUANTA_JIT_ARCH_X64) || defined(QUANTA_JIT_ARCH_A64)
    const bool on = !(e && *e == '0');
#else
    const bool on = false; (void)e;
#endif
    return on ? g_osr_budget_init : INT32_MAX;
}();

struct Frame {
    // A pointer, not a reference: a reference binds once, so a frame built into a reused slot
    // (stackless calls) had to be constructed afresh, every field, on every call.
    const BytecodeChunk* chunk;
    // Repointable, not a reference: a frame-resident Context (once wired in)
    // can be materialized to a fresh heap address mid-call, and every
    // subsequent read here needs to see the new address, not the one this
    // field held when the frame was built. A reference could not do that --
    // it binds once and never changes what it refers to.
    Context* ctx;
    std::span<const Value> args;
    Function* owner;
    // Whether this frame's inline caches may hold cells: true when a function
    // owns the chunk and traces it, and true for the top-level script, whose
    // chunk run_script roots for the duration. Separate from `owner`, which
    // also decides ROUTING -- a chunk shared across instances needs each
    // instance's own lookup/private caches, and only a function has those.
    bool feedback_rooted;
    Value* regs;
    Environment** env_saves;
    // A reference resolved before the right side of an assignment runs, parked
    // until the store. Only a body with a direct eval needs it: eval is the one
    // thing that can add a nearer binding between the two.
    Environment** resolved_envs;
    BytecodeChunk::LookupCacheEntry* lookup_cache_data;
    PrivateFeedback* private_feedback_data;
    const uint8_t* code;
    const Value* constants;
    Environment* entry_env;
    // Written by the loop and read by run() after an exception unwinds out of
    // it, so these cannot be locals of the dispatch function.
    Value this_value;
    Value acc;
    uint32_t pc;
    uint32_t instr_pc;
    uint8_t env_save_top;
    bool this_resolved;
    // Non-null only for a fast_gate call: carries this call's own lexical/
    // variable environment when ctx is the caller's shared Context rather
    // than a freshly pool-acquired one, so ctx's own fields (which then
    // still hold the CALLER's environment) are not the source of truth.
    // Stack-resident only, built fresh per call, never escapes past it.
    const CallInfo* call_info = nullptr;
    // The environment actually open RIGHT NOW, as opposed to call_info's own
    // fields (the call's fixed entry/closure-capture environment -- see its
    // own doc comment, unchanged by this). Only meaningful when call_info is
    // non-null: seeded from call_info's own environment at frame setup, then
    // moved by frame_push_block_scope/frame_pop_block_scope exactly the way
    // ctx.lexical_environment_ itself moves for every other call shape. A
    // call_info-bearing frame whose chunk never opens a block scope (every
    // fast_gate call today) never touches these past their initial seed --
    // this is what an env-mode-owning fast path with its own block scopes
    // needs that fast_gate's closure-capture-only use of call_info does not.
    Environment* current_lexical_env = nullptr;
    Environment* current_variable_env = nullptr;
    // Set by h_JitHalt when a step of the baseline JIT (Jit.inc) has run the
    // one instruction it was asked for; Frame::pc then names where it stopped.
    bool jit_halted = false;
    // Back edges left before the interpreter offers this activation to the baseline
    // JIT (osr_try, Jit.inc): a loop that has run this long is worth compiling for.
    int32_t osr_budget = g_osr_budget_init;
    // Stackless calls (see InlineArena). A frame the interpreter built for a call it made
    // itself, rather than one run_with_regs built on the C++ stack, has a caller: the Return
    // that ends it dispatches the caller's next instruction instead of returning a value.
    Frame* caller = nullptr;
    // The activation's own frame -- the one run_with_regs built -- and, on that one, the
    // innermost stackless frame it has running (null when there is none).
    Frame* base = nullptr;
    Frame* active = nullptr;
    uint32_t return_pc = 0;
    uint32_t value_words = 0;    // words this frame holds on the side stack
    // Whether a call made from this frame may run as a stackless one: only an activation the
    // interpreter itself is driving (not one the baseline JIT steps through).
    bool inline_ok = false;
    // A stackless frame of an environment-mode function: popping it releases the call
    // environment, restores the context's strictness and `this`, and drops its two roots.
    bool env_call = false;
    // A stackless frame of a `new` (h_ConstructInlineGo): its Return picks between the value and `this`,
    // and popping it puts back the context flags the construction set.
    bool construct_call = false;
    // Either of the two above: the one test the return and pop paths make on the way through.
    bool rare_pop = false;
    // The unit of this frame was entered through its native entry (Opt.inc: emit_native_entry): its exits hand the value to a native caller.
    bool native_entered = false;
    // A stackless frame whose strictness is not the caller's (a class method called from sloppy code, or the reverse): the context's flag was switched
    // for it, and popping the frame puts the caller's back (rare_pop is set with it).
    bool own_call_state = false;
    // A stackless frame of an accessor read by GetNamedStar: its return stores the value in the caller's register named by InlineSlot::store_reg.
    bool store_acc_reg = false;
};

// The permanent form of the diagnostic's frame_lex_env_diag(f): falls back
// to ctx's own ambient field exactly like today whenever call_info is null
// (every call path except a migrated fast_gate), so nothing changes for
// fast_env_gate/the general path/native calls until they opt in.
//
// Reads current_lexical_env/current_variable_env, not call_info's own
// fields directly: call_info's environment is the call's fixed entry point
// (what Op::CreateClosure/DeclareFunction close over when nothing more
// specific is open -- see their own use of these same two functions), while
// these track whatever block scope is open RIGHT NOW. For a chunk that never
// opens one (every fast_gate call today) the two never diverge, since
// current_lexical_env starts equal to call_info's own value and nothing
// moves it -- so this is not a behavior change for fast_gate, only a second
// reader added ahead of it for a call_info-bearing frame that does open one.
// Whether a binding found exactly at the frame's entry environment may be cached. A function's own call environment is made anew on every call, so its
// bindings may not be; a script's is the persistent script environment. A frame that made no environment of its own enters at its closure's captured one,
// which is the same on every call of that closure -- and such a frame's lookup entries are the closure's own (a chunk that looks names up keeps them per
// closure), never the ones the chunk shares among all of its closures.
inline bool entry_env_cacheable(const Frame& f) {
    if (f.chunk->script_mode) return true;
    return f.owner && f.entry_env && f.entry_env == f.owner->get_closure_environment() &&
           f.lookup_cache_data != f.chunk->lookup_cache.data();
}
inline Environment* frame_lexical_env(Frame& f) {
    return f.call_info ? f.current_lexical_env : f.ctx->get_lexical_environment();
}
inline Environment* frame_variable_env(Frame& f) {
    return f.call_info ? f.current_variable_env : f.ctx->get_variable_environment();
}

// Context::is_in_tdz_interned/is_in_tdz's own loop (Context.cpp), duplicated
// rather than called: both walk from ctx's own lexical_environment_, which
// for a call_info-bearing frame is the CALLER's field, not this call's own
// chain (frame_lexical_env(f)/current_lexical_env is the only thing that is)
// -- see find_binding_env_interned's identical situation just below, whose
// own comment first established why this Context method "can't be
// redirected without duplicating its loop with an explicit start point."
// Reading ctx's field here for a fast_no_closures call walks an unrelated
// scope chain (the caller's, e.g. an enclosing script's own block/loop
// scopes) that can coincidentally hold a same-named binding genuinely in
// TDZ right now, producing a false "before initialization" throw for the
// wrong variable entirely.
inline bool frame_is_in_tdz_interned(Frame& f, const std::string* key) {
    for (Environment* env = frame_lexical_env(f); env; env = env->get_outer()) {
        bool in_tdz = false;
        if (env->declarative_binding_tdz_interned(key, in_tdz)) return in_tdz;
    }
    return false;
}
inline bool frame_is_in_tdz(Frame& f, const std::string& name) {
    for (Environment* env = frame_lexical_env(f); env; env = env->get_outer()) {
        bool in_tdz = false;
        if (env->declarative_binding_tdz(name, in_tdz)) return in_tdz;
    }
    return false;
}

// Environment::push_block_scope/pop_block_scope's own logic (Context.cpp),
// mirrored here against a tracked pointer instead of ctx's own field, for a
// call_info-bearing call whose chunk (unlike fast_gate's) can open one. ctx's
// own field is untouched either way -- the whole point of routing through
// call_info at all is that ctx may be the caller's shared object. Takes
// Context&/Environment*& rather than Frame& because run_with_regs's own
// parameter-binding prologue (below) needs this before a Frame exists to
// pass one -- frame_push_block_scope/frame_pop_block_scope are these two
// closed over Frame's own fields, for every other call site, which already
// has one.
inline void push_block_scope_into(Context& ctx, const CallInfo* call_info, Environment*& cur_lex, size_t slots = 0) {
    if (call_info) {
        cur_lex = Environment::create(Environment::Type::Declarative, cur_lex, slots, 3);
    } else {
        ctx.push_block_scope(slots);
        cur_lex = ctx.get_lexical_environment();
    }
}
inline void pop_block_scope_into(Context& ctx, const CallInfo* call_info, Environment*& cur_lex) {
    if (call_info) {
        Environment* popped = cur_lex;
        if (popped && popped->get_outer()) {
            cur_lex = popped->get_outer();
            if (!popped->is_escaped()) {
                Collector::release_env(popped);
            } else if (Engine* e = ctx.get_engine()) {
                e->add_survivor_environment(popped);
            }
        }
    } else {
        ctx.pop_block_scope();
        cur_lex = ctx.get_lexical_environment();
    }
}
inline void frame_push_block_scope(Frame& f, size_t slots = 0) {
    push_block_scope_into(*f.ctx, f.call_info, f.current_lexical_env, slots);
}
inline void frame_pop_block_scope(Frame& f) {
    pop_block_scope_into(*f.ctx, f.call_info, f.current_lexical_env);
}
inline void frame_set_variable_env(Frame& f, Environment* env) {
    if (f.call_info) f.current_variable_env = env;
    else f.ctx->set_variable_environment(env);
}
// Op::RestoreEnv's own write target: a saved environment popped off env_saves
// (see h_gen_SaveEnv/h_gen_RestoreEnv) has to land back in whatever
// frame_lexical_env(f) itself reads from, exactly like every block-scope
// push/pop above -- writing straight to ctx unconditionally, as this used to,
// corrupts the CALLER's real environment for a call_info-bearing frame (e.g.
// fast_no_closures) whose ctx is the caller's own shared object, not a
// throwaway: the write lands on the caller's field instead of this frame's
// own current_lexical_env, and nothing here ever reads it back correctly.
inline void frame_set_lexical_env(Frame& f, Environment* env) {
    if (f.call_info) f.current_lexical_env = env;
    else f.ctx->set_lexical_environment(env);
}

// Tail-call threaded dispatch.
//
// This started as a single switch over every opcode, which kept the
// interpreter's state on the stack: run's frame had 133 distinct slots and
// even `code`, a pointer that never changes, was reloaded per opcode -- 48
// instructions and ~15 loads for an opcode like Ldar that needs about four. A
// handler per opcode carries the hot state in argument registers instead, and
// musttail makes each one reuse the same machine frame rather than growing
// the stack.
//
// `pc` names the opcode byte itself, never its operands, so a handler that
// only covers the common shape can hand that same pc to a slower one.
// regs/code ride in registers through the whole handler chain (preserve_none leaves enough of them
// free) so a handler never reloads them from the Frame.
#if defined(__clang__) && __has_attribute(preserve_none)
#define QUANTA_HANDLER [[clang::preserve_none]]
#define QUANTA_HANDLER_TYPE __attribute__((preserve_none))
#else
#define QUANTA_HANDLER_TYPE
#define QUANTA_HANDLER
#endif
#define HANDLER_PARAMS Frame& f, uint32_t pc, Value acc, Value* regs, const uint8_t* code
typedef Value HandlerFn(Frame&, uint32_t, Value, Value*, const uint8_t*) QUANTA_HANDLER_TYPE;
using Handler = HandlerFn*;

// Called at a loop's back edge once Frame::osr_budget runs out. 1: a JIT tier ran the rest of the
// function and left its result in Frame::acc (the caller returns it as the function's value). 2: the optimized code ran the loop and handed the
// frame back (Frame::pc and Frame::acc say where the interpreter picks up). 0: declined, the
// interpreter carries on at the back edge's target.
int osr_try(Frame& f, uint32_t target_pc, const Value& acc);
// The optimizing tier's function-entry hook (Jit.inc). opt_note_call counts a call of a chunk and, once it is hot, arms
// it: frames then start from the chunk's entry code, whose first instruction is kOptEntryOp. opt_fn_enter answers like osr_try.
void opt_note_call(const BytecodeChunk& chunk, Frame& callee);
int opt_fn_enter(Frame& f);
constexpr uint8_t kOptEntryOp = 0xFE;
// In JitCode::resume_code, the instruction after a call: the compiled code takes the frame back (h_JitResume, Jit.inc).
constexpr uint8_t kJitResumeOp = 0xFD;
// osr_try answered 3: the frame the interpreter goes on in (the optimizing tier rebuilt the frames of the callees it had inlined).
inline thread_local Frame* g_osr_target = nullptr;

QUANTA_HANDLER Value h_JitResume(HANDLER_PARAMS);      // (Jit.inc)
extern const std::array<Handler, 256> kHandlers;

// Sets the first `used` registers of a 32-register bank to undefined, four at a time (the
// bank is 256 bytes, so rounding up to a multiple of four never leaves it). The loop it
// replaces indexed each pair from a counter -- shift, shift, store, add, extend,
// compare, branch -- eight instructions per two registers; walking a pointer is four
// per four.
[[gnu::always_inline]] inline void init_register_bank(unsigned char* bank, unsigned used) {
    if (used == 0) return;
    const uint64_t undef_bits = std::bit_cast<uint64_t>(Value());
#if defined(__SSE2__)
    const __m128i pair = _mm_set1_epi64x(static_cast<long long>(undef_bits));
    __m128i* p = reinterpret_cast<__m128i*>(bank);
    __m128i* const end = p + ((used + 3) >> 2) * 2;
    do {
        _mm_store_si128(p, pair);
        _mm_store_si128(p + 1, pair);
        p += 2;
    } while (p < end);
#else
    // The same count the SSE2 form writes: the collector scans the whole frame the stackless
    // calls reserve (see inline_frame_words), so the registers rounded up to a multiple of four
    // must not keep what an earlier frame left there.
    for (unsigned i = 0; i < ((used + 3) & ~3u); i++) std::memcpy(bank + i * sizeof(Value), &undef_bits, sizeof undef_bits);
#endif
}


// ---------------------------------------------------------------------------------------------
// Stackless calls
//
// A call from interpreted code to a plain compiled function used to be a C++ call chain: the
// call handler, Function::call_fast_gate, run_register_call and finally the dispatch loop of the
// callee, each with its own saved registers and frame, about three hundred instructions in all
// before the callee's first bytecode. A stackless call builds the callee's Frame in a slot of a
// per-thread arena and tail-calls straight into the callee's first handler; its Return finds the
// Frame's `caller` and tail-calls the caller's next handler. The C++ stack does not grow with
// JS call depth any more, and nothing is saved or restored around the transfer.
//
// What keeps it honest:
//  * Only a frame the interpreter itself is driving may start one (Frame::inline_ok): a frame the
//    baseline JIT steps through ends every step at a halt byte that a callee's code would never
//    reach.
//  * The callee must be a function the JIT has declined (jit_state == 2) or the JIT is off: one
//    it would compile has to be entered through run_entry, or it never gets compiled.
//  * The callee's registers live on a side stack of Values that the collector scans exactly
//    (Collector::set_value_stack); the C++ stack scan cannot see them.
//  * An exception that no handler of the callee's covers pops its frame and looks in the
//    caller's, from the instruction that made the call (h_Unwind). A C++ exception from a native
//    lands in run_with_regs, which finds the innermost stackless frame of its activation and does
//    the same search (it is what Frame::base and Frame::active are for).
//  * The side stack is a LIFO shared by every fiber of the thread. That holds because a fiber is
//    only ever suspended by the base frame of a generator or async function (a plain function
//    cannot yield or await), and a base frame has no stackless frames running at that moment.
//
// QUANTA_INLINE_CALLS=0 turns it off.
namespace {

constexpr uint32_t kInlineMaxRegs = 32;
// A stackless frame lies on the side stack, so it may be larger than what compiled callers keep on the native one (those check nregs themselves).
constexpr uint32_t kStacklessMaxRegs = 128;
// QUANTA_BL_ENVFRAMES=0: a stackless call of an environment-mode function whose chunk is compiled stays in the interpreter.
const bool g_bl_env_frames = [] { const char* e = std::getenv("QUANTA_BL_ENVFRAMES"); return !(e && e[0] == '0'); }();

// What an environment-mode frame owes when it ends: the environment it made, the context state
// it replaced (the tree-walker pieces a body may delegate to read strictness and `this` from the
// context), and the two collector roots on its current environments.
struct InlineEnvState {
    Environment* call_env;
    Value saved_this;
    Context* prev_context;
    bool saved_strict;
    alignas(EnvironmentRoot) unsigned char roots[2][sizeof(EnvironmentRoot)];
};

// What a stackless `new` changed on the context, to be put back when its frame ends -- the same five
// flags construct_plain's ConstructFlagsGuard keeps, and new.target.
struct InlineConstructState {
    bool derived;           // a derived class constructor: `this` comes from super()
    bool super_parent;      // entered for a super() of the frame below
    Value saved_new_target;
    Object* proto;
    Object* super_override;
    bool super_called;
    bool in_constructor_call;
    bool super_override_needs_reparent;
    bool construct_explicit_return;
};

struct InlineSlot {
    alignas(Frame) unsigned char frame_storage[sizeof(Frame)];
    CallInfo call_info;
    Environment* env_saves[64];
    Environment* resolved_envs[8];
    InlineEnvState env;
    InlineConstructState construct;
    CallState call_state;      // in force while the frame runs, when it differs from the caller's
    uint8_t store_reg;
    Frame& frame() { return *reinterpret_cast<Frame*>(frame_storage); }
};

struct InlineArena {
    InlineSlot* slots = nullptr;
    Value* values = nullptr;
    Value* top = nullptr;
    Value* limit = nullptr;
    uint32_t depth = 0;
    // Slots [0, ready) hold a Frame whose fields that never change from one call to the next are
    // already set (see inline_slot_frame_init), so a call writes only the ones that do.
    uint32_t ready = 0;
};
// Plain data and constant-initialised, so the hot path reads it with no thread-local guard;
// the memory it points at is given back by ArenaOwner when the thread ends.
constinit thread_local InlineArena g_arena;
void scan_frame_envs(Visitor& v);
// The value stack is cache-line aligned. The two spellings of that request are not
// interchangeable (the Microsoft C runtime has no aligned_alloc, and a block from its
// _aligned_malloc may only go to _aligned_free).
void* alloc_value_stack(size_t bytes) {
#ifdef _WIN32
    return _aligned_malloc(bytes, 64);
#else
    return std::aligned_alloc(64, bytes);
#endif
}
void free_value_stack(void* p) {
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}
struct ArenaOwner {
    ~ArenaOwner() {
        if (g_arena.values) { Collector::set_value_stack(nullptr, nullptr); Collector::set_frame_env_scanner(nullptr); }
        std::free(g_arena.slots);
        free_value_stack(g_arena.values);
        g_arena = InlineArena{};
    }
};

// Read once at load, not behind a function-local static: that one is a guard test per call.
const bool g_inline_calls_enabled = [] {
    const char* e = std::getenv("QUANTA_INLINE_CALLS");
    return !(e && e[0] == '0');
}();
inline bool inline_calls_enabled() { return g_inline_calls_enabled; }
// A polymorphic named read's site keeps the entry that served last at the front (QUANTA_IC_MRU=0: in the order the site learned them).
const bool g_ic_mru = [] {
    const char* e = std::getenv("QUANTA_IC_MRU");
    return !(e && e[0] == '0');
}();

// Words one frame reserves: `this` and a pad word (so the registers start 16-aligned), then the
// registers rounded up to the four init_register_bank writes at a time.
constexpr uint32_t inline_frame_words(uint32_t regs) { return 2 + ((regs + 3) & ~3u); }

[[gnu::noinline]] bool inline_arena_init() {
    constexpr size_t kDepth = CallStack::MAX_STACK_DEPTH;
    constexpr size_t kWords = kDepth * inline_frame_words(kInlineMaxRegs);
    g_arena.slots = static_cast<InlineSlot*>(std::malloc(sizeof(InlineSlot) * kDepth));
    g_arena.values = static_cast<Value*>(alloc_value_stack(sizeof(Value) * kWords));
    if (!g_arena.slots || !g_arena.values) {
        std::free(g_arena.slots);
        free_value_stack(g_arena.values);
        g_arena.slots = nullptr;
        g_arena.values = nullptr;
        return false;
    }
    g_arena.top = g_arena.values;
    g_arena.limit = g_arena.values + kWords;
    g_arena.depth = 0;
    // Every stackless call pushes onto it without asking whether it exists yet.
    (void)CallStack::instance();
    Collector::set_value_stack(g_arena.values, &g_arena.top);
    Collector::set_frame_env_scanner(&scan_frame_envs);
    static thread_local ArenaOwner owner;
    (void)owner;
    return true;
}

// Sets the fields of a slot's Frame that stay the same for every call that ever uses the slot:
// where its side stacks are, that its caches are traced, that calls from it may be stackless.
// Nothing writes them afterwards (osr_budget is the one a loop's back edge counts down, and a
// stackless frame never consults it: the callee's chunk is one the JIT declined).
inline void inline_slot_frame_init(InlineSlot& slot) {
    Frame* fr = new (slot.frame_storage) Frame{
        nullptr, nullptr, std::span<const Value>(), nullptr, true, nullptr, slot.env_saves, slot.resolved_envs,
        nullptr, nullptr, nullptr, nullptr, nullptr, Value(), Value(), 0, 0, 0, true};
    fr->call_info = &slot.call_info;
    fr->osr_budget = g_stackless_osr_budget;
    fr->inline_ok = true;
}

// Frames are prepared a few dozen at a time: touching every slot of the arena up front would
// commit memory a program that never recurses deeply does not need.
[[gnu::noinline]] void inline_slots_grow() {
    constexpr uint32_t kBatch = 64;
    const uint32_t end = std::min<uint32_t>(g_arena.ready + kBatch, static_cast<uint32_t>(CallStack::MAX_STACK_DEPTH));
    for (uint32_t i = g_arena.ready; i < end; i++) inline_slot_frame_init(g_arena.slots[i]);
    g_arena.ready = end;
}

[[gnu::always_inline]] inline Frame* inline_slot_frame(InlineSlot& slot) {
    return std::launder(reinterpret_cast<Frame*>(slot.frame_storage));
}

// The environments the live environment-mode frames name (Collector::set_frame_env_scanner): with environments as cells these are the roots the EnvironmentRoot pair used to be.
void scan_frame_envs(Visitor& v) {
    for (uint32_t i = 0; i < g_arena.depth; i++) {
        InlineSlot& s = g_arena.slots[i];
        Frame& fr = s.frame();
        for (uint32_t k = 0; k < fr.env_save_top; k++) v.visit_environment(s.env_saves[k]);
        v.visit_environment(fr.current_lexical_env);
        v.visit_environment(fr.current_variable_env);
        v.visit_environment(fr.entry_env);
        if (fr.env_call) v.visit_environment(s.env.call_env);
    }
}

// Takes a stackless frame off the arena and the call stack, and tells its activation's base.
// Ends an environment-mode frame's own state: what call_default_impl does after VM::run for the
// same kind of call -- the roots, the environments (those that escaped go to the survivors), the
// context's strictness and `this`.
[[gnu::noinline]] void inline_env_release(Frame& f) {
    InlineSlot& slot = *reinterpret_cast<InlineSlot*>(&f);
    InlineEnvState& st = slot.env;
    Context& ctx = *f.ctx;
    if (st.call_env->is_cell()) {
        for (Environment* e = f.current_lexical_env; e && e != st.call_env;) {
            Environment* outer = e->get_outer();
            if (!e->is_escaped()) Collector::release_env(e);
            e = outer;
        }
        if (!st.call_env->is_escaped()) Collector::release_env(st.call_env);
    } else {
        reinterpret_cast<EnvironmentRoot*>(st.roots[1])->~EnvironmentRoot();
        reinterpret_cast<EnvironmentRoot*>(st.roots[0])->~EnvironmentRoot();
        for (Environment* e = f.current_lexical_env; e && e != st.call_env;) {
            Environment* outer = e->get_outer();
            if (!e->is_escaped()) Collector::release_env(e);
            else if (Engine* eng = ctx.get_engine()) eng->add_survivor_environment(e);
            e = outer;
        }
        if (!st.call_env->is_escaped()) Collector::release_env(st.call_env);
        else if (Engine* eng = ctx.get_engine()) eng->add_survivor_environment(st.call_env);
    }
    Object::current_context_ = st.prev_context;
    ctx.set_strict_mode(st.saved_strict);
    ctx.set_this_value(st.saved_this);
    f.env_call = false;   // the slot's next frame is a plain one unless it says otherwise
}

// What a stackless `new` put on the context, undone: new.target and the flags construct_plain's guard keeps.
// What a `new` sets on the context for the constructor's body, kept in the callee's slot until its frame is popped.
[[gnu::always_inline]] inline void inline_construct_begin(Context& ctx, Frame& callee, Function* fn, Object* proto, const Value& new_target) {
    InlineConstructState& st = reinterpret_cast<InlineSlot*>(&callee)->construct;
    st.saved_new_target = ctx.get_new_target();
    st.proto = proto;
    st.derived = false;
    st.super_parent = false;
    st.super_called = ctx.was_super_called();
    st.in_constructor_call = ctx.is_in_constructor_call();
    st.super_override = ctx.last_super_override();
    st.super_override_needs_reparent = ctx.last_super_override_needs_reparent();
    st.construct_explicit_return = ctx.last_construct_explicit_return();
    ctx.set_in_constructor_call(true);
    ctx.set_super_called(false);
    ctx.set_new_target(new_target);
    ctx.set_last_super_override(nullptr);
    ctx.set_last_super_override_needs_reparent(false);
    callee.construct_call = true;
    callee.rare_pop = true;
}

void inline_construct_restore(Frame& f) {
    InlineConstructState& st = reinterpret_cast<InlineSlot*>(&f)->construct;
    Context& ctx = *f.ctx;
    ctx.set_new_target(st.saved_new_target);
    ctx.set_super_called(st.super_called);
    ctx.set_in_constructor_call(st.in_constructor_call);
    ctx.set_last_super_override(st.super_override);
    ctx.set_last_super_override_needs_reparent(st.super_override_needs_reparent);
    ctx.set_last_construct_explicit_return(st.construct_explicit_return);
    f.construct_call = false;
}

// Popping a frame that holds more than its registers, without returning from it (an exception is
// passing through): the construction's context flags, then the call environment.
[[gnu::noinline]] void inline_release_rare(Frame& f) {
    if (f.construct_call) inline_construct_restore(f);
    if (f.env_call) inline_env_release(f);
    if (f.own_call_state) {
        f.ctx->pop_call_state();
        f.own_call_state = false;
    }
    f.store_acc_reg = false;
    f.rare_pop = false;
}

[[gnu::always_inline]] inline void inline_frame_pop(Frame& f) {
    if (UNLIKELY(f.rare_pop)) inline_release_rare(f);
    Frame* c = f.caller;
    f.base->active = (c == f.base) ? nullptr : c;
    g_arena.top -= f.value_words;
    g_arena.depth--;
    CallStack::established().pop_frame_unchecked();
}

// What the chunk's verdict (BytecodeChunk::inline_state) says. Everything it is made from is
// fixed by the declaration site, so closures sharing the chunk agree: 0 not decided, 1 never,
// otherwise kInlineOk plus the two bits the per-call test needs.
constexpr uint8_t kInlineNever = 1;
constexpr uint8_t kInlineOk = 2;
constexpr uint8_t kInlineStrict = 4;      // the callee runs strict
constexpr uint8_t kInlineWantsThis = 8;   // a sloppy callee that reads `this` (it boxes a primitive)
constexpr uint8_t kInlineEnv = 16;        // an environment-mode callee (inline_call_enter_env)
// A body that is only `return <constant | this | this.name>`: no frame to build at all (try_leaf_call).
// Not an Ok verdict, so a screen that takes anything but kInlineNever to be a stackless one tests for it first.
constexpr uint8_t kInlineLeaf = 32;
// The optimizing tier has code for a loop of this chunk: a call starts with a budget of one back edge, so
// the first loop it reaches is offered at once instead of after another few hundred iterations.
constexpr uint8_t kInlineHasOpt = 64;
// The chunk's call sites record what they call (the optimizing tier's profile phase).
constexpr uint8_t kInlineRecordCalls = 128;
constexpr uint8_t kInlineKeepBits = kInlineHasOpt | kInlineRecordCalls;

static const std::string kArrowNewTarget = "__arrow_new_target__";

// An arrow that makes a call environment of its own is let into the stackless entry, with its own `this` (see inline_call_enter_env). What the general path does
// for an arrow that this one does not is: a direct eval inside it (the Context of an arrow is told so, for what eval may name), and an arrow born in a class
// field initializer (its calls re-arm the ban on `arguments`). Both are told by properties the closure's site gives it, the same for every closure of the site,
// so the verdict made once for the chunk holds.
static bool arrow_env_ok(Function* fn) {
    return !fn->has_own_property("__contains_eval__") && !fn->has_own_property("__in_cfi__");
}

// A method that reads super only through its own home object and its frame's `this` (super.x, super[k], not a super store or call), makes no closure
// that could reach for super through the environment, and is no class constructor or arrow: its frame need not be the general call's.
inline bool super_frame_ok(const FunctionExecutable& exe, const BytecodeChunk& chunk, const Function* fn) {
    return !chunk.super_via_ctx && exe.fast_no_closures && !chunk.has_nested_closures && !chunk.needs_own_context && !fn->is_arrow() && !fn->is_class_constructor();
}

[[gnu::noinline]] uint8_t inline_classify(const FunctionExecutable& exe, const BytecodeChunk& chunk, Function* fn, bool baseline_compiled = false) {
    // Decided by the body alone, so it does not wait for the JIT: a leaf is answered without ever
    // running, which means nothing ever moves its jit_state off "not seen yet".
    if (exe.fast_leaf && !fn->is_arrow()) {
        chunk.inline_state = kInlineLeaf | (chunk.inline_state & kInlineKeepBits);
        return chunk.inline_state;
    }
    // Only a state the JIT will not leave is a verdict to keep: 1 (compiled) and 2 (refused or off).
    // 0 is "not seen yet" and 3 and 4 are "counting calls toward a decision", and a chunk in any of
    // them goes on to 1 or 2 -- a verdict cached then (a loop function is in 3 on its first call)
    // would hold the stackless path closed against it for good, though the JIT refuses most of them.
    // With the optimizing tier on, a function with a loop that has not been offered yet (state 3) is
    // as good as one the baseline JIT declined: its loops go to the tier, not to a compile on call 2.
    const bool undecided_loop = g_stackless_osr_budget != INT32_MAX && chunk.jit_state == 3;
    if (chunk.jit_state != 1 && chunk.jit_state != 2 && !undecided_loop) return 0;
    const bool strict = fn->is_strict() || exe.fast_strict;
    uint8_t v = kInlineNever;
    const bool declined = chunk.jit_state == 2 || undecided_loop || baseline_compiled || chunk.bl_compiled;      // (a chunk the baseline compiler has: the verdict is what a direct call of it needs)
    if (declined && !chunk.env_mode && chunk.register_count <= kStacklessMaxRegs &&
        (!exe.fast_uses_super || super_frame_ok(exe, chunk, fn) || (fn->is_class_constructor() && fn->derived_frame_ok())) && !exe.fast_leaf) {
        v = kInlineOk | (strict ? kInlineStrict : 0) | (exe.fast_uses_this ? kInlineWantsThis : 0);
    } else if (declined && chunk.env_mode && chunk.env && chunk.register_count <= kStacklessMaxRegs &&
               exe.fast_env_gate && (exe.fast_no_closures || exe.fast_shared_ctx) && (!fn->is_arrow() || arrow_env_ok(fn)) &&
               !exe.fast_uses_super) {
        // An environment-mode function whose bindings can be laid down by index. The keys are
        // interned by the first call through the ordinary path, so until then: not decided.
        if (!chunk.env->env_keys_ready) return 0;
        // (Parameters with defaults start uninitialized and the body's own instructions fill them in: nothing to lay down by index either.)
        // (A direct eval needs a context of its own: the general path.)
        if (chunk.needs_own_context && chunk.needs_arguments) v = kInlineNever;
        else if (chunk.needs_arguments ? chunk.env->env_seed_ok : chunk.env->env_seed_ok || (chunk.env_params_tdz && !chunk.lex_scope_split)) v = kInlineOk | kInlineEnv | (strict ? kInlineStrict : 0);
    }
    v |= chunk.inline_state & kInlineKeepBits;
    // With the optimizing tier on every function that runs stackless is watched for becoming hot.
    if (g_stackless_osr_budget != INT32_MAX && (v & kInlineOk)) v |= kInlineHasOpt;
    chunk.inline_state = v;
    return v;
}

static const bool g_env_partial_seed = !std::getenv("QUANTA_ENV_PARTIAL_SEED") || std::getenv("QUANTA_ENV_PARTIAL_SEED")[0] != '0';

// The caches an instance of a shared chunk keeps for itself -- see run_with_regs. Out of line:
// only a chunk that reads a global/closure name or a private name needs them.
[[gnu::noinline]] void inline_instance_caches(const BytecodeChunk& chunk, Function* fn,
                                              BytecodeChunk::LookupCacheEntry*& lookup,
                                              PrivateFeedback*& priv) {
    if (chunk.uses_lookup_cache) {
        auto& instance_cache = fn->instance_lookup_cache();
        if (instance_cache.size() < chunk.names.size()) instance_cache.resize(chunk.names.size());
        lookup = instance_cache.data();
    }
    const size_t private_count = chunk.ic_feedback ? chunk.ic_feedback->private_feedback.size() : 0;
    if (private_count > 0) {
        auto& instance_pf = fn->instance_private_feedback();
        if (instance_pf.size() < private_count) instance_pf.resize(private_count);
        priv = instance_pf.data();
    }
}

// Lays a fresh call environment down by index: the parameters' values, the locals as the plan says.
template <typename Plan>
[[gnu::always_inline]] inline void seed_call_env(Environment* call_env, const Plan& plan, const Value* argv, uint32_t argc, uint32_t layout_id) {
    call_env->stamp_layout(layout_id);
    size_t at = 0;
    for (const auto& se : plan) {
        Environment::BindingSlot slot{Value(), true, true, false};
        if (se.param_index >= 0) {
            if (static_cast<uint32_t>(se.param_index) < argc) slot.value = argv[se.param_index];
        } else {
            slot.mutable_flag = (se.flags & 2) == 0;
            slot.initialized = (se.flags & 1) == 0;
            if (se.flags & 2) slot.const_binding = true;
        }
        call_env->seed_binding(at++, se.key, slot);
    }
}

// inline_call_enter for an environment-mode callee (one that needs a call environment of its own
// and creates no closures). It does what call_default_impl's fast environment path does around
// VM::run, with the undoing deferred to inline_env_release: the call environment is made and
// seeded, the context's strictness and `this` are replaced (a body may delegate pieces to the
// tree-walker, which reads them from the context), the two environment roots are registered.
// Returns false, with nothing changed, for anything it does not take: a sloppy callee given a
// primitive `this`, a constructor call, another realm, or an environment that cannot be seeded
// by index.
[[gnu::noinline]] bool inline_call_enter_env(Frame* fp, Context& ctx, Function* fn, const FunctionExecutable& exe,
                                              const BytecodeChunk& chunk, const Value* argv, uint32_t argc,
                                              const Value& this_value, uint32_t return_pc, Frame*& out,
                                              uint8_t verdict, Environment* existing = nullptr, bool rebuild = false) {
    if (UNLIKELY(exe.owner_realm() != g_current_realm || !fn->fast_env_callable() ||
                 (ctx.is_in_constructor_call() && !ctx.get_new_target().is_undefined()))) {
        return false;
    }
    // A closure made here takes the enclosing new.target and class-field-init state off the context
    // at creation (the shared-context call in call_default_impl asks the same).
    if (!exe.fast_no_closures && (!ctx.get_new_target().is_undefined() || ctx.is_in_class_field_init())) return false;
    const bool strict = (verdict & kInlineStrict) != 0;
    Value actual_this = this_value;
    if (UNLIKELY(fn->is_arrow())) {
        // An arrow runs with the `this` it was made with, whatever it is called on (a closure made in it takes that one off the context); it has a new.target
        // only if it captured one, and one inside a constructor that is still waiting for super() is the general path's.
        // (`rebuild`: the frame of a body the optimizing tier ran inline, which can see neither -- see its choice of arrows.)
        if (UNLIKELY(!rebuild && (fn->has_internal_slot(kArrowNewTarget) || ctx.this_needs_super() ||
                     (fn->get_closure_context() && fn->get_closure_context()->this_needs_super())))) return false;
        if (fn->has_arrow_this()) actual_this = fn->arrow_this();
    } else if (!strict) {
        if (this_value.is_undefined() || this_value.is_null()) {
            Object* global = ctx.get_global_this();
            if (!global) return false;
            actual_this = Value(global);
        } else if (!this_value.is_object() && !this_value.is_function()) {
            return false;   // ToObject of a primitive: the general path boxes it
        }
    }
    InlineArena& arena = g_arena;
    if (UNLIKELY(!arena.values)) {
        if (!inline_arena_init()) return false;
    }
    CallStack& stack = CallStack::established();
    const uint32_t nregs = std::max<uint32_t>(chunk.register_count, chunk.parameter_count);
    const uint32_t words = inline_frame_words(nregs);
    if (UNLIKELY(stack.depth() + 1 >= CallStack::MAX_STACK_DEPTH || arena.top + words > arena.limit)) return false;

    Environment* outer_env = fn->get_closure_environment();
    if (!outer_env && fn->get_closure_context()) outer_env = fn->get_closure_context()->get_lexical_environment();
    if (!outer_env) outer_env = ctx.get_lexical_environment();
    // Only a chunk that can hand out a closure can make this chain outlive the call.
    if (outer_env && !exe.fast_no_closures) outer_env->mark_escaped();

    // The environment, seeded before anything is committed: if it cannot be laid down by index
    // it is simply dropped again.
    const auto& plan = chunk.env->env_seed_plan;
    // `existing`: the environment an optimized unit made for this call before it left (the frame is being rebuilt around it).
    Environment* call_env = existing ? existing : Environment::create(Environment::Type::Function, outer_env, chunk.env->env_slot_total, 4);
    // A body that wants `arguments` has it bound ahead of everything else (the compiler laid the slots out so), and the object made once the frame stands.
    const bool wants_arguments = UNLIKELY(chunk.needs_arguments) && !fn->is_arrow();
    static const std::string* const k_arguments = Shape::intern("arguments");
    if (UNLIKELY(!existing && !wants_arguments && chunk.env->env_seed_ok && !call_env->fresh_with_room(plan.size()))) {
        Collector::release_env(call_env);
        return false;
    }
    if (!existing && wants_arguments) {
        call_env->create_binding_interned(k_arguments, Value(), true);
        for (size_t i = 0; i < chunk.env->env_param_keys.size(); i++) {
            const Value v = i < argc ? argv[i] : Value();
            if (!call_env->create_binding_interned(chunk.env->env_param_keys[i], v, true)) call_env->initialize_binding_interned(chunk.env->env_param_keys[i], v);
        }
        for (size_t li = 0; li < chunk.env->env_locals.size(); li++) {
            const auto& loc = chunk.env->env_locals[li];
            const std::string* lk = chunk.env->env_local_keys[li];
            if (loc.is_lexical) {
                call_env->create_uninitialized_binding_interned(lk, !loc.is_const);
                if (loc.is_const) call_env->mark_const_binding(loc.name);
            } else {
                call_env->create_binding_interned(lk, Value(), true);
            }
        }
    } else if (!existing && !chunk.env->env_seed_ok) {
        for (const auto* k : chunk.env->env_param_keys) call_env->create_uninitialized_binding_interned(k, true);
    } else if (!existing) {
        seed_call_env(call_env, plan, argv, argc, chunk.env->layout_id);
    }
    ctx.consume_pending_construct_call();

    BytecodeChunk::LookupCacheEntry* lookup_cache_data = chunk.lookup_cache.data();
    PrivateFeedback* private_feedback_data = chunk.ic_feedback ? chunk.ic_feedback->private_feedback.data() : nullptr;
    if (UNLIKELY(chunk.uses_lookup_cache || private_feedback_data))
        inline_instance_caches(chunk, fn, lookup_cache_data, private_feedback_data);

    Value* bank = arena.top;
    Value* regs = bank + 2;
    bank[0] = actual_this;
    bank[1] = Value();   // the alignment word: scanned with the frame, so never left stale
    init_register_bank(reinterpret_cast<unsigned char*>(regs), nregs);
    const uint32_t copy = std::min<uint32_t>(chunk.parameter_count, argc);
    for (uint32_t i = 0; i < copy; i++) regs[i] = argv[i];
    arena.top = bank + words;

    if (UNLIKELY(arena.depth >= arena.ready)) inline_slots_grow();
    InlineSlot& slot = arena.slots[arena.depth++];
    slot.call_info.lexical_environment_ = call_env;
    slot.call_info.variable_environment_ = call_env;
    Frame* callee = inline_slot_frame(slot);
    callee->chunk = &chunk;
    callee->ctx = &ctx;
    callee->args = std::span<const Value>(argv, argc);
    callee->owner = fn;
    callee->regs = regs;
    callee->lookup_cache_data = lookup_cache_data;
    callee->private_feedback_data = private_feedback_data;
    callee->code = chunk.code.data();
    callee->constants = chunk.constants.data();
    callee->entry_env = call_env;
    callee->this_value = actual_this;
    callee->env_save_top = 0;
    callee->current_lexical_env = call_env;
    callee->current_variable_env = call_env;
    callee->caller = fp;
    Frame* base = fp ? (fp->base ? fp->base : fp) : callee;
    callee->base = base;
    callee->return_pc = return_pc;
    callee->value_words = words;
    callee->env_call = true;
    callee->rare_pop = true;
    if (UNLIKELY(verdict & kInlineHasOpt)) {
        if (!chunk.opt_loops) callee->osr_budget = 1;
        if (chunk.opt_entry != 2) opt_note_call(chunk, *callee);
    }

    // (new.target as for a register-mode callee, see inline_call_enter_p.)
    Value new_target;
    if (fn->is_arrow() && fn->has_internal_slot(kArrowNewTarget)) new_target = fn->get_internal_slot(kArrowNewTarget);
    if (UNLIKELY(!new_target.is_undefined() || !ctx.call_state().new_target.is_undefined())) {
        CallState& state = slot.call_state;
        state = ctx.call_state();
        state.new_target = new_target;
        ctx.push_call_state(&state);
        callee->own_call_state = true;
    }

    InlineEnvState& st = slot.env;
    st.call_env = call_env;
    st.saved_this = ctx.get_this_value();
    st.saved_strict = ctx.is_strict_mode();
    st.prev_context = Object::current_context_;
    ctx.set_strict_mode(strict);
    ctx.set_this_value(actual_this);
    Object::current_context_ = &ctx;
    if (!call_env->is_cell()) {
        new (st.roots[0]) EnvironmentRoot(&callee->current_lexical_env);
        new (st.roots[1]) EnvironmentRoot(&callee->current_variable_env);
    }

    if (fp) base->active = callee;
    stack.push_frame_unchecked(&ctx.get_current_filename(), fn);
    if (wants_arguments && !existing) call_env->initialize_binding_interned(k_arguments, fn->make_arguments_object(ctx, call_env, std::span<const Value>(argv, argc)));
    out = callee;
    return true;
}

// A stackless call is a call the baseline JIT's counters would otherwise never see (they run in run()): the call of a chunk whose compile has not been decided is counted here.
}  // namespace
void bl_consider(const BytecodeChunk& chunk) noexcept;      // (defined with the JIT hooks below, in VM, not in the unnamed namespace)
// While the host holds the optimizing tier back (Embed::OptimizerHold: a browser's own scripts as a window is made, each loop and function of which runs a few times and is
// not seen again), no loop or function is offered to it: the interpreter goes on, and what is hot once the hold is let go is offered then.
inline int g_opt_hold = 0;
void opt_hold(int delta) noexcept { g_opt_hold += delta; }
namespace {

// Starts a stackless call of `fn` from `f` if everything allows it; true with the callee's
// frame in `out` (the caller has only to dispatch it), false with nothing touched.
// `fp` is the calling frame, or null for a call from native code, whose frame then stands alone as the root of its own run (it has no caller, and its return hands the value back
// to whoever started it).
template <bool NoteCall = true>
[[gnu::always_inline]] inline bool inline_call_enter_p(Frame* fp, Context& ctx, Function* fn, const Value* argv, uint32_t argc,
                                                       const Value& this_value, uint32_t return_pc, Frame*& out, Environment* existing = nullptr, bool rebuild = false,
                                                       bool constructing = false) {
    const FunctionExecutable& exe = *fn->get_executable().get();
    const BytecodeChunk& chunk = *exe.bytecode_chunk;
    if (UNLIKELY(static_cast<uint8_t>(chunk.jit_state - 1) > 1)) bl_consider(chunk);      // (0 not seen, 3 and 4 counting: neither 1 compiled nor 2 never)
    uint8_t verdict = chunk.inline_state;
    if (UNLIKELY(!(verdict & kInlineOk))) {
        if (verdict == kInlineNever) return false;
        verdict = inline_classify(exe, chunk, fn);
        if (!(verdict & kInlineOk)) return false;
    }
    // A stackless frame runs on the caller's context, so a function of another realm (a frame's, a worker's sibling) takes the general path, which changes
    // realms. A second realm in the thread is no reason for the calls within one to take it too.
    if (UNLIKELY(Engine::multi_engine())) {
        const Context* made_in = fn->get_closure_context();
        if (!made_in || made_in->realm() != ctx.realm()) return false;
    }
    if (UNLIKELY(verdict & kInlineEnv))
        return inline_call_enter_env(fp, ctx, fn, exe, chunk, argv, argc, this_value, return_pc, out, verdict, existing, rebuild);
    // (A body that reads super does it through the function's home object: a closure of the chunk that has none is the general path's.)
    if (UNLIKELY(exe.fast_uses_super) && !fn->class_slots().home_object) return false;
    const bool offer_loops = UNLIKELY(verdict & kInlineHasOpt);
    // An arrow reads the `this` it was created with, not the receiver, and has a new.target only if it captured one;
    // one that is inside a constructor still waiting for super() is the general path's.
    const Value* tv = &this_value;
    Value arrow_this;
    bool arrow = false;
    if (UNLIKELY(fn->is_arrow())) {
        arrow = true;
        if (UNLIKELY(!rebuild && fn->get_closure_context() && fn->get_closure_context()->this_needs_super())) return false;
        if (exe.fast_uses_this && fn->has_arrow_this()) { arrow_this = fn->arrow_this(); tv = &arrow_this; }
    }
    // A callee of another realm is the general path's. (this_needs_super, a derived constructor before super(): a plain function gets a state of its
    // own that says no; an arrow reads that constructor's `this`.)
    if (UNLIKELY((ctx.this_needs_super() && arrow) || exe.owner_realm() != g_current_realm)) return false;
    // OrdinaryCallBindThis for a sloppy callee that reads `this` (the realm is the caller's, checked above).
    Value bound_this;
    if (UNLIKELY(!arrow && (verdict & (kInlineWantsThis | kInlineStrict)) == kInlineWantsThis && !this_value.is_object() && !this_value.is_function())) {
        if (this_value.is_undefined() || this_value.is_null()) {
            Object* global = ctx.get_global_this();
            if (!global) return false;
            bound_this = Value(global);
        } else {
            bound_this = ObjectFactory::box_primitive_this_sloppy(ctx, this_value);
        }
        tv = &bound_this;
    }
    // new.target of a call that is not a construction: the one an arrow captured, else none -- not the caller's. (A construction sets it after this.)
    // (A construction made by the caller has set it, and the body reads that one.)
    Value new_target;
    if (arrow && fn->has_internal_slot(kArrowNewTarget)) new_target = fn->get_internal_slot(kArrowNewTarget);
    else if (UNLIKELY(constructing)) new_target = ctx.call_state().new_target;
    // A callee that reads differently from its caller (the other strictness, no pending super(), another new.target) runs with a state of its own
    // until it is popped.
    const bool callee_strict = (verdict & kInlineStrict) != 0;
    const bool own_state = UNLIKELY(ctx.is_strict_mode() != callee_strict || ctx.this_needs_super() ||
                                    !new_target.is_undefined() || !ctx.call_state().new_target.is_undefined());
    InlineArena& arena = g_arena;
    if (UNLIKELY(!arena.values)) {
        if (!inline_arena_init()) return false;
    }
    CallStack& stack = CallStack::established();
    const uint32_t nregs = std::max<uint32_t>(chunk.register_count, chunk.parameter_count);
    const uint32_t words = inline_frame_words(nregs);
    if (UNLIKELY(stack.depth() + 1 >= CallStack::MAX_STACK_DEPTH || arena.top + words > arena.limit)) return false;
    ctx.consume_pending_construct_call();

    Environment* outer_env = fn->get_closure_environment();
    if (!outer_env && fn->get_closure_context()) outer_env = fn->get_closure_context()->get_lexical_environment();
    if (!outer_env) outer_env = ctx.get_lexical_environment();
    if (outer_env && !exe.fast_no_closures) outer_env->mark_escaped();

    BytecodeChunk::LookupCacheEntry* lookup_cache_data = chunk.lookup_cache.data();
    PrivateFeedback* private_feedback_data = chunk.ic_feedback ? chunk.ic_feedback->private_feedback.data() : nullptr;
    if (UNLIKELY(chunk.uses_lookup_cache || private_feedback_data)) {
        const size_t private_n = chunk.ic_feedback ? chunk.ic_feedback->private_feedback.size() : 0;
        if (!fn->instance_caches_ready(chunk.uses_lookup_cache ? chunk.names.size() : 0, private_n, lookup_cache_data, private_feedback_data))
            inline_instance_caches(chunk, fn, lookup_cache_data, private_feedback_data);
    }

    Value* bank = arena.top;
    Value* regs = bank + 2;
    bank[0] = *tv;
    bank[1] = Value();
    init_register_bank(reinterpret_cast<unsigned char*>(regs), nregs);
    const uint32_t copy = std::min<uint32_t>(chunk.parameter_count, argc);
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
    for (uint32_t i = 0; i < copy; i++) {
        regs[i] = argv[i];
        __asm__ volatile("" ::: "memory");
    }
    arena.top = bank + words;

    if (UNLIKELY(arena.depth >= arena.ready)) inline_slots_grow();
    InlineSlot& slot = arena.slots[arena.depth++];
    slot.call_info.lexical_environment_ = outer_env;
    slot.call_info.variable_environment_ = outer_env;
    // resolved_envs is not cleared: each slot is written by the resolve op before the op that reads it.
    Frame* callee = inline_slot_frame(slot);
    callee->chunk = &chunk;
    callee->ctx = &ctx;
    callee->args = std::span<const Value>(argv, argc);
    callee->owner = fn;
    callee->regs = regs;
    callee->lookup_cache_data = lookup_cache_data;
    callee->private_feedback_data = private_feedback_data;
    callee->code = chunk.code.data();
    callee->constants = chunk.constants.data();
    callee->entry_env = outer_env;
    callee->this_value = *tv;
    callee->env_save_top = 0;
    callee->current_lexical_env = outer_env;
    callee->current_variable_env = outer_env;
    callee->caller = fp;
    Frame* base = fp ? (fp->base ? fp->base : fp) : callee;
    callee->base = base;
    callee->return_pc = return_pc;
    callee->value_words = words;
    if (UNLIKELY(offer_loops)) {
        if (!chunk.opt_loops) callee->osr_budget = 1;
        if (NoteCall && chunk.opt_entry != 2) opt_note_call(chunk, *callee);
    }
    if (UNLIKELY(own_state)) {
        CallState& state = reinterpret_cast<InlineSlot*>(callee)->call_state;
        state = ctx.call_state();
        state.strict = callee_strict;
        state.this_needs_super = false;
        state.new_target = new_target;
        ctx.push_call_state(&state);
        callee->own_call_state = true;
        callee->rare_pop = true;
    }
    if (fp) base->active = callee;
    stack.push_frame_unchecked(&ctx.get_current_filename(), fn);
    out = callee;
    return true;
}

template <bool NoteCall = true>
[[gnu::always_inline]] inline bool inline_call_enter(Frame& f, Function* fn, const Value* argv, uint32_t argc,
                                                       const Value& this_value, uint32_t return_pc, Frame*& out, Environment* existing = nullptr, bool rebuild = false) {
    return inline_call_enter_p<NoteCall>(&f, *f.ctx, fn, argv, argc, this_value, return_pc, out, existing, rebuild);
}

// Enters a call whose arguments lie nowhere that outlives the instruction (a spread's, an apply's array): they are put on the side stack under the callee's
// registers, where the collector sees them, and go with its frame. False, with nothing done, when the callee is not one to enter so.
[[gnu::noinline]] bool inline_call_enter_copied(Frame& f, Function* fn, const Value* argv, uint32_t argc, const Value& this_value, uint32_t return_pc,
                                                Frame*& out) {
    if (!f.inline_ok || !fn->fast_callable() || fn->get_executable()->bytecode_chunk->inline_state == kInlineNever) return false;
    InlineArena& arena = g_arena;
    if (UNLIKELY(!arena.values) && !inline_arena_init()) return false;
    const uint32_t words = (argc + 1) & ~1u;      // (the bank above is written sixteen bytes at a time: the stack stays on that)
    if (UNLIKELY(arena.top + words > arena.limit)) return false;
    Value* kept = arena.top;
    for (uint32_t i = 0; i < argc; i++) kept[i] = argv[i];
    if (argc & 1) kept[argc] = Value();
    arena.top += words;
    if (!inline_call_enter(f, fn, kept, argc, this_value, return_pc, out)) {
        arena.top -= words;
        return false;
    }
    out->value_words += words;
    return true;
}

// The value a construction's frame hands back, its body having returned `acc`. False, with an exception pending, for what a derived constructor may not do.
inline bool inline_construct_result(Frame& f, Value& acc) {
    InlineConstructState& st = reinterpret_cast<InlineSlot*>(&f)->construct;
    Context& ctx = *f.ctx;
    Object* self = f.this_value.as_object();
    const bool object = acc.is_object() || acc.is_function();
    if (st.derived) {
        if (object) return true;
        if (!acc.is_undefined()) {
            ctx.throw_type_error("Derived constructors may only return object or undefined");
            return false;
        }
        if (!ctx.was_super_called()) {
            ctx.throw_reference_error("Must call super constructor before accessing 'this' in derived class constructor");
            return false;
        }
        acc = Value(ctx.get_this_binding());
        return true;
    }
    // construct_plain's ending: an explicit `return obj` is used as it is, and an object that came back with no prototype gets the one `this` would have had.
    if (object && acc.as_object() != self) {
        Object* ret_obj = acc.as_object();
        if (st.proto && !ret_obj->get_prototype_raw()) ret_obj->set_prototype(st.proto);
    } else {
        f.owner->learn_construct_slot_hint(self);
        acc = f.this_value;
    }
    return true;
}

// The frame of a derived class constructor: `self` is its `this`, out of reach until it has called super(). It has a call state of its own for that.
[[gnu::noinline]] bool inline_enter_derived(Frame* fp, Context& ctx, Function* fn, const Value* argv, uint32_t argc, Object* self, const Value& new_target,
                                            uint32_t return_pc, Frame*& out) {
    if (!inline_call_enter_p<false>(fp, ctx, fn, argv, argc, Value(self), return_pc, out, nullptr, false, true)) return false;
    Frame& callee = *out;
    if (!callee.own_call_state) {
        CallState& state = reinterpret_cast<InlineSlot*>(&callee)->call_state;
        state = ctx.call_state();
        ctx.push_call_state(&state);
        callee.own_call_state = true;
    }
    inline_construct_begin(ctx, callee, fn, nullptr, new_target);
    reinterpret_cast<InlineSlot*>(&callee)->construct.derived = true;
    ctx.set_this_binding(self);
    ctx.set_this_needs_super(true);
    return true;
}

// The frame a `new` of a class that derives runs in: its own body, or the one it stands in for (Function::construct_body), with `this` as that body expects it.
bool inline_enter_class(Frame* fp, Context& ctx, Function* body, const Value* argv, uint32_t argc, Object* self, const Value& new_target, uint32_t return_pc, Frame*& out) {
    if (body->is_class_constructor() && body->is_derived_ctor()) return inline_enter_derived(fp, ctx, body, argv, argc, self, new_target, return_pc, out);
    if (!inline_call_enter_p<false>(fp, ctx, body, argv, argc, Value(self), return_pc, out, nullptr, false, true)) return false;
    inline_construct_begin(ctx, *out, body, nullptr, new_target);
    return true;
}

// The frame super() of a derived constructor's frame runs in: the parent, on the same object. False, with nothing done, for one that does not qualify.
[[gnu::noinline]] bool inline_enter_super(Frame& f, const Value* argv, uint32_t argc, uint32_t return_pc, Frame*& out) {
    Context& ctx = *f.ctx;
    Function* parent = f.owner->class_slots().super_ctor;
    if (!parent || !f.this_value.is_object()) return false;
    parent = parent->construct_body();
    if (!parent->super_frame_parent()) return false;
    const Value new_target = ctx.get_new_target();
    if (!inline_enter_class(&f, ctx, parent, argv, argc, f.this_value.as_object(), new_target, return_pc, out)) return false;
    reinterpret_cast<InlineSlot*>(out)->construct.super_parent = true;
    return true;
}

// The most arguments a bound call is opened here with; more go through the bound function itself.
constexpr uint32_t kBoundMaxArgs = 32;

// What calling `fn` with these arguments calls, a bound function of a bound function and so on opened up: the target, its receiver and all the arguments in
// `out`. Null for a chain with more arguments than fit.
[[gnu::noinline]] Function* open_bound(Function* fn, const Value* argv, uint32_t argc, Value* out, uint32_t& n, Value& this_value) {
    if (argc > kBoundMaxArgs) return nullptr;
    n = argc;
    for (uint32_t i = 0; i < argc; i++) out[i] = argv[i];
    while (const BoundInfo* b = fn->bound()) {
        const uint32_t more = static_cast<uint32_t>(b->args.size());
        if (n + more > kBoundMaxArgs) return nullptr;
        for (uint32_t i = n; i-- > 0;) out[i + more] = out[i];
        for (uint32_t i = 0; i < more; i++) out[i] = b->args[i];
        n += more;
        this_value = b->this_value;
        fn = b->target;
    }
    return fn;
}

// A call of a bound function from the interpreter: the target's frame is entered, without the native layer of the bound function.
[[gnu::noinline]] bool inline_call_enter_bound(Frame& f, Function* fn, const Value* argv, uint32_t argc, uint32_t return_pc, Frame*& out) {
    Value all[kBoundMaxArgs];
    uint32_t n = 0;
    Value this_value;
    Function* target = open_bound(fn, argv, argc, all, n, this_value);
    return target && inline_call_enter_copied(f, target, all, n, this_value, return_pc, out);
}

}  // namespace

#define DISPATCH() [[clang::musttail]] return kHandlers[code[pc]](f, pc, acc, regs, code)

// Opcodes that cannot raise: nothing but the dispatch separates one from the
// next, no exception check in between.
#define CONST_HANDLER(name, val)                                           \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        acc = (val);                                                       \
        pc += 1;                                                           \
        DISPATCH();                                                        \
    }

CONST_HANDLER(h_LdaZero, Value(0.0))
CONST_HANDLER(h_LdaUndefined, Value())
CONST_HANDLER(h_LdaNull, Value::null())
CONST_HANDLER(h_LdaTrue, Value(true))
CONST_HANDLER(h_LdaFalse, Value(false))

QUANTA_HANDLER Value h_Ldar(HANDLER_PARAMS) {
    acc = regs[code[pc + 1]];
    pc += 2;
    DISPATCH();
}

QUANTA_HANDLER Value h_Star(HANDLER_PARAMS) {
    regs[code[pc + 1]] = acc;
    pc += 2;
    DISPATCH();
}

QUANTA_HANDLER Value h_Mov(HANDLER_PARAMS) {
    regs[code[pc + 2]] = regs[code[pc + 1]];
    pc += 3;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaSmi(HANDLER_PARAMS) {
    acc = Value(static_cast<double>(static_cast<int8_t>(code[pc + 1])));
    pc += 2;
    DISPATCH();
}

// The pair fuse_store_pairs rewrites: produce, then park. Each does exactly
// what its two instructions did, in the same order, so the accumulator is
// left holding the same value and only one dispatch is paid for.
QUANTA_HANDLER Value h_LdarStar(HANDLER_PARAMS) {
    acc = regs[code[pc + 1]];
    regs[code[pc + 2]] = acc;
    pc += 3;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaSmiStar(HANDLER_PARAMS) {
    acc = Value(static_cast<double>(static_cast<int8_t>(code[pc + 1])));
    regs[code[pc + 2]] = acc;
    pc += 3;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaZeroStar(HANDLER_PARAMS) {
    acc = Value(0.0);
    regs[code[pc + 1]] = acc;
    pc += 2;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaConstStar(HANDLER_PARAMS) {
    acc = f.constants[read_u16(code, pc + 1)];
    regs[code[pc + 3]] = acc;
    pc += 4;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaConst(HANDLER_PARAMS) {
    acc = f.constants[read_u16(code, pc + 1)];
    pc += 3;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaConstWide(HANDLER_PARAMS) {
    const uint8_t* c = code + pc + 1;
    acc = f.constants[static_cast<uint32_t>(c[0]) | (static_cast<uint32_t>(c[1]) << 8) |
                      (static_cast<uint32_t>(c[2]) << 16) | (static_cast<uint32_t>(c[3]) << 24)];
    pc += 5;
    DISPATCH();
}

// Return from a stackless frame: its caller's next handler runs with the value as the
// accumulator, exactly as the call handler would have gone on after a call that returned.
// The collector's safepoint is a call on a path almost never taken, and having it here made this
// handler save five registers on every return; so it only tests and hands the rare case on.
[[gnu::noinline]] QUANTA_HANDLER Value h_ReturnSafepoint(HANDLER_PARAMS) {
    Collector::safepoint_slow();
    DISPATCH();
}

QUANTA_HANDLER Value h_ExceptionAt(HANDLER_PARAMS);
QUANTA_HANDLER Value h_ReturnInline(HANDLER_PARAMS);

// The return of a frame that holds more than its registers: the call environment is undone, and a
// construction's result is chosen (an object the body returned, or `this`) before the flags it set go
// back. Calls, so not folded into h_ReturnInline, which would then save registers on every return.
[[gnu::noinline]] QUANTA_HANDLER Value h_ReturnInlineRare(HANDLER_PARAMS) {
    bool super_returned = false;
    if (f.construct_call) {
        super_returned = reinterpret_cast<InlineSlot*>(&f)->construct.super_parent;
        if (UNLIKELY(!inline_construct_result(f, acc))) {
            Frame* const thrower = f.caller;
            inline_frame_pop(f);
            [[clang::musttail]] return h_ExceptionAt(*thrower, thrower->instr_pc, Value(), thrower->regs, thrower->code);
        }
        inline_construct_restore(f);
    }
    if (f.env_call) inline_env_release(f);
    if (f.own_call_state) {
        f.ctx->pop_call_state();
        f.own_call_state = false;
    }
    if (f.store_acc_reg) {
        f.caller->regs[reinterpret_cast<InlineSlot*>(&f)->store_reg] = acc;
        f.store_acc_reg = false;
    }
    f.rare_pop = false;
    // super() returned: the constructor below has its `this` from here on (the parent's, or the object the parent returned instead).
    if (super_returned) {
        Context& ctx = *f.ctx;
        ctx.set_super_called(true);
        ctx.set_this_needs_super(false);
        ctx.set_this_binding(acc.as_object());
        f.caller->this_value = acc;
        f.caller->this_resolved = true;
    }
    [[clang::musttail]] return h_ReturnInline(f, pc, acc, regs, code);
}

[[gnu::noinline]] QUANTA_HANDLER Value h_ReturnInline(HANDLER_PARAMS) {
    (void)pc;
    if (UNLIKELY(f.rare_pop)) [[clang::musttail]] return h_ReturnInlineRare(f, pc, acc, regs, code);
    Frame* const caller = f.caller;
    const uint32_t return_pc = f.return_pc;
    inline_frame_pop(f);
    if (UNLIKELY(Collector::safepoint_armed())) [[clang::musttail]] return h_ReturnSafepoint(*caller, return_pc, acc, caller->regs, caller->code);
    [[clang::musttail]] return kHandlers[caller->code[return_pc]](*caller, return_pc, acc, caller->regs, caller->code);
}

QUANTA_HANDLER Value h_Return(HANDLER_PARAMS) {
    if (UNLIKELY(f.caller != nullptr)) [[clang::musttail]] return h_ReturnInline(f, pc, acc, regs, code);
    return acc;
}

// What a backward jump owes that a forward one does not: the collector's safepoint and
// the baseline JIT's offer to take the loop over. Both are rare and both are calls, and
// a call anywhere in a function makes the compiler save callee-saved registers on the
// way in -- three pushes and three pops, paid by every jump of every loop to guard a
// path almost none of them take. So the hot handlers below only test whether either is
// due and, if so, tail-call this, which owns the frame.
[[gnu::noinline]] QUANTA_HANDLER Value h_BackEdgeDue(HANDLER_PARAMS) {
    Collector::safepoint();
    if (f.osr_budget < 0) {
        const int r = osr_try(f, pc, acc);
        if (r == 1) {
            acc = f.acc;
            // A unit that left because something it called threw has finished the frame with the exception pending.
            if (UNLIKELY(f.ctx->has_exception())) [[clang::musttail]] return h_ExceptionAt(f, f.instr_pc, acc, regs, code);
            [[clang::musttail]] return h_Return(f, pc, acc, regs, code);
        }
        if (r == 2) { pc = f.pc; acc = f.acc; }
        if (r == 3) { Frame* t = g_osr_target; [[clang::musttail]] return kHandlers[t->code[t->pc]](*t, t->pc, t->acc, t->regs, t->code); }
    }
    DISPATCH();
}

// Counts one back edge and says whether the slow half has anything to do. The two tests
// are combined with a non-short-circuit | so the budget is charged exactly once.
#define BACK_EDGE_DUE() (Collector::safepoint_armed() | (--f.osr_budget < 0))

QUANTA_HANDLER Value h_Jump(HANDLER_PARAMS) {
    int16_t off = read_i16(code, pc + 1);
    pc += 3 + off;
    if (off < 0 && UNLIKELY(BACK_EDGE_DUE())) [[clang::musttail]] return h_BackEdgeDue(f, pc, acc, regs, code);
    DISPATCH();
}

QUANTA_HANDLER Value h_JumpLong(HANDLER_PARAMS) {
    const int32_t off = static_cast<int32_t>(read_u32(code, pc + 1));
    pc = static_cast<uint32_t>(static_cast<int64_t>(pc) + 5 + off);
    if (off < 0 && UNLIKELY(BACK_EDGE_DUE())) [[clang::musttail]] return h_BackEdgeDue(f, pc, acc, regs, code);
    DISPATCH();
}

#define BRANCH_HANDLER(name, cond)                                         \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        int16_t off = read_i16(code, pc + 1);                            \
        pc += 3;                                                           \
        if (cond) {                                                        \
            pc += off;                                                     \
            if (off < 0) Collector::safepoint();                           \
        }                                                                  \
        DISPATCH();                                                        \
    }

// The accumulator is a boolean nearly every time -- a comparison just left it
// there -- and asking Value::to_boolean out of line for it made the handler
// save five registers and spill acc to reach a call whose answer was already
// in the tag. A boolean is decided here; anything else tail-calls the general
// handler, which keeps the coercion in one place.
template <bool JumpWhen>
QUANTA_HANDLER Value h_JumpIfSlow(HANDLER_PARAMS) {
    int16_t off = read_i16(code, pc + 1);
    pc += 3;
    if (acc.to_boolean() == JumpWhen) {
        pc += off;
        if (off < 0) {
            Collector::safepoint();
            if (__builtin_expect(--f.osr_budget < 0, 0)) {
                const int r = osr_try(f, pc, acc);
                if (r == 1) {
                    acc = f.acc;
                    if (UNLIKELY(f.ctx->has_exception())) [[clang::musttail]] return h_ExceptionAt(f, f.instr_pc, acc, regs, code);
                    [[clang::musttail]] return h_Return(f, pc, acc, regs, code);
                }
                if (r == 2) { pc = f.pc; acc = f.acc; }
                if (r == 3) { Frame* t = g_osr_target; [[clang::musttail]] return kHandlers[t->code[t->pc]](*t, t->pc, t->acc, t->regs, t->code); }
            }
        }
    }
    DISPATCH();
}

// The truthiness of every value a condition is commonly tested on without a
// call: a boolean, undefined and null, an object or function, and a finite
// number. A string, a BigInt, a symbol, NaN or an infinity leaves it undecided.
inline bool truthiness_inline(const Value& v, bool& truthy) {
    if (LIKELY(v.is_boolean())) { truthy = v.as_boolean(); return true; }
    if (v.is_undefined() || v.is_null()) { truthy = false; return true; }
    if (v.is_object() || v.is_function()) { truthy = true; return true; }
    if (v.is_finite_double()) { truthy = v.as_finite_double() != 0.0; return true; }
    return false;
}

template <bool JumpWhen>
QUANTA_HANDLER Value h_JumpIf(HANDLER_PARAMS) {
    bool truthy;
    if (LIKELY(truthiness_inline(acc, truthy))) {
        int16_t off = read_i16(code, pc + 1);
        pc += 3;
        if (truthy == JumpWhen) {
            pc += off;
            if (off < 0 && UNLIKELY(BACK_EDGE_DUE())) [[clang::musttail]] return h_BackEdgeDue(f, pc, acc, regs, code);
        }
        DISPATCH();
    }
    [[clang::musttail]] return h_JumpIfSlow<JumpWhen>(f, pc, acc, regs, code);
}

// Numeric fast paths only. Anything else re-enters the switch at this same
// opcode and runs through the shared slow path exactly as before, so a
// handler never duplicates the coercion, the BigInt case or the raise check.

#undef CONST_HANDLER
#undef BRANCH_HANDLER

// On exception, find the innermost handler covering instr_pc and move pc
// to it. NOT a do-while(0) macro at the point of use: the `continue` is
// meant to leave the do/while(0) that wraps a generated handler body, so
// the rest of that body stops running with pc already pointed at the
// handler -- which would clobber the exception value in acc (found via
// ~{valueOf(){throw}} in a try).
// Reads/clears through f.ctx, not the ambient `ctx` alias a handler may have
// cached at its own entry: a call this same handler just made can hand its
// own context off to a fresh heap address (native capture, a captured
// closure, ...), and f.ctx is the one thing every such handoff repoints --
// a stale local alias would silently miss the exception this call set on
// the NEW address, which is the failure mode `capture_closure_context` and
// call_native's own escape marking are specifically written not to allow.
#define CHECK_EXC()                                                        \
    if (f.ctx->has_exception()) {                                          \
        int32_t handler_pc = -1;                                           \
        uint32_t best_width = UINT32_MAX;                                  \
        if (chunk.handlers) for (const auto& h : *chunk.handlers) {       \
            if (instr_pc >= h.start_pc && instr_pc < h.end_pc) {           \
                uint32_t width = h.end_pc - h.start_pc;                    \
                if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); } \
            }                                                              \
        }                                                                  \
        if (handler_pc < 0) return Value();                               \
        acc = f.ctx->get_exception();                                      \
        f.ctx->clear_exception();                                          \
        pc = static_cast<uint32_t>(handler_pc);                           \
        continue;                                                          \
    } else ((void)0)

#define BINARY_OP(binop, expr)                                             \
    do {                                                                   \
        const Value& lhs = regs[code[pc]];                                 \
        pc += 1;                                                           \
        if (LIKELY(lhs.is_finite_double() && acc.is_finite_double())) {    \
            double l = lhs.as_finite_double();                             \
            double r = acc.as_finite_double();                             \
            (void)l; (void)r;                                              \
            acc = (expr);                                                  \
        } else {                                                           \
            acc = binary_slow(ctx, binop, lhs, acc);                       \
            CHECK_EXC();                                                   \
        }                                                                  \
    } while (0)

// A fused producer runs the very handler the plain one does; all it adds is
// parking the result in the register named by the byte that follows the plain
// form's operands. Both opcodes therefore map to the same function, which
// reads which of the two it is off the instruction itself. `base` is the
// plain form's total length.
//
// FUSED_TAIL is for an exit that still has `pc` on the opcode. It answers at
// compile time, off the handler's own template argument, because answering at
// run time cost more than the dispatch it saves: the test is paid by every
// execution of the plain form too, and these are the hottest handlers there
// are. FUSED_EPILOGUE is for a generated handler, which has already walked pc
// past its operands and keeps the instruction's own address in instr_pc; it
// runs rarely enough to read the answer off the instruction instead.
//
// The epilogue's pc test is what tells a body that ran to the end from one
// that raised: CHECK_EXC inside a body does not leave the exception pending,
// it clears it and points pc at the covering handler, so asking the context
// afterwards learns nothing. Reaching the end leaves pc exactly one operand
// run past the instruction, and every one of these has fixed-size operands.
// A handler cannot itself start there, because that address is the fused
// Star's own and fuse_store_pairs refuses to swallow a Star anything can
// arrive at.
#define FUSED_TAIL(base)                                                    \
    do {                                                                     \
        if constexpr (Fused) {                                               \
            regs[code[pc + (base)]] = acc;                               \
            pc += (base) + 1;                                                \
        } else {                                                             \
            pc += (base);                                                    \
        }                                                                    \
        DISPATCH();                                                          \
    } while (0)

#define FUSED_EPILOGUE(fused_op, base)                                      \
    if (pc == instr_pc + (base) &&                                          \
        code[instr_pc] == static_cast<uint8_t>(fused_op)) {               \
        regs[code[instr_pc + (base)]] = acc;                            \
        pc = instr_pc + (base) + 1;                                         \
    } else ((void)0)

// The check the switch ran after every case, for an opcode that set an
// exception on the context without saying so. Unlike CHECK_EXC there is no
// loop to continue to: it only moves pc, and the DISPATCH that follows
// carries on from the handler. CHECK_EXC itself stays usable inside a
// generated body -- its `continue` binds to the do/while(0) wrapper and
// leaves it, which is exactly where the epilogue picks up.
#define CHECK_EXC_TAIL()                                                   \
    if (f.ctx->has_exception()) {                                          \
        int32_t handler_pc = -1;                                           \
        uint32_t best_width = UINT32_MAX;                                  \
        if (chunk.handlers) for (const auto& h : *chunk.handlers) {       \
            if (instr_pc >= h.start_pc && instr_pc < h.end_pc) {           \
                uint32_t width = h.end_pc - h.start_pc;                    \
                if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); } \
            }                                                              \
        }                                                                  \
        if (handler_pc < 0) return Value();                               \
        acc = f.ctx->get_exception();                                      \
        f.ctx->clear_exception();                                          \
        pc = static_cast<uint32_t>(handler_pc);                           \
    } else ((void)0)

// Two finite doubles is the whole fast form; a string, a BigInt or an object
// with valueOf goes to binary_slow, and the split matters because the fast
// half stays small enough to keep its operands in registers. Putting both in
// one handler made every iteration of a numeric loop carry the prologue the
// slow half needs -- chunk, ctx, instr_pc -- to reach a call it never makes.
// What a comparison does with its boolean when the very next instruction is a
// conditional jump, which is nearly always: leave it in the accumulator (the
// jump's other readers get it as before) and take the branch here, instead of
// dispatching to a handler whose first act is to test the tag of a boolean
// this one just built. The jump is still its own instruction -- another path
// can land on it -- and is only skipped by the path that falls into it.
[[gnu::noinline]] void note_odd_operand(const BytecodeChunk& chunk, uint32_t pc, uint8_t bit = 1) {
    auto& ic = const_cast<BytecodeChunk&>(chunk).ensure_ic_feedback();
    if (!ic.odd_operands) ic.odd_operands = std::make_unique<uint8_t[]>(chunk.code.size());
    ic.odd_operands[pc] |= bit;
}

#define BRANCH_AFTER_COMPARE(truth)                                                   \
    do {                                                                              \
        const bool truth_ = (truth);                                                  \
        acc = Value(truth_);                                                          \
        pc += 2;                                                                      \
        const uint8_t next_ = code[pc];                                             \
        if (next_ == static_cast<uint8_t>(Op::JumpIfFalse) ||                         \
            next_ == static_cast<uint8_t>(Op::JumpIfTrue)) {                          \
            const int16_t off_ = read_i16(code, pc + 1);                            \
            pc += 3;                                                                  \
            if (truth_ == (next_ == static_cast<uint8_t>(Op::JumpIfTrue))) {          \
                pc += off_;                                                           \
                if (off_ < 0 && UNLIKELY(BACK_EDGE_DUE()))                            \
                    [[clang::musttail]] return h_BackEdgeDue(f, pc, acc, regs, code);             \
            }                                                                         \
        }                                                                             \
        DISPATCH();                                                                   \
    } while (0)

#define NUMERIC_COMPARE_HANDLER(name, binop, cmp)                          \
    QUANTA_HANDLER Value name##_slow(HANDLER_PARAMS) {                  \
        const BytecodeChunk& chunk = *f.chunk;                              \
        Context& ctx = *f.ctx;                                              \
        uint32_t& instr_pc = f.instr_pc;                                   \
        instr_pc = pc;                                                     \
        note_odd_operand(chunk, pc);                                       \
        acc = binary_slow(ctx, binop, regs[code[pc + 1]], acc);        \
        pc += 2;                                                           \
        CHECK_EXC_TAIL();                                                  \
        DISPATCH();                                                        \
    }                                                                      \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        const Value& lhs = regs[code[pc + 1]];                         \
        if (LIKELY(lhs.is_finite_double() && acc.is_finite_double())) {    \
            const double l = lhs.as_finite_double();                       \
            const double r = acc.as_finite_double();                       \
            BRANCH_AFTER_COMPARE(cmp);                                     \
        }                                                                  \
        [[clang::musttail]] return name##_slow(f, pc, acc, regs, code);                \
    }

#define NUMERIC_BINARY_HANDLER(name, binop, expr)                          \
    QUANTA_HANDLER Value name##_slow(HANDLER_PARAMS) {                  \
        const BytecodeChunk& chunk = *f.chunk;                              \
        Context& ctx = *f.ctx;                                              \
        uint32_t& instr_pc = f.instr_pc;                                   \
        instr_pc = pc;                                                     \
        note_odd_operand(chunk, pc);                                       \
        acc = binary_slow(ctx, binop, regs[code[pc + 1]], acc);        \
        pc += 2;                                                           \
        CHECK_EXC_TAIL();                                                  \
        DISPATCH();                                                        \
    }                                                                      \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        const Value& lhs = regs[code[pc + 1]];                         \
        if (LIKELY(lhs.is_finite_double() && acc.is_finite_double())) {    \
            double l = lhs.as_finite_double();                             \
            double r = acc.as_finite_double();                             \
            (void)l; (void)r;                                              \
            acc = (expr);                                                  \
            pc += 2;                                                       \
            DISPATCH();                                                    \
        }                                                                  \
        [[clang::musttail]] return name##_slow(f, pc, acc, regs, code);                \
    }

QUANTA_HANDLER Value h_gen_Mod(HANDLER_PARAMS);

// Both operands int32-valued and the divisor neither 0 nor -1 is a hardware
// remainder, which is most of what a loop's `% n` is; the sign of a zero result
// follows the dividend (there is no negative zero in an int). Everything else,
// fmod's cases included, is the generated handler's.
QUANTA_HANDLER Value h_Mod(HANDLER_PARAMS) {
    const Value& lhs = regs[code[pc + 1]];
    if (LIKELY(lhs.is_finite_double() && acc.is_finite_double())) {
        const double l = lhs.as_finite_double();
        const double r = acc.as_finite_double();
        if (LIKELY(l >= -2147483648.0 && l <= 2147483647.0 && r >= -2147483648.0 && r <= 2147483647.0)) {
            const int32_t li = static_cast<int32_t>(l);
            const int32_t ri = static_cast<int32_t>(r);
            if (LIKELY(static_cast<double>(li) == l && static_cast<double>(ri) == r && ri != 0 && ri != -1)) {
                const int32_t rem = li % ri;
                acc = Value(rem != 0 ? static_cast<double>(rem) : (std::signbit(l) ? -0.0 : 0.0));
                pc += 2;
                DISPATCH();
            }
        }
    }
    [[clang::musttail]] return h_gen_Mod(f, pc, acc, regs, code);
}

NUMERIC_BINARY_HANDLER(h_Add, BinOp::ADD, Value(l + r))
NUMERIC_BINARY_HANDLER(h_Sub, BinOp::SUBTRACT, Value(l - r))
NUMERIC_BINARY_HANDLER(h_Mul, BinOp::MULTIPLY, Value(l * r))
NUMERIC_COMPARE_HANDLER(h_TestLt, BinOp::LESS_THAN, l < r)
NUMERIC_COMPARE_HANDLER(h_TestGt, BinOp::GREATER_THAN, l > r)
NUMERIC_COMPARE_HANDLER(h_TestLe, BinOp::LESS_EQUAL, l <= r)
NUMERIC_COMPARE_HANDLER(h_TestGe, BinOp::GREATER_EQUAL, l >= r)
// == and != : two finite numbers compare as doubles; otherwise the values' bits settle
// the common cases (loose_equal_quick) and only a conversion reaches apply_operator.
#define LOOSE_EQUALITY_HANDLER(name, binop, want_equal)                    \
    QUANTA_HANDLER Value name##_slow(HANDLER_PARAMS) {                  \
        const BytecodeChunk& chunk = *f.chunk;                              \
        Context& ctx = *f.ctx;                                              \
        uint32_t& instr_pc = f.instr_pc;                                   \
        instr_pc = pc;                                                     \
        acc = binary_slow(ctx, binop, regs[code[pc + 1]], acc);        \
        pc += 2;                                                           \
        CHECK_EXC_TAIL();                                                  \
        DISPATCH();                                                        \
    }                                                                      \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        const Value& lhs = regs[code[pc + 1]];                         \
        if (LIKELY(lhs.is_finite_double() && acc.is_finite_double())) {    \
            const bool equal = lhs.as_finite_double() == acc.as_finite_double(); \
            BRANCH_AFTER_COMPARE(equal == (want_equal));                   \
        }                                                                  \
        const int q = loose_equal_quick(lhs, acc);                         \
        if (q != 2) {                                                      \
            BRANCH_AFTER_COMPARE((q == 1) == (want_equal));                \
        }                                                                  \
        [[clang::musttail]] return name##_slow(f, pc, acc, regs, code);                \
    }
LOOSE_EQUALITY_HANDLER(h_TestEq, BinOp::EQUAL, true)
LOOSE_EQUALITY_HANDLER(h_TestNe, BinOp::NOT_EQUAL, false)
// The strict comparisons settle most non-numeric operands without a frame: the
// values' own bits decide (see strict_equal_quick), so only two strings, BigInts or
// symbols reach the slow half. The macro's handler would have gone there for every
// object, null, boolean and undefined it was handed.
#define STRICT_EQUALITY_HANDLER(name, binop, want_equal)                   \
    QUANTA_HANDLER Value name##_slow(HANDLER_PARAMS) {                  \
        const BytecodeChunk& chunk = *f.chunk;                              \
        Context& ctx = *f.ctx;                                             \
        uint32_t& instr_pc = f.instr_pc;                                   \
        instr_pc = pc;                                                     \
        note_odd_operand(chunk, pc);                                       \
        acc = binary_slow(ctx, binop, regs[code[pc + 1]], acc);        \
        pc += 2;                                                           \
        CHECK_EXC_TAIL();                                                  \
        DISPATCH();                                                        \
    }                                                                      \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        const Value& lhs = regs[code[pc + 1]];                         \
        const int q = strict_equal_quick(lhs, acc);                        \
        if (LIKELY(q != 2)) {                                              \
            BRANCH_AFTER_COMPARE((q == 1) == (want_equal));                \
        }                                                                  \
        [[clang::musttail]] return name##_slow(f, pc, acc, regs, code);                \
    }
STRICT_EQUALITY_HANDLER(h_TestStrictEq, BinOp::STRICT_EQUAL, true)
STRICT_EQUALITY_HANDLER(h_TestStrictNe, BinOp::STRICT_NOT_EQUAL, false)

// A bitwise op is a couple of instructions of real work, so the handler stays
// as lean as the arithmetic one and splits its fallback out the same way.
// Two finite doubles is the gate, one test each; NaN, an infinity, a string, a
// BigInt or an object with valueOf takes the slow half, which reaches
// binary_slow directly.
// ToInt32 of a double a cast can answer exactly: truncating toward zero into an int64
// and keeping the low 32 bits IS the specification's modulo-2^32 for every magnitude
// below 2^63, which covers the hash-style `x | 0` and `x >>> 0` on values well past
// 2^31 as well as the plain int32 case. Only an operand beyond that (or infinite) takes
// js_to_int32, whose fmod is a call -- and a call in the same function is what made
// every bitwise handler open with five pushes it almost never used.
inline bool to_int32_by_cast(double d, int32_t& out) {
    if (!(d > -9.2e18 && d < 9.2e18)) return false;
    out = static_cast<int32_t>(static_cast<int64_t>(d));
    return true;
}

#define BITWISE_BINARY_HANDLER(name, binop, expr)                          \
    QUANTA_HANDLER Value name##_slow(HANDLER_PARAMS) {                  \
        const BytecodeChunk& chunk = *f.chunk;                              \
        Context& ctx = *f.ctx;                                              \
        uint32_t& instr_pc = f.instr_pc;                                   \
        instr_pc = pc;                                                     \
        note_odd_operand(chunk, pc);                                       \
        acc = binary_slow(ctx, binop, regs[code[pc + 1]], acc);        \
        pc += 2;                                                           \
        CHECK_EXC_TAIL();                                                  \
        DISPATCH();                                                        \
    }                                                                      \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        const Value& lhs = regs[code[pc + 1]];                         \
        int32_t l, r;                                                      \
        if (LIKELY(lhs.is_finite_double() && acc.is_finite_double() &&     \
                   to_int32_by_cast(lhs.as_finite_double(), l) &&          \
                   to_int32_by_cast(acc.as_finite_double(), r))) {         \
            acc = (expr);                                                  \
            pc += 2;                                                       \
            DISPATCH();                                                    \
        }                                                                  \
        [[clang::musttail]] return name##_slow(f, pc, acc, regs, code);                \
    }

BITWISE_BINARY_HANDLER(h_BitAnd, BinOp::BITWISE_AND, Value(static_cast<double>(l & r)))
BITWISE_BINARY_HANDLER(h_BitOr,  BinOp::BITWISE_OR,  Value(static_cast<double>(l | r)))
BITWISE_BINARY_HANDLER(h_BitXor, BinOp::BITWISE_XOR, Value(static_cast<double>(l ^ r)))
BITWISE_BINARY_HANDLER(h_Shl, BinOp::LEFT_SHIFT,
    Value(static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(l) << (r & 31)))))
BITWISE_BINARY_HANDLER(h_Sar, BinOp::RIGHT_SHIFT, Value(static_cast<double>(l >> (r & 31))))
BITWISE_BINARY_HANDLER(h_Shr, BinOp::UNSIGNED_RIGHT_SHIFT,
    Value(static_cast<double>(static_cast<uint32_t>(l) >> (r & 31))))

// ToNumeric plus the BigInt step, which is everything Inc and Dec do once the
// accumulator turns out not to be a plain number.
static Value step_numeric(Context& ctx, const Value& acc, double delta) {
    Value numeric = acc;
    if (!numeric.is_number() && !numeric.is_bigint()) {
        numeric = UnaryExpression::to_numeric(ctx, numeric);
        if (ctx.has_exception()) return Value();
    }
    if (numeric.is_bigint()) {
        return Value(new BigInt(delta > 0 ? *numeric.as_bigint() + BigInt(1)
                                          : *numeric.as_bigint() - BigInt(1)));
    }
    return Value(numeric.to_number() + delta);
}

#define UNARY_STEP_HANDLER(name, delta)                                    \
    QUANTA_HANDLER Value name##_slow(HANDLER_PARAMS) {                  \
        const BytecodeChunk& chunk = *f.chunk;                              \
        Context& ctx = *f.ctx;                                              \
        uint32_t& instr_pc = f.instr_pc;                                   \
        instr_pc = pc;                                                     \
        note_odd_operand(chunk, pc);                                       \
        acc = step_numeric(ctx, acc, (delta));                             \
        pc += 1;                                                           \
        CHECK_EXC_TAIL();                                                  \
        DISPATCH();                                                        \
    }                                                                      \
    QUANTA_HANDLER Value name(HANDLER_PARAMS) {                         \
        if (LIKELY(acc.is_finite_double())) {                              \
            acc = Value(acc.as_finite_double() + (delta));                 \
            pc += 1;                                                       \
            DISPATCH();                                                    \
        }                                                                  \
        [[clang::musttail]] return name##_slow(f, pc, acc, regs, code);                \
    }

UNARY_STEP_HANDLER(h_Inc, 1.0)
UNARY_STEP_HANDLER(h_Dec, -1.0)

QUANTA_HANDLER Value h_gen_LdaThis(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    bool& this_resolved = f.this_resolved;
    Value& this_value = f.this_value;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                // Derived-constructor this-TDZ (spec 9.1.1.3.4 GetThisBinding):
                // mirrors Identifier::evaluate's check for "this" -- must be
                // re-checked on every read, not just once, since a `super()`
                // call between two reads flips it mid-frame.
                //
                // f.call_info && chunk.env_mode uniquely identifies a
                // fast_no_closures frame (fast_gate is always !env_mode), and
                // fast_no_closures's own gate already excludes is_class_
                // constructor_ and is_arrow_ -- so this frame's OWN `this` can
                // never be TDZ-gated, and ctx.this_needs_super() here is not
                // even about this frame: it is the CALLER's shared field
                // (fast_no_closures never gets a Context of its own), read
                // here only because nothing narrower exists to check. Reading
                // it for this frame's own LdaThis used to force ctx.this_needs_
                // super() false for the whole call so this check wouldn't
                // wrongly fire -- but the SAME shared ctx is also whatever a
                // derived constructor further up the call chain uses as its
                // OWN this_needs_super storage, and forcing it false is
                // visible to anything invoked from within this call that reads
                // it through that same Context object (e.g. an arrow taken as
                // a callback, whose closure_context_ IS that constructor's own
                // Context) -- silently letting a real this-TDZ violation
                // through. Skipping the read here instead removes the need to
                // ever force it, so the value nested code reads back is always
                // the caller's real, unmutated one.
                if (!(f.call_info && chunk.env_mode) && ctx.this_needs_super()) {
                    ctx.throw_reference_error("Must call super constructor before accessing 'this' in derived class constructor");
                    CHECK_EXC();
                    break;
                }
                if (!this_resolved) {
                    // find_binding_env("this")/has_binding("this")/get_binding
                    // ("this") each special-case the name and return in one
                    // step -- no environment has owned `this` since it became
                    // pure Context frame state, so the chain-walk shape this
                    // used to have (env lookup, then a binding fetch) was
                    // three redundant "this"-string compares (each paying a
                    // temporary std::string construction) to reach exactly
                    // what get_this_value() already holds directly.
                    this_value = ctx.get_this_value();
                    CHECK_EXC();
                    this_resolved = true;
                }
                acc = this_value;
                break;
            }
    } while (0);
    FUSED_EPILOGUE(Op::LdaThisStar, 1);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// `this` once the frame has it: nearly every read after the first. The general
// handler pays its whole prologue for a derived-constructor check and a lazy
// resolve that a plain method or function never needs, so the settled case
// answers from the frame and everything else tail-calls it.
template <bool Fused>
QUANTA_HANDLER Value h_LdaThisFast(HANDLER_PARAMS) {
    if (LIKELY(f.this_resolved && !f.ctx->this_needs_super())) {
        acc = f.this_value;
        FUSED_TAIL(1);
    }
    [[clang::musttail]] return h_gen_LdaThis(f, pc, acc, regs, code);
}

// Writes a constant and cannot raise, so it needs none of the generated
// handler's bookkeeping -- like the other constant loads above.
QUANTA_HANDLER Value h_LdaTdzStar(HANDLER_PARAMS) {
    (void)acc;
    acc = Value::vm_tdz_sentinel();
    regs[code[pc + 1]] = acc;
    pc += 2;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaTdz(HANDLER_PARAMS) {
    (void)acc;
    acc = Value::vm_tdz_sentinel();
    pc += 1;
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdarChecked(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                pc += 3;
                if (regs[reg].is_vm_tdz_sentinel()) {
                    ctx.throw_reference_error("Cannot access '" + chunk.name_at(name_idx) +
                                               "' before initialization");
                    CHECK_EXC();
                    break;
                }
                acc = regs[reg];
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StarChecked(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                pc += 3;
                if (regs[reg].is_vm_tdz_sentinel()) {
                    ctx.throw_reference_error("Cannot access '" + chunk.name_at(name_idx) +
                                               "' before initialization");
                    CHECK_EXC();
                    break;
                }
                regs[reg] = acc;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Div(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                BINARY_OP(BinOp::DIVIDE, Value(l / r)); break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Mod(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const Value& lhs = regs[code[pc]];
                pc += 1;
                if (LIKELY(lhs.is_number() && acc.is_number())) {
                    acc = Value(js_modulo(lhs.as_number(), acc.as_number()));
                } else {
                    acc = binary_slow(ctx, BinOp::MODULO, lhs, acc);
                    CHECK_EXC();
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Exp(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const Value& lhs = regs[code[pc]];
                pc += 1;
                acc = binary_slow(ctx, BinOp::EXPONENT, lhs, acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_TestInstanceOf(HANDLER_PARAMS);

// The common `instanceof` -- an object, an unbound function, no Proxy, no
// Symbol.hasInstance anywhere -- is a walk up the prototype chain, which needs
// neither the context nor an exception check, so it is answered before the
// general handler builds its frame.
QUANTA_HANDLER Value h_TestInstanceOf(HANDLER_PARAMS) {
    bool result;
    if (LIKELY(instanceof_quick(regs[code[pc + 1]], acc, result))) {
        acc = Value(result);
        pc += 2;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_TestInstanceOf(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_TestInstanceOf(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const Value& lhs = regs[code[pc]];
                pc += 1;
                acc = binary_slow(ctx, BinOp::INSTANCEOF, lhs, acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_TestIn(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const Value& lhs = regs[code[pc]];
                pc += 1;
                // A for-in loop re-asks this about a key it just enumerated,
                // on the object it enumerated -- which is the overwhelming
                // caller of this opcode, once per key per pass. A shape slot
                // IS an own data property, so finding one answers `in`
                // outright: no ToPropertyKey copy of the key, no walk up the
                // prototype chain, and none of the general operator dispatch
                // behind them. Deleting a shape-resident property migrates the
                // object to dictionary mode, so a key that has been deleted
                // can no longer be found here and falls through unchanged.
                if (lhs.is_string() && acc.is_object()) {
                    Object* o = acc.as_object();
                    if (shape_fast_path_ok(o->get_type()) &&
                        !o->has_any_descriptor_override()) {
                        if (Shape* s = o->get_shape()) {
                            if (s->find_slot(lhs.as_string()->str()) >= 0) {
                                acc = Value(true);
                                break;
                            }
                        }
                    }
                }
                acc = binary_slow(ctx, BinOp::IN, lhs, acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}


QUANTA_HANDLER Value h_gen_Neg(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                if (acc.is_object() || acc.is_function()) {
                    acc = UnaryExpression::to_numeric(ctx, acc);
                    CHECK_EXC();
                }
                acc = acc.unary_minus();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LogicalNot(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                acc = acc.logical_not();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// A condition is nearly always one of the values truthiness_inline decides, and
// the answer is a boolean built from it; anything else -- a string, a BigInt --
// goes to the generated handler.
QUANTA_HANDLER Value h_LogicalNotFast(HANDLER_PARAMS) {
    bool truthy;
    if (LIKELY(truthiness_inline(acc, truthy))) {
        acc = Value(!truthy);
        pc += 1;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_LogicalNot(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_BitNot(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                if (acc.is_object() || acc.is_function()) {
                    acc = UnaryExpression::to_numeric(ctx, acc);
                    CHECK_EXC();
                }
                acc = acc.bitwise_not();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Await(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const bool has_argument = code[pc + 1] != 0;
    pc += 2;
    acc = perform_await(ctx, acc, has_argument);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_YieldStar(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    acc = perform_yield_delegate(ctx, acc);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SettleReturn(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const uint8_t bits = code[pc + 1];
    pc += 2;
    acc = perform_return_completion(ctx, acc, (bits & 1) != 0, (bits & 2) != 0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaNewTarget(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    pc += 1;
    acc = ctx.get_new_target();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaImportMeta(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    // Unlike new.target this builds the object on first use, so it can throw.
    acc = ctx.get_import_meta();
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Yield(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    // Everything a yield does happens in here: the value goes out, the fiber
    // switches, and whatever next() sent comes back in the accumulator. A
    // return() resumption leaves as a C++ GeneratorReturnException, which run()
    // is already the landing pad for.
    acc = perform_yield(ctx, acc);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_TypeOf(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                acc = acc.typeof_op();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ToNumber(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                if (acc.is_object() || acc.is_function()) {
                    acc = UnaryExpression::to_numeric(ctx, acc);
                    CHECK_EXC();
                    if (acc.is_bigint()) {
                        ctx.throw_type_error("Cannot convert a BigInt value to a number");
                        CHECK_EXC();
                        break;
                    }
                } else {
                    acc = acc.unary_plus();
                }
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ToNumeric(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                acc = UnaryExpression::to_numeric(ctx, acc);
                CHECK_EXC();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// ToNumeric of something already a number is that number, and `~x` of a number that
// fits an int is two instructions; both used to go through the generated handlers
// and out-of-line conversions (about seventy instructions for `~str.indexOf(..)`,
// which minified code uses constantly).
QUANTA_HANDLER Value h_ToNumericFast(HANDLER_PARAMS) {
    if (LIKELY(acc.is_number())) {
        pc += 1;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_ToNumeric(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_BitNotFast(HANDLER_PARAMS) {
    if (LIKELY(acc.is_finite_double())) {
        int32_t i;
        if (LIKELY(to_int32_by_cast(acc.as_finite_double(), i))) {
            acc = Value(static_cast<double>(~i));
            pc += 1;
            DISPATCH();
        }
    }
    [[clang::musttail]] return h_gen_BitNot(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_ToTemplateString(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                acc = Value(TemplateLiteral::stringify_element(ctx, acc));
                CHECK_EXC();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Template literal, built in one pass: every register in [start, start+count)
// already holds a String (literal pieces are compile-time constants; each
// interpolated one already ran through Op::ToTemplateString, which throws
// before this opcode is ever reached if the value has no string form).
// Concatenating count-1 times via Op::Add instead -- what a template
// literal used to compile to -- built and immediately discarded count-1
// intermediate String cells; this sizes and fills one std::string, then
// wraps it in exactly one.
QUANTA_HANDLER Value h_gen_BuildTemplateString(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t start = code[pc];
                uint8_t count = code[pc + 1];
                pc += 2;
                size_t total = 0;
                for (uint8_t i = 0; i < count; i++) {
                    total += regs[start + i].as_string()->str().size();
                }
                if (total > String::kMaxBytes) {
                    ctx.throw_range_error("Invalid string length");
                    CHECK_EXC();
                    break;
                }
                std::string buf;
                buf.reserve(total);
                for (uint8_t i = 0; i < count; i++) {
                    buf += regs[start + i].as_string()->str();
                }
                acc = Value(String::make_flat_string(std::move(buf)));
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ToPropertyKey(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                // A number is left alone: converting it is what the keyed
                // opcodes downstream already do for themselves, and unlike an
                // object key it has no valueOf/toString to observe, so running
                // the conversion here early buys nothing and costs every
                // compound element write its index string.
                if (!acc.is_string() && !acc.is_number()) {
                    acc = Value(acc.to_property_key());
                    CHECK_EXC();
                }
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CheckObjectCoercible(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                if (acc.is_null() || acc.is_undefined()) {
                    ctx.throw_type_error(std::string("Cannot read properties of ") +
                        (acc.is_null() ? "null" : "undefined"));
                    CHECK_EXC();
                }
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Only the throw needs the generated handler's bookkeeping; the value that is
// coercible, which is every one that reaches a destructuring pattern in a
// working program, has nothing to do.
QUANTA_HANDLER Value h_CheckObjectCoercibleFast(HANDLER_PARAMS) {
    if (LIKELY(!acc.is_null() && !acc.is_undefined())) {
        pc += 1;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_CheckObjectCoercible(f, pc, acc, regs, code);
}

// A chunk whose closures share its lookup cache (shared_lookups) keeps only the global object's entries there: a binding of a scope is a different
// one for each closure. A frame reading through the shared cache that finds one caches nothing, and the chunk's later closures keep caches of their own.
#ifdef QUANTA_JIT_PLATFORM_OK
namespace jit { void forget_code_ways(const BytecodeChunk* chunk) noexcept; }
#endif
[[gnu::always_inline]] inline bool shared_slot_refused(const BytecodeChunk& chunk, const BytecodeChunk::LookupCacheEntry* data) {
    if (__builtin_expect(!chunk.shared_lookups, 1) || data != chunk.lookup_cache.data()) return false;
#ifdef QUANTA_JIT_PLATFORM_OK
    if (!chunk.uses_lookup_cache) jit::forget_code_ways(&chunk);
#endif
    // The call stub took the chunk's own cache from what it read when it was filled: it reads the closure's from now on, or every captured name a
    // closure's unit reads would be refused here, and looked up again, at every read.
    if (!chunk.uses_lookup_cache && chunk.direct) {
        auto& d = const_cast<BytecodeChunk::DirectCall&>(*chunk.direct);
        // (with the count of names the closure's cache must hold: a stub that was filled before the chunk read its names had none, and sized the closure's cache from it)
        d.names = static_cast<uint32_t>(chunk.names.size());
        d.uses_lookup = true;
        d.uses_caches = true;
    }
    chunk.uses_lookup_cache = true;
    return true;
}

QUANTA_HANDLER Value h_gen_LdaLookup(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    BytecodeChunk::LookupCacheEntry* lookup_cache_data = f.lookup_cache_data;
    Environment* entry_env = f.entry_env;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t name_idx = read_u16(code, pc);
                pc += 2;
                {
                    // Captured-chain fast path: the resolved binding address is
                    // stable for this chunk's lifetime (see lookup_cache).
                    const auto& entry = lookup_cache_data[name_idx];
                    if (entry.shadow_epoch != Environment::binding_shadow_epoch()) {
                        // a closer binding may have appeared since
                    } else if (entry.dict_desc()) {
                        Object* bo = entry.env->get_binding_object();
                        if (bo && !bo->get_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
                            entry.dict_desc()->is_data_descriptor()) {
                            acc = entry.dict_desc()->get_value();
                            break;
                        }
                    } else if (entry.obj_shape()) {
                        Object* bo = entry.env->get_binding_object();
                        if (bo && bo->get_shape() == entry.obj_shape() &&
                            entry.descriptor_epoch == Object::descriptor_epoch()) {
                            if (const Value* s = bo->get_shape_slot_unchecked(entry.obj_slot_index)) {
                                acc = *s;
                                break;
                            }
                        }
                    } else if (entry.slot()) { acc = *entry.slot(); break; }
                    else if (const PropertyDescriptor* gd = entry.getter_desc()) {
                        // An accessor of the global object (document, location): its getter, on the global object.
                        Object* bo = entry.env->get_binding_object();
                        if (bo && !bo->get_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
                            gd->is_accessor_descriptor() && gd->get_getter() && gd->get_getter()->is_function()) {
                            acc = static_cast<Function*>(gd->get_getter())->call_register_args(ctx, {}, Value(bo));
                            CHECK_EXC();
                            break;
                        }
                    }
                }
                // Mirrors Identifier::evaluate: TDZ first, then one scope-chain walk.
                const std::string* key = chunk.names[name_idx];
                const std::string& name = *key;
                if (frame_is_in_tdz_interned(f, key)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                Environment* env = frame_lexical_env(f);
                bool found = false;
                // Only a binding at or beyond the frame's entry environment
                // outlives this frame. One found closer -- a block or a loop
                // body's own scope -- is gone (or replaced by a fresh one)
                // the next time this instruction runs, so its address is not
                // something to remember.
                bool beyond_frame = false;
                {
                    // A `with` asks HasProperty on its object, which a Proxy
                    // traps: the trap reports through whichever context is
                    // current, and losing that leaves a bare "not defined"
                    // where a TypeError or the trap's own throw belongs. This
                    // is the cache-miss path, so the save costs nothing hot.
                    Context* prev_cc = Object::current_context_;
                    Object::current_context_ = &ctx;
                    for (; env; env = env->get_outer()) {
                        if (env == entry_env) beyond_frame = true;
                        if (env->try_get_binding_interned(key, acc, &ctx)) { found = true; break; }
                        if (ctx.has_exception()) break;
                    }
                    Object::current_context_ = prev_cc;
                }
                CHECK_EXC();
                if (found) {
                    // A script's entry_env is the persistent script environment,
                    // not a per-call frame like a function's -- so caching a slot
                    // found exactly there is safe too, unlike for a function chunk.
                    if (beyond_frame && (env != entry_env || entry_env_cacheable(f)) &&
                        !env->is_per_call_scope()) {
                        uint32_t obj_slot = 0;
                        bool slot_writable = false;
                        bool dict_writable = false;
                        // See the identical block in the main dispatch loop.
                        if (Value* slot = env->stable_binding_slot(name, &slot_writable)) {
                            env->mark_referenced();
                            if (!shared_slot_refused(chunk, lookup_cache_data))
                                lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_slot(env, slot, slot_writable, Environment::binding_shadow_epoch());
                        } else if (bool obj_writable = false;
                                   env->cacheable_object_binding(name, obj_slot, &obj_writable)) {
                            env->mark_referenced();
                            lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_shape(env, env->get_binding_object()->get_shape(), Object::descriptor_epoch(), obj_slot, obj_writable, Environment::binding_shadow_epoch());
                            if (chunk.uses_lookup_cache) chunk.lookup_cache.data()[name_idx] = lookup_cache_data[name_idx];
                        } else if (const PropertyDescriptor* dd = env->cacheable_object_dictionary_binding(name, &dict_writable)) {
                            env->mark_referenced();
                            lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_dict(env, dd, Object::descriptor_epoch(), dict_writable, Environment::binding_shadow_epoch());
                            if (chunk.uses_lookup_cache) chunk.lookup_cache.data()[name_idx] = lookup_cache_data[name_idx];
                        } else if (const PropertyDescriptor* gd = env->cacheable_object_dictionary_getter(name)) {
                            env->mark_referenced();
                            lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_getter(env, gd, Object::descriptor_epoch(), Environment::binding_shadow_epoch());
                        }
                    }
                } else if (Environment* lex = frame_lexical_env(f); lex && lex->has_binding(name)) {
                    acc = lex->get_binding(name);
                    CHECK_EXC();
                } else {
                    ctx.throw_reference_error(name + " is not defined");
                    CHECK_EXC();
                }
                break;
            }
    } while (0);
    FUSED_EPILOGUE(Op::LdaLookupStar, 3);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_LdaLookup -- see h_GetNamedWide's own comment
// (add_name's own pool, this time, not a feedback one -- see add_name's
// doc comment for why only this opcode and StaLookup got the wide form).
// Never fused (no LdaLookupStarWide exists), so no FUSED_EPILOGUE. Kept
// as the same do/while(0)+break shape the narrow form uses, for the same
// musttail/CHECK_EXC reason h_GetKeyedWide's own comment explains.
QUANTA_HANDLER Value h_LdaLookupWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    BytecodeChunk::LookupCacheEntry* lookup_cache_data = f.lookup_cache_data;
    Environment* entry_env = f.entry_env;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    do {
        {
            uint32_t name_idx = read_u32(code, pc + 1);
            pc += 5;
            {
                const auto& entry = lookup_cache_data[name_idx];
                if (entry.shadow_epoch != Environment::binding_shadow_epoch()) {
                } else if (entry.dict_desc()) {
                        Object* bo = entry.env->get_binding_object();
                        if (bo && !bo->get_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
                            entry.dict_desc()->is_data_descriptor()) {
                            acc = entry.dict_desc()->get_value();
                            break;
                        }
                    } else if (entry.obj_shape()) {
                    Object* bo = entry.env->get_binding_object();
                    if (bo && bo->get_shape() == entry.obj_shape() &&
                        entry.descriptor_epoch == Object::descriptor_epoch()) {
                        if (const Value* s = bo->get_shape_slot_unchecked(entry.obj_slot_index)) {
                            acc = *s;
                            break;
                        }
                    }
                } else if (entry.slot()) { acc = *entry.slot(); break; }
            }
            const std::string* key = chunk.names[name_idx];
            const std::string& name = *key;
            if (frame_is_in_tdz_interned(f, key)) {
                ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                CHECK_EXC();
                break;
            }
            Environment* env = frame_lexical_env(f);
            bool found = false;
            bool beyond_frame = false;
            {
                Context* prev_cc = Object::current_context_;
                Object::current_context_ = &ctx;
                for (; env; env = env->get_outer()) {
                    if (env == entry_env) beyond_frame = true;
                    if (env->try_get_binding_interned(key, acc, &ctx)) { found = true; break; }
                    if (ctx.has_exception()) break;
                }
                Object::current_context_ = prev_cc;
            }
            CHECK_EXC();
            if (found) {
                if (beyond_frame && (env != entry_env || entry_env_cacheable(f)) &&
                    !env->is_per_call_scope()) {
                    uint32_t obj_slot = 0;
                    bool slot_writable = false;
                    bool dict_writable = false;
                    if (Value* slot = env->stable_binding_slot(name, &slot_writable)) {
                        env->mark_referenced();
                        if (!shared_slot_refused(chunk, lookup_cache_data))
                            lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_slot(env, slot, slot_writable, Environment::binding_shadow_epoch());
                    } else if (bool obj_writable = false;
                               env->cacheable_object_binding(name, obj_slot, &obj_writable)) {
                        env->mark_referenced();
                        lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_shape(env, env->get_binding_object()->get_shape(), Object::descriptor_epoch(), obj_slot, obj_writable, Environment::binding_shadow_epoch());
                    } else if (const PropertyDescriptor* dd = env->cacheable_object_dictionary_binding(name, &dict_writable)) {
                        env->mark_referenced();
                        lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_dict(env, dd, Object::descriptor_epoch(), dict_writable, Environment::binding_shadow_epoch());
                    }
                }
            } else if (Environment* lex = frame_lexical_env(f); lex && lex->has_binding(name)) {
                acc = lex->get_binding(name);
                CHECK_EXC();
            } else {
                ctx.throw_reference_error(name + " is not defined");
                CHECK_EXC();
            }
            break;
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaLookupTypeof(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                // `typeof x` suppresses only the unresolved-binding case, not TDZ.
                const std::string& name = chunk.name_at(read_u16(code, pc));
                pc += 2;
                if (frame_is_in_tdz(f, name)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                Environment* env = nullptr;
                if (name != "this") {
                    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                        if (e->has_own_binding(name)) { env = e; break; }
                    }
                }
                CHECK_EXC();
                if (env) {
                    acc = env->get_binding_direct(name, &ctx);
                    CHECK_EXC();
                } else if (Environment* lex = frame_lexical_env(f); lex && lex->has_binding(name)) {
                    acc = lex->get_binding(name);
                    CHECK_EXC();
                } else {
                    acc = Value();
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// The store through a cached object-environment entry: the binding object still
// has the shape the entry was made against, nothing has changed a property's
// attributes since (descriptor_epoch), and the slot is there. The entry only
// exists for a property that was writable when it was cached, and defining it
// non-writable afterwards moves the epoch. The descriptor's own copy of the value
// is not refreshed here -- reading the descriptor takes the value from the slot.
[[gnu::always_inline]] inline bool store_via_object_entry(const BytecodeChunk::LookupCacheEntry& entry, const Value& acc) {
    Object* bo = entry.env->get_binding_object();
    if (entry.dict_desc()) {
        // Dictionary-mode global: the value lives in the descriptor itself.
        // Checked per store rather than trusted from when the entry was made.
        auto* pd = const_cast<PropertyDescriptor*>(entry.dict_desc());
        if (!(bo && !bo->get_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
              pd->is_data_descriptor() && pd->is_writable() && !pd->value_cached())) {
            return false;
        }
        write_barrier_for(bo, acc);
        pd->set_value(acc);
        return true;
    }
    if (!(bo && bo->get_shape() == entry.obj_shape() &&
          entry.descriptor_epoch == Object::descriptor_epoch())) {
        return false;
    }
    Value* slot = bo->get_shape_slot_unchecked(entry.obj_slot_index);
    if (!slot) return false;
    write_barrier_for(bo, acc);
    bo->note_slot_store(slot, acc);
    *slot = acc;
    return true;
}

// After a store that resolved by name: a binding beyond the frame's entry
// environment keeps its address, so the next store to it can go through the
// cache instead of walking for it. Same rule as Op::LdaLookup -- only a binding
// beyond the entry environment is cacheable. This path resolved without
// walking, so the reach is checked here, on the cache-miss path only. A
// script's entry environment is persistent for the whole execution, not
// per-call, so a binding found exactly there is beyond the frame too (unlike a
// function's own).
inline void cache_store_binding(Frame& f, Environment* env, const std::string& name,
                                uint32_t name_idx) {
    Environment* entry_env = f.entry_env;
    const bool entry_ok = entry_env_cacheable(f);
    if (!(env != entry_env || entry_ok)) return;
    bool beyond_frame = entry_ok && env == entry_env;
    if (!beyond_frame) {
        for (Environment* e = entry_env->get_outer(); e; e = e->get_outer()) {
            if (e == env) { beyond_frame = true; break; }
        }
    }
    bool slot_writable = false;
    Value* slot = beyond_frame ? env->stable_binding_slot(name, &slot_writable) : nullptr;
    if (slot && slot_writable && !env->is_per_call_scope()) {
        env->mark_referenced();  // see Op::LdaLookup's note
        if (!shared_slot_refused(*f.chunk, f.lookup_cache_data))
            f.lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_slot(env, slot, true, Environment::binding_shadow_epoch());
        return;
    }
    // A binding on an object environment -- a global `var` or function -- is
    // cached by the shape and slot index of its own property, the form
    // Op::LdaLookup keeps, and only while writing through it is allowed.
    uint32_t obj_slot = 0;
    bool obj_writable = false;
    if (beyond_frame && !env->is_per_call_scope() &&
        env->cacheable_object_binding(name, obj_slot, &obj_writable) && obj_writable) {
        env->mark_referenced();
        f.lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_shape(env, env->get_binding_object()->get_shape(), Object::descriptor_epoch(), obj_slot, true, Environment::binding_shadow_epoch());
        if (f.chunk->uses_lookup_cache) f.chunk->lookup_cache.data()[name_idx] = f.lookup_cache_data[name_idx];
    } else if (bool dict_writable = false; beyond_frame && !env->is_per_call_scope()) {
        if (const PropertyDescriptor* dd = env->cacheable_object_dictionary_binding(name, &dict_writable);
            dd && dict_writable) {
            env->mark_referenced();
            f.lookup_cache_data[name_idx] = BytecodeChunk::LookupCacheEntry::make_dict(env, dd, Object::descriptor_epoch(), true, Environment::binding_shadow_epoch());
            if (f.chunk->uses_lookup_cache) f.chunk->lookup_cache.data()[name_idx] = f.lookup_cache_data[name_idx];
        }
    }
}

QUANTA_HANDLER Value h_gen_StaLookup(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    BytecodeChunk::LookupCacheEntry* lookup_cache_data = f.lookup_cache_data;
    Environment* entry_env = f.entry_env;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t sta_name_idx = read_u16(code, pc);
                pc += 2;
                {
                    const auto& entry = lookup_cache_data[sta_name_idx];
                    // The obj_shape form is LdaLookup's alone -- writing a
                    // global needs [[Set]]'s readonly/setter handling. And a
                    // const binding is cached for reading only: storing here
                    // would skip the TypeError the slow path raises.
                    if (entry.slot() && !entry.obj_shape() && entry.writable &&
                        entry.shadow_epoch == Environment::binding_shadow_epoch()) {
                        // The barrier records "env gained a reference" for the
                        // remembered set -- storing a non-heap value can't.
                        if (acc.is_object() || acc.is_function() || acc.is_string() ||
                            acc.is_symbol() || acc.is_bigint()) {
                            Collector::write_barrier_env(entry.env);
                        }
                        *entry.slot() = acc;
                        break;
                    }
                }
                // Mirrors AssignmentExpression's identifier PutValue. `with` and
                // direct eval bail out of the VM, so resolving the reference at
                // write time matches the tree-walker's captured-env behavior.
                const std::string* key = chunk.names[sta_name_idx];
                const std::string& name = *key;
                if (frame_is_in_tdz_interned(f, key)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                // Same as Context::find_binding_env_interned, but starting
                // from frame_lexical_env(f) instead of ctx's own field.
                Environment* env = nullptr;
                if (*key != "this") {
                    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                        if (e->has_own_binding_interned(key)) { env = e; break; }
                    }
                }
                CHECK_EXC();
                if (!env) {
                    if (ctx.is_strict_mode()) {
                        ctx.throw_reference_error(name + " is not defined");
                        CHECK_EXC();
                        break;
                    }
                    // Sloppy PutValue on an unresolvable reference: global object.
                    Object* global = ctx.get_global_object();
                    if (global) global->set_property(name, acc);
                    break;
                }
                if (env->get_type() == Environment::Type::Object && env->get_binding_object()) {
                    Object* bobj = env->get_binding_object();
                    if (!bobj->has_own_property(name) && ctx.is_strict_mode()) {
                        ctx.throw_reference_error(name + " is not defined");
                        CHECK_EXC();
                        break;
                    }
                    bool ok = bobj->set_property(name, acc);
                    if (!ok && (ctx.is_strict_mode() || env->is_const_binding(name))) {
                        ctx.throw_type_error("Assignment to constant variable.");
                    } else if (ok) {
                        cache_store_binding(f, env, name, sta_name_idx);
                    }
                } else {
                    bool ok = env->set_binding(name, acc);
                    if (!ok && (ctx.is_strict_mode() || env->is_const_binding(name))) {
                        ctx.throw_type_error("Assignment to constant variable.");
                    } else if (ok) {
                        cache_store_binding(f, env, name, sta_name_idx);
                    }
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_StaLookup -- see h_LdaLookupWide's own comment.
QUANTA_HANDLER Value h_StaLookupWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    BytecodeChunk::LookupCacheEntry* lookup_cache_data = f.lookup_cache_data;
    Environment* entry_env = f.entry_env;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    do {
        {
            uint32_t sta_name_idx = read_u32(code, pc + 1);
            pc += 5;
            {
                const auto& entry = lookup_cache_data[sta_name_idx];
                if (entry.slot() && !entry.obj_shape() && entry.writable &&
                    entry.shadow_epoch == Environment::binding_shadow_epoch()) {
                    if (acc.is_object() || acc.is_function() || acc.is_string() ||
                        acc.is_symbol() || acc.is_bigint()) {
                        Collector::write_barrier_env(entry.env);
                    }
                    *entry.slot() = acc;
                    break;
                }
            }
            const std::string* key = chunk.names[sta_name_idx];
            const std::string& name = *key;
            if (frame_is_in_tdz_interned(f, key)) {
                ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                CHECK_EXC();
                break;
            }
            Environment* env = nullptr;
            if (*key != "this") {
                for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                    if (e->has_own_binding_interned(key)) { env = e; break; }
                }
            }
            CHECK_EXC();
            if (!env) {
                if (ctx.is_strict_mode()) {
                    ctx.throw_reference_error(name + " is not defined");
                    CHECK_EXC();
                    break;
                }
                Object* global = ctx.get_global_object();
                if (global) global->set_property(name, acc);
                break;
            }
            if (env->get_type() == Environment::Type::Object && env->get_binding_object()) {
                Object* bobj = env->get_binding_object();
                if (!bobj->has_own_property(name) && ctx.is_strict_mode()) {
                    ctx.throw_reference_error(name + " is not defined");
                    CHECK_EXC();
                    break;
                }
                bool ok = bobj->set_property(name, acc);
                if (!ok && (ctx.is_strict_mode() || env->is_const_binding(name))) {
                    ctx.throw_type_error("Assignment to constant variable.");
                } else if (ok) {
                    cache_store_binding(f, env, name, sta_name_idx);
                }
            } else {
                bool ok = env->set_binding(name, acc);
                if (!ok && (ctx.is_strict_mode() || env->is_const_binding(name))) {
                    ctx.throw_type_error("Assignment to constant variable.");
                } else if (ok) {
                    cache_store_binding(f, env, name, sta_name_idx);
                }
            }
            CHECK_EXC();
            break;
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// GetIdentifierReference, kept. The write below belongs to the binding that
// answered here, not to whatever the right side may have introduced since --
// a direct eval in there can declare a nearer one.
QUANTA_HANDLER Value h_gen_ResolveBindingEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const std::string* key = chunk.names[read_u16(code, pc + 1)];
    uint8_t slot = code[pc + 3];
    pc += 4;
    {
        Environment* env = nullptr;
        if (*key != "this") {
            for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                if (e->has_own_binding_interned(key)) { env = e; break; }
            }
        }
        f.resolved_envs[slot] = env;
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaResolvedEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t slot = code[pc + 1];
    const std::string& name = chunk.name_at(read_u16(code, pc + 2));
    pc += 4;
    do {
        Environment* env = f.resolved_envs[slot];
        if (!env) {
            ctx.throw_reference_error(name + " is not defined");
            break;
        }
        if (env->binding_in_tdz(name)) {
            ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
            break;
        }
        acc = env->get_binding(name);
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaResolvedEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t slot = code[pc + 1];
    const std::string& name = chunk.name_at(read_u16(code, pc + 2));
    pc += 4;
    do {
        Environment* env = f.resolved_envs[slot];
        if (!env) {
            // Unresolvable when the reference was made, and that verdict stands
            // even if the right side has since created the binding.
            if (ctx.is_strict_mode()) {
                ctx.throw_reference_error(name + " is not defined");
                break;
            }
            if (Object* global = ctx.get_global_object()) global->set_property(name, acc);
            break;
        }
        if (env->binding_in_tdz(name)) {
            ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
            break;
        }
        if (env->get_type() == Environment::Type::Object && env->get_binding_object()) {
            Object* bobj = env->get_binding_object();
            if (!bobj->has_own_property(name) && ctx.is_strict_mode()) {
                ctx.throw_reference_error(name + " is not defined");
                break;
            }
            if (!bobj->set_property(name, acc) &&
                (ctx.is_strict_mode() || env->is_const_binding(name))) {
                ctx.throw_type_error("Assignment to constant variable.");
            }
            break;
        }
        if (!env->set_binding(name, acc) &&
            (ctx.is_strict_mode() || env->is_const_binding(name))) {
            ctx.throw_type_error("Assignment to constant variable.");
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetDirectEval(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    ctx.set_direct_eval_call(code[pc + 1] != 0);
    pc += 2;
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_EnterParamEval(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const uint8_t flags = code[pc + 1];
    pc += 2;
    if (flags & 1) {
        std::unordered_set<std::string> pn;
        if (chunk.env) for (const auto& p : chunk.env->env_params) pn.insert(p);
        ctx.set_eval_param_names(std::move(pn));
        ctx.set_eval_arguments_conflict((flags & 2) != 0);
        ctx.set_in_param_eval(true);
    } else {
        ctx.set_in_param_eval(false);
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CheckLookupResolvable(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const std::string& name = chunk.name_at(read_u16(code, pc));
                pc += 2;
                bool found = false;
                if (name != "this") {
                    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                        if (e->has_own_binding(name)) { found = true; break; }
                    }
                }
                if (!found) {
                    Environment* lex = frame_lexical_env(f);
                    found = lex && lex->has_binding(name);
                }
                acc = Value(found);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// A name the chunk has already resolved reads and writes through a cached
// binding address: one load, or one store plus a barrier. The generated
// handlers reach that in a few instructions but pay a fixed prologue first
// (five frame fields plus the instr_pc store an exception would need), which
// is most of the cost once the cache is warm. A script's top-level let/const
// is reached this way on every access, so the warm path gets a handler of its
// own and everything else tail-calls the generated one unchanged.
// A global's lookup entry whose descriptor epoch has moved (some descriptor was defined somewhere since it was learned): checked again the way a lookup
// would find the name -- the binding is still a plain data property in the same place -- and given the current epoch, instead of being resolved from the
// scope chain again. True when the entry is good again.
bool revalidate_entry(const std::string& name, BytecodeChunk::LookupCacheEntry& e) {
    if (e.shadow_epoch != Environment::binding_shadow_epoch() || !e.env) return false;
    if (e.obj_shape()) {
        uint32_t slot = 0;
        bool writable = false;
        Object* bo = e.env->get_binding_object();
        if (!bo || bo->get_shape() != e.obj_shape() || !e.env->cacheable_object_binding(name, slot, &writable) || slot != e.obj_slot_index) return false;
    } else if (e.dict_desc()) {
        bool writable = false;
        const PropertyDescriptor* dd = e.env->cacheable_object_dictionary_binding(name, &writable);
        if (!dd || !dd->is_data_descriptor()) return false;
        e.dict_ = dd;
    } else {
        return false;
    }
    e.descriptor_epoch = Object::descriptor_epoch();
    return true;
}
bool revalidate_global_entry(Frame& f, uint32_t idx) {
    const BytecodeChunk& chunk = *f.chunk;
    if (idx >= chunk.names.size()) return false;
    return revalidate_entry(*chunk.names[idx], f.lookup_cache_data[idx]);
}
// A frame's entry for a name of the global object, made again for a unit that found it empty or from before the last change of the bindings (every eval that
// declares something retires them all). Only where nothing has to run to know the answer: no `with` on the way and no binding of the name closer than the global
// object's. False leaves the lookup to the interpreter.
// refill_global_entry's entry for the global object's environment `env`, once the walk has found nothing closer.
static bool fill_global_entry(Frame& f, uint32_t idx, Environment* env) {
    const BytecodeChunk& chunk = *f.chunk;
    const std::string* key = chunk.names[idx];
    uint32_t slot = 0;
    bool writable = false;
    BytecodeChunk::LookupCacheEntry made;
    if (env->cacheable_object_binding(*key, slot, &writable)) {
        made = BytecodeChunk::LookupCacheEntry::make_shape(env, env->get_binding_object()->get_shape(), Object::descriptor_epoch(), slot, writable, Environment::binding_shadow_epoch());
    } else if (const PropertyDescriptor* dd = env->cacheable_object_dictionary_binding(*key, &writable)) {
        made = BytecodeChunk::LookupCacheEntry::make_dict(env, dd, Object::descriptor_epoch(), writable, Environment::binding_shadow_epoch());
    } else {
        return false;
    }
    env->mark_referenced();
    f.lookup_cache_data[idx] = made;
    if (chunk.uses_lookup_cache) chunk.lookup_cache.data()[idx] = made;
    return true;
}

bool refill_global_entry(Frame& f, uint32_t idx) {
    const BytecodeChunk& chunk = *f.chunk;
    if (idx >= chunk.names.size() || idx >= chunk.lookup_cache.size() || !f.lookup_cache_data) return false;
    const std::string* key = chunk.names[idx];
    if (frame_is_in_tdz_interned(f, key)) return false;
    for (Environment* env = frame_lexical_env(f); env; env = env->get_outer()) {
        if (env->is_with_environment()) return false;
        if (env->get_type() != Environment::Type::Object) {
            if (env->has_own_binding_interned(key)) return false;
            continue;
        }
        if (env->get_outer()) return false;
        return fill_global_entry(f, idx, env);
    }
    return false;
}

// The same for any name a unit reads: a captured binding of a scope that outlives the frame is kept by its slot's address, under the rule Op::LdaLookup keeps
// (found at or beyond the frame's entry environment, not at it in a function, not in a scope built anew per call); anything else is the global object's.
// QUANTA_LOOKUP_HINTS=0: a closure's empty name cache is filled by asking every scope out from the frame, as before.
static bool config_lookup_hints() {
    static const bool on = [] { const char* e = std::getenv("QUANTA_LOOKUP_HINTS"); return !(e && e[0] == '0'); }();
    return on;
}
static bool config_entry_turn() {
    static const bool on = [] { const char* e = std::getenv("QUANTA_ENTRY_TURN"); return !(e && e[0] == '0'); }();
    return on;
}
bool refill_binding_entry(Frame& f, uint32_t idx) {
    const BytecodeChunk& chunk = *f.chunk;
    if (idx >= chunk.names.size() || idx >= chunk.lookup_cache.size() || !f.lookup_cache_data) return false;
    const std::string* key = chunk.names[idx];
    bool beyond_frame = false;
    // Where this name was found the last time, while no binding has been shadowed since: looked at there first. The scopes passed on the way are the
    // ones the last walk passed (a closure's chain is laid out by its code), and their inline entries are asked all the same.
    Environment* hinted = nullptr;
    Value* hinted_slot = nullptr;
    bool hinted_writable = false, hinted_beyond = false;
    if (chunk.ic_feedback && idx < chunk.ic_feedback->lookup_hints.size() && config_lookup_hints()) {
        const uint64_t h = chunk.ic_feedback->lookup_hints[idx];
        if (h && static_cast<uint32_t>(h >> 32) == Environment::binding_shadow_epoch()) {
            const uint32_t hops = static_cast<uint32_t>(h >> 16) & 0xFFFF, at = static_cast<uint32_t>(h & 0xFFFF) - 1;
            const bool global = (h & 0xFFFF) == 0xFFFF;
            Environment* env = frame_lexical_env(f);
            bool beyond = false;
            for (uint32_t k = 0; env; k++, env = env->get_outer()) {
                if (env == f.entry_env) beyond = true;
                if (env->is_with_environment()) { env = nullptr; break; }
                if (k == hops) break;
                if (env->get_type() == Environment::Type::Object || env->binds_inline(key)) { env = nullptr; break; }
            }
            // (Last time no scope on the way had the name, and it was the global object's.)
            if (global) {
                if (env && env->get_type() == Environment::Type::Object && !env->get_outer()) return fill_global_entry(f, idx, env);
                env = nullptr;
            }
            if (env && env->get_type() == Environment::Type::Object) env = nullptr;
            if (env) {
                bool bound = false, writable = false;
                Value* slot = env->stable_binding_slot_at(at, key, bound, writable);
                if (slot) { hinted = env; hinted_slot = slot; hinted_writable = writable; hinted_beyond = beyond; }
            }
        }
    }
    uint32_t hops = 0;
    for (Environment* env = hinted ? hinted : frame_lexical_env(f); env; env = env->get_outer(), hops++) {
        if (hinted) beyond_frame = hinted_beyond;
        else if (env == f.entry_env) beyond_frame = true;
        if (env->is_with_environment()) return false;
        if (env->get_type() == Environment::Type::Object) {
            // (No scope on the way binds the name, in its dead zone or not: the global object's entry, as refill_global_entry would make it after walking again.)
            if (!hinted && config_lookup_hints() && !env->get_outer() && hops < 0xFFFF && fill_global_entry(f, idx, env)) {
                auto& hints = const_cast<BytecodeChunk&>(chunk).ensure_ic_feedback().lookup_hints;
                if (hints.size() < chunk.names.size()) hints.resize(chunk.names.size(), 0);
                hints[idx] = (static_cast<uint64_t>(Environment::binding_shadow_epoch()) << 32) | (static_cast<uint64_t>(hops) << 16) | 0xFFFFu;
                return true;
            }
            break;
        }
        bool bound = false, writable = false;
        Value* slot = hinted ? hinted_slot : env->stable_binding_slot_interned(key, bound, writable);
        if (hinted) { bound = true; writable = hinted_writable; }
        else if (!bound) continue;
        // (A binding of the closure's own scope read by a frame that still has the chunk's shared cache: the chunk turns to a cache per closure
        // below, as for a scope further out, rather than refusing the entry, and the name being looked up again, at every read.)
        const bool entry_shared = env == f.entry_env && !entry_env_cacheable(f) && config_entry_turn() && chunk.shared_lookups && f.owner &&
                                  f.entry_env == f.owner->get_closure_environment() && f.lookup_cache_data == chunk.lookup_cache.data();
        if (!slot || !beyond_frame || (env == f.entry_env && !entry_env_cacheable(f) && !entry_shared) || env->is_per_call_scope()) return false;
        if (!hinted && config_lookup_hints() && hops < 0xFFFF) {
            const int32_t at = env->binding_entry_index(slot);
            if (at >= 0 && at < 0xFFFF) {
                auto& hints = const_cast<BytecodeChunk&>(chunk).ensure_ic_feedback().lookup_hints;
                if (hints.size() < chunk.names.size()) hints.resize(chunk.names.size(), 0);
                hints[idx] = (static_cast<uint64_t>(Environment::binding_shadow_epoch()) << 32) | (static_cast<uint64_t>(hops) << 16) | static_cast<uint64_t>(at + 1);
            }
        }
        if (shared_slot_refused(chunk, f.lookup_cache_data)) {
            // A frame that was given the chunk's own cache before the chunk turned to a cache per closure (a call that was set up from what it read
            // earlier): it takes its closure's from here on, or this lookup is refused and made again at every read.
            if (!f.owner || f.owner->get_executable().get() == nullptr || f.owner->get_executable()->bytecode_chunk.get() != &chunk) return false;
            PrivateFeedback* unused_private = nullptr;
            inline_instance_caches(chunk, f.owner, f.lookup_cache_data, unused_private);
            if (f.lookup_cache_data == chunk.lookup_cache.data()) return false;
        } else if (entry_shared) {
            return false;
        }
        env->mark_referenced();
        f.lookup_cache_data[idx] = BytecodeChunk::LookupCacheEntry::make_slot(env, slot, writable, Environment::binding_shadow_epoch());
        return true;
    }
    return refill_global_entry(f, idx);
}

template <bool Fused>
QUANTA_HANDLER Value h_LdaLookupFast(HANDLER_PARAMS) {
    const auto& entry = f.lookup_cache_data[read_u16(code, pc + 1)];
    if (entry.shadow_epoch != Environment::binding_shadow_epoch()) {
        // fall through to the general path, which re-resolves and re-caches
    } else if (entry.dict_desc()) {
        Object* bo = entry.env->get_binding_object();
        if (LIKELY(bo && !bo->get_shape() && entry.descriptor_epoch == Object::descriptor_epoch() &&
                   entry.dict_desc()->is_data_descriptor())) {
            acc = entry.dict_desc()->get_value();
            FUSED_TAIL(3);
        }
    } else if (LIKELY(entry.obj_shape())) {
        // A name bound on the global object, which is where a script's `var`
        // and its function declarations live -- so calling a top-level
        // function reaches its callee through here on every call.
        Object* bo = entry.env->get_binding_object();
        if (LIKELY(bo && bo->get_shape() == entry.obj_shape() &&
                   entry.descriptor_epoch == Object::descriptor_epoch())) {
            if (const Value* s = bo->get_shape_slot_unchecked(entry.obj_slot_index)) {
                acc = *s;
                FUSED_TAIL(3);
            }
        }
    } else if (LIKELY(entry.slot())) {
        acc = *entry.slot();
        FUSED_TAIL(3);
    }
    if (entry.shadow_epoch == Environment::binding_shadow_epoch() && (entry.obj_shape() || entry.dict_desc()) &&
        entry.descriptor_epoch != Object::descriptor_epoch() && revalidate_global_entry(f, read_u16(code, pc + 1))) {
        [[clang::musttail]] return h_LdaLookupFast<Fused>(f, pc, acc, regs, code);
    }
    // A closure of a chunk that keeps a cache per closure starts with an empty one: a name that resolved to the global object for another closure of the chunk
    // (the scope chain's shape is the same for all of them) is taken from the chunk's shared entry instead of being looked for again.
    if (UNLIKELY(f.chunk->uses_lookup_cache) && !f.chunk->dynamic_scope && entry.shadow_epoch != Environment::binding_shadow_epoch()) {
        const auto& shared = f.chunk->lookup_cache.data()[read_u16(code, pc + 1)];
        if (shared.shadow_epoch == Environment::binding_shadow_epoch() && (shared.dict_desc() || shared.obj_shape())) {
            const_cast<BytecodeChunk::LookupCacheEntry&>(entry) = shared;
            [[clang::musttail]] return h_LdaLookupFast<Fused>(f, pc, acc, regs, code);
        }
    }
    [[clang::musttail]] return h_gen_LdaLookup(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_StaLookupFast(HANDLER_PARAMS) {
    const auto& entry = f.lookup_cache_data[read_u16(code, pc + 1)];
    if (LIKELY(entry.slot() && !entry.obj_shape() && entry.writable &&
               entry.shadow_epoch == Environment::binding_shadow_epoch())) {
        if (acc.is_object() || acc.is_function() || acc.is_string() ||
            acc.is_symbol() || acc.is_bigint()) {
            Collector::write_barrier_env(entry.env);
        }
        *entry.slot() = acc;
        pc += 3;
        DISPATCH();
    }
    if ((entry.obj_shape() || entry.dict_desc()) && entry.writable &&
        entry.shadow_epoch == Environment::binding_shadow_epoch() &&
        store_via_object_entry(entry, acc)) {
        pc += 3;
        DISPATCH();
    }
    // (As LdaLookup's: a closure's empty cache takes the chunk's shared entry for a global.)
    if (UNLIKELY(f.chunk->uses_lookup_cache) && !f.chunk->dynamic_scope && entry.shadow_epoch != Environment::binding_shadow_epoch()) {
        const auto& shared = f.chunk->lookup_cache.data()[read_u16(code, pc + 1)];
        if (shared.shadow_epoch == Environment::binding_shadow_epoch() && (shared.dict_desc() || shared.obj_shape()) && shared.writable) {
            const_cast<BytecodeChunk::LookupCacheEntry&>(entry) = shared;
            [[clang::musttail]] return h_StaLookupFast(f, pc, acc, regs, code);
        }
    }
    [[clang::musttail]] return h_gen_StaLookup(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_StaLookupChecked(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t resolved_reg = code[pc];
                const uint16_t name_idx = read_u16(code, pc + 1);
                const std::string& name = chunk.name_at(name_idx);
                pc += 3;
                if (!regs[resolved_reg].to_boolean()) {
                    // Unresolvable BEFORE the RHS ran -- honor that verdict
                    // even if the RHS just created the binding (e.g.
                    // `x = (this.x = 1)`): PutValue resolves before GetValue
                    // of the RHS, spec 13.15.2 step 1-4.
                    if (ctx.is_strict_mode()) {
                        ctx.throw_reference_error(name + " is not defined");
                        CHECK_EXC();
                        break;
                    }
                    Object* global = ctx.get_global_object();
                    if (global) global->set_property(name, acc);
                    break;
                }
                if (frame_is_in_tdz(f, name)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                // Same as Context::find_binding_env, but starting from
                // frame_lexical_env(f) instead of ctx's own field.
                Environment* env = nullptr;
                if (name != "this") {
                    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                        if (e->has_own_binding(name)) { env = e; break; }
                    }
                }
                CHECK_EXC();
                if (env) {
                    bool ok = env->set_binding(name, acc);
                    if (!ok && (ctx.is_strict_mode() || env->is_const_binding(name))) {
                        ctx.throw_type_error("Assignment to constant variable.");
                    } else if (ok) {
                        cache_store_binding(f, env, name, name_idx);
                    }
                } else if (Environment* lex = frame_lexical_env(f); lex && lex->has_binding(name)) {
                    // Object environment record (global/with) path.
                    lex->set_binding(name, acc);
                } else {
                    // Resolvable before the RHS ran, but the RHS deleted the
                    // binding (e.g. `x = (delete global.x, 2)`) --
                    // SetMutableBinding's own HasBinding check now fails.
                    if (ctx.is_strict_mode()) {
                        ctx.throw_reference_error(name + " is not defined");
                        CHECK_EXC();
                        break;
                    }
                    Object* global = ctx.get_global_object();
                    if (global) global->set_property(name, acc);
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// The two halves of a plain assignment to a name that is not a local -- the
// check that it resolves, made before the right side runs, and the store after
// it -- each walked the environment chain by name and hashed the name at every
// step. Once a store has resolved a binding beyond the frame the chunk holds
// its address (cache_store_binding), and then neither half has anything left to
// find: the check is "is there a live cache entry" and the store is one write
// through it, the same entry StaLookup's own fast path uses.
QUANTA_HANDLER Value h_CheckLookupResolvableFast(HANDLER_PARAMS) {
    const auto& entry = f.lookup_cache_data[read_u16(code, pc + 1)];
    if (LIKELY(entry.slot() && !entry.obj_shape() &&
               entry.shadow_epoch == Environment::binding_shadow_epoch())) {
        acc = Value(true);
        pc += 3;
        DISPATCH();
    }
    if (entry.obj_shape() && entry.shadow_epoch == Environment::binding_shadow_epoch()) {
        Object* bo = entry.env->get_binding_object();
        if (bo && bo->get_shape() == entry.obj_shape() &&
            entry.descriptor_epoch == Object::descriptor_epoch() &&
            bo->get_shape_slot_unchecked(entry.obj_slot_index)) {
            acc = Value(true);
            pc += 3;
            DISPATCH();
        }
    }
    [[clang::musttail]] return h_gen_CheckLookupResolvable(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_StaLookupCheckedFast(HANDLER_PARAMS) {
    const Value& resolved = regs[code[pc + 1]];
    const auto& entry = f.lookup_cache_data[read_u16(code, pc + 2)];
    if (LIKELY(resolved.is_boolean() && resolved.as_boolean() &&
               entry.slot() && !entry.obj_shape() && entry.writable &&
               entry.shadow_epoch == Environment::binding_shadow_epoch())) {
        if (acc.is_object() || acc.is_function() || acc.is_string() ||
            acc.is_symbol() || acc.is_bigint()) {
            Collector::write_barrier_env(entry.env);
        }
        *entry.slot() = acc;
        pc += 4;
        DISPATCH();
    }
    if (resolved.is_boolean() && resolved.as_boolean() && (entry.obj_shape() || entry.dict_desc()) && entry.writable &&
        entry.shadow_epoch == Environment::binding_shadow_epoch() &&
        store_via_object_entry(entry, acc)) {
        pc += 4;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_StaLookupChecked(f, pc, acc, regs, code);
}

// The read, write and hop-walking forms of an environment slot, for the case a
// slot the compiler predicted is there, initialised, and (for a write) mutable.
// A hole, a const, a slot that is not where it was predicted and every exception
// go to the generated handler, which redoes the whole thing from the start. The
// generated ones pay a prologue and the instr_pc store for a path that cannot
// throw, which was most of what a read of a captured variable cost.
QUANTA_HANDLER Value h_gen_LdaEnvSlotAt(HANDLER_PARAMS);
QUANTA_HANDLER Value h_gen_StaEnvSlot(HANDLER_PARAMS);
QUANTA_HANDLER Value h_gen_StaEnvSlotAt(HANDLER_PARAMS);

QUANTA_HANDLER Value h_LdaEnvSlotAtFast(HANDLER_PARAMS) {
    Environment* env = frame_lexical_env(f);
    for (uint8_t h = code[pc + 1]; h > 0 && env; h--) env = env->get_outer();
    if (LIKELY(env != nullptr)) {
        if (auto* e = env->inline_slot_interned(code[pc + 2], f.chunk->names[read_u16(code, pc + 3)])) {
            if (LIKELY(e->slot.initialized)) {
                acc = e->slot.value;
                pc += 5;
                DISPATCH();
            }
        }
    }
    [[clang::musttail]] return h_gen_LdaEnvSlotAt(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_StaEnvSlotFast(HANDLER_PARAMS) {
    if (Environment* env = frame_lexical_env(f)) {
        if (auto* e = env->inline_slot_interned(code[pc + 1], f.chunk->names[read_u16(code, pc + 2)])) {
            if (LIKELY(e->slot.initialized && e->slot.mutable_flag)) {
                Collector::write_barrier_env_for(env, acc);
                e->slot.value = acc;
                pc += 4;
                DISPATCH();
            }
        }
    }
    [[clang::musttail]] return h_gen_StaEnvSlot(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_StaEnvSlotAtFast(HANDLER_PARAMS) {
    Environment* env = frame_lexical_env(f);
    for (uint8_t h = code[pc + 1]; h > 0 && env; h--) env = env->get_outer();
    if (LIKELY(env != nullptr)) {
        if (auto* e = env->inline_slot_interned(code[pc + 2], f.chunk->names[read_u16(code, pc + 3)])) {
            if (LIKELY(e->slot.initialized && e->slot.mutable_flag)) {
                Collector::write_barrier_env_for(env, acc);
                e->slot.value = acc;
                pc += 5;
                DISPATCH();
            }
        }
    }
    [[clang::musttail]] return h_gen_StaEnvSlotAt(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_LdaEnv(HANDLER_PARAMS);

// Only the read that the declarative chain answers outright. `this` is not in
// any environment, an object environment on the way has to be asked in the
// order the full handler asks it, and a hole has to be reported -- all three
// tail-call below.
template <bool Fused>
QUANTA_HANDLER Value h_LdaEnvFast(HANDLER_PARAMS) {
    static const std::string* kThis = Shape::intern("this");
    const std::string* key = f.chunk->names[read_u16(code, pc + 1)];
    if (LIKELY(key != kThis)) {
        if (Environment* env = frame_lexical_env(f)) {
            Value out;
            if (LIKELY(env->try_read_declarative_chain(key, out))) {
                acc = out;
                FUSED_TAIL(3);
            }
        }
    }
    [[clang::musttail]] return h_gen_LdaEnv(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_LdaEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const std::string* key = chunk.names[read_u16(code, pc)];
                const std::string& name = *key;
                pc += 2;
                // `this` is not in any environment; it is answered from the
                // frame, so it keeps the general path.
                if (name != "this") {
                    // One walk for both questions. The value comes from the
                    // first environment that binds the name; whether it can be
                    // read at all comes from the first DECLARATIVE one, which
                    // may be further out -- so an object environment's answer
                    // is held and the walk goes on.
                    Value object_value;
                    bool from_object = false;
                    int r = Environment::kNotBound;
                    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                        r = e->env_read_step_interned(key, acc, &ctx);
                        CHECK_EXC();
                        if (r == Environment::kObjectValue) {
                            if (!from_object) { from_object = true; object_value = acc; }
                            r = Environment::kNotBound;
                            continue;
                        }
                        if (r != Environment::kNotBound) break;
                    }
                    if (r == Environment::kTdz) {
                        ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    } else if (from_object) {
                        acc = object_value;
                    } else if (r == Environment::kNotBound) {
                        ctx.throw_reference_error(name + " is not defined");
                    }
                    CHECK_EXC();
                    break;
                }
                if (frame_is_in_tdz(f, name)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                // `is_local` doesn't mean the scope is still active --
                // "not found" here is the same as never-declared.
                Environment* env = nullptr;
                for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                    if (e->has_own_binding(name)) { env = e; break; }
                }
                if (env) {
                    acc = env->get_binding_direct(name, &ctx);
                } else {
                    ctx.throw_reference_error(name + " is not defined");
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    FUSED_EPILOGUE(Op::LdaEnvStar, 3);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const std::string* key = chunk.names[read_u16(code, pc)];
                const std::string& name = *key;
                pc += 2;
                if (frame_is_in_tdz_interned(f, key)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                Environment* env = nullptr;
                if (*key != "this") {
                    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
                        if (e->has_own_binding_interned(key)) { env = e; break; }
                    }
                }
                if (env) {
                    if (!env->set_binding_direct_interned(key, acc, &ctx) &&
                        (ctx.is_strict_mode() || env->is_const_binding(name))) {
                        ctx.throw_type_error("Assignment to constant variable.");
                        CHECK_EXC();
                    }
                } else {
                    ctx.throw_reference_error(name + " is not defined");
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaEnvInit(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                const std::string* key = chunk.names[read_u16(code, pc)];
                pc += 2;
                frame_lexical_env(f)->initialize_binding_interned(key, acc);  // current environment, no chain walk
                break;
            }

            // Guarded direct-slot variants (see BytecodeCompiler.h's
            // EnvSlotInfo and Environment::inline_slot for why the
            // predicted slot needs re-validation). On a guard miss these
            // fall through to IDENTICAL code to LdaEnv/StaEnv/StaEnvInit --
            // a miss only costs the fast path, never correctness.
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaEnvSlot(HANDLER_PARAMS);

// Only the read that lands in the frame environment's own slot at the index
// the compiler assigned. A TDZ hole, a name that is not there and the chain
// walk behind it all tail-call the generated handler, so the common read
// stops paying its prologue.
template <bool Fused>
QUANTA_HANDLER Value h_LdaEnvSlotFast(HANDLER_PARAMS) {
    const uint8_t slot = code[pc + 1];
    const std::string* key = f.chunk->names[read_u16(code, pc + 2)];
    if (Environment* env = frame_lexical_env(f)) {
        if (auto* e = env->inline_slot_interned(slot, key)) {
            if (LIKELY(e->slot.initialized)) {
                acc = e->slot.value;
                FUSED_TAIL(4);
            }
        }
    }
    [[clang::musttail]] return h_gen_LdaEnvSlot(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_LdaEnvSlot(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t slot = code[pc];
                pc += 1;
                const std::string* key = chunk.names[read_u16(code, pc)];
                const std::string& name = *key;
                pc += 2;
                Environment* diag_start = frame_lexical_env(f);
                if (auto* e = diag_start->inline_slot_interned(slot, key)) {
                    if (!e->slot.initialized) {
                        ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                        CHECK_EXC();
                        break;
                    }
                    acc = e->slot.value;
                    break;
                }
                if (frame_is_in_tdz_interned(f, key)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                // Same as Context::find_binding_env_interned, but starting
                // from frame_lexical_env(f) instead of ctx's own field --
                // that Context method can't be redirected without
                // duplicating its loop with an explicit start point.
                Environment* env = nullptr;
                if (*key != "this") {
                    for (Environment* e = diag_start; e; e = e->get_outer()) {
                        if (e->has_own_binding_interned(key)) { env = e; break; }
                    }
                }
                if (env) {
                    acc = env->get_binding_direct_interned(key, &ctx);
                } else {
                    ctx.throw_reference_error(name + " is not defined");
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    FUSED_EPILOGUE(Op::LdaEnvSlotStar, 4);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaEnvSlot(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t slot = code[pc];
                pc += 1;
                const std::string* key = chunk.names[read_u16(code, pc)];
                const std::string& name = *key;
                pc += 2;
                Environment* diag_start = frame_lexical_env(f);
                if (auto* e = diag_start->inline_slot_interned(slot, key)) {
                    // The slot is a shortcut past the chain walk, not past the
                    // checks: the matching load asks this too, and a write to a
                    // binding still in its own initialiser has to raise.
                    if (!e->slot.initialized) {
                        ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                        CHECK_EXC();
                        break;
                    }
                    // The refusal used to be spelled as a silent skip, so a
                    // const write here vanished instead of raising.
                    if (!e->slot.mutable_flag) {
                        if (ctx.is_strict_mode() || e->slot.const_binding) {
                            ctx.throw_type_error("Assignment to constant variable.");
                            CHECK_EXC();
                        }
                        break;
                    }
                    Collector::write_barrier_env_for(diag_start, acc);
                    e->slot.value = acc;
                    break;
                }
                if (frame_is_in_tdz_interned(f, key)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                // Same as Context::find_binding_env_interned, but starting
                // from frame_lexical_env(f) instead of ctx's own field.
                Environment* env = nullptr;
                if (*key != "this") {
                    for (Environment* e = diag_start; e; e = e->get_outer()) {
                        if (e->has_own_binding_interned(key)) { env = e; break; }
                    }
                }
                if (env) {
                    if (!env->set_binding_direct_interned(key, acc, &ctx) &&
                        (ctx.is_strict_mode() || env->is_const_binding(name))) {
                        ctx.throw_type_error("Assignment to constant variable.");
                        CHECK_EXC();
                    }
                } else {
                    ctx.throw_reference_error(name + " is not defined");
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaEnvSlotInit(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t slot = code[pc];
                pc += 1;
                const std::string* key = chunk.names[read_u16(code, pc)];
                pc += 2;
                if (auto* e = frame_lexical_env(f)->inline_slot_interned(slot, key)) {
                    // Skipping the name lookup is the point of this path; the
                    // barrier initialize_binding runs below is not optional
                    // with it. An environment already traced by an open major
                    // is never revisited on its own, so a declaration storing
                    // a fresh cell here would leave it unmarked and swept
                    // while the binding still points at it.
                    Collector::write_barrier_env_for(frame_lexical_env(f), acc);
                    e->slot.value = acc;
                    e->slot.initialized = true;
                    break;
                }
                frame_lexical_env(f)->initialize_binding_interned(key, acc);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// LdaEnvSlot's exact-depth guarantee, carried one further: the compiler has
// proven the binding lives a fixed, known number of Environments out from the
// one active here (see BytecodeCompiler::emit_read_local), so that many
// get_outer() calls -- plain pointer follows, not a name comparison at each
// one the way the chain walk below pays -- land on the declaring Environment
// directly. Still re-checked by name before being trusted, the same
// not-yet-fully-installed-in-that-slot guard LdaEnvSlot itself relies on
// (see EnvSlotInfo's doc comment): a wrong hop count only costs the miss
// path, never a wrong answer.
QUANTA_HANDLER Value h_gen_LdaEnvSlotAt(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t hops = code[pc];
                uint8_t slot = code[pc + 1];
                pc += 2;
                const std::string* key = chunk.names[read_u16(code, pc)];
                const std::string& name = *key;
                pc += 2;
                Environment* diag_start = frame_lexical_env(f);
                Environment* env = diag_start;
                for (uint8_t h = 0; h < hops && env; h++) env = env->get_outer();
                if (env) {
                    if (auto* e = env->inline_slot_interned(slot, key)) {
                        if (!e->slot.initialized) {
                            ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                            CHECK_EXC();
                            break;
                        }
                        acc = e->slot.value;
                        break;
                    }
                }
                // Miss: the same general chain walk LdaEnv itself does, from
                // the innermost Environment rather than trusting the hop
                // count any further -- see its own copy of this loop for why
                // an object environment's answer is held while the walk
                // continues.
                Value object_value;
                bool from_object = false;
                int r = Environment::kNotBound;
                for (Environment* e = diag_start; e; e = e->get_outer()) {
                    r = e->env_read_step_interned(key, acc, &ctx);
                    CHECK_EXC();
                    if (r == Environment::kObjectValue) {
                        if (!from_object) { from_object = true; object_value = acc; }
                        r = Environment::kNotBound;
                        continue;
                    }
                    if (r != Environment::kNotBound) break;
                }
                if (r == Environment::kTdz) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                } else if (from_object) {
                    acc = object_value;
                } else if (r == Environment::kNotBound) {
                    ctx.throw_reference_error(name + " is not defined");
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaEnvSlotAt(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t hops = code[pc];
                uint8_t slot = code[pc + 1];
                pc += 2;
                const std::string* key = chunk.names[read_u16(code, pc)];
                const std::string& name = *key;
                pc += 2;
                Environment* diag_start = frame_lexical_env(f);
                Environment* env = diag_start;
                for (uint8_t h = 0; h < hops && env; h++) env = env->get_outer();
                if (env) {
                    if (auto* e = env->inline_slot_interned(slot, key)) {
                        if (!e->slot.initialized) {
                            ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                            CHECK_EXC();
                            break;
                        }
                        if (!e->slot.mutable_flag) {
                            if (ctx.is_strict_mode() || e->slot.const_binding) {
                                ctx.throw_type_error("Assignment to constant variable.");
                                CHECK_EXC();
                            }
                            break;
                        }
                        Collector::write_barrier_env_for(env, acc);
                        e->slot.value = acc;
                        break;
                    }
                }
                // Miss: same general resolve-and-write LdaEnv/StaEnv rely on.
                if (frame_is_in_tdz_interned(f, key)) {
                    ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                    CHECK_EXC();
                    break;
                }
                Environment* found = nullptr;
                if (*key != "this") {
                    for (Environment* e = diag_start; e; e = e->get_outer()) {
                        if (e->has_own_binding_interned(key)) { found = e; break; }
                    }
                }
                if (found) {
                    if (!found->set_binding_direct_interned(key, acc, &ctx) &&
                        (ctx.is_strict_mode() || found->is_const_binding(name))) {
                        ctx.throw_type_error("Assignment to constant variable.");
                        CHECK_EXC();
                    }
                } else {
                    ctx.throw_reference_error(name + " is not defined");
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_BindEnvLocals(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const uint8_t split_scope = code[pc + 1];
    pc += 2;
    do {
                {
                Environment* params_env = frame_lexical_env(f);
                if (split_scope) {
                    frame_push_block_scope(f);
                    // The body's scope is its variable environment too, so a
                    // `var` or a hoisted function declaration lands there
                    // rather than beside the parameters.
                    frame_set_variable_env(f, frame_lexical_env(f));
                }
                Environment* env = frame_lexical_env(f);
                // Interned, not name-based: chunk.env->env_local_keys is already
                // populated (VM::run's own entry seeding fills it before any
                // bytecode -- this opcode included -- ever dispatches), so
                // reaching for the cached pointer here instead of the raw name
                // skips a Shape::intern() per local on every single call.
                if (chunk.env) for (size_t li = 0; li < chunk.env->env_locals.size(); li++) {
                    const auto& loc = chunk.env->env_locals[li];
                    const std::string* key = chunk.env->env_local_keys[li];
                    if (loc.is_lexical) {
                        env->create_uninitialized_binding_interned(key, !loc.is_const);
                        // The "Assignment to constant variable" checks ask for the const mark, not just the cleared mutable
                        // flag, and every "Assignment to constant variable" check gates on
                        // it -- without this they are all inert in sloppy mode for a binding
                        // the VM created.
                        if (loc.is_const) env->mark_const_binding(loc.name);
                    }
                    // Spec FDI: in the split scope a var that repeats a
                    // parameter's name starts from that parameter's value, not
                    // undefined -- the two are separate bindings from here on.
                    else if (split_scope && params_env->has_own_binding_interned(key)) {
                        env->create_binding_interned(key, params_env->get_binding_direct_interned(key), true);
                    }
                    else env->create_binding_interned(key, Value(), true);
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// The chunk's loop-env names, interned once. Unlike the parameter and local
// lists, this one is rebound on every iteration rather than once per call, so
// probing the intern pool per name here was the heaviest of the three.
const std::vector<const std::string*>& loop_env_keys_for(const BytecodeChunk& chunk, uint16_t idx) {
    auto& b = const_cast<BytecodeChunk::EnvBundle&>(*chunk.env);
    if (!b.loop_env_keys_ready) {
        b.loop_env_keys.resize(b.loop_envs.size());
        for (size_t li = 0; li < b.loop_envs.size(); li++) {
            auto& keys = b.loop_env_keys[li];
            keys.reserve(b.loop_envs[li].size());
            for (const auto& v : b.loop_envs[li]) keys.push_back(Shape::intern(v.name));
        }
        b.loop_env_keys_ready = true;
    }
    return b.loop_env_keys[idx];
}

// Binds a loop or block scope's variables into the environment just pushed for it, by index and
// with no lookups, when it has room and the names are distinct (the case for nearly every
// scope). `carried`, when given, holds the values a `for` header's variables take from the
// previous iteration. False means the caller binds them one by one.
static bool seed_scope_bindings(Environment* env, const std::vector<BytecodeChunk::LoopEnvVar>& vars,
                                const std::vector<const std::string*>& keys, const Value* carried) {
    if (!env->fresh_with_room(vars.size())) return false;
    for (size_t i = 0; i < keys.size(); i++)
        for (size_t j = i + 1; j < keys.size(); j++)
            if (keys[i] == keys[j]) return false;
    for (size_t i = 0; i < vars.size(); i++) {
        const auto& v = vars[i];
        Environment::BindingSlot slot = v.is_lexical ? Environment::BindingSlot{Value(), !v.is_const, false, false, true}
                                                     : Environment::BindingSlot{Value(), true, true, false};
        if (v.is_lexical && v.is_const) slot.const_binding = true;
        if (carried && v.copy_forward) { slot.value = carried[i]; slot.initialized = true; }
        env->seed_binding(i, keys[i], slot);
    }
    return true;
}

QUANTA_HANDLER Value h_gen_EnterLoopEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t idx = read_u16(code, pc);
                pc += 2;
                const auto& vars = chunk.env->loop_envs[idx];
                frame_push_block_scope(f, vars.size());
                Environment* env = frame_lexical_env(f);
                const auto& keys = loop_env_keys_for(chunk, idx);
                if (seed_scope_bindings(env, vars, keys, nullptr)) break;
                for (size_t i = 0; i < vars.size(); i++) {
                    const auto& v = vars[i];
                    if (v.is_lexical) {
                        env->create_uninitialized_binding_interned(keys[i], !v.is_const);
                        if (v.is_const) env->mark_const_binding(v.name);
                    }
                    else env->create_binding_interned(keys[i], Value(), true);
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_AdvanceLoopEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t idx = read_u16(code, pc);
                pc += 2;
                const auto& vars = chunk.env->loop_envs[idx];
                const auto& keys = loop_env_keys_for(chunk, idx);
                // A fresh environment per iteration is there for the closures that hold on to one (spec CreatePerIterationEnvironment). The loop's own
                // environment that nothing stored a pointer to -- no closure was made in this iteration, no eval, no inner scope that kept it -- cannot be told
                // from a copy of itself, so a loop that makes closures only now and then does not pay for one on the iterations where it makes none. Only
                // when every binding is carried forward: one that starts again uninitialized (a loop's own const or its per-iteration `of` variable) is
                // not the same binding the next iteration.
                {
                    Environment* current = frame_lexical_env(f);
                    if (current && current->provably_unreachable()) {
                        bool all_carried = true;
                        for (const auto& v : vars) all_carried &= v.copy_forward;
                        if (all_carried) break;
                    }
                }
                // On the stack for the usual few variables: a heap vector per iteration was
                // the dearest part of advancing a `for (let ...)` loop that makes closures.
                Value carried_small[8];
                std::vector<Value> carried_large;
                Value* carried_ptr = carried_small;
                if (vars.size() > 8) { carried_large.resize(vars.size()); carried_ptr = carried_large.data(); }
                Environment* old_env = frame_lexical_env(f);
                for (size_t i = 0; i < vars.size(); i++) {
                    if (vars[i].copy_forward) carried_ptr[i] = old_env->get_binding_direct_interned(keys[i], &ctx);
                }
                frame_pop_block_scope(f);
                frame_push_block_scope(f, vars.size());
                Environment* new_env = frame_lexical_env(f);
                if (seed_scope_bindings(new_env, vars, keys, carried_ptr)) break;
                for (size_t i = 0; i < vars.size(); i++) {
                    const auto& v = vars[i];
                    if (v.is_lexical) {
                        new_env->create_uninitialized_binding_interned(keys[i], !v.is_const);
                        if (v.is_const) new_env->mark_const_binding(v.name);
                    }
                    else new_env->create_binding_interned(keys[i], Value(), true);
                    if (v.copy_forward) new_env->initialize_binding_interned(keys[i], carried_ptr[i]);
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ExitLoopEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                frame_pop_block_scope(f);
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SaveEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Environment** env_saves = f.env_saves;
    uint8_t& env_save_top = f.env_save_top;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                env_saves[env_save_top++] = frame_lexical_env(f);
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_RestoreEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Environment** env_saves = f.env_saves;
    uint8_t& env_save_top = f.env_save_top;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                frame_set_lexical_env(f, env_saves[--env_save_top]);
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_PopEnvSave(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint8_t& env_save_top = f.env_save_top;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                env_save_top--;
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetIterator(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t next_fn_reg = code[pc];
                pc += 1;
                Value iterator, next_fn;
                if (!ForOfStatement::get_iterator(ctx, acc, iterator, next_fn)) {
                    CHECK_EXC();
                    break;
                }
                regs[next_fn_reg] = next_fn;
                acc = iterator;
                // (Not the index form of an array: the optimizing tier's loop over an array is not for this site.)
                if (!next_fn.is_finite_double()) note_odd_operand(chunk, instr_pc);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_IteratorNextOrJump(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t iter_reg = code[pc];
                uint8_t next_fn_reg = code[pc + 1];
                int16_t off = read_i16(code, pc + 2);
                pc += 4;
                bool done = false;
                Value value;
                // (A string in the index form is noted too: the optimizing tier walks a single-byte one by bytes, and an array by elements.)
                if (!regs[next_fn_reg].is_finite_double()) note_odd_operand(chunk, instr_pc);
                else if (regs[iter_reg].is_string() && !(chunk.odd_bits(instr_pc) & 2)) note_odd_operand(chunk, instr_pc, 2);
                if (!ForOfStatement::iterator_step(ctx, regs[iter_reg], regs[next_fn_reg], done, value)) {
                    CHECK_EXC();
                    break;
                }
                if (done) {
                    pc += off;
                } else {
                    acc = value;
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_IteratorClose(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t iter_reg = code[pc];
                uint8_t mode = code[pc + 1];
                pc += 2;
                if (mode == 0) {
                    ForOfStatement::iterator_close(ctx, regs[iter_reg], /*validate_result=*/true,
                                                    /*is_pending=*/false, Value());
                } else {
                    Value pending = acc;
                    ForOfStatement::iterator_close(ctx, regs[iter_reg], /*validate_result=*/false,
                                                    /*is_pending=*/true, pending);
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetAsyncIterator(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t next_fn_reg = code[pc + 1];
    uint8_t from_sync_reg = code[pc + 2];
    pc += 3;
    do {
        Value next_fn;
        bool from_sync = false;
        Value iterator = get_async_iterator(ctx, acc, next_fn, from_sync);
        // CHECK_EXC_TAIL redirects pc and puts the exception in acc, so
        // nothing below may run once one is pending.
        if (ctx.has_exception()) break;
        regs[next_fn_reg] = next_fn;
        regs[from_sync_reg] = Value(from_sync);
        acc = iterator;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_AsyncIteratorNextOrJump(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t iter_reg = code[pc + 1];
    uint8_t next_fn_reg = code[pc + 2];
    uint8_t from_sync_reg = code[pc + 3];
    int16_t off = read_i16(code, pc + 4);
    pc += 6;
    do {
        Value value;
        const bool done = async_iterator_step(ctx, regs[iter_reg], regs[next_fn_reg],
                                              regs[from_sync_reg].to_boolean(), value);
        if (ctx.has_exception()) break;
        if (done) {
            pc += off;
        } else {
            acc = value;
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_AsyncIteratorClose(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t iter_reg = code[pc + 1];
    uint8_t mode = code[pc + 2];
    pc += 3;
    if (mode == 0) {
        async_iterator_close(ctx, regs[iter_reg]);
    } else {
        // Unwinding: the pending exception is what leaves, so a failure while
        // closing is dropped rather than replacing it.
        Value pending = acc;
        async_iterator_close(ctx, regs[iter_reg]);
        if (ctx.has_exception()) ctx.clear_exception();
        ctx.throw_exception(pending, true);
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

namespace {

// A for-in key list is decided by the receiver's shape alone (see
// Object::for_in_cache_shape) plus a prototype chain that reports nothing of
// its own, so one built list serves every object sharing that shape and every
// pass of every loop over them -- which is what a loop enumerating the same
// object ten thousand times was rebuilding, keys, array and all, each time.
// Direct-mapped and small: a program walking many shapes evicts rather than
// growing a table the collector would then have to keep alive for good. The
// arrays are held as Values in one rooted vector, since nothing else refers
// to them between passes.
constexpr size_t kForInCacheSlots = 16;

struct ForInKeyCache {
    Shape* shapes[kForInCacheSlots] = {};
    std::vector<Value> arrays{kForInCacheSlots};
    ForInKeyCache() { Collector::push_value_vector(&arrays); }
    ~ForInKeyCache() { Collector::pop_value_vector(&arrays); }
};

ForInKeyCache& for_in_key_cache() {
    static thread_local ForInKeyCache cache;
    static thread_local const bool registered = ShapeCaches::on_forget([] { for (size_t i = 0; i < kForInCacheSlots; i++) { cache.shapes[i] = nullptr; cache.arrays[i] = Value(); } });
    return cache;
}

size_t for_in_cache_slot(Shape* s) {
    return (reinterpret_cast<uintptr_t>(s) >> 4) & (kForInCacheSlots - 1);
}

// Whether anything above `obj` would report a name of its own. The whole
// shortcut rests on this: with nothing inherited to merge or shadow, the
// receiver's own shape order is the entire answer.
bool for_in_proto_chain_silent(Object* obj) {
    for (Object* p = obj->get_prototype(); p; p = p->get_prototype()) {
        if (p->any_own_enumerable()) return false;
    }
    return true;
}

}  // namespace

// for-in's per-key "is it still there" test. The loop's keys came from an
// array this very object produced; if the array remembered for the receiver's
// CURRENT shape is that same array, then the receiver still has exactly the
// keys in it and the answer is yes without touching the key at all. Anything
// that could have removed one -- a delete, an attribute change, a new element
// -- moves the object off that shape or gives it an extras block, and either
// makes this test fail and fall through to the real `in`.
QUANTA_HANDLER Value h_gen_ForInKeyPresent(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        const Value& recv = regs[code[pc]];
        const Value& keys = regs[code[pc + 1]];
        const Value& key = regs[code[pc + 2]];
        pc += 3;
        if (Object* o = as_object_like(recv)) {
            if (Shape* s = o->for_in_cache_shape()) {
                ForInKeyCache& cache = for_in_key_cache();
                size_t slot = for_in_cache_slot(s);
                if (cache.shapes[slot] == s && cache.arrays[slot].is_object() &&
                    keys.is_object() && cache.arrays[slot].as_object() == keys.as_object()) {
                    acc = Value(true);
                    break;
                }
            }
        }
        acc = binary_slow(ctx, BinOp::IN, key, recv);
        CHECK_EXC();
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CreateForInKeys(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_out = code[pc];
                pc += 1;
                // ToObject, same as the tree-walker's head evaluation: a string
                // enumerates through its wrapper. Null and undefined pass
                // through unboxed and produce no keys, which is their answer.
                if (!acc.is_object_like() && !acc.is_null() && !acc.is_undefined()) {
                    acc = ObjectFactory::box_primitive_this_sloppy(ctx, acc);
                    CHECK_EXC();
                }
                Object* obj = as_object_like(acc);
                // The loop re-asks this object whether a key is still there, so
                // it has to be the very object enumerated here rather than the
                // head's value: a receiver this converts stays converted.
                regs[obj_out] = obj ? Value(obj) : Value();
                // Nothing about the list this builds depends on the object
                // beyond its shape and a silent prototype chain, so a list
                // built for either is handed back as it is.
                Shape* cache_shape = obj ? obj->for_in_cache_shape() : nullptr;
                if (cache_shape && !for_in_proto_chain_silent(obj)) cache_shape = nullptr;
                size_t cache_slot = 0;
                if (cache_shape) {
                    ForInKeyCache& cache = for_in_key_cache();
                    cache_slot = for_in_cache_slot(cache_shape);
                    if (cache.shapes[cache_slot] == cache_shape &&
                        cache.arrays[cache_slot].is_object()) {
                        acc = cache.arrays[cache_slot];
                        break;
                    }
                }
                // Collected before the array exists so the array can be built
                // at its final size: set_element grew the element store one
                // key at a time, and a loop over a thirty-property object paid
                // that growth (and the length bump behind it) on every entry.
                std::vector<std::string> keys;
                if (obj && !ForInStatement::collect_keys(ctx, obj, keys)) {
                    CHECK_EXC();
                    break;
                }
                const uint32_t key_count = static_cast<uint32_t>(keys.size());
                Object* result = ObjectFactory::create_array(key_count).release();
                if (key_count) {
                    for (uint32_t i = 0; i < key_count; i++) {
                        result->set_element(i, Value(keys[i]));
                    }
                }
                if (cache_shape) {
                    ForInKeyCache& cache = for_in_key_cache();
                    cache.shapes[cache_slot] = cache_shape;
                    cache.arrays[cache_slot] = Value(result);
                }
                acc = Value(result);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_TryCollectRestArray(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t dst_reg = code[pc];
                uint8_t iter_reg = code[pc + 1];
                uint8_t next_fn_reg = code[pc + 2];
                int16_t off = read_i16(code, pc + 3);
                pc += 5;
                // The number form is GetIterator's array fast-path marker
                // (see ForOfStatement::get_iterator): r_iter IS the source
                // array, and the number is the next index the per-element
                // loop would have read. Re-checked here for the same reason
                // iterator_step re-checks it -- a body earlier in this same
                // pattern's binding could have made the array sparse.
                const Value& next_fn = regs[next_fn_reg];
                if (next_fn.is_number()) {
                    Object* src = regs[iter_reg].is_object() ? regs[iter_reg].as_object() : nullptr;
                    if (src && src->get_type() == Object::ObjectType::Array &&
                        src->has_only_dense_elements()) {
                        const uint32_t start = static_cast<uint32_t>(next_fn.as_number());
                        const uint32_t len = src->element_count();
                        if (len > start) {
                            Object* dst = regs[dst_reg].as_object();
                            dst->copy_elements_from(*src, start, 0, len - start);
                            dst->set_length(len - start);
                        }
                        // Marks the source exhausted, same as iterator_step
                        // does when i reaches element_count() -- a stray
                        // re-read of this iterator (there is none today, a
                        // rest element is always last) would see done too.
                        regs[next_fn_reg] = Value(static_cast<double>(len));
                        pc += off;
                    }
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_JumpIfNotNullish(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                int16_t off = read_i16(code, pc);
                pc += 2;
                if (!acc.is_null() && !acc.is_undefined()) pc += off;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_JumpIfNullish(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                int16_t off = read_i16(code, pc);
                pc += 2;
                if (acc.is_null() || acc.is_undefined()) pc += off;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_JumpIfNotUndefined(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                int16_t off = read_i16(code, pc);
                pc += 2;
                if (!acc.is_undefined()) pc += off;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Switch binary-search dispatch's type guard: acc holds the discriminant,
// jumps to the linear chain's own default-or-end target the moment it isn't
// the same primitive type as the switch's (all-number or all-string) case
// literals, so no ordering comparison ever runs against a mismatched type --
// see BytecodeCompiler.cpp's SWITCH_STATEMENT case for why that matters.
QUANTA_HANDLER Value h_gen_JumpIfNotNumber(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                int16_t off = read_i16(code, pc);
                pc += 2;
                if (!acc.is_number()) pc += off;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// The same for a switch whose cases are all int32 values: a number that is not a whole int32 (a fraction, NaN, an infinity, one past the range) is
// strictly equal to none of them, and leaves with the non-numbers. A negative zero is a whole number here (it is strictly equal to a `case 0`).
QUANTA_HANDLER Value h_gen_JumpIfNotInt32(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                int16_t off = read_i16(code, pc);
                pc += 2;
                bool whole = false;
                if (acc.is_number()) {
                    const double d = acc.as_number();
                    whole = d >= -2147483648.0 && d <= 2147483647.0 && d == static_cast<double>(static_cast<int32_t>(d));
                }
                if (!whole) pc += off;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_JumpIfNotString(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                int16_t off = read_i16(code, pc);
                pc += 2;
                if (!acc.is_string()) pc += off;
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CreateClosure(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t idx = read_u16(code, pc);
                pc += 2;
                if (Function* fn = Function::make_plain_closure(
                        ctx, (*chunk.closures)[idx], f.call_info ? frame_lexical_env(f) : ctx.get_lexical_environment(),
                        f.call_info != nullptr)) {
                    acc = Value(fn);
                    break;
                }
                // instantiate_closure (language.cpp) reads ctx.get_lexical_
                // environment() ambiently -- both directly (needs_self_binding)
                // and indirectly (Function's own constructor captures
                // closure_environment_ from whatever ctx currently holds).
                // When call_info carries this call's real environment
                // (a fast_gate call that shares the caller's Context), ctx's
                // own field would be the CALLER's -- swap the true value in
                // for the duration of the call, restore right after.
                if (f.call_info) {
                    Environment* saved_lex = ctx.get_lexical_environment();
                    Environment* saved_var = ctx.get_variable_environment();
                    // saved_lex/saved_var can be an ANCESTOR caller's own real,
                    // load-bearing environment (e.g. an env-mode function whose
                    // ctx got reused for this call because this call itself
                    // qualified for a call_info-sharing gate) -- ctx's own field
                    // is what the GC's Context trace reads, and it points away
                    // from saved_lex/saved_var for this whole window, so without
                    // an explicit root here that ancestor's environment is
                    // reachable only through this plain C++ local. Environments
                    // are not conservatively stack-scanned (see env_saves above),
                    // and instantiate_closure allocates, so a collection in that
                    // window could reclaim it out from under the ancestor.
                    EnvironmentRoot saved_lex_root(&saved_lex);
                    EnvironmentRoot saved_var_root(&saved_var);
                    ctx.set_lexical_environment(frame_lexical_env(f));
                    ctx.set_variable_environment(frame_variable_env(f));
                    acc = instantiate_closure(ctx, (*chunk.closures)[idx], true);
                    ctx.set_lexical_environment(saved_lex);
                    ctx.set_variable_environment(saved_var);
                } else {
                    acc = instantiate_closure(ctx, (*chunk.closures)[idx]);
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DeclareFunction(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t idx = read_u16(code, pc);
                pc += 2;
                // Same as h_gen_CreateClosure above -- declare_function both
                // makes its own scope-placement decision off ctx and calls
                // instantiate_closure internally.
                if (f.call_info) {
                    Environment* saved_lex = ctx.get_lexical_environment();
                    Environment* saved_var = ctx.get_variable_environment();
                    // See h_gen_CreateClosure's identical rationale.
                    EnvironmentRoot saved_lex_root(&saved_lex);
                    EnvironmentRoot saved_var_root(&saved_var);
                    ctx.set_lexical_environment(frame_lexical_env(f));
                    ctx.set_variable_environment(frame_variable_env(f));
                    declare_function(ctx, (*chunk.closures)[idx], true);
                    ctx.set_lexical_environment(saved_lex);
                    ctx.set_variable_environment(saved_var);
                } else {
                    declare_function(ctx, (*chunk.closures)[idx]);
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_CreateClosure -- see h_GetNamedWide's own
// comment (same alloc_feedback_slot-style overflow, this time on
// chunk_->ensure_closures() rather than a feedback pool).
QUANTA_HANDLER Value h_CreateClosureWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint32_t idx = read_u32(code, pc + 1);
    pc += 5;
    if (Function* fn = Function::make_plain_closure(
            ctx, (*chunk.closures)[idx], f.call_info ? frame_lexical_env(f) : ctx.get_lexical_environment(),
            f.call_info != nullptr)) {
        acc = Value(fn);
    } else if (f.call_info) {
        Environment* saved_lex = ctx.get_lexical_environment();
        Environment* saved_var = ctx.get_variable_environment();
        // See h_gen_CreateClosure's identical rationale.
        EnvironmentRoot saved_lex_root(&saved_lex);
        EnvironmentRoot saved_var_root(&saved_var);
        ctx.set_lexical_environment(frame_lexical_env(f));
        ctx.set_variable_environment(frame_variable_env(f));
        acc = instantiate_closure(ctx, (*chunk.closures)[idx], true);
        ctx.set_lexical_environment(saved_lex);
        ctx.set_variable_environment(saved_var);
    } else {
        acc = instantiate_closure(ctx, (*chunk.closures)[idx]);
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_DeclareFunction -- see h_CreateClosureWide's
// own comment.
QUANTA_HANDLER Value h_DeclareFunctionWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint32_t idx = read_u32(code, pc + 1);
    pc += 5;
    if (f.call_info) {
        Environment* saved_lex = ctx.get_lexical_environment();
        Environment* saved_var = ctx.get_variable_environment();
        // See h_gen_CreateClosure's identical rationale.
        EnvironmentRoot saved_lex_root(&saved_lex);
        EnvironmentRoot saved_var_root(&saved_var);
        ctx.set_lexical_environment(frame_lexical_env(f));
        ctx.set_variable_environment(frame_variable_env(f));
        declare_function(ctx, (*chunk.closures)[idx], true);
        ctx.set_lexical_environment(saved_lex);
        ctx.set_variable_environment(saved_var);
    } else {
        declare_function(ctx, (*chunk.closures)[idx]);
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}


QUANTA_HANDLER Value h_gen_DefineClass(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t idx = read_u16(code, pc);
                pc += 2;
                ASTNode* node = const_cast<ASTNode*>(chunk.side_tables->ast_nodes[idx]);
                acc = static_cast<ClassDeclaration*>(node)->define_class(ctx);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_BuildClass(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        Object* ctor = regs[code[pc]].as_object();
        Object* proto = regs[code[pc + 1]].as_object();
        const uint8_t flags = code[pc + 2];
        pc += 3;
        // Spec 15.7.14: the prototype is fixed in place, and it names the
        // constructor back. The constructor is written first so that it comes
        // first in the prototype's own-key order.
        // Both were made just above and no script has run since, so no cache can have seen either: the descriptors written here move no epoch (moving it
        // retired every compiled guard on the page at each class a script defined).
        Object::DescriptorEpochHold epoch_hold;
        PropertyDescriptor proto_desc(Value(proto), static_cast<PropertyAttributes>(0));
        ctor->set_property_descriptor("prototype", proto_desc);
        PropertyDescriptor ctor_desc(Value(ctor),
            static_cast<PropertyAttributes>(PropertyAttributes::Writable |
                                            PropertyAttributes::Configurable));
        proto->set_property_descriptor("constructor", ctor_desc);
        auto* fn = static_cast<Function*>(ctor);
        fn->set_is_class_constructor(true);
        fn->set_is_strict(true);
        // The constructor is a method definition too: `super.x` inside it (or
        // inside an arrow closing over it) homes on the prototype.
        fn->set_home_object(proto);
        // A constructor the class did not write is the one construction fills
        // in: for a derived class that means forwarding its arguments to the
        // superclass before the (empty) body runs.
        if (flags & 0x1) fn->set_default_ctor();
        fn->set_internal_slot("__private_class_brand__", Value(proto));
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_BindClassName(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        uint16_t name_idx = read_u16(code, pc);
        pc += 2;
        const std::string& cname = chunk.name_at(name_idx);
        // The scope may already hold the name, reserved and uninitialized;
        // the forced form is what settles it then.
        if (!ctx.create_lexical_binding(cname, acc, true)) {
            ctx.create_lexical_binding_force(cname, acc);
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LinkClassHeritage(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        auto* ctor = static_cast<Function*>(regs[code[pc]].as_object());
        Object* proto = regs[code[pc + 1]].as_object();
        pc += 2;
        if (acc.is_null()) {
            // `extends null`: still a derived class, but super() can never
            // succeed, so the constructor is marked rather than linked.
            if (proto) proto->initialize_prototype(nullptr);
            ctor->set_super_is_null();
            break;
        }
        if (!acc.is_object_like() || !acc.as_object()) {
            ctx.throw_type_error("Class extends value " + acc.to_string() +
                                 " is not a constructor or null");
            CHECK_EXC();
            break;
        }
        Object* super_obj = acc.as_object();
        // A Proxy standing in front of a constructor is one too; it answers
        // is_function() for itself, not for what it wraps.
        Function* super_fn = resolve_construct_target(super_obj);
        if (!super_fn) {
            ctx.throw_type_error("Class extends value is not a constructor or null");
            CHECK_EXC();
            break;
        }
        // Read once: the superclass can be a Proxy, and this Get is observable.
        Value super_proto = super_obj->get_property("prototype");
        CHECK_EXC();
        if (!super_proto.is_null() && !super_proto.is_object() && !super_proto.is_function()) {
            ctx.throw_type_error("Class extends value has invalid prototype property");
            CHECK_EXC();
            break;
        }
        ctor->initialize_prototype(super_fn);
        ctor->set_super_constructor(super_fn);
        // `super.x` in a member resolves against the class's own superclass, so
        // every member installed above is told which one that is. Descriptors
        // are read rather than the properties themselves: asking for an
        // accessor's value would run it.
        auto stamp = [&](Object* holder, bool skip_class_keys) {
            if (!holder) return;
            for (const auto& key : holder->get_own_property_keys_unfiltered()) {
                if (skip_class_keys) {
                    if (key == "prototype" || key == "name" || key == "length") continue;
                } else if (key == "constructor") {
                    continue;
                }
                PropertyDescriptor d = holder->get_property_descriptor(key);
                if (d.is_accessor_descriptor()) {
                    if (d.has_getter() && d.get_getter())
                        static_cast<Function*>(d.get_getter())->set_super_constructor(super_fn);
                    if (d.has_setter() && d.get_setter())
                        static_cast<Function*>(d.get_setter())->set_super_constructor(super_fn);
                } else if (d.has_value() && d.get_value().is_function()) {
                    d.get_value().as_function()->set_super_constructor(super_fn);
                }
            }
        };
        stamp(proto, /*skip_class_keys=*/false);
        stamp(ctor, /*skip_class_keys=*/true);
        if (proto) {
            Object* super_proto_obj = super_proto.is_object()   ? super_proto.as_object()
                                    : super_proto.is_function() ? super_proto.as_function()
                                                                : nullptr;
            if (super_proto_obj) proto->initialize_prototype(super_proto_obj);
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_AddFieldInitializer(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        auto* ctor = static_cast<Function*>(regs[code[pc]].as_object());
        uint16_t name_idx = read_u16(code, pc + 1);
        const uint8_t field_flags = code[pc + 3];
        pc += 4;
        if (acc.is_function()) {
            Function* init = acc.as_function();
            // The initializer is method code: `super.x` in it resolves against
            // the class prototype, and a direct eval written in it inherits
            // both that and the `arguments` ban.
            init->set_home_object(ctor->home_object());
            init->set_is_field_initializer();
        }
        ctor->add_field_initializer(chunk.name_at(name_idx), acc, field_flags);
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_RunStaticElement(HANDLER_PARAMS) {
    Context& ctx = *f.ctx;
    const BytecodeChunk& chunk = *f.chunk;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        auto* ctor = static_cast<Function*>(regs[code[pc]].as_object());
        pc += 1;
        if (!acc.is_function()) break;
        Function* fn = acc.as_function();
        // A static element homes on the constructor, so `super.x` in it reads
        // the superclass; and it is initializer code, where `arguments` is an
        // early error a direct eval has to enforce too.
        fn->set_home_object(ctor);
        fn->set_is_field_initializer();
        fn->set_is_strict(true);
        acc = fn->call(ctx, {}, Value(ctor));
        CHECK_EXC();
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_AddFieldInitializerKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        auto* ctor = static_cast<Function*>(regs[code[pc]].as_object());
        std::string key = regs[code[pc + 1]].to_property_key();
        CHECK_EXC();
        const uint8_t field_flags = code[pc + 2];
        pc += 3;
        if (acc.is_function()) {
            Function* init = acc.as_function();
            init->set_home_object(ctor->home_object());
            init->set_is_field_initializer();
        }
        ctor->add_field_initializer(key, acc, field_flags);
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DeclarePrivateName(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        auto* ctor = static_cast<Function*>(regs[code[pc]].as_object());
        Object* proto = regs[code[pc + 1]].as_object();
        const std::string& name = chunk.name_at(read_u16(code, pc + 2));
        const uint8_t flags = code[pc + 4];
        pc += 5;
        Object* brands = ctor->private_brands();
        if (!brands) {
            auto fresh = ObjectFactory::create_object();
            // A class written inside another one can name the outer class's
            // private names, so the map starts from the running frame's.
            CallStack& cs = CallStack::instance();
            if (!cs.is_empty() && cs.top().function_ptr) {
                if (Object* outer = cs.top().function_ptr->private_brands()) {
                    for (const auto& k : outer->get_own_property_keys())
                        fresh->set_property(k, outer->get_property(k));
                }
            }
            brands = fresh.release();
            ctor->set_private_brands(brands);
        }
        Object* holder = (flags & 0x1) ? static_cast<Object*>(ctor) : proto;
        brands->set_property(name, Value(holder));
        if ((flags & 0x2) && !(flags & 0x1)) {
            // A private method is reached through a brand the instance carries,
            // not through a slot of its own, so the class needs a slot name no
            // other evaluation of it shares.
            if (ctor->pm_brand_slot().empty()) {
                ctor->set_pm_brand_slot(
                    "#[[pm:" + std::to_string(reinterpret_cast<uintptr_t>(proto)) + "]]");
            }
            Value names = ctor->get_internal_slot("__private_method_names__");
            Object* names_obj = names.is_object() ? names.as_object() : nullptr;
            if (!names_obj) {
                auto fresh = ObjectFactory::create_object();
                names_obj = fresh.release();
                ctor->set_internal_slot("__private_method_names__", Value(names_obj));
            }
            names_obj->set_property(name, Value(true));
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DefinePrivateMember(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        Object* holder = regs[code[pc]].as_object();
        const std::string& name = chunk.name_at(read_u16(code, pc + 1));
        const uint8_t kind = code[pc + 3];
        pc += 4;
        if (!holder || !acc.is_function()) break;
        Function* fn = acc.as_function();
        fn->set_name(kind == 1 ? "get " + name : kind == 2 ? "set " + name : name);
        fn->set_home_object(holder);
        fn->set_is_strict(true);
        fn->set_internal_slot("__private_class_brand__", Value(holder));
        if (fn->is_constructor()) {
            fn->set_is_constructor(false);
            fn->set_function_prototype(nullptr);
        }
        // The key a private name resolves to on the object that brands it, so
        // an ordinary property spelled the same can never reach it.
        std::string qualified =
            name + "@" + std::to_string(reinterpret_cast<uintptr_t>(holder));
        if (kind == 0) {
            PropertyDescriptor d(acc, static_cast<PropertyAttributes>(
                PropertyAttributes::Writable | PropertyAttributes::Configurable));
            holder->set_property_descriptor(qualified, d);
        } else {
            // The other half of the pair is asked for by descriptor, not by
            // has_own_property: a qualified key is kept out of the object's
            // observable own keys, so asking that way answers no.
            PropertyDescriptor d;
            PropertyDescriptor existing = holder->get_property_descriptor(qualified);
            if (existing.is_accessor_descriptor()) d = existing;
            if (kind == 1) d.set_getter(fn); else d.set_setter(fn);
            d.set_enumerable(false);
            d.set_configurable(true);
            holder->set_property_descriptor(qualified, d);
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LinkPrivateBrands(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        auto* ctor = static_cast<Function*>(regs[code[pc]].as_object());
        Object* proto = regs[code[pc + 1]].as_object();
        pc += 2;
        Object* brands = ctor->private_brands();
        if (!brands) break;
        // A derived class's instances are branded where super() returns, so a
        // method of one has to carry the slot name to check against.
        const bool derived = ctor->is_derived_ctor();
        const std::string pm_slot = derived ? ctor->pm_brand_slot() : std::string();
        Value pm_names = derived ? ctor->get_internal_slot("__private_method_names__") : Value();
        auto stamp = [&](Object* holder) {
            if (!holder) return;
            for (const auto& key : holder->get_own_property_keys_unfiltered()) {
                PropertyDescriptor d = holder->get_property_descriptor(key);
                Function* fns[2] = {nullptr, nullptr};
                if (d.is_accessor_descriptor()) {
                    fns[0] = d.has_getter() ? as_function(d.get_getter()) : nullptr;
                    fns[1] = d.has_setter() ? as_function(d.get_setter()) : nullptr;
                } else if (d.has_value() && d.get_value().is_function()) {
                    fns[0] = d.get_value().as_function();
                }
                for (Function* fn : fns) {
                    if (!fn || fn == ctor) continue;
                    fn->set_private_brands(brands);
                    if (!pm_slot.empty()) {
                        fn->set_pm_brand_slot(pm_slot);
                        if (!pm_names.is_undefined())
                            fn->set_internal_slot("__private_method_names__", pm_names);
                    }
                }
            }
        };
        stamp(proto);
        stamp(ctor);
        // The field initializers run private code too.
        if (Object* fields = ctor->field_initializers()) {
            uint32_t n = static_cast<uint32_t>(fields->get_length());
            for (uint32_t i = 1; i < n; i += 3) {
                Value v = fields->get_element(i);
                if (v.is_function()) v.as_function()->set_private_brands(brands);
            }
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DefinePrivateStatic(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        Object* ctor = regs[code[pc]].as_object();
        const std::string& name = chunk.name_at(read_u16(code, pc + 1));
        pc += 3;
        if (!ctor) break;
        ctor->add_private_field(
            name + "@" + std::to_string(reinterpret_cast<uintptr_t>(ctor)), acc);
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LinkExports(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        uint16_t idx = read_u16(code, pc);
        pc += 2;
        link_export_record(ctx, chunk.side_tables->exports[idx], acc);
        CHECK_EXC();
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CopyRestProperties(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t src_reg = code[pc];
                uint8_t keys_reg = code[pc + 1];
                pc += 2;
                std::vector<std::string> taken;
                if (Object* keys = as_object_like(regs[keys_reg])) {
                    uint32_t n = static_cast<uint32_t>(keys->get_property("length").to_number());
                    for (uint32_t i = 0; i < n; i++) taken.push_back(keys->get_element(i).to_string());
                }
                acc = build_rest_object(ctx, regs[src_reg], as_object_like(regs[src_reg]), taken);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Call(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t callee_reg = code[pc];
                uint8_t args_start = code[pc + 1];
                uint8_t argc = code[pc + 2];
                uint16_t name_idx = read_u16(code, pc + 3);
                pc += 5;
                const Value& callee = regs[callee_reg];
                std::span<const Value> call_args(regs + args_start, argc);
                if (callee.is_function()) {
                    Function* fn = callee.as_function();
                    Frame* bound_frame;
                    if (fn->bound() && inline_call_enter_bound(f, fn, regs + args_start, argc, pc, bound_frame))
                        [[clang::musttail]] return kHandlers[bound_frame->code[0]](*bound_frame, 0, Value(), bound_frame->regs, bound_frame->code);
                    acc = fn->fast_callable() ? fn->call_fast_gate(ctx, call_args, Value())
                                              : fn->call_register_args(ctx, call_args, Value());
                } else if (callee.is_object() &&
                           callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                    std::vector<Value> trap_args(call_args.begin(), call_args.end());
                    acc = static_cast<Proxy*>(callee.as_object())->apply_trap(trap_args, Value());
                } else {
                    ctx.throw_type_error(chunk.name_at(name_idx) + " is not a function");
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CallDirectEval(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t callee_reg = code[pc];
                uint8_t args_start = code[pc + 1];
                uint8_t argc = code[pc + 2];
                uint16_t name_idx = read_u16(code, pc + 3);
                pc += 5;
                const Value& callee = regs[callee_reg];
                std::span<const Value> call_args(regs + args_start, argc);
                if (callee.is_function()) {
                    // The flag belongs to the caller, and what it restores is
                    // whatever was true before this call -- a nested direct eval
                    // inside an argument has come and gone by now.
                    const bool saved = ctx.is_direct_eval_call();
                    // Only the running realm's own %eval% makes the call direct; one
                    // taken from another realm is an ordinary call (19.2.1).
                    Function* fn = callee.as_function();
                    Context* home = fn->is_native() ? fn->get_closure_context() : nullptr;
                    ctx.set_direct_eval_call(!home || home->realm() == g_current_realm);
                    acc = fn->call_register_args(ctx, call_args, Value());
                    ctx.set_direct_eval_call(saved);
                } else {
                    ctx.throw_type_error(chunk.name_at(name_idx) + " is not a function");
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CallResolved(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    std::span<const Value> args = f.args;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                // Callee already resolved+validated by GetNamed before args
                // were compiled (spec order); this just invokes it.
                uint8_t func_reg = code[pc];
                uint8_t this_reg = code[pc + 1];
                uint8_t args_start = code[pc + 2];
                uint8_t argc = code[pc + 3];
                uint16_t name_idx = read_u16(code, pc + 4);
                pc += 6;
                const Value& callee = regs[func_reg];
                const Value& receiver = regs[this_reg];
                std::span<const Value> call_args(regs + args_start, argc);
                if (callee.is_function()) {
                    Function* fn = callee.as_function();
                    Frame* bound_frame;
                    if (fn->bound() && inline_call_enter_bound(f, fn, regs + args_start, argc, pc, bound_frame))
                        [[clang::musttail]] return kHandlers[bound_frame->code[0]](*bound_frame, 0, Value(), bound_frame->regs, bound_frame->code);
                    acc = fn->fast_callable() ? fn->call_fast_gate(ctx, call_args, receiver)
                                              : fn->call_register_args(ctx, call_args, receiver);
                } else if (callee.is_object() &&
                           callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                    std::vector<Value> trap_args(call_args.begin(), call_args.end());
                    acc = static_cast<Proxy*>(callee.as_object())->apply_trap(trap_args, receiver);
                } else {
                    ctx.throw_type_error(chunk.name_at(name_idx) + " is not a function");
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// A call that threw, seen from the handler that made it: the catch handler that
// covers the call instruction, or a return to this frame's caller. Out of line
// so the call handlers below keep the search -- a loop over the handler table --
// out of the body that every call, thrown or not, has to run.
[[gnu::noinline]] QUANTA_HANDLER Value h_ExceptionAt(Frame& f, uint32_t instr_pc_value, Value acc, Value* regs, const uint8_t* code) {
    const BytecodeChunk& chunk = *f.chunk;
    uint32_t pc = instr_pc_value;
    uint32_t instr_pc = instr_pc_value;
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Call and CallResolved when the callee is a function -- compiled or native,
// which is nearly all of them. The generated handlers they stand in for hold the
// whole instruction in registers across the call -- six saved registers, the
// operand decode, two exception tests -- when all that has to survive it is the
// frame and the pc. A callee that is not a function (a Proxy, a non-callable)
// tail-calls the generated handler untouched.
QUANTA_HANDLER Value h_CallInline(HANDLER_PARAMS);

// A callee whose whole body is `return <constant | this | this.name>` (try_leaf_call) is answered
// here, ahead of call_fast_gate, which would otherwise be entered for no more than the same test:
// a call that needs neither a frame nor a call-stack entry. The same conditions call_fast_gate
// applies before it asks -- an arrow takes `this` from its enclosing function, and a construct
// call in flight belongs to the callee's own entry.
inline bool answer_leaf(Function& fn, Context& ctx, const Value& receiver, Value& out) {
    const FunctionExecutable& exe = *fn.get_executable();
    return UNLIKELY(exe.fast_leaf) && !fn.is_arrow() && !ctx.has_pending_construct_call() &&
           try_leaf_call(*exe.bytecode_chunk, receiver, out);
}

// The stackless attempt (h_CallInline) is its own function: folded in here it costs this one a
// longer prologue on every call, including the ones that never qualify.
QUANTA_HANDLER Value h_CallPlain(HANDLER_PARAMS) {
    const Value& callee = regs[code[pc + 1]];
    if (LIKELY(callee.is_function())) {
        Function* fn = callee.as_function();
        f.instr_pc = pc;
        Context& ctx = *f.ctx;
        const std::span<const Value> call_args(regs + code[pc + 2], code[pc + 3]);
        if (LIKELY(fn->fast_callable())) {
            if (answer_leaf(*fn, ctx, Value(), acc)) {
                pc += 6;
                DISPATCH();
            }
            acc = fn->call_fast_gate(ctx, call_args, Value());
        } else {
            Frame* bound_frame;
            if (fn->bound() && inline_call_enter_bound(f, fn, regs + code[pc + 2], code[pc + 3], pc + 6, bound_frame))
                [[clang::musttail]] return kHandlers[bound_frame->code[0]](*bound_frame, 0, Value(), bound_frame->regs, bound_frame->code);
            acc = fn->call_register_args(ctx, call_args, Value());
        }
        if (UNLIKELY(ctx.has_exception())) [[clang::musttail]] return h_ExceptionAt(f, pc, acc, regs, code);
        Collector::safepoint();
        pc += 6;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_Call(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_CallResolvedInline(HANDLER_PARAMS);

QUANTA_HANDLER Value h_CallResolvedPlain(HANDLER_PARAMS) {
    const Value& callee = regs[code[pc + 1]];
    if (LIKELY(callee.is_function())) {
        Function* fn = callee.as_function();
        f.instr_pc = pc;
        Context& ctx = *f.ctx;
        const std::span<const Value> call_args(regs + code[pc + 3], code[pc + 4]);
        const Value& receiver = regs[code[pc + 2]];
        if (LIKELY(fn->fast_callable())) {
            if (answer_leaf(*fn, ctx, receiver, acc)) {
                pc += 7;
                DISPATCH();
            }
            acc = fn->call_fast_gate(ctx, call_args, receiver);
        } else {
            // s.charCodeAt(i) for a string and a number: no call needed to answer it.
            if (fn->intrinsic() == 1 && receiver.is_string() && call_args.size() == 1 && call_args[0].is_number()) {
                acc = Value(receiver.as_string()->char_code_at_number(call_args[0].as_number()));
                pc += 7;
                DISPATCH();
            }
            Frame* bound_frame;
            if (fn->bound() && inline_call_enter_bound(f, fn, regs + code[pc + 3], code[pc + 4], pc + 7, bound_frame))
                [[clang::musttail]] return kHandlers[bound_frame->code[0]](*bound_frame, 0, Value(), bound_frame->regs, bound_frame->code);
            acc = fn->call_register_args(ctx, call_args, receiver);
        }
        if (UNLIKELY(ctx.has_exception())) [[clang::musttail]] return h_ExceptionAt(f, pc, acc, regs, code);
        Collector::safepoint();
        pc += 7;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_CallResolved(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_CallLean(HANDLER_PARAMS) {
    if (f.inline_ok) [[clang::musttail]] return h_CallInline(f, pc, acc, regs, code);
    [[clang::musttail]] return h_CallPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_CallResolvedLean(HANDLER_PARAMS) {
    if (f.inline_ok) [[clang::musttail]] return h_CallResolvedInline(f, pc, acc, regs, code);
    [[clang::musttail]] return h_CallResolvedPlain(f, pc, acc, regs, code);
}

// What the optimizing tier's profile phase adds in front of the call handlers: a chunk marked to record notes who each
// of its call sites calls. Installed in the handler table only when the tier is on, so nothing else pays for it.
[[gnu::noinline]] void note_call(const BytecodeChunk& caller, uint32_t pc, Function* fn, Function* owner) {
    auto& sites = const_cast<BytecodeChunk&>(caller).ensure_ic_feedback().call_sites;
    const FunctionExecutable* exe = fn->get_executable().get();
    const void* id = exe ? static_cast<const void*>(exe) : static_cast<const void*>(fn);
    // Kept in the order of pc, and found by halving: a function that sets up a program has thousands of call sites, and each call looked through all of them.
    auto at = std::lower_bound(sites.begin(), sites.end(), pc, [](const BytecodeChunk::IcFeedback::CallSite& s, uint32_t p) { return s.pc < p; });
    if (at == sites.end() || at->pc != pc) {
        at = sites.emplace(at);
        at->pc = pc;
    }
    BytecodeChunk::IcFeedback::CallSite* site = &*at;
    if (site->mega) return;
    for (uint8_t k = 0; k < site->n; k++) if (site->ids[k] == id) return;
    if (site->n == BytecodeChunk::IcFeedback::CallSite::kMaxTargets) { site->mega = true; return; }
    site->fns[site->n] = fn;
    site->ids[site->n] = id;
    site->n++;
    // What a recorded callee calls is worth knowing too (its body may be inlined): it starts recording from now, instead of
    // when it has been called often enough to be watched for itself.
    if (exe && exe->bytecode_chunk) {
        const BytecodeChunk& callee = *exe->bytecode_chunk;
        if ((callee.inline_state & kInlineHasOpt) && callee.opt_entry == 0) callee.inline_state |= kInlineRecordCalls;
    }
    // A new reference to a cell from a chunk's feedback: the collector must see the chunk again (see learn_transition).
    Collector::write_barrier(owner);
    mark_owner_feedback_dirty(owner);
}

QUANTA_HANDLER Value h_CallLeanRec(HANDLER_PARAMS) {
    if (UNLIKELY(f.chunk->inline_state & kInlineRecordCalls) && f.feedback_rooted && regs[code[pc + 1]].is_function())
        note_call(*f.chunk, pc, regs[code[pc + 1]].as_function(), f.owner);
    [[clang::musttail]] return h_CallLean(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_ConstructLean(HANDLER_PARAMS);

QUANTA_HANDLER Value h_ConstructLeanRec(HANDLER_PARAMS) {
    if (UNLIKELY(f.chunk->inline_state & kInlineRecordCalls) && f.feedback_rooted && regs[code[pc + 1]].is_function())
        note_call(*f.chunk, pc, regs[code[pc + 1]].as_function(), f.owner);
    [[clang::musttail]] return h_ConstructLean(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_CallResolvedLeanRec(HANDLER_PARAMS) {
    if (UNLIKELY(f.chunk->inline_state & kInlineRecordCalls) && f.feedback_rooted && regs[code[pc + 1]].is_function())
        note_call(*f.chunk, pc, regs[code[pc + 1]].as_function(), f.owner);
    [[clang::musttail]] return h_CallResolvedLean(f, pc, acc, regs, code);
}

// The two stackless entries are a cheap screen and the heavy part behind it: the heavy part saves
// six registers on the way in, and a call the chunk's verdict has already refused (a third of
// them in a closure-heavy program) should not pay that to be sent on to the ordinary path.
QUANTA_HANDLER Value h_RunCompiledFrame(HANDLER_PARAMS);      // (Jit.inc)

QUANTA_HANDLER Value h_CallInlineGo(HANDLER_PARAMS) {
    Function* fn = regs[code[pc + 1]].as_function();
    f.instr_pc = pc;
    Frame* callee_frame;
    if (inline_call_enter(f, fn, regs + code[pc + 2], code[pc + 3], Value(), pc + 6, callee_frame)) {
        if (UNLIKELY(callee_frame->chunk->bl_compiled) && (!callee_frame->env_call || g_bl_env_frames)) [[clang::musttail]] return h_RunCompiledFrame(*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
        [[clang::musttail]] return kHandlers[callee_frame->code[0]](*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
    }
    [[clang::musttail]] return h_CallPlain(f, pc, acc, regs, code);
}

// A call to a leaf (kInlineLeaf): answered from the body's own bytes. What the entry tests besides
// the verdict is the one thing it cannot know, a construct call in flight, which the callee's own
// entry would have consumed; and the receiver may not suit the body (a primitive `this` in a sloppy
// function), in which case the ordinary call decides.
QUANTA_HANDLER Value h_CallLeaf(HANDLER_PARAMS) {
    Function* fn = regs[code[pc + 1]].as_function();
    if (LIKELY(!f.ctx->has_pending_construct_call() &&
               try_leaf_call(*fn->get_executable()->bytecode_chunk, Value(), acc))) {
        pc += 6;
        DISPATCH();
    }
    [[clang::musttail]] return h_CallPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_CallResolvedLeaf(HANDLER_PARAMS) {
    Function* fn = regs[code[pc + 1]].as_function();
    if (LIKELY(!f.ctx->has_pending_construct_call() &&
               try_leaf_call(*fn->get_executable()->bytecode_chunk, regs[code[pc + 2]], acc))) {
        pc += 7;
        DISPATCH();
    }
    [[clang::musttail]] return h_CallResolvedPlain(f, pc, acc, regs, code);
}

[[gnu::noinline]] QUANTA_HANDLER Value h_CallInline(HANDLER_PARAMS) {
    const Value& callee = regs[code[pc + 1]];
    if (LIKELY(callee.is_function())) {
        Function* fn = callee.as_function();
        if (LIKELY(fn->fast_callable())) {
            const uint8_t verdict = fn->get_executable()->bytecode_chunk->inline_state;
            if (verdict == kInlineLeaf) [[clang::musttail]] return h_CallLeaf(f, pc, acc, regs, code);
            if (verdict != kInlineNever)
                [[clang::musttail]] return h_CallInlineGo(f, pc, acc, regs, code);
        } else if (fn->maybe_env_callable() && fn->get_executable()->bytecode_chunk->inline_state != kInlineNever) {
            [[clang::musttail]] return h_CallInlineGo(f, pc, acc, regs, code);
        }
    }
    [[clang::musttail]] return h_CallPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_CallResolvedInlineGo(HANDLER_PARAMS) {
    Function* fn = regs[code[pc + 1]].as_function();
    f.instr_pc = pc;
    Frame* callee_frame;
    if (inline_call_enter(f, fn, regs + code[pc + 3], code[pc + 4], regs[code[pc + 2]], pc + 7, callee_frame)) {
        if (UNLIKELY(callee_frame->chunk->bl_compiled) && (!callee_frame->env_call || g_bl_env_frames)) [[clang::musttail]] return h_RunCompiledFrame(*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
        [[clang::musttail]] return kHandlers[callee_frame->code[0]](*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
    }
    [[clang::musttail]] return h_CallResolvedPlain(f, pc, acc, regs, code);
}

[[gnu::noinline]] QUANTA_HANDLER Value h_CallResolvedInline(HANDLER_PARAMS) {
    const Value& callee = regs[code[pc + 1]];
    if (LIKELY(callee.is_function())) {
        Function* fn = callee.as_function();
        if (LIKELY(fn->fast_callable())) {
            const uint8_t verdict = fn->get_executable()->bytecode_chunk->inline_state;
            if (verdict == kInlineLeaf) [[clang::musttail]] return h_CallResolvedLeaf(f, pc, acc, regs, code);
            if (verdict != kInlineNever)
                [[clang::musttail]] return h_CallResolvedInlineGo(f, pc, acc, regs, code);
        } else if (fn->maybe_env_callable() && fn->get_executable()->bytecode_chunk->inline_state != kInlineNever) {
            [[clang::musttail]] return h_CallResolvedInlineGo(f, pc, acc, regs, code);
        }
    }
    [[clang::musttail]] return h_CallResolvedPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_Construct(HANDLER_PARAMS);

// `new F(...)` with F a function, keeping only the frame and pc across the call (see
// h_CallLean). Anything else -- a Proxy, a non-constructor -- is the generated handler's.
QUANTA_HANDLER Value h_ConstructPlain(HANDLER_PARAMS);

// A constructor whose body is nothing but `this.name = <parameter or small constant>` stores (the most common constructor there is: `function P(x, y) { this.x = x; this.y = y; }`) needs
// no frame: when each store is the property-adding transition its site has already learned, the object is made and filled in place, which is what the stores would have done, and
// nothing in between can run script, throw or be seen. What does not fit (a store the site has not learned, a setter on the chain, a prototype that changed) is the ordinary road's,
// before anything is stored.
constexpr int kCtorLeafMax = 8;
struct CtorLeafStore { uint8_t is_const; uint8_t param; Value constant; uint16_t name; uint16_t fb; };

static int decode_ctor_leaf(const BytecodeChunk& c, CtorLeafStore* out) {
    const uint8_t* code = c.code.data();
    const size_t n = c.code.size();
    if ((c.handlers && !c.handlers->empty()) || n < 8 || static_cast<Op>(code[0]) != Op::LdaThisStar) return -1;
    const uint8_t rt = code[1];
    if (rt < c.parameter_count) return -1;
    size_t pc = 2;
    int cnt = 0;
    while (pc < n) {
        const Op op = static_cast<Op>(code[pc]);
        if (op == Op::LdaUndefined && pc + 2 == n && static_cast<Op>(code[pc + 1]) == Op::Return) return cnt > 0 ? cnt : -1;
        CtorLeafStore st{};
        switch (op) {
        case Op::Ldar: if (code[pc + 1] >= c.parameter_count) return -1; st.param = code[pc + 1]; pc += 2; break;
        case Op::LdaSmi: st.is_const = 1; st.constant = Value(static_cast<double>(static_cast<int8_t>(code[pc + 1]))); pc += 2; break;
        case Op::LdaZero: st.is_const = 1; st.constant = Value(0.0); pc += 1; break;
        case Op::LdaNull: st.is_const = 1; st.constant = Value::null(); pc += 1; break;
        case Op::LdaTrue: st.is_const = 1; st.constant = Value(true); pc += 1; break;
        case Op::LdaFalse: st.is_const = 1; st.constant = Value(false); pc += 1; break;
        case Op::LdaUndefined: st.is_const = 1; st.constant = Value(); pc += 1; break;
        default: return -1;
        }
        if (pc + 6 > n || static_cast<Op>(code[pc]) != Op::SetNamed || code[pc + 1] != rt || cnt == kCtorLeafMax) return -1;
        st.name = read_u16(code, pc + 2);
        st.fb = read_u16(code, pc + 4);
        pc += 6;
        out[cnt++] = st;
    }
    return -1;
}

[[gnu::always_inline]] inline bool ctor_leaf_construct(Function* fn, Object* proto, const Value* argv, uint32_t argc, Value& out) {
    static const bool off = std::getenv("QUANTA_NO_CTOR_LEAF") != nullptr;
    const FunctionExecutable* exe = fn->get_executable().get();
    const BytecodeChunk& chunk = *exe->bytecode_chunk;
    if (chunk.ctor_leaf == 2 || off) return false;
    CtorLeafStore st[kCtorLeafMax];
    int n;
    if (UNLIKELY(chunk.ctor_leaf == 0)) {
        n = ((fn->is_class_constructor() && !fn->plain_class_ctor()) || fn->is_arrow() || exe->owner_realm() != g_current_realm) ? -1 : decode_ctor_leaf(chunk, st);
        if (n < 0) { chunk.ctor_leaf = 2; return false; }
        chunk.ctor_leaf = 1;
    } else {
        if (UNLIKELY(exe->owner_realm() != g_current_realm)) return false;
        n = decode_ctor_leaf(chunk, st);
        if (n < 0) { chunk.ctor_leaf = 2; return false; }
    }
    Object* self = fn->new_construct_object(proto);
    Shape* to[kCtorLeafMax];
    Shape* cur = self->get_shape();
    const uint64_t epoch = Object::proto_epoch();
    for (int i = 0; i < n; i++) {
        const FeedbackBody* fb = st[i].fb < chunk.feedback.size() ? chunk.feedback[st[i].fb].peek() : nullptr;
        Shape* next = nullptr;
        if (fb && !fb->transition_mega)
            for (uint8_t k = 0; k < fb->transition_count; k++) {
                const auto& te = fb->transitions[k];
                if (te.from_shape == cur && te.prototype == proto && te.proto_epoch == epoch) { next = te.to_shape; break; }
            }
        if (!next) {
            // (a site that fails twice in a row is left to the ordinary road for good)
            chunk.ctor_leaf = chunk.ctor_leaf == 1 ? 3 : 2;
            return false;
        }
        to[i] = next;
        cur = next;
    }
    for (int i = 0; i < n; i++) {
        const Value v = st[i].is_const ? st[i].constant : (st[i].param < argc ? argv[st[i].param] : Value());
        write_barrier_for(self, v);
        self->add_shape_property_cached(*chunk.names[st[i].name], v, to[i]);
    }
    chunk.ctor_leaf = 1;
    fn->learn_construct_slot_hint(self);
    out = Value(self);
    return true;
}

// `new F(...)` as a stackless call, for the commonest F (construct_plain's: a base constructor that
// is not a default one). The object is made as construct_plain makes it and handed to the callee as
// `this`; what the call changes on the context is kept in the frame's slot and put back when it ends,
// and its Return (h_ReturnInlineRare) chooses between the value and `this`. Anything the stackless
// entry declines is the ordinary road's, before it has done anything the road would repeat.
[[gnu::noinline]] QUANTA_HANDLER Value h_ConstructInlineGo(HANDLER_PARAMS) {
    Function* fn = regs[code[pc + 1]].as_function();
    Context& ctx = *f.ctx;
    f.instr_pc = pc;
    const Value proto_value = fn->constructor_prototype();
    Object* proto = proto_value.is_function() ? static_cast<Object*>(proto_value.as_function())
                  : proto_value.is_object()   ? proto_value.as_object() : nullptr;
    Frame* callee;
    if (proto) {
        Value made;
        if (ctor_leaf_construct(fn, proto, regs + code[pc + 2], code[pc + 3], made)) {
            acc = made;
            pc += 6;
            DISPATCH();
        }
        Object* self = fn->new_construct_object(proto);
        if (inline_call_enter(f, fn, regs + code[pc + 2], code[pc + 3], Value(self), pc + 6, callee)) {
            // The brand and fields of a class come on before its body (InitializeInstanceElements); it
            // can run script, with the callee's frame already holding `this` for the collector.
            fn->initialize_base_instance(ctx, self);
            if (UNLIKELY(ctx.has_exception())) {
                inline_frame_pop(*callee);
                [[clang::musttail]] return h_ExceptionAt(f, pc, Value(), regs, code);
            }
            inline_construct_begin(ctx, *callee, fn, proto, Value(static_cast<Object*>(fn)));
            [[clang::musttail]] return kHandlers[callee->code[0]](*callee, 0, Value(), callee->regs, callee->code);
        }
    }
    [[clang::musttail]] return h_ConstructPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_ConstructPlain(HANDLER_PARAMS);

// `new` of a derived class constructor that runs on a stackless frame.
[[gnu::noinline]] QUANTA_HANDLER Value h_ConstructDerived(HANDLER_PARAMS) {
    Function* fn = regs[code[pc + 1]].as_function();
    Context& ctx = *f.ctx;
    f.instr_pc = pc;
    const Value proto_value = fn->constructor_prototype();
    Object* proto = proto_value.is_function() ? static_cast<Object*>(proto_value.as_function()) : proto_value.is_object() ? proto_value.as_object() : nullptr;
    Frame* callee;
    if (proto && inline_enter_class(&f, ctx, fn->construct_body(), regs + code[pc + 2], code[pc + 3], fn->new_construct_object(proto), Value(static_cast<Object*>(fn)), pc + 6, callee))
        [[clang::musttail]] return kHandlers[callee->code[0]](*callee, 0, Value(), callee->regs, callee->code);
    [[clang::musttail]] return h_ConstructPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_ConstructLean(HANDLER_PARAMS) {
    const Value& callee = regs[code[pc + 1]];
    if (LIKELY(callee.is_function() && f.inline_ok && callee.as_function()->stackless_constructible()))
        [[clang::musttail]] return h_ConstructInlineGo(f, pc, acc, regs, code);
    if (callee.is_function() && f.inline_ok && callee.as_function()->is_class_constructor() && callee.as_function()->class_frame_constructible())
        [[clang::musttail]] return h_ConstructDerived(f, pc, acc, regs, code);
    [[clang::musttail]] return h_ConstructPlain(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_ConstructPlain(HANDLER_PARAMS) {
    const Value& callee = regs[code[pc + 1]];
    if (LIKELY(callee.is_function())) {
        f.instr_pc = pc;
        Context& ctx = *f.ctx;
        // A literal `new X()` targets X regardless of any ambient new.target from an
        // enclosing constructor call.
        const Value old_new_target = ctx.get_new_target();
        ctx.set_new_target(callee);
        acc = callee.as_function()->construct(ctx, std::span<const Value>(regs + code[pc + 2], code[pc + 3]));
        ctx.set_new_target(old_new_target);
        if (UNLIKELY(ctx.has_exception())) [[clang::musttail]] return h_ExceptionAt(f, pc, acc, regs, code);
        Collector::safepoint();
        pc += 6;
        DISPATCH();
    }
    [[clang::musttail]] return h_gen_Construct(f, pc, acc, regs, code);
}

// `X.call(thisArg, ...rest)`, compiled as if "call" were an ordinary method
// (args_start/argc count the WHOLE original argument list, thisArg
// included -- see Bytecode.h's own comment). The fast path below answers
// the exact same question get_named's ProtoEntry cache would for a plain
// `GetNamed 'call'` on X (same shape/prototype/epoch keys, same
// from_descriptor shape), just without ever materializing the read: a hit
// only needs to know the cached value IS the pristine Function.prototype.call,
// not what it equals, so nothing here is skipped that a real read would
// have had to do to stay correct. A miss -- shadowed, monkeypatched,
// absent, or X not a function at all -- resolves "call" for real through
// get_named (which, on the way, is what actually populates the cache the
// next call at this site checks) and invokes whatever that yields exactly
// like CallResolved would.
QUANTA_HANDLER Value h_gen_CallViaFunctionCall(HANDLER_PARAMS);

// `fn.call(this, ...)` as a call site the profile phase listens to: the function that is called is the receiver of `call`.
QUANTA_HANDLER Value h_CallViaFunctionCallRec(HANDLER_PARAMS) {
    if (UNLIKELY(f.chunk->inline_state & kInlineRecordCalls) && f.feedback_rooted && regs[code[pc + 1]].is_function())
        note_call(*f.chunk, pc, regs[code[pc + 1]].as_function(), f.owner);
    [[clang::musttail]] return h_gen_CallViaFunctionCall(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_CallViaFunctionApply(HANDLER_PARAMS);

// `fn.apply(this, arguments)` with the frame's own arguments, as a call site the profile phase listens to: the function called is the receiver of `apply`.
QUANTA_HANDLER Value h_CallViaFunctionApplyRec(HANDLER_PARAMS) {
    if (UNLIKELY(f.chunk->inline_state & kInlineRecordCalls) && f.feedback_rooted && regs[code[pc + 1]].is_function() &&
        regs[code[pc + 2] + 1].is_vm_tdz_sentinel())
        note_call(*f.chunk, pc, regs[code[pc + 1]].as_function(), f.owner);
    [[clang::musttail]] return h_gen_CallViaFunctionApply(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_CallViaFunctionCall(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint8_t args_start = code[pc + 1];
                uint8_t argc = code[pc + 2];
                uint16_t fb_idx = read_u16(code, pc + 3);
                pc += 5;
                const Value& target = regs[obj_reg];
                FeedbackSlot& fb_slot = chunk.feedback[fb_idx];
                bool handled = false;
                if (target.is_function()) {
                    Object* obj = target.as_object();
                    const FeedbackBody& fb = fb_slot.read();
                    if (f.feedback_rooted && !fb.proto_mega && !obj->has_any_descriptor_override()) {
                        Shape* rs = obj->get_shape();
                        Object* p0 = obj->get_prototype();
                        uint64_t pep = Object::proto_epoch();
                        for (uint8_t k = 0; k < fb.proto_count; k++) {
                            const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                            if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                                if (pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() &&
                                    pe.cached_value.is_function() &&
                                    pe.cached_value.as_function() == ObjectFactory::get_pristine_function_call()) {
                                    Value this_arg = argc > 0 ? regs[args_start] : Value();
                                    std::span<const Value> call_args(
                                        regs + args_start + (argc > 0 ? 1 : 0), argc > 0 ? argc - 1 : 0);
                                    // A plain function is entered stackless, as CallResolved enters it: no nested run of the interpreter.
                                    Function* tf = target.as_function();
                                    if (LIKELY(f.inline_ok && tf->fast_callable() &&
                                               tf->get_executable()->bytecode_chunk->inline_state != kInlineNever)) {
                                        Frame* callee_frame;
                                        if (inline_call_enter(f, tf, call_args.data(), static_cast<uint32_t>(call_args.size()), this_arg, pc, callee_frame))
                                            [[clang::musttail]] return kHandlers[callee_frame->code[0]](*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
                                    }
                                    acc = tf->call_register_args(ctx, call_args, this_arg);
                                    handled = true;
                                }
                                break;
                            }
                        }
                    }
                }
                if (!handled) {
                    Value method = get_named(ctx, target, "call", &fb_slot, owner, f.feedback_rooted);
                    CHECK_EXC();
                    std::span<const Value> call_args(regs + args_start, argc);
                    if (method.is_function()) {
                        acc = method.as_function()->call_register_args(ctx, call_args, target);
                    } else if (method.is_object() &&
                               method.as_object()->get_type() == Object::ObjectType::Proxy) {
                        std::vector<Value> trap_args(call_args.begin(), call_args.end());
                        acc = static_cast<Proxy*>(method.as_object())->apply_trap(trap_args, target);
                    } else {
                        ctx.throw_type_error("value.call is not a function");
                    }
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_CallViaFunctionCall -- see h_GetNamedWide's
// own comment. Identical body past the operand-read prologue; only fb_idx
// widens.
QUANTA_HANDLER Value h_CallViaFunctionCallWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint8_t args_start = code[pc + 2];
    uint8_t argc = code[pc + 3];
    uint32_t fb_idx = read_u32(code, pc + 4);
    pc += 8;
    const Value& target = regs[obj_reg];
    FeedbackSlot& fb_slot = chunk.feedback[fb_idx];
    bool handled = false;
    if (target.is_function()) {
        Object* obj = target.as_object();
        const FeedbackBody& fb = fb_slot.read();
        if (f.feedback_rooted && !fb.proto_mega && !obj->has_any_descriptor_override()) {
            Shape* rs = obj->get_shape();
            Object* p0 = obj->get_prototype();
            uint64_t pep = Object::proto_epoch();
            for (uint8_t k = 0; k < fb.proto_count; k++) {
                const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                    if (pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() &&
                        pe.cached_value.is_function() &&
                        pe.cached_value.as_function() == ObjectFactory::get_pristine_function_call()) {
                        Value this_arg = argc > 0 ? regs[args_start] : Value();
                        std::span<const Value> call_args(
                            regs + args_start + (argc > 0 ? 1 : 0), argc > 0 ? argc - 1 : 0);
                        acc = target.as_function()->call_register_args(ctx, call_args, this_arg);
                        handled = true;
                    }
                    break;
                }
            }
        }
    }
    if (!handled) {
        Value method = get_named(ctx, target, "call", &fb_slot, owner, f.feedback_rooted);
        CHECK_EXC_TAIL();
        std::span<const Value> call_args(regs + args_start, argc);
        if (method.is_function()) {
            acc = method.as_function()->call_register_args(ctx, call_args, target);
        } else if (method.is_object() &&
                   method.as_object()->get_type() == Object::ObjectType::Proxy) {
            std::vector<Value> trap_args(call_args.begin(), call_args.end());
            acc = static_cast<Proxy*>(method.as_object())->apply_trap(trap_args, target);
        } else {
            ctx.throw_type_error("value.call is not a function");
        }
    }
    Collector::safepoint();
    CHECK_EXC_TAIL();
    DISPATCH();
}

// `X.apply(thisArg, argsArray)`, exactly two arguments (any other count
// takes the plain GetNamed+CallResolved path). Same idea as
// CallViaFunctionCall but for "apply": the fast path unpacks argsArray via
// Object::get_element (CreateListFromArrayLike, matching Function.
// prototype.apply's own native body) instead of the iterator-protocol
// spread CallSpread uses, since apply's argsArray only has to be
// array-like, never iterable.
QUANTA_HANDLER Value h_gen_CallViaFunctionApply(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint8_t args_start = code[pc + 1];
                uint16_t fb_idx = read_u16(code, pc + 2);
                pc += 4;
                const Value& target = regs[obj_reg];
                FeedbackSlot& fb_slot = chunk.feedback[fb_idx];
                bool frame_args = regs[args_start + 1].is_vm_tdz_sentinel();
                bool handled = false;
                if (target.is_function()) {
                    Object* obj = target.as_object();
                    const FeedbackBody& fb = fb_slot.read();
                    if (f.feedback_rooted && !fb.proto_mega && !obj->has_any_descriptor_override()) {
                        Shape* rs = obj->get_shape();
                        Object* p0 = obj->get_prototype();
                        uint64_t pep = Object::proto_epoch();
                        for (uint8_t k = 0; k < fb.proto_count; k++) {
                            const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                            if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                                if (pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() &&
                                    pe.cached_value.is_function() &&
                                    pe.cached_value.as_function() == ObjectFactory::get_pristine_function_apply()) {
                                    if (frame_args) {
                                        // X.apply(t, arguments) with `arguments` elided: the frame's own
                                        // argument list is exactly what CreateListFromArrayLike would
                                        // have read off the object, so no object is built.
                                        // (A plain function is entered stackless, as `.call` enters it: its arguments stay where this frame has them,
                                        // and this frame outlives it.)
                                        Function* tf = target.as_function();
                                        if (LIKELY(f.inline_ok && tf->fast_callable() && tf->get_executable()->bytecode_chunk->inline_state != kInlineNever)) {
                                            Frame* callee_frame;
                                            if (inline_call_enter(f, tf, f.args.data(), static_cast<uint32_t>(f.args.size()), regs[args_start], pc, callee_frame))
                                                [[clang::musttail]] return kHandlers[callee_frame->code[0]](*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
                                        }
                                        acc = tf->call_register_args(ctx, f.args, regs[args_start]);
                                        handled = true;
                                        break;
                                    }
                                    const Value& this_arg = regs[args_start];
                                    const Value& args_array = regs[args_start + 1];
                                    // Most .apply() calls pass a handful of
                                    // arguments -- a stack array is scanned as
                                    // a GC root the same way this frame's own
                                    // locals are, so call_register_args's
                                    // Plain-function path takes it with no
                                    // allocation and no vector to root. Only
                                    // an argArray longer than this falls back
                                    // to one, same as before.
                                    constexpr uint32_t kInlineApplyArgs = 8;
                                    // A short ordinary array of real elements is read without running anything, and a plain function takes it
                                    // without nesting. (Its own block: nothing in it has a destructor for the tail call to skip.)
                                    if (args_array.is_object() && args_array.as_object()->get_type() == Object::ObjectType::Array) {
                                        const Object* source = args_array.as_object();
                                        const uint32_t count = source->element_count();
                                        if (count <= kInlineApplyArgs && source->has_only_dense_elements()) {
                                            Value copied[kInlineApplyArgs];
                                            for (uint32_t i = 0; i < count; i++) copied[i] = source->get_element_unchecked(i);
                                            Frame* callee_frame;
                                            if (inline_call_enter_copied(f, target.as_function(), copied, count, this_arg, pc, callee_frame))
                                                [[clang::musttail]] return kHandlers[callee_frame->code[0]](*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
                                        }
                                    }
                                    Value stack_args[kInlineApplyArgs];
                                    uint32_t inline_count = 0;
                                    std::vector<Value> heap_args;
                                    bool use_heap = false;
                                    if (!args_array.is_undefined() && !args_array.is_null()) {
                                        if (!args_array.is_object() && !args_array.is_function()) {
                                            ctx.throw_type_error(
                                                "CreateListFromArrayLike: argArray must be an object");
                                        } else if (args_array.is_object()) {
                                            Object* arr_obj = args_array.as_object();
                                            Value length_val = arr_obj->get_property("length");
                                            CHECK_EXC();
                                            if (length_val.is_number()) {
                                                uint32_t length = static_cast<uint32_t>(length_val.to_number());
                                                if (length <= kInlineApplyArgs) {
                                                    for (uint32_t i = 0; i < length; i++) {
                                                        stack_args[i] = arr_obj->get_element(i);
                                                    }
                                                    inline_count = length;
                                                } else {
                                                    use_heap = true;
                                                    heap_args.reserve(length);
                                                    for (uint32_t i = 0; i < length; i++) {
                                                        heap_args.push_back(arr_obj->get_element(i));
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    CHECK_EXC();
                                    if (use_heap) {
                                        ValueVectorRoot heap_args_root(&heap_args);
                                        acc = target.as_function()->call_register_args(ctx, heap_args, this_arg);
                                    } else {
                                        acc = target.as_function()->call_register_args(
                                            ctx, std::span<const Value>(stack_args, inline_count), this_arg);
                                    }
                                    handled = true;
                                }
                                break;
                            }
                        }
                    }
                }
                if (!handled && frame_args && owner) {
                    // Anything other than the pristine apply gets to see a real
                    // arguments object, as it would have without the elision.
                    regs[args_start + 1] = Value(owner->build_arguments_object(ctx, f.args, true).release());
                }
                if (!handled) {
                    Value method = get_named(ctx, target, "apply", &fb_slot, owner, f.feedback_rooted);
                    CHECK_EXC();
                    std::span<const Value> call_args(regs + args_start, 2);
                    if (method.is_function()) {
                        acc = method.as_function()->call_register_args(ctx, call_args, target);
                    } else if (method.is_object() &&
                               method.as_object()->get_type() == Object::ObjectType::Proxy) {
                        std::vector<Value> trap_args(call_args.begin(), call_args.end());
                        acc = static_cast<Proxy*>(method.as_object())->apply_trap(trap_args, target);
                    } else {
                        ctx.throw_type_error("value.apply is not a function");
                    }
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_CallViaFunctionApply -- see h_GetNamedWide's
// own comment. Identical body past the operand-read prologue; only fb_idx
// widens.
QUANTA_HANDLER Value h_CallViaFunctionApplyWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint8_t args_start = code[pc + 2];
    uint32_t fb_idx = read_u32(code, pc + 3);
    pc += 7;
    const Value& target = regs[obj_reg];
    FeedbackSlot& fb_slot = chunk.feedback[fb_idx];
    bool frame_args = regs[args_start + 1].is_vm_tdz_sentinel();
    bool handled = false;
    if (target.is_function()) {
        Object* obj = target.as_object();
        const FeedbackBody& fb = fb_slot.read();
        if (f.feedback_rooted && !fb.proto_mega && !obj->has_any_descriptor_override()) {
            Shape* rs = obj->get_shape();
            Object* p0 = obj->get_prototype();
            uint64_t pep = Object::proto_epoch();
            for (uint8_t k = 0; k < fb.proto_count; k++) {
                const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                    if (pe.from_descriptor && pe.desc_epoch == Object::descriptor_epoch() &&
                        pe.cached_value.is_function() &&
                        pe.cached_value.as_function() == ObjectFactory::get_pristine_function_apply()) {
                        if (frame_args) {
                            // X.apply(t, arguments) with `arguments` elided: the frame's own
                            // argument list is exactly what CreateListFromArrayLike would
                            // have read off the object, so no object is built.
                            acc = target.as_function()->call_register_args(ctx, f.args, regs[args_start]);
                            handled = true;
                            break;
                        }
                        const Value& this_arg = regs[args_start];
                        const Value& args_array = regs[args_start + 1];
                        constexpr uint32_t kInlineApplyArgs = 8;
                        Value stack_args[kInlineApplyArgs];
                        uint32_t inline_count = 0;
                        std::vector<Value> heap_args;
                        bool use_heap = false;
                        if (!args_array.is_undefined() && !args_array.is_null()) {
                            if (!args_array.is_object() && !args_array.is_function()) {
                                ctx.throw_type_error(
                                    "CreateListFromArrayLike: argArray must be an object");
                            } else if (args_array.is_object()) {
                                Object* arr_obj = args_array.as_object();
                                Value length_val = arr_obj->get_property("length");
                                CHECK_EXC_TAIL();
                                if (length_val.is_number()) {
                                    uint32_t length = static_cast<uint32_t>(length_val.to_number());
                                    if (length <= kInlineApplyArgs) {
                                        for (uint32_t i = 0; i < length; i++) {
                                            stack_args[i] = arr_obj->get_element(i);
                                        }
                                        inline_count = length;
                                    } else {
                                        use_heap = true;
                                        heap_args.reserve(length);
                                        for (uint32_t i = 0; i < length; i++) {
                                            heap_args.push_back(arr_obj->get_element(i));
                                        }
                                    }
                                }
                            }
                        }
                        CHECK_EXC_TAIL();
                        if (use_heap) {
                            ValueVectorRoot heap_args_root(&heap_args);
                            acc = target.as_function()->call_register_args(ctx, heap_args, this_arg);
                        } else {
                            acc = target.as_function()->call_register_args(
                                ctx, std::span<const Value>(stack_args, inline_count), this_arg);
                        }
                        handled = true;
                    }
                    break;
                }
            }
        }
    }
    if (!handled && frame_args && owner) {
        // Anything other than the pristine apply gets to see a real
        // arguments object, as it would have without the elision.
        regs[args_start + 1] = Value(owner->build_arguments_object(ctx, f.args, true).release());
    }
    if (!handled) {
        Value method = get_named(ctx, target, "apply", &fb_slot, owner, f.feedback_rooted);
        CHECK_EXC_TAIL();
        std::span<const Value> call_args(regs + args_start, 2);
        if (method.is_function()) {
            acc = method.as_function()->call_register_args(ctx, call_args, target);
        } else if (method.is_object() &&
                   method.as_object()->get_type() == Object::ObjectType::Proxy) {
            std::vector<Value> trap_args(call_args.begin(), call_args.end());
            acc = static_cast<Proxy*>(method.as_object())->apply_trap(trap_args, target);
        } else {
            ctx.throw_type_error("value.apply is not a function");
        }
    }
    Collector::safepoint();
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Construct(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t callee_reg = code[pc];
                uint8_t args_start = code[pc + 1];
                uint8_t argc = code[pc + 2];
                uint16_t name_idx = read_u16(code, pc + 3);
                pc += 5;
                const Value& callee = regs[callee_reg];
                std::span<const Value> call_args(regs + args_start, argc);
                if (callee.is_function()) {
                    // A literal `new X()` targets X regardless of any ambient
                    // new.target from an enclosing constructor call.
                    Value old_new_target = ctx.get_new_target();
                    ctx.set_new_target(callee);
                    acc = callee.as_function()->construct(ctx, call_args);
                    ctx.set_new_target(old_new_target);
                } else if (callee.is_object() &&
                           callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                    acc = static_cast<Proxy*>(callee.as_object())->construct_trap(call_args);
                } else {
                    ctx.throw_type_error(chunk.name_at(name_idx) + " is not a constructor");
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CallSpread(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t func_reg = code[pc];
                uint8_t this_reg = code[pc + 1];
                uint8_t args_reg = code[pc + 2];
                uint16_t name_idx = read_u16(code, pc + 3);
                pc += 5;
                const Value& callee = regs[func_reg];
                // The operand is a spread SOURCE, not necessarily a
                // materialized argument array: a call whose whole argument
                // list is one spread (`f(...xs)`, the common shape) hands the
                // original iterable straight through, so nothing is
                // allocated. Mixed lists still arrive as a prebuilt Array,
                // which append_spread_values bulk-copies.
                constexpr uint32_t kInlineSpreadArgs = 8;
                Value stack_args[kInlineSpreadArgs];
                uint32_t inline_count = 0;
                if (try_spread_small_array(regs[args_reg], stack_args, kInlineSpreadArgs, inline_count)) {
                    std::span<const Value> call_args(stack_args, inline_count);
                    if (callee.is_function()) {
                        Frame* callee_frame;
                        if (inline_call_enter_copied(f, callee.as_function(), stack_args, inline_count, regs[this_reg], pc, callee_frame))
                            [[clang::musttail]] return kHandlers[callee_frame->code[0]](*callee_frame, 0, Value(), callee_frame->regs, callee_frame->code);
                        acc = callee.as_function()->call_register_args(ctx, call_args, regs[this_reg]);
                    } else if (callee.is_object() &&
                               callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                        std::vector<Value> trap_args(call_args.begin(), call_args.end());
                        acc = static_cast<Proxy*>(callee.as_object())->apply_trap(trap_args, regs[this_reg]);
                    } else {
                        ctx.throw_type_error(chunk.name_at(name_idx) + " is not a function");
                    }
                } else {
                    std::vector<Value> call_args;
                    ValueVectorRoot call_args_root(&call_args);
                    append_spread_values(ctx, regs[args_reg], call_args);
                    CHECK_EXC();
                    if (callee.is_function()) {
                        acc = callee.as_function()->call(ctx, call_args, regs[this_reg]);
                    } else if (callee.is_object() &&
                               callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                        std::vector<Value> trap_args(call_args.begin(), call_args.end());
                        acc = static_cast<Proxy*>(callee.as_object())->apply_trap(trap_args, regs[this_reg]);
                    } else {
                        ctx.throw_type_error(chunk.name_at(name_idx) + " is not a function");
                    }
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ConstructSpread(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t callee_reg = code[pc];
                uint8_t args_reg = code[pc + 1];
                uint16_t name_idx = read_u16(code, pc + 2);
                pc += 4;
                const Value& callee = regs[callee_reg];
                // See CallSpread: a spread source, not always an array.
                constexpr uint32_t kInlineSpreadArgs = 8;
                Value stack_args[kInlineSpreadArgs];
                uint32_t inline_count = 0;
                if (try_spread_small_array(regs[args_reg], stack_args, kInlineSpreadArgs, inline_count)) {
                    std::span<const Value> call_args(stack_args, inline_count);
                    if (callee.is_function()) {
                        Value old_new_target = ctx.get_new_target();
                        ctx.set_new_target(callee);
                        acc = callee.as_function()->construct(ctx, call_args);
                        ctx.set_new_target(old_new_target);
                    } else if (callee.is_object() &&
                               callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                        std::vector<Value> trap_args(call_args.begin(), call_args.end());
                        acc = static_cast<Proxy*>(callee.as_object())->construct_trap(trap_args);
                    } else {
                        ctx.throw_type_error(chunk.name_at(name_idx) + " is not a constructor");
                    }
                } else {
                    std::vector<Value> call_args;
                    ValueVectorRoot call_args_root(&call_args);
                    append_spread_values(ctx, regs[args_reg], call_args);
                    CHECK_EXC();
                    if (callee.is_function()) {
                        Value old_new_target = ctx.get_new_target();
                        ctx.set_new_target(callee);
                        acc = callee.as_function()->construct(ctx, call_args);
                        ctx.set_new_target(old_new_target);
                    } else if (callee.is_object() &&
                               callee.as_object()->get_type() == Object::ObjectType::Proxy) {
                        acc = static_cast<Proxy*>(callee.as_object())->construct_trap(call_args);
                    } else {
                        ctx.throw_type_error(chunk.name_at(name_idx) + " is not a constructor");
                    }
                }
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CreateRegExp(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t pat_idx = read_u16(code, pc);
                uint16_t flg_idx = read_u16(code, pc + 2);
                pc += 4;
                acc = create_regexp_literal(ctx, chunk.name_at(pat_idx), chunk.name_at(flg_idx));
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaEngineHelper(HANDLER_PARAMS) {
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t kind = code[pc];
                pc += 1;
                Object* global = ctx.get_global_object();
                acc = global ? global->get_internal_slot(
                          EngineHelper::slot_name(static_cast<EngineHelper::Kind>(kind)))
                             : Value();
                break;
            }
    } while (0);
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_HasPrivate(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t name_idx = read_u16(code, pc);
                pc += 2;
                acc = private_name_in(ctx, chunk.name_at(name_idx), acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetSuper(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t name_idx = read_u16(code, pc);
                pc += 2;
                if (!f.this_resolved && !ctx.this_needs_super()) { f.this_value = ctx.get_this_value(); CHECK_EXC(); f.this_resolved = true; }
                acc = super_get(ctx, chunk.name_at(name_idx), f.owner, frame_lexical_env(f), f.this_resolved ? &f.this_value : nullptr);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetSuper(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t base_reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                pc += 3;
                super_set_on(ctx, as_object_like(regs[base_reg]), chunk.name_at(name_idx), acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ResolveSuperBase(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t dst = code[pc];
                pc += 1;
                // The this-TDZ check belongs here rather than in the keyed opcodes:
                // GetThisBinding precedes the key expression, whose side effects must
                // not run first (13.3.7.1 step 2).
                if (ctx.this_needs_super()) {
                    ctx.throw_reference_error("Must call super constructor before accessing 'this' in derived class constructor");
                    CHECK_EXC();
                    break;
                }
                Object* base = resolve_super_base(ctx, f.owner, frame_lexical_env(f));
                CHECK_EXC();
                regs[dst] = base ? Value(base) : Value();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetSuperKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t base_reg = code[pc];
                pc += 1;
                std::string key = acc.to_property_key();
                CHECK_EXC();
                if (!f.this_resolved) { f.this_value = ctx.get_this_value(); CHECK_EXC(); f.this_resolved = true; }
                acc = super_get_on(ctx, as_object_like(regs[base_reg]), key, &f.this_value);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetSuperKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t base_reg = code[pc];
                uint8_t key_reg = code[pc + 1];
                pc += 2;
                std::string key = regs[key_reg].to_property_key();
                CHECK_EXC();
                super_set_on(ctx, as_object_like(regs[base_reg]), key, acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ThrowSuperDelete(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    (void)chunk;
    (void)code;
    ctx.throw_reference_error("Unsupported reference to 'super'");
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SuperCallSpread(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t arr_reg = code[pc];
                pc += 1;
                std::vector<Value> call_args;
                if (Object* arr = regs[arr_reg].is_object() ? regs[arr_reg].as_object() : nullptr) {
                    uint32_t n = static_cast<uint32_t>(arr->get_length());
                    call_args.reserve(n);
                    for (uint32_t i = 0; i < n; i++) call_args.push_back(arr->get_element(i));
                }
                acc = perform_super_call(ctx, call_args, ctx.was_super_called());
                CHECK_EXC();
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SuperCall(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    // (Compiled code runs this with stackless calls off: the general super() then, and the frame's `this` follows all the same.)
    const bool derived_frame = f.construct_call && reinterpret_cast<InlineSlot*>(&f)->construct.derived;
    if (derived_frame && f.inline_ok && !ctx.was_super_called()) {
        Frame* parent_frame;
        if (inline_enter_super(f, regs + code[pc + 1], code[pc + 2], pc + 3, parent_frame))
            [[clang::musttail]] return kHandlers[parent_frame->code[0]](*parent_frame, 0, Value(), parent_frame->regs, parent_frame->code);
    }
    pc += 1;
    do {
                {
                uint8_t args_start = code[pc];
                uint8_t argc = code[pc + 1];
                pc += 2;
                std::vector<Value> call_args(regs + args_start, regs + args_start + argc);
                // The arguments already ran, so sampling here is what the
                // tree-walker gets by OR-ing its before/after samples.
                acc = perform_super_call(ctx, call_args, ctx.was_super_called());
                CHECK_EXC();
                // (The general super() gave the constructor its `this`: the frame's own copy follows.)
                if (derived_frame) { f.this_value = Value(ctx.get_this_binding()); f.this_resolved = true; }
                Collector::safepoint();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ObjectSpreadInto(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                pc += 1;
                if (Object* target = as_object_like(regs[obj_reg])) {
                    object_spread_into(ctx, target, acc);
                }
                CHECK_EXC();
                }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SpreadInto(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t arr_reg = code[pc];
                uint8_t idx_reg = code[pc + 1];
                pc += 2;
                std::vector<Value> expanded;
                ValueVectorRoot expanded_root(&expanded);
                append_spread_values(ctx, acc, expanded);
                CHECK_EXC();
                if (Object* target = as_object_like(regs[arr_reg])) {
                    uint32_t idx = static_cast<uint32_t>(regs[idx_reg].to_number());
                    for (const Value& v : expanded) target->set_element(idx++, v);
                    regs[idx_reg] = Value(static_cast<double>(idx));
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetNamed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                uint16_t fb_idx = read_u16(code, pc + 3);
                pc += 5;
                // Read before the call: a getter can write the register.
                Object* const learn_from = regs[obj_reg].is_object() ? regs[obj_reg].as_object() : nullptr;
                acc = get_named(ctx, regs[obj_reg], chunk.name_at(name_idx), &chunk.feedback[fb_idx], owner, f.feedback_rooted);
                CHECK_EXC();
                if (learn_from) {
                    const FeedbackBody* site = chunk.feedback[fb_idx].peek();
                    if (site && (site->mega || site->proto_mega)) mega_learn(learn_from, &chunk.name_at(name_idx));
                }
                break;
            }
    } while (0);
    FUSED_EPILOGUE(Op::GetNamedStar, 6);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_GetNamed, for a chunk needing more feedback
// slots than the narrow form's u16 operand can index -- see
// BytecodeCompiler::alloc_feedback_slot's own doc comment. Never fused
// (fused_store_form has no case for it), so no FUSED_EPILOGUE: the fast
// path's own optimizations don't apply either, since this opcode only
// exists on a path already vanishingly rare.
QUANTA_HANDLER Value h_GetNamedWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint16_t name_idx = read_u16(code, pc + 2);
    uint32_t fb_idx = read_u32(code, pc + 4);
    pc += 8;
    acc = get_named(ctx, regs[obj_reg], chunk.name_at(name_idx), &chunk.feedback[fb_idx], owner, f.feedback_rooted);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// A monomorphic own-property read is a shape compare and a slot load, and it
// cannot throw. get_named reaches that in a handful of instructions but the
// generated handler pays its prologue first, including the instr_pc store only
// a throw would ever need. The first feedback entry is the whole fast path
// here: a miss, a polymorphic site or anything that is not a plain object
// tail-calls the generated handler, which rescans from scratch.
// The prototype entry a site has learned for this receiver, when it is a data
// property: a shape slot on the holder or a value cached against the descriptor
// epoch. A getter or an absence has its own handling in the ordinary receiver's
// scan and is left to the generated handler here. Only meaningful for a receiver
// whose own names the caller has already ruled out.
inline bool inherited_data_entry(const FeedbackBody& fb, Object* obj, Value& out) {
    if (fb.proto_count == 0 || fb.proto_mega || obj->has_any_descriptor_override()) return false;
    const uint64_t word = obj->raw_shape_word();
    Object* p0 = obj->get_prototype_raw();
    const uint64_t pep = Object::proto_epoch();
    for (uint8_t k = 0; k < fb.proto_count; k++) {
        const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
        if (pe.receiver_word != word || pe.prototype != p0 || pe.proto_epoch != pep) continue;
        if (pe.is_getter || pe.absent) return false;
        if (pe.from_descriptor) {
            if (pe.desc_epoch != Object::descriptor_epoch()) return false;
            out = pe.cached_value;
            return true;
        }
        const Value* hs = pe.holder->get_shape_slot_unchecked(pe.slot_index);
        if (!hs) return false;
        out = *hs;
        return true;
    }
    return false;
}

// Runs an accessor's getter for a GetNamed read served from the inline cache.
// The call can throw, and this handler has no do/while(0) wrapper for CHECK_EXC's
// `continue` to land in, so the handler-table search CHECK_EXC does is here by
// hand: 0 -- the value is in acc; 1 -- a catch handler took the exception, pc
// and acc are set for the dispatch that resumes there; 2 -- nothing catches it
// in this frame and the handler returns.
// A getter read from an inline cache: the entry to a function whose gate is open (a leaf body answered in place, no context of its own) and not the
// general one, which a class getter called on every token of a parse was paying for.
inline Value call_getter_fast(Function* getter_fn, Context& ctx, const Value& receiver) {
    if (getter_fn->fast_callable()) return getter_fn->call_fast_gate(ctx, {}, receiver);
    return getter_fn->call_register_args(ctx, {}, receiver);
}

// A getter read as a stackless call: the accessor's frame is built the way a call's is, and its return finishes the read (stores the value in the register a
// GetNamedStar names, then goes on after the instruction). False, with nothing done, for a getter the stackless path does not take.
template <bool Fused>
[[gnu::always_inline]] inline bool enter_getter_frame(Frame& f, uint32_t pc, const uint8_t* code, Function* getter_fn, const Value& receiver, Frame*& cf) {
    if (UNLIKELY(!f.inline_ok)) return false;
    if (!getter_fn->fast_callable() && !getter_fn->maybe_env_callable()) return false;
    f.instr_pc = pc;
    if (!inline_call_enter(f, getter_fn, nullptr, 0, receiver, pc + (Fused ? 7u : 6u), cf)) return false;
    if constexpr (Fused) {
        reinterpret_cast<InlineSlot*>(cf)->store_reg = code[pc + 6];
        cf->store_acc_reg = true;
        cf->rare_pop = true;
    }
    return true;
}

#define DISPATCH_ENTERED_FRAME(cf)                                                                                                                  \
    do {                                                                                                                                             \
        if (UNLIKELY((cf)->chunk->bl_compiled)) [[clang::musttail]] return h_RunCompiledFrame(*(cf), 0, Value(), (cf)->regs, (cf)->code);            \
        [[clang::musttail]] return kHandlers[(cf)->code[0]](*(cf), 0, Value(), (cf)->regs, (cf)->code);                                              \
    } while (0)

inline int call_cached_getter(Frame& f, uint32_t& pc, Value& acc, Function* getter_fn,
                              const Value& receiver) {
    if (typed_length_getter(getter_fn, receiver, acc)) return 0;
    f.instr_pc = pc;
    Value result = call_getter_fast(getter_fn, *f.ctx, receiver);
    if (!f.ctx->has_exception()) { acc = result; return 0; }
    const BytecodeChunk& chunk = *f.chunk;
    int32_t handler_pc = -1;
    uint32_t best_width = UINT32_MAX;
    if (chunk.handlers) for (const auto& h : *chunk.handlers) {
        if (pc >= h.start_pc && pc < h.end_pc) {
            uint32_t width = h.end_pc - h.start_pc;
            if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
        }
    }
    if (handler_pc < 0) return 2;
    acc = f.ctx->get_exception();
    f.ctx->clear_exception();
    pc = static_cast<uint32_t>(handler_pc);
    return 1;
}

template <bool Fused> QUANTA_HANDLER Value h_GetNamedRest(HANDLER_PARAMS);

// Only the read that answers from the receiver's own shape slot, which is
// seven in ten of them. Everything else -- an Array's length, an inherited
// property, a primitive receiver, a miss -- tail-calls the handler below, so
// the common read stops paying that handler's prologue: it saves five
// callee-saved registers and a frame, for paths it does not take.
template <bool Fused>
QUANTA_HANDLER Value h_GetNamedFast(HANDLER_PARAMS) {
    const Value& receiver = regs[code[pc + 1]];
    if (LIKELY(receiver.is_object())) {
        Object* obj = receiver.as_object();
        const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
        const FeedbackSlot::Entry& e = fb.entries[0];
        // The receiver's own word -- shape and object type together -- against the one the site
        // learned: a hit means a plain data property on a type this path serves (anything else
        // is stored with a word no receiver has). The shape says the slot exists, which is the
        // same promise the collector's trace relies on to walk the butterfly unchecked, so no
        // capacity test here either.
        if (LIKELY(e.word == obj->raw_shape_word() && !obj->has_any_descriptor_override())) {
            acc = *obj->shape_slot_for_cached_index(e.slot_index);
            FUSED_TAIL(6);
        }
        {
            // The other read that decides most of them: a method or a field
            // found on the prototype, through the site's first inherited entry.
            // It costs the slower handler a five-register prologue and a scan
            // of the own entries to get to the same compare. Getters, absences
            // and further entries are still that handler's.
            // The entry's word carries the receiver's type, so one compare
            // stands in for the type gate and the shape test both -- and an
            // Array or a Map, which that gate used to keep out, is served by
            // an entry only its own type could have produced.
            if (f.feedback_rooted && fb.proto_count != 0 && !fb.proto_mega &&
                !obj->has_any_descriptor_override()) {
                const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[0];
                if (pe.receiver_word == obj->raw_shape_word() &&
                    pe.prototype == obj->get_prototype_raw() &&
                    pe.proto_epoch == Object::proto_epoch() &&
                    !pe.absent && !pe.is_getter) {
                    if (pe.from_descriptor) {
                        if (pe.desc_epoch == Object::descriptor_epoch()) {
                            acc = pe.cached_value;
                            FUSED_TAIL(6);
                        }
                    } else if (const Value* hs = pe.holder->get_shape_slot_unchecked(pe.slot_index)) {
                        acc = *hs;
                        FUSED_TAIL(6);
                    }
                }
            }
        }
    }
    [[clang::musttail]] return h_GetNamedRest<Fused>(f, pc, acc, regs, code);
}

template <bool Fused>
QUANTA_HANDLER Value h_GetNamedRest(HANDLER_PARAMS) {
    const Value& receiver = regs[code[pc + 1]];
    // An own property that lives in the receiver's descriptor map -- every
    // namespace builtin, where the shape-slot entry above can never hit
    // because a non-enumerable property has no slot to be in. The receiver's
    // own identity is the key and the descriptor epoch retires the entry, so
    // the whole test is two compares against a site that has learned one.
    // It sits ahead of the is_object() gate because a constructor namespace
    // is a function object, and those never reach that gate at all.
    {
        const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
        if (fb.own_desc_receiver() != nullptr &&
            fb.own_desc_epoch() == Object::descriptor_epoch() &&
            as_object_like(receiver) == fb.own_desc_receiver()) {
            acc = fb.own_desc_value();
            FUSED_TAIL(6);
        }
    }
    if (receiver.is_string()) {
        // A string's `length`, and a method read from String.prototype, answered from what the site has learned: the generic
        // read below would walk get_named and the primitive-receiver path for either.
        const FeedbackBody& sfb = f.chunk->feedback[read_u16(code, pc + 4)].read();
        if (sfb.str_length) {
            acc = Value(static_cast<double>(receiver.as_string()->utf16_length()));
            FUSED_TAIL(6);
        }
        if (sfb.prim_valid() && !sfb.prim_is_getter() && sfb.prim_desc_epoch() == Object::descriptor_epoch() &&
            sfb.prim_proto() == Context::primitive_prototype(Context::PrimitiveKind::String)) {
            acc = sfb.prim_value();
            FUSED_TAIL(6);
        }
    }
    if (LIKELY(receiver.is_object())) {
        Object* obj = receiver.as_object();
        if (obj->get_type() == Object::ObjectType::TypedArray) {
            const FeedbackBody& tfb = f.chunk->feedback[read_u16(code, pc + 4)].read();
            if (tfb.ta_length && typed_length_ok(obj)) {
                // (Another view than the one the site noted: the optimizing tier is told, so that it does not build on the first alone.)
                if (UNLIKELY(tfb.ta_word != obj->raw_shape_word() && !tfb.ta_mixed)) {
                    FeedbackBody& b = f.chunk->feedback[read_u16(code, pc + 4)].ensure();
                    b.note_ta_view(obj->raw_shape_word(), static_cast<uint8_t>(static_cast<TypedArrayBase*>(obj)->get_array_type()));
                }
                acc = Value(static_cast<double>(static_cast<TypedArrayBase*>(obj)->length()));
                FUSED_TAIL(6);
            }
        } else if (obj->get_type() == Object::ObjectType::Array) {
            // A dense Array's length is its element count, and `length` can
            // never become an accessor on one, so the count answers the read
            // exactly. A length moved into a descriptor fails the dense check
            // and takes the general path.
            const FeedbackBody& afb = f.chunk->feedback[read_u16(code, pc + 4)].read();
            if (LIKELY(afb.array_length && obj->has_only_dense_elements())) {
                acc = Value(static_cast<double>(obj->element_count()));
                FUSED_TAIL(6);
            }
            // A method read off Array.prototype -- push, pop, map, indexOf -- is
            // an inherited property like any other. get_named admits an Array
            // receiver for every name but `length` and the indices and learns
            // the entry, but this handler never looked one up for an Array, so
            // every array method call took the generated handler and the full
            // get_named to find an entry that was sitting here. No name test
            // is needed: an entry carries the receiver's type, so only one
            // learned from an Array can match, and none is ever learned for
            // `length`.
            if (f.feedback_rooted && inherited_data_entry(afb, obj, acc)) {
                FUSED_TAIL(6);
            }
        } else if (obj->get_type() == Object::ObjectType::Map || obj->get_type() == Object::ObjectType::Set) {
            // The same for a Map or a Set, whose only own name besides the
            // shape's is `size` -- never learned, for the same reason.
            if (f.feedback_rooted &&
                inherited_data_entry(f.chunk->feedback[read_u16(code, pc + 4)].read(), obj, acc)) {
                FUSED_TAIL(6);
            }
        } else if (obj->get_type() == Object::ObjectType::Custom && plain_custom_named(obj)) {
            // A generator or an iterator: `next` and the rest are inherited methods.
            if (f.feedback_rooted &&
                inherited_data_entry(f.chunk->feedback[read_u16(code, pc + 4)].read(), obj, acc)) {
                FUSED_TAIL(6);
            }
        } else if (LIKELY(shape_fast_path_ok(obj->get_type()))) {
            const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
            // Every learned entry, not just the first. The handler above tries
            // that one and hands the rest here, so a site that has seen more
            // than one shape -- three objects taking turns is enough -- reached
            // the generated handler on every read but the one whose shape
            // happened to be learned first, and rescanned from scratch to find
            // an entry that was sitting right here.
            //
            // The stamp and the receiver's own map answer the same question
            // from different sides: the stamp says no object had an override
            // when the entry was learned, the map says this object has none
            // now. The stamp is global, so a single defineProperty anywhere
            // retires every entry and nothing revives them -- which is what
            // sent nearly every read here down the general path. The map is
            // per-receiver and re-establishes itself on every read, and it is
            // the one that can be trusted from a single object.
            Shape* own_shape = obj->get_shape();
            for (uint8_t k = 0; k < fb.count; k++) {
                const FeedbackSlot::Entry& cand = fb.entries[k];
                if (cand.shape() != own_shape) continue;
                cand.met(obj->raw_shape_word());
                if (obj->has_any_descriptor_override()) break;
                if (const Value* slot = obj->get_shape_slot_unchecked(cand.slot_index)) {
                    if (!cand.is_accessor) {
                        acc = *slot;
                        // (The entry that served comes first from now on: the fast handler tries that one alone, and the optimizing tier tries its shapes in
                        // the site's order, so the one the program is meeting now is the first compare of both.)
                        if (k && g_ic_mru) {
                            FeedbackBody& wb = f.chunk->feedback[read_u16(code, pc + 4)].ensure();
                            std::swap(wb.entries[0], wb.entries[k]);
                        }
                        FUSED_TAIL(6);
                    }
                    // An own accessor pair holds its getter in the slot; a
                    // setter-only property holds nothing callable, and reads as
                    // undefined on the general path.
                    if (Function* getter_fn = as_function(as_object_like(*slot))) {
                        if (Frame* gcf; enter_getter_frame<Fused>(f, pc, code, getter_fn, receiver, gcf)) DISPATCH_ENTERED_FRAME(gcf);
                        switch (call_cached_getter(f, pc, acc, getter_fn, receiver)) {
                            case 0: FUSED_TAIL(6);
                            case 1: DISPATCH();
                            default: return Value();
                        }
                    }
                }
                break;
            }
            // Inherited-property fast path -- the same entry scan get_named
            // does, hoisted here. Reading a method off a prototype is the
            // single commonest read this handler could not serve, and each
            // one paid the generated handler's prologue and a rescan from
            // scratch. The own-descriptor guard is the whole-object form
            // rather than the keyed one: strictly stronger, and O(1).
            if (f.feedback_rooted && !fb.proto_mega && fb.proto_count > 0 &&
                !obj->has_any_descriptor_override()) {
                Shape* rs = obj->get_shape();
                // Not get_prototype(): a Proxy is the only type whose answer is not the
            // stored pointer, and neither gate this sits behind lets one through.
            Object* p0 = obj->get_prototype_raw();
                uint64_t pep = Object::proto_epoch();
                for (uint8_t k = 0; k < fb.proto_count; k++) {
                    const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                    if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                        // An absence is a value like any other here: undefined.
                        if (pe.absent) {
                            acc = Value();
                            FUSED_TAIL(6);
                        }
                        // An inherited getter (class `get x()`, always a
                        // prototype descriptor, never a shape slot) used to
                        // fall all the way to h_gen_GetNamed here -- a full
                        // descriptor rebuild plus chain walk on every single
                        // call, even once this exact call site had already
                        // proven it monomorphic. The call itself can still
                        // throw, so it gets the same handler-table search
                        // CHECK_EXC does, just written by hand: this handler
                        // has no do/while(0)+FUSED_EPILOGUE wrapper of its own
                        // for the macro's `continue` to land in.
                        if (pe.is_getter) {
                            if (pe.desc_epoch == Object::descriptor_epoch()) {
                                if (Function* getter_fn = pe.cached_value.as_function()) {
                                    if (typed_length_getter(getter_fn, receiver, acc)) FUSED_TAIL(6);
                                    if (Frame* gcf; enter_getter_frame<Fused>(f, pc, code, getter_fn, receiver, gcf)) DISPATCH_ENTERED_FRAME(gcf);
                                    f.instr_pc = pc;
                                    Value result = call_getter_fast(getter_fn, *f.ctx, receiver);
                                    if (f.ctx->has_exception()) {
                                        const BytecodeChunk& chunk = *f.chunk;
                                        int32_t handler_pc = -1;
                                        uint32_t best_width = UINT32_MAX;
                                        if (chunk.handlers) for (const auto& h : *chunk.handlers) {
                                            if (pc >= h.start_pc && pc < h.end_pc) {
                                                uint32_t width = h.end_pc - h.start_pc;
                                                if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
                                            }
                                        }
                                        if (handler_pc < 0) return Value();
                                        acc = f.ctx->get_exception();
                                        f.ctx->clear_exception();
                                        pc = static_cast<uint32_t>(handler_pc);
                                        DISPATCH();
                                    }
                                    acc = result;
                                    FUSED_TAIL(6);
                                }
                            }
                            break;
                        }
                        if (pe.from_descriptor) {
                            if (pe.desc_epoch == Object::descriptor_epoch()) {
                                acc = pe.cached_value;
                                if (k && g_ic_mru) {
                                    FeedbackBody& wb = f.chunk->feedback[read_u16(code, pc + 4)].ensure();
                                    std::swap(wb.proto_entries[0], wb.proto_entries[k]);
                                }
                                FUSED_TAIL(6);
                            }
                        } else if (const Value* hs = pe.holder->get_shape_slot_unchecked(pe.slot_index)) {
                            acc = *hs;
                            if (k && g_ic_mru) {
                                FeedbackBody& wb = f.chunk->feedback[read_u16(code, pc + 4)].ensure();
                                std::swap(wb.proto_entries[0], wb.proto_entries[k]);
                            }
                            FUSED_TAIL(6);
                        }
                        break;
                    }
                }
            }
        }
    } else if (receiver.is_function()) {
        // `F.prototype`, read off a function: the field itself, where the general path checks the
        // key against "arguments", "caller", "name" and "length" first and then walks the
        // descriptors -- the commonest read a function receiver gets (`new` setups, class
        // factories, every `instanceof` written by hand).
        {
            // The interned "prototype", made on the first function read this thread does (a plain
            // thread_local, so the test is one load rather than a guarded static).
            static constinit thread_local const std::string* prototype_name = nullptr;
            if (UNLIKELY(!prototype_name)) prototype_name = Shape::intern("prototype");
            if (f.chunk->names[read_u16(code, pc + 2)] == prototype_name) {
                Function* fn = receiver.as_function();
                if (fn->has_plain_prototype()) {
                    acc = fn->constructor_prototype();
                    FUSED_TAIL(6);
                }
            }
        }
        // A function's own data property (`F.superConstructor`, a static): the shape's slot, as for an ordinary receiver, for every name
        // Function::get_property does not answer itself.
        {
            static constinit thread_local const std::string* special[5] = {};
            if (UNLIKELY(!special[0])) {
                special[0] = Shape::intern("prototype"); special[1] = Shape::intern("name"); special[2] = Shape::intern("length");
                special[3] = Shape::intern("arguments"); special[4] = Shape::intern("caller");
            }
            const std::string* nm = f.chunk->names[read_u16(code, pc + 2)];
            if (nm != special[0] && nm != special[1] && nm != special[2] && nm != special[3] && nm != special[4]) {
                Object* fo = receiver.as_object();
                const FeedbackBody& ffb = f.chunk->feedback[read_u16(code, pc + 4)].read();
                Shape* own_shape = fo->get_shape();
                for (uint8_t k = 0; k < ffb.count; k++) {
                    const FeedbackSlot::Entry& cand = ffb.entries[k];
                    if (cand.shape() != own_shape) continue;
                    cand.met(fo->raw_shape_word());
                    if (fo->has_any_descriptor_override() || cand.is_accessor) break;
                    if (const Value* slot = fo->get_shape_slot_unchecked(cand.slot_index)) {
                        acc = *slot;
                        FUSED_TAIL(6);
                    }
                    break;
                }
            }
        }
        // A function is not is_object() (see Value's own tag split), so it
        // never reaches the branch above -- but Function IS-A Object in the
        // C++ hierarchy, and as_object() reads the same payload bits
        // regardless of which of the two tags produced them. The own-shape
        // scan above is skipped here on purpose: call/apply/bind and every
        // other Function.prototype builtin are (barring a rare, deliberate
        // shadow) never an own property, so only the inherited-property
        // scan -- the exact copy of get_named's own, restricted to the same
        // five names function_proto_read_cacheable excludes -- is worth
        // hoisting here. Anything this scan does not resolve still falls
        // through to get_named below, which is unconditionally correct for
        // an own "call" a shadow would create (a different shape than any
        // entry learned here could match).
        Object* obj = receiver.as_object();
        const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
        if (f.feedback_rooted && !fb.proto_mega && fb.proto_count > 0 &&
            !obj->has_any_descriptor_override() &&
            function_proto_read_cacheable(f.chunk->name_at(read_u16(code, pc + 2)))) {
            Shape* rs = obj->get_shape();
            // Not get_prototype(): a Proxy is the only type whose answer is not the
            // stored pointer, and neither gate this sits behind lets one through.
            Object* p0 = obj->get_prototype_raw();
            uint64_t pep = Object::proto_epoch();
            for (uint8_t k = 0; k < fb.proto_count; k++) {
                const FeedbackSlot::ProtoEntry& pe = fb.proto_entries[k];
                if (pe.receiver_shape == rs && pe.prototype == p0 && pe.proto_epoch == pep) {
                    if (pe.absent) {
                        acc = Value();
                        FUSED_TAIL(6);
                    }
                    // Same reasoning as the object-receiver scan above.
                    if (pe.is_getter) {
                        if (pe.desc_epoch == Object::descriptor_epoch()) {
                            if (Function* getter_fn = pe.cached_value.as_function()) {
                                if (typed_length_getter(getter_fn, receiver, acc)) FUSED_TAIL(6);
                                f.instr_pc = pc;
                                Value result = getter_fn->call_register_args(*f.ctx, {}, receiver);
                                if (f.ctx->has_exception()) {
                                    const BytecodeChunk& chunk = *f.chunk;
                                    int32_t handler_pc = -1;
                                    uint32_t best_width = UINT32_MAX;
                                    if (chunk.handlers) for (const auto& h : *chunk.handlers) {
                                        if (pc >= h.start_pc && pc < h.end_pc) {
                                            uint32_t width = h.end_pc - h.start_pc;
                                            if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
                                        }
                                    }
                                    if (handler_pc < 0) return Value();
                                    acc = f.ctx->get_exception();
                                    f.ctx->clear_exception();
                                    pc = static_cast<uint32_t>(handler_pc);
                                    DISPATCH();
                                }
                                acc = result;
                                FUSED_TAIL(6);
                            }
                        }
                        break;
                    }
                    if (pe.from_descriptor) {
                        if (pe.desc_epoch == Object::descriptor_epoch()) {
                            acc = pe.cached_value;
                            FUSED_TAIL(6);
                        }
                    } else if (const Value* hs = pe.holder->get_shape_slot_unchecked(pe.slot_index)) {
                        acc = *hs;
                        FUSED_TAIL(6);
                    }
                    break;
                }
            }
        }
    } else {
        // Primitive receiver. get_primitive_named already caches the resolved
        // value per site (prim_*), but only after get_named's entry checks, its
        // own `length`/index early-outs and the kind dispatch have all run --
        // so a `s.charCodeAt` that the cache can answer outright still pays the
        // generated handler's prologue and two calls to get there. This is the
        // identical predicate, asked where the read starts.
        //
        // The two string early-outs get_primitive_named runs first (`length`
        // and a canonical index) are not skipped, they are unreachable: a
        // GetNamed site's name is a compile-time constant, and either of those
        // returns before the cache is ever written, so a site whose name is one
        // of them can only carry a prim entry learned from a DIFFERENT kind --
        // whose prototype then fails the identity check below.
        const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
        if (LIKELY(fb.prim_valid() && !fb.prim_is_getter() &&
                   fb.prim_desc_epoch() == Object::descriptor_epoch())) {
            using PK = Context::PrimitiveKind;
            PK kind = receiver.is_string()  ? PK::String
                    : receiver.is_number()  ? PK::Number
                    : receiver.is_boolean() ? PK::Boolean
                    : receiver.is_bigint()  ? PK::BigInt
                    : receiver.is_symbol()  ? PK::Symbol
                                            : PK::Count;
            if (LIKELY(kind != PK::Count && Context::primitive_prototype(kind) == fb.prim_proto())) {
                acc = fb.prim_value();
                FUSED_TAIL(6);
            }
        }
    }
    // Past the site's own entries: the shared cache for what it cannot hold.
    if (receiver.is_object()) {
        Value cached;
        if (mega_probe(receiver.as_object(), &f.chunk->name_at(read_u16(code, pc + 2)), cached)) {
            acc = cached;
            FUSED_TAIL(6);
        }
    }
    [[clang::musttail]] return h_gen_GetNamed(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_SetNamed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                uint16_t fb_idx = read_u16(code, pc + 3);
                pc += 5;
                set_named(ctx, regs[obj_reg], chunk.name_at(name_idx), acc, &chunk.feedback[fb_idx], owner, f.feedback_rooted);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_SetNamed -- see h_GetNamedWide's own comment.
QUANTA_HANDLER Value h_SetNamedWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    Function* owner = f.owner;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint16_t name_idx = read_u16(code, pc + 2);
    uint32_t fb_idx = read_u32(code, pc + 4);
    pc += 8;
    set_named(ctx, regs[obj_reg], chunk.name_at(name_idx), acc, &chunk.feedback[fb_idx], owner, f.feedback_rooted);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// The write counterpart of h_GetNamedFast, with the same reasoning: a
// monomorphic own-property store is a shape compare and a slot write, and it
// cannot throw. The barrier still runs, since the store is what the remembered
// set needs to hear about.
QUANTA_HANDLER Value h_SetNamedRest(HANDLER_PARAMS);

// Whether storing `value` into an object can create an old-to-young edge the
// collector has to be told about (see write_barrier_for). A number, boolean,
// undefined or null cannot.
inline bool store_needs_barrier(const Value& value) {
    return !(value.is_number() || value.is_boolean() || value.is_undefined() || value.is_null());
}

// The half of a named store that has to call the collector. Reached by tail call after
// the value is already in its slot -- the order does not matter to the collector, which
// is told which object changed and cannot run between the two -- so that h_SetNamedFast,
// which stores numbers and booleans most of the time, keeps the call out of its own body
// and with it the seven pushes and pops a call used to cost every store.
[[gnu::noinline]] QUANTA_HANDLER Value h_SetNamedBarrier(HANDLER_PARAMS) {
    Collector::write_barrier(regs[code[pc + 1]].as_object());
    pc += 6;
    DISPATCH();
}

// A store that adds a property the site has seen added before: the shape changes and the
// object gets one more slot, which is a call.
[[gnu::noinline]] QUANTA_HANDLER Value h_SetNamedTransitionSlow(HANDLER_PARAMS);

// The common add: a number or boolean (no barrier), a slot the object already has room for.
// Nothing here calls, so the handler has no frame to build around the six checks and two
// stores; a store that needs the collector's barrier or a bigger butterfly is the slow form's.
QUANTA_HANDLER Value h_SetNamedTransition(HANDLER_PARAMS) {
    const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
    if (LIKELY(!fb.transition_mega && fb.transition_count != 0 && !store_needs_barrier(acc))) {
        const FeedbackSlot::TransitionEntry& te = fb.transitions[0];
        Object* obj = regs[code[pc + 1]].as_object();
        if (te.from_shape && te.from_shape == obj->get_shape() &&
            te.prototype == obj->get_prototype_raw() &&
            te.proto_epoch == Object::proto_epoch() &&
            obj->is_extensible() && !obj->has_any_descriptor_override() &&
            obj->add_shape_property_in_place(acc, te.to_shape)) {
            pc += 6;
            DISPATCH();
        }
    }
    [[clang::musttail]] return h_SetNamedTransitionSlow(f, pc, acc, regs, code);
}

[[gnu::noinline]] QUANTA_HANDLER Value h_SetNamedTransitionSlow(HANDLER_PARAMS) {
    const Value& receiver = regs[code[pc + 1]];
    Object* obj = receiver.as_object();
    const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
    // transitions[0] only -- the entry the sole-shape monomorphic case always hits;
    // te.from_shape's own null-ness (not fb.transition_count) is the guard, since an
    // unlearned slot must never be trusted even when obj->get_shape() itself happens to
    // be null (dictionary mode) and proto_epoch is still its initial 0.
    if (LIKELY(!fb.transition_mega && fb.transition_count != 0)) {
        const FeedbackSlot::TransitionEntry& te = fb.transitions[0];
        if (te.from_shape && te.from_shape == obj->get_shape() &&
            te.prototype == obj->get_prototype_raw() &&
            te.proto_epoch == Object::proto_epoch() &&
            obj->is_extensible()) {
            const std::string& name = f.chunk->name_at(read_u16(code, pc + 2));
            if (!obj->has_descriptor_override(name)) {
                // A number or boolean store needs no barrier, and the barrier is a
                // call: asking first keeps it (and the saves around it) off the
                // path of `this.x = 0`.
                if (store_needs_barrier(acc)) Collector::write_barrier(obj);
                obj->add_shape_property_cached(name, acc, te.to_shape);
                pc += 6;
                DISPATCH();
            }
        }
    }
    [[clang::musttail]] return h_SetNamedRest(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_SetNamedFast(HANDLER_PARAMS) {
    const Value& receiver = regs[code[pc + 1]];
    if (LIKELY(receiver.is_object())) {
        Object* obj = receiver.as_object();
        const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
        const FeedbackSlot::Entry& e = fb.entries[0];
        // Same word compare as the read side; the stamp is global and never revived, the
        // receiver's own map answers for itself.
        if (LIKELY(e.word == obj->raw_shape_word() && !obj->has_any_descriptor_override())) {
            obj->note_slot_store(obj->shape_slot_for_cached_index(e.slot_index), acc);
            *obj->shape_slot_for_cached_index(e.slot_index) = acc;
            if (store_needs_barrier(acc)) [[clang::musttail]] return h_SetNamedBarrier(f, pc, acc, regs, code);
            pc += 6;
            DISPATCH();
        }
        if (LIKELY(shape_fast_path_ok(obj->get_type()))) {
            // New-property transition cache: see h_SetNamedTransition.
            if (LIKELY(!fb.transition_mega && fb.transition_count != 0)) {
                [[clang::musttail]] return h_SetNamedTransition(f, pc, acc, regs, code);
            }
        }
    }
    if (receiver.is_function()) {
        // A function's own writable data property (`F.count = n`): the shape's slot, for every name Function::set_property does not treat itself.
        static constinit thread_local const std::string* special[5] = {};
        if (UNLIKELY(!special[0])) {
            special[0] = Shape::intern("prototype"); special[1] = Shape::intern("name"); special[2] = Shape::intern("length");
            special[3] = Shape::intern("arguments"); special[4] = Shape::intern("caller");
        }
        const std::string* nm = f.chunk->names[read_u16(code, pc + 2)];
        if (nm != special[0] && nm != special[1] && nm != special[2] && nm != special[3] && nm != special[4]) {
            Object* fo = receiver.as_object();
            const FeedbackBody& ffb = f.chunk->feedback[read_u16(code, pc + 4)].read();
            Shape* own_shape = fo->get_shape();
            for (uint8_t k = 0; k < ffb.count; k++) {
                const FeedbackSlot::Entry& cand = ffb.entries[k];
                if (cand.shape() != own_shape) continue;
                cand.met(fo->raw_shape_word());
                if (fo->has_any_descriptor_override() || cand.is_accessor) break;
                if (Value* slot = fo->get_shape_slot_unchecked(cand.slot_index)) {
                    write_barrier_for(fo, acc);
                    fo->note_slot_store(slot, acc);
                    *slot = acc;
                    pc += 6;
                    DISPATCH();
                }
                break;
            }
        }
    }
    [[clang::musttail]] return h_SetNamedRest(f, pc, acc, regs, code);
}

// The entries the handler above did not try. Split for the reason the read
// side is split: a monomorphic write is the overwhelming case and must not
// walk a loop to find the one entry it always hits, while a site that has
// seen more than one shape should not reach the general handler and rescan
// from scratch for an entry that is sitting right here.
QUANTA_HANDLER Value h_SetNamedRest(HANDLER_PARAMS) {
    const Value& receiver = regs[code[pc + 1]];
    if (LIKELY(receiver.is_object())) {
        Object* obj = receiver.as_object();
        if (LIKELY(shape_fast_path_ok(obj->get_type()))) {
            const FeedbackBody& fb = f.chunk->feedback[read_u16(code, pc + 4)].read();
            Shape* own_shape = obj->get_shape();
            for (uint8_t k = 1; k < fb.count; k++) {
                const FeedbackSlot::Entry& e = fb.entries[k];
                if (e.shape() != own_shape || e.is_accessor) continue;
                e.met(obj->raw_shape_word());
                if (obj->has_any_descriptor_override()) break;
                if (Value* slot = obj->get_shape_slot_unchecked(e.slot_index)) {
                    write_barrier_for(obj, acc);
                    obj->note_slot_store(slot, acc);
                    *slot = acc;
                    if (g_ic_mru) {      // (as for a read: the entry that served first from now on)
                        FeedbackBody& wb = f.chunk->feedback[read_u16(code, pc + 4)].ensure();
                        std::swap(wb.entries[0], wb.entries[k]);
                    }
                    pc += 6;
                    DISPATCH();
                }
                break;
            }
            // Transition-cache scan (entry 0 already tried by Fast above); see
            // its comment for the full precondition list being mirrored here.
            if (!fb.transition_mega && own_shape && obj->is_extensible()) {
                Object* proto0 = obj->get_prototype_raw();
                uint64_t epoch = Object::proto_epoch();
                for (uint8_t i = 1; i < fb.transition_count; i++) {
                    const auto& te = fb.transitions[i];
                    if (te.from_shape != own_shape || te.prototype != proto0 ||
                        te.proto_epoch != epoch) continue;
                    const std::string& name = f.chunk->name_at(read_u16(code, pc + 2));
                    if (obj->has_descriptor_override(name)) break;
                    write_barrier_for(obj, acc);
                    obj->add_shape_property_cached(name, acc, te.to_shape);
                    pc += 6;
                    DISPATCH();
                }
            } else if (fb.transition_mega) {
                const std::string& name = f.chunk->name_at(read_u16(code, pc + 2));
                if (Shape* to = mega_transition_probe(obj, &name)) {
                    write_barrier_for(obj, acc);
                    obj->add_shape_property_cached(name, acc, to);
                    pc += 6;
                    DISPATCH();
                }
            }
        }
    }
    [[clang::musttail]] return h_gen_SetNamed(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_GetKeyed(HANDLER_PARAMS);
QUANTA_HANDLER Value h_gen_SetKeyed(HANDLER_PARAMS);

QUANTA_HANDLER Value h_GetKeyedElement(HANDLER_PARAMS);

// An indexed access that just read or wrote a plain typed array: the site remembers the element type, so the optimizing tier can
// compile the access for it. A site that sees a second kind is marked as having none.
[[gnu::noinline]] void note_typed_elem_slow(const Frame& f, uint32_t fb, uint8_t kind) {
    auto* ic = f.chunk->ic_feedback.get();
    if (!ic || fb >= ic->keyed_feedback.size()) return;
    KeyedFeedback* kf = ic->keyed(fb);
    kf->elem_kind = kf->elem_kind == 0 || kf->elem_kind == kind ? kind : static_cast<uint8_t>(0xFF);
}
[[gnu::always_inline]] inline void note_typed_elem(const Frame& f, uint32_t fb, const TypedArrayBase* ta) {
    const uint8_t kind = static_cast<uint8_t>(1 + static_cast<uint8_t>(ta->get_array_type()));
    auto* ic = f.chunk->ic_feedback.get();
    if (LIKELY(ic && fb < ic->keyed_feedback.size())) {
        const KeyedFeedback* kf = ic->keyed_feedback[fb].get();
        if (LIKELY(kf && kf->elem_kind == kind)) return;
    }
    note_typed_elem_slow(f, fb, kind);
}

// An indexed access at this site went through the plain-element road: the optimizing tier can compile it for that.
[[gnu::noinline]] void note_plain_elem(const Frame& f, uint32_t fb) {
    auto* ic = f.chunk->ic_feedback.get();
    if (!ic || fb >= ic->keyed_feedback.size()) return;
    ic->keyed(fb)->plain_elems = true;
}

[[gnu::noinline]] void note_dense_elem_slow(const Frame& f, uint32_t fb) {
    auto* ic = f.chunk->ic_feedback.get();
    if (!ic || fb >= ic->keyed_feedback.size()) return;
    ic->keyed(fb)->saw_dense = true;
}
[[gnu::always_inline]] inline void note_dense_elem(const Frame& f, uint32_t fb) {
    auto* ic = f.chunk->ic_feedback.get();
    if (LIKELY(ic && fb < ic->keyed_feedback.size())) {
        const KeyedFeedback* kf = ic->keyed_feedback[fb].get();
        if (LIKELY(kf && kf->saw_dense)) return;
    }
    note_dense_elem_slow(f, fb);
}

[[gnu::noinline]] void note_other_receiver(const Frame& f, uint32_t fb, const Value& recv) {
    if (recv.is_object() && recv.as_object()->is_verified_dense_array()) return;
    auto* ic = f.chunk->ic_feedback.get();
    if (!ic || fb >= ic->keyed_feedback.size()) return;
    ic->keyed(fb)->other_receiver = true;
}

// Indexing an array whose density is already known, or a plain typed array, is
// a bounds check and a load, and this handler is kept to exactly that: it calls
// nothing, so the compiler gives it no frame to build and tear down around the
// load.
QUANTA_HANDLER Value h_GetKeyedFast(HANDLER_PARAMS) {
    uint32_t index;
    if (LIKELY(array_index_key(acc, index))) {
        const Value& recv = regs[code[pc + 1]];
        if (LIKELY(recv.is_object())) {
            Object* obj = recv.as_object();
            if (LIKELY(obj->is_verified_dense_array() && index < obj->element_count())) {
                // (A site not yet marked as having read a dense array, KeyedFeedback::saw_dense, is marked by the handler below, once.)
                const auto* ic = f.chunk->ic_feedback.get();
                const uint32_t kfi = read_u16(code, pc + 2);
                const KeyedFeedback* kf = ic && kfi < ic->keyed_feedback.size() ? ic->keyed_feedback[kfi].get() : nullptr;
                if (UNLIKELY(!kf || !kf->saw_dense)) [[clang::musttail]] return h_GetKeyedElement(f, pc, acc, regs, code);
                acc = obj->get_element_unchecked(index);
                pc += 4;
                DISPATCH();
            }
        }
    }
    // A typed array's read is a call (read_plain_number), and a call anywhere in this
    // function would have it open with five pushes for the dense-array load that is
    // nearly every execution of it. h_GetKeyedElement handles the typed array just as well.
    [[clang::musttail]] return h_GetKeyedElement(f, pc, acc, regs, code);
}

// What the leaf handler above declined: an array whose density is not cached
// yet, a typed array that is not a plain view, anything else with an index. Everything past that, the
// null receiver included, goes to the generated handler, which does the whole
// spec-ordered sequence from the start.
QUANTA_HANDLER Value h_GetKeyedElement(HANDLER_PARAMS) {
    uint32_t index;
    Object* dense;
    TypedArrayBase* typed;
    if (LIKELY(array_index_key(acc, index))) {
        const Value& recv = regs[code[pc + 1]];
        if (LIKELY(dense_element_slot(recv, index, dense))) {
            acc = dense->get_element_unchecked(index);
            note_dense_elem(f, read_u16(code, pc + 2));
            pc += 4;
            DISPATCH();
        }
        if (plain_element_slot(recv, index, dense)) {
            acc = dense->get_element_unchecked(index);
            note_plain_elem(f, read_u16(code, pc + 2));
            pc += 4;
            DISPATCH();
        }
        if (Object* obj = as_object_like(recv); obj && obj->get_type() == Object::ObjectType::TypedArray) {
            double element;
            if (static_cast<TypedArrayBase*>(obj)->read_plain_number(index, element)) {
                note_typed_elem(f, read_u16(code, pc + 2), static_cast<TypedArrayBase*>(obj));
                acc = Value(element);
                pc += 4;
                DISPATCH();
            }
        }
        if (typed_element_slot(recv, index, typed)) {
            acc = typed->get_element_unchecked(index);
            pc += 4;
            DISPATCH();
        }
        // A character of a string of ASCII, inside it: the shared one-character string (the general path spelled the index out and parsed it back).
        if (recv.is_string()) {
            const String* text = recv.as_string();
            if (text->is_ascii() && index < text->str().size()) {
                note_other_receiver(f, read_u16(code, pc + 2), recv);
                acc = Value(String::single_char(static_cast<unsigned char>(text->str()[index])));
                pc += 4;
                DISPATCH();
            }
        }
    }
    if (!acc.is_finite_double()) note_odd_operand(*f.chunk, pc);
    else note_other_receiver(f, read_u16(code, pc + 2), regs[code[pc + 1]]);
    [[clang::musttail]] return h_gen_GetKeyed(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_SetKeyedElement(HANDLER_PARAMS);

// Overwriting an element of an array whose density is known with a number is a
// bounds check and a store, and like its read counterpart this handler calls
// nothing. An append or a value that is a cell: the next handler.
QUANTA_HANDLER Value h_SetKeyedFast(HANDLER_PARAMS) {
    uint32_t index;
    if (LIKELY(acc.is_finite_double() && array_index_key(regs[code[pc + 2]], index))) {
        const Value& recv = regs[code[pc + 1]];
        if (LIKELY(recv.is_object())) {
            Object* obj = recv.as_object();
            if (LIKELY(acc.is_finite_double() && obj->is_verified_dense_array() &&
                       index < obj->element_count())) {
                obj->overwrite_dense_number(index, acc);
                pc += 5;
                DISPATCH();
            }
            if (obj->get_type() == Object::ObjectType::TypedArray &&
                static_cast<TypedArrayBase*>(obj)->write_plain_number(index, acc.as_finite_double())) {
                note_typed_elem(f, read_u16(code, pc + 3), static_cast<TypedArrayBase*>(obj));
                pc += 5;
                DISPATCH();
            }
        }
    }
    [[clang::musttail]] return h_SetKeyedElement(f, pc, acc, regs, code);
}

// The rest of SetKeyed's element cases: appends and non-number stores to a dense
// array, and typed arrays. Anything that has to think goes to the generated
// handler untouched.
QUANTA_HANDLER Value h_SetKeyedElement(HANDLER_PARAMS) {
    uint32_t index;
    if (LIKELY(array_index_key(regs[code[pc + 2]], index))) {
        const Value& recv = regs[code[pc + 1]];
        Object* dense;
        if (LIKELY(dense_element_store_slot(recv, index, dense)) &&
            dense->store_dense_element(index, acc)) {
            pc += 5;
            DISPATCH();
        }
        if (plain_element_store(recv, index, acc)) {
            note_plain_elem(f, read_u16(code, pc + 3));
            pc += 5;
            DISPATCH();
        }
        if (acc.is_number()) {
            if (Object* obj = as_object_like(recv); obj && obj->get_type() == Object::ObjectType::TypedArray &&
                static_cast<TypedArrayBase*>(obj)->write_plain_number(index, acc.as_number())) {
                note_typed_elem(f, read_u16(code, pc + 3), static_cast<TypedArrayBase*>(obj));
                pc += 5;
                DISPATCH();
            }
        }
    }
    if (regs[code[pc + 2]].is_finite_double()) note_other_receiver(f, read_u16(code, pc + 3), regs[code[pc + 1]]);
    [[clang::musttail]] return h_gen_SetKeyed(f, pc, acc, regs, code);
}

// `arguments.length` and `arguments[i]` in a function the compiler found to use
// `arguments` for nothing else: the argument list the frame already holds
// answers them, and no object is built. Nothing can have changed the object
// the spec would have made -- there is no way to write to it or to see it.
QUANTA_HANDLER Value h_LdaArgLength(HANDLER_PARAMS) {
    acc = Value(static_cast<double>(f.args.size()));
    pc += 1;
    DISPATCH();
}

// Op::CreateArguments: unmapped, so the elements are plain values.
[[gnu::noinline]] QUANTA_HANDLER Value h_CreateArguments(HANDLER_PARAMS) {
    f.instr_pc = pc;
    acc = Value(f.owner->build_arguments_object(*f.ctx, f.args, true).release());
    if (UNLIKELY(f.ctx->has_exception())) [[clang::musttail]] return h_ExceptionAt(f, pc, Value(), regs, code);
    pc += 1;
    DISPATCH();
}

// Whether the array a `map` or `filter` of `array` makes is a plain Array of this realm (ArraySpeciesCreate asks nothing that could run script).
static bool plain_species(Object* array) {
    static const std::string kConstructor = "constructor";
    // (The loop writes the result's elements as assignments: nothing up the chain may have an index of its own to intercept one.)
    if (array->has_own_property(kConstructor) || !array->proto_chain_has_no_indices()) return false;
    Object* proto = array->get_prototype_raw();
    if (!proto || proto->get_type() != Object::ObjectType::Array) return false;
    const PropertyDescriptor desc = proto->get_property_descriptor(kConstructor);
    if (!desc.is_data_descriptor() || !desc.get_value().is_function()) return false;
    Function* ctor = desc.get_value().as_function();
    if (ctor->intrinsic() != 3) return false;
    const PropertyDescriptor species = ctor->get_property_descriptor(Symbol::SPECIES);
    Object* getter = species.is_accessor_descriptor() ? species.get_getter() : nullptr;
    return getter && getter->is_function() && static_cast<Function*>(getter)->is_native();
}

[[gnu::noinline]] QUANTA_HANDLER Value h_TestArrayMethod(HANDLER_PARAMS) {
    const Value& method = regs[code[pc + 1]];
    const Value& receiver = regs[code[pc + 2]];
    const uint8_t kind = code[pc + 3];
    bool ok = method.is_function() && method.as_function()->intrinsic() == kArrayMethodIntrinsic + kind && receiver.is_object() &&
              receiver.as_object()->get_type() == Object::ObjectType::Array;
    if (ok && (kind == static_cast<uint8_t>(InlineArrayMethod::Map) || kind == static_cast<uint8_t>(InlineArrayMethod::Filter))) ok = plain_species(receiver.as_object());
    acc = Value(ok);
    pc += 4;
    DISPATCH();
}

// See Op::LdaFrameArgsMarker: consumed by the very next CallViaFunctionApply.
QUANTA_HANDLER Value h_LdaFrameArgsMarker(HANDLER_PARAMS) {
    acc = Value::vm_tdz_sentinel();
    pc += 1;
    DISPATCH();
}

QUANTA_HANDLER Value h_LdaArgAtSlow(HANDLER_PARAMS);

QUANTA_HANDLER Value h_LdaArgAt(HANDLER_PARAMS) {
    uint32_t index;
    if (LIKELY(array_index_key(acc, index) && index < f.args.size())) {
        acc = f.args[index];
        pc += 1;
        DISPATCH();
    }
    [[clang::musttail]] return h_LdaArgAtSlow(f, pc, acc, regs, code);
}

// A key the direct read cannot answer: it is put to the object the call would
// have made, once, so a name, a symbol, `callee`, an index past the end that
// the prototype chain answers, or a key whose conversion runs script all come
// out exactly as they would have.
QUANTA_HANDLER Value h_LdaArgAtSlow(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
        {
            std::string key = acc.to_property_key();
            CHECK_EXC();
            Value object(f.owner->build_arguments_object(ctx, f.args, true).release());
            acc = get_keyed(ctx, object, key, nullptr);
            CHECK_EXC();
            break;
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetPrivate(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    PrivateFeedback* private_feedback_data = f.private_feedback_data;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                uint16_t fb_idx = read_u16(code, pc + 3);
                pc += 5;
                acc = get_private(ctx, regs[obj_reg], chunk.name_at(name_idx), &private_feedback_data[fb_idx], f.owner);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_GetPrivate -- see h_GetNamedWide's own comment.
// private_feedback_data is its own pool (alloc_private_feedback), separate
// from chunk.feedback -- indexed here the same way, just with a u32 index.
QUANTA_HANDLER Value h_GetPrivateWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    PrivateFeedback* private_feedback_data = f.private_feedback_data;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint16_t name_idx = read_u16(code, pc + 2);
    uint32_t fb_idx = read_u32(code, pc + 4);
    pc += 8;
    acc = get_private(ctx, regs[obj_reg], chunk.name_at(name_idx), &private_feedback_data[fb_idx], f.owner);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetPrivate(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    PrivateFeedback* private_feedback_data = f.private_feedback_data;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                uint16_t fb_idx = read_u16(code, pc + 3);
                pc += 5;
                set_private(ctx, regs[obj_reg], chunk.name_at(name_idx), acc, &private_feedback_data[fb_idx], f.owner);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_SetPrivate -- see h_GetPrivateWide's own comment.
QUANTA_HANDLER Value h_SetPrivateWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    PrivateFeedback* private_feedback_data = f.private_feedback_data;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint16_t name_idx = read_u16(code, pc + 2);
    uint32_t fb_idx = read_u32(code, pc + 4);
    pc += 8;
    set_private(ctx, regs[obj_reg], chunk.name_at(name_idx), acc, &private_feedback_data[fb_idx], f.owner);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_GetKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t fb_idx = read_u16(code, pc + 1);
                pc += 3;
                const Value& recv = regs[obj_reg];
                // Null/undefined check must run before ToPropertyKey on the key (spec order).
                if (recv.is_null() || recv.is_undefined()) {
                    std::string message = std::string("Cannot read properties of ") + (recv.is_null() ? "null" : "undefined");
                    if (acc.is_string() || acc.is_number()) message += " (reading '" + acc.to_string() + "')";
                    ctx.throw_type_error(message);
                    CHECK_EXC();
                    break;
                }
                uint32_t index;
                Object* dense;
                TypedArrayBase* typed;
                if (array_index_key(acc, index)) {
                    if (dense_element_slot(recv, index, dense)) {
                        acc = dense->get_element_unchecked(index);
                        break;
                    }
                    if (typed_element_slot(recv, index, typed)) {
                        acc = typed->get_element_unchecked(index);
                        break;
                    }
                    // A host object's index (children[i], childNodes[i]): the hook is asked for it, not the index made a string and parsed back.
                    if (Object* host = as_object_like(recv); host && is_host_object(host)) {
                        acc = host->get_element(index);
                        CHECK_EXC();
                        break;
                    }
                }
                // The common case is already a string, and to_property_key()
                // would only copy it byte-for-byte out of the cell it already
                // sits in -- read its own backing std::string directly instead.
                if (acc.is_string()) {
                    acc = get_keyed(ctx, recv, acc.as_string()->str(), chunk.ic_feedback->keyed(fb_idx), f.owner, f.feedback_rooted);
                    CHECK_EXC();
                    break;
                }
                if (acc.is_symbol()) {
                    acc = get_keyed(ctx, recv, acc.as_symbol()->property_key(), chunk.ic_feedback->keyed(fb_idx), f.owner, f.feedback_rooted);
                    CHECK_EXC();
                    break;
                }
                std::string key = acc.to_property_key();
                CHECK_EXC();
                acc = get_keyed(ctx, recv, key, chunk.ic_feedback->keyed(fb_idx), f.owner, f.feedback_rooted);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_GetKeyed -- see h_GetNamedWide's own comment.
// keyed_feedback is its own pool (alloc_keyed_feedback), indexed the same
// way with a u32 index.
// Wide counterpart of h_gen_GetKeyed -- see h_GetNamedWide's own comment.
// keyed_feedback is its own pool (alloc_keyed_feedback), indexed the same
// way with a u32 index. Kept as the same do/while(0)+break shape the
// narrow form uses (rather than early DISPATCH()s per branch): CHECK_EXC
// relies on `continue` to skip the rest of the block when an exception is
// pending, which an early standalone CHECK_EXC_TAIL() does not -- and a
// live std::string (the to_property_key() branch) crossing a musttail
// DISPATCH() would refuse the tail call outright, which is exactly why
// the narrow form scopes it inside the block too.
QUANTA_HANDLER Value h_GetKeyedWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    do {
        {
            uint8_t obj_reg = code[pc + 1];
            uint32_t fb_idx = read_u32(code, pc + 2);
            pc += 6;
            const Value& recv = regs[obj_reg];
            if (recv.is_null() || recv.is_undefined()) {
                ctx.throw_type_error("Cannot read property of null or undefined");
                CHECK_EXC();
                break;
            }
            uint32_t index;
            Object* dense;
            TypedArrayBase* typed;
            if (array_index_key(acc, index)) {
                if (dense_element_slot(recv, index, dense)) {
                    acc = dense->get_element_unchecked(index);
                    break;
                }
                if (typed_element_slot(recv, index, typed)) {
                    acc = typed->get_element_unchecked(index);
                    break;
                }
                if (Object* host = as_object_like(recv); host && is_host_object(host)) {
                    acc = host->get_element(index);
                    CHECK_EXC();
                    break;
                }
            }
            if (acc.is_string()) {
                acc = get_keyed(ctx, recv, acc.as_string()->str(), chunk.ic_feedback->keyed(fb_idx), f.owner, f.feedback_rooted);
                CHECK_EXC();
                break;
            }
            if (acc.is_symbol()) {
                acc = get_keyed(ctx, recv, acc.as_symbol()->property_key(), chunk.ic_feedback->keyed(fb_idx), f.owner, f.feedback_rooted);
                CHECK_EXC();
                break;
            }
            std::string key = acc.to_property_key();
            CHECK_EXC();
            acc = get_keyed(ctx, recv, key, chunk.ic_feedback->keyed(fb_idx), f.owner, f.feedback_rooted);
            CHECK_EXC();
            break;
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint8_t key_reg = code[pc + 1];
                uint16_t fb_idx = read_u16(code, pc + 2);
                pc += 4;
                const Value& recv = regs[obj_reg];
                if (recv.is_null() || recv.is_undefined()) {
                    ctx.throw_type_error(set_on_nullish_message(recv, regs[key_reg].is_object() || regs[key_reg].is_function() ? std::string("[object Object]") : regs[key_reg].to_string()));
                    CHECK_EXC();
                    break;
                }
                uint32_t index;
                Object* dense;
                TypedArrayBase* typed;
                if (array_index_key(regs[key_reg], index)) {
                    if (dense_element_store_slot(recv, index, dense) &&
                        dense->store_dense_element(index, acc)) {
                        break;
                    }
                    if (typed_element_slot(recv, index, typed)) {
                        typed->set_element_unchecked(index, acc);
                        break;
                    }
                }
                // Same reasoning as the GetKeyed fast path above.
                if (regs[key_reg].is_string()) {
                    set_keyed(ctx, recv, regs[key_reg].as_string()->str(), acc, chunk.ic_feedback->keyed(fb_idx), f.owner);
                    CHECK_EXC();
                    break;
                }
                if (regs[key_reg].is_symbol()) {
                    set_keyed(ctx, recv, regs[key_reg].as_symbol()->property_key(), acc, chunk.ic_feedback->keyed(fb_idx), f.owner);
                    CHECK_EXC();
                    break;
                }
                std::string key = regs[key_reg].to_property_key();
                CHECK_EXC();
                set_keyed(ctx, recv, key, acc, chunk.ic_feedback->keyed(fb_idx), f.owner);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_SetKeyed -- see h_GetKeyedWide's own comment.
// Wide counterpart of h_gen_SetKeyed -- see h_GetKeyedWide's own comment
// for why this keeps the do/while(0)+break shape rather than early
// DISPATCH()s per branch.
QUANTA_HANDLER Value h_SetKeyedWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    do {
        {
            uint8_t obj_reg = code[pc + 1];
            uint8_t key_reg = code[pc + 2];
            uint32_t fb_idx = read_u32(code, pc + 3);
            pc += 7;
            const Value& recv = regs[obj_reg];
            if (recv.is_null() || recv.is_undefined()) {
                ctx.throw_type_error(set_on_nullish_message(recv, regs[key_reg].is_object() || regs[key_reg].is_function() ? std::string("[object Object]") : regs[key_reg].to_string()));
                CHECK_EXC();
                break;
            }
            uint32_t index;
            Object* dense;
            TypedArrayBase* typed;
            if (array_index_key(regs[key_reg], index)) {
                if (dense_element_store_slot(recv, index, dense) &&
                    dense->store_dense_element(index, acc)) {
                    break;
                }
                if (typed_element_slot(recv, index, typed)) {
                    typed->set_element_unchecked(index, acc);
                    break;
                }
            }
            if (regs[key_reg].is_string()) {
                set_keyed(ctx, recv, regs[key_reg].as_string()->str(), acc, chunk.ic_feedback->keyed(fb_idx), f.owner);
                CHECK_EXC();
                break;
            }
            if (regs[key_reg].is_symbol()) {
                set_keyed(ctx, recv, regs[key_reg].as_symbol()->property_key(), acc, chunk.ic_feedback->keyed(fb_idx), f.owner);
                CHECK_EXC();
                break;
            }
            std::string key = regs[key_reg].to_property_key();
            CHECK_EXC();
            set_keyed(ctx, recv, key, acc, chunk.ic_feedback->keyed(fb_idx), f.owner);
            CHECK_EXC();
            break;
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DeleteNamed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    const Op op = Op::DeleteNamed;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                std::string property_name;
                if (op == Op::DeleteNamed) {
                    property_name = chunk.name_at(read_u16(code, pc + 1));
                    pc += 3;
                } else {
                    pc += 1;
                }
                const Value& recv = regs[obj_reg];
                Object* obj = recv.is_object() ? recv.as_object()
                            : recv.is_function() ? static_cast<Object*>(recv.as_function())
                            : nullptr;
                if (!obj) {
                    // null/undefined: ToObject throws; other primitives wrap into a
                    // temporary whose delete trivially succeeds.
                    if (recv.is_null() || recv.is_undefined()) {
                        ctx.throw_type_error("Cannot convert undefined or null to object");
                        CHECK_EXC();
                        break;
                    }
                    if (op == Op::DeleteKeyed) {
                        (void)acc.to_property_key();  // ToPropertyKey may still throw
                        CHECK_EXC();
                    }
                    acc = Value(true);
                    break;
                }
                if (op == Op::DeleteKeyed) {
                    property_name = acc.to_property_key();
                    CHECK_EXC();
                }
                bool deleted;
                if (obj->get_type() == Object::ObjectType::Proxy) {
                    deleted = static_cast<Proxy*>(obj)->delete_trap(Value(property_name));
                } else {
                    deleted = obj->delete_property(property_name);
                }
                CHECK_EXC();
                if (!deleted && ctx.is_strict_mode()) {
                    ctx.throw_type_error("Cannot delete property '" + property_name + "' of " + object_label(obj));
                    CHECK_EXC();
                    break;
                }
                acc = Value(deleted);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DeleteKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    const Op op = Op::DeleteKeyed;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                std::string property_name;
                if (op == Op::DeleteNamed) {
                    property_name = chunk.name_at(read_u16(code, pc + 1));
                    pc += 3;
                } else {
                    pc += 1;
                }
                const Value& recv = regs[obj_reg];
                Object* obj = recv.is_object() ? recv.as_object()
                            : recv.is_function() ? static_cast<Object*>(recv.as_function())
                            : nullptr;
                if (!obj) {
                    // null/undefined: ToObject throws; other primitives wrap into a
                    // temporary whose delete trivially succeeds.
                    if (recv.is_null() || recv.is_undefined()) {
                        ctx.throw_type_error("Cannot convert undefined or null to object");
                        CHECK_EXC();
                        break;
                    }
                    if (op == Op::DeleteKeyed) {
                        (void)acc.to_property_key();  // ToPropertyKey may still throw
                        CHECK_EXC();
                    }
                    acc = Value(true);
                    break;
                }
                if (op == Op::DeleteKeyed) {
                    property_name = acc.to_property_key();
                    CHECK_EXC();
                }
                bool deleted;
                if (obj->get_type() == Object::ObjectType::Proxy) {
                    deleted = static_cast<Proxy*>(obj)->delete_trap(Value(property_name));
                } else {
                    deleted = obj->delete_property(property_name);
                }
                CHECK_EXC();
                if (!deleted && ctx.is_strict_mode()) {
                    ctx.throw_type_error("Cannot delete property '" + property_name + "' of " + object_label(obj));
                    CHECK_EXC();
                    break;
                }
                acc = Value(deleted);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DefineOwn(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t name_idx = read_u16(code, pc + 1);
                uint16_t fb_idx = read_u16(code, pc + 3);
                pc += 5;
                Object* obj = as_object_like(regs[obj_reg]);
                define_own_cached(obj, chunk.name_at(name_idx), acc, &chunk.feedback[fb_idx]);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// An object literal's add that needs the collector's barrier or a bigger butterfly.
[[gnu::noinline]] QUANTA_HANDLER Value h_DefineOwnAdd(HANDLER_PARAMS) {
    Object* obj = regs[code[pc + 1]].as_object();
    const FeedbackBody* fb = f.chunk->feedback[read_u16(code, pc + 4)].peek();
    write_barrier_for(obj, acc);
    obj->add_shape_property_cached(f.chunk->name_at(read_u16(code, pc + 2)), acc,
                                   fb->transitions[0].to_shape);
    pc += 6;
    DISPATCH();
}

// The object-literal property that adds a key the site has already learned to
// add: a shape compare against the first transition entry and a slot write.
// Building a literal is nearly all of these, and each paid the generated
// handler's prologue and define_own_cached's own checks first. Anything else --
// a site that has not learned the transition, an object that is not plain or has
// descriptors, a second shape at the site -- tail-calls the generated handler.
// A literal is built presized, so the slot is nearly always already there and the
// value a number, a string or an object nothing older points into -- that add
// calls nothing, and is what this handler is. One that needs the barrier or a
// bigger butterfly is h_DefineOwnAdd's, for the same reason h_SetNamedTransition
// keeps its slow form out of line: the call would otherwise cost every add a frame.
QUANTA_HANDLER Value h_DefineOwnFast(HANDLER_PARAMS) {
    const Value& target = regs[code[pc + 1]];
    if (LIKELY(target.is_object())) {
        Object* obj = target.as_object();
        if (LIKELY(shape_fast_path_ok(obj->get_type()) && obj->is_extensible() &&
                   !obj->has_any_descriptor_override())) {
            const FeedbackBody* fb = f.chunk->feedback[read_u16(code, pc + 4)].peek();
            // An object that already has the literal's final shape (Op::CreateObjectT made it so):
            // this property is in its slot, and the value goes there.
            if (fb && fb->lit_shape() && fb->lit_shape() == obj->get_shape()) {
                obj->note_slot_store(obj->shape_slot_for_cached_index(fb->lit_slot()), acc);
                *obj->shape_slot_for_cached_index(fb->lit_slot()) = acc;
                if (UNLIKELY(store_needs_barrier(acc))) [[clang::musttail]] return h_SetNamedBarrier(f, pc, acc, regs, code);
                pc += 6;
                DISPATCH();
            }
            if (LIKELY(fb && !fb->transition_mega && fb->transition_count != 0)) {
                const FeedbackSlot::TransitionEntry& te = fb->transitions[0];
                if (te.from_shape == obj->get_shape()) {
                    if (LIKELY(!store_needs_barrier(acc) &&
                               obj->add_shape_property_in_place(acc, te.to_shape))) {
                        pc += 6;
                        DISPATCH();
                    }
                    [[clang::musttail]] return h_DefineOwnAdd(f, pc, acc, regs, code);
                }
            }
        }
    }
    [[clang::musttail]] return h_gen_DefineOwn(f, pc, acc, regs, code);
}

// Wide counterpart of h_gen_DefineOwn -- see h_GetNamedWide's own comment.
QUANTA_HANDLER Value h_DefineOwnWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint16_t name_idx = read_u16(code, pc + 2);
    uint32_t fb_idx = read_u32(code, pc + 4);
    pc += 8;
    Object* obj = as_object_like(regs[obj_reg]);
    define_own_cached(obj, chunk.name_at(name_idx), acc, &chunk.feedback[fb_idx]);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DefineElement(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint8_t key_reg = code[pc + 1];
                pc += 2;
                Object* obj = as_object_like(regs[obj_reg]);
                if (obj) obj->set_element(static_cast<uint32_t>(regs[key_reg].to_number()), acc);
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// An array literal's element: the write that lands one past the last element of
// a plain array, which is every one of them. The generated handler sends it
// through set_element, which re-asks a dozen questions a fresh array has
// already answered and stores the element by way of a resize.
QUANTA_HANDLER Value h_DefineElementFast(HANDLER_PARAMS) {
    const Value& target = regs[code[pc + 1]];
    const Value& key = regs[code[pc + 2]];
    if (LIKELY(target.is_object() && key.is_finite_double())) {
        Object* obj = target.as_object();
        const double d = key.as_finite_double();
        if (LIKELY(obj->get_type() == Object::ObjectType::Array && d >= 0 && d < 4294967295.0 &&
                   obj->is_extensible() && !obj->has_index_descriptor() &&
                   d == static_cast<double>(obj->element_count()) &&
                   obj->store_dense_element(static_cast<uint32_t>(d), acc))) {
            pc += 3;
            DISPATCH();
        }
    }
    [[clang::musttail]] return h_gen_DefineElement(f, pc, acc, regs, code);
}

QUANTA_HANDLER Value h_gen_ToPropertyKeyStrict(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                if (!acc.is_string()) {
                    acc = Value(acc.to_property_key_strict(ctx));
                    CHECK_EXC();
                }
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DefineOwnKeyed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint8_t key_reg = code[pc + 1];
                pc += 2;
                Object* obj = as_object_like(regs[obj_reg]);
                if (obj) {
                    std::string key = regs[key_reg].to_property_key();
                    CHECK_EXC();
                    if (key == "__proto__") {
                        // Computed __proto__ is a plain data property, never
                        // [[Prototype]] (Annex B.3.1 only special-cases the
                        // non-computed literal form) -- set_property() would
                        // otherwise find Object.prototype's own __proto__
                        // ACCESSOR via its inherited-setter walk and wrongly
                        // invoke it instead of creating an own property.
                        // create_own_data_property, not a Default-attribute
                        // descriptor: the latter builds a real descriptors_
                        // map (RareExtras), which never goes away once
                        // allocated and would have taken this object's every
                        // other property off the shape-slot fast path too,
                        // not just this one.
                        obj->create_own_data_property(key, acc);
                    } else {
                        obj->set_property(key, acc);
                    }
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_FinalizeStaticProperty(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    const Op op = Op::FinalizeStaticProperty;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint16_t key_name_idx = read_u16(code, pc + 1);
                uint16_t display_name_idx = read_u16(code, pc + 3);
                uint8_t raw_kind = code[pc + 5];
                // Bit 0x4: the compiler proved this method's body never
                // references `super`, so the [[HomeObject]] write below
                // (needed only for super resolution, see member.cpp) was
                // skipped entirely -- see BytecodeCompiler.cpp's
                // method_references_super. Getter/Setter never set this bit.
                uint8_t kind = raw_kind & 0x3;
                bool super_free = (raw_kind & 0x4) != 0;
                // Bit 0x8: a class element, not an object-literal property. A
                // class method is non-enumerable and strict, so it is written
                // as a descriptor rather than through the create-data-property
                // cache, which only ever produces the enumerable form.
                bool class_element = (raw_kind & 0x8) != 0;
                uint16_t fb_idx = read_u16(code, pc + 6);
                pc += 8;
                Object* obj = as_object_like(regs[obj_reg]);
                if (acc.is_function()) {
                    Function* fn = acc.as_function();
                    // Only rename if currently unnamed -- method/getter/setter
                    // shorthand syntax can't produce a pre-named function, but
                    // mirror literals.cpp's own guard exactly rather than
                    // assume that.
                    if (fn->get_name().empty() || fn->get_name() == "<arrow>") {
                        fn->set_name(chunk.name_at(display_name_idx));
                    }
                    const std::string& key = chunk.name_at(key_name_idx);
                    if (kind == 0) {
                        // Method: spec 14.3.9 -- non-generator methods are not
                        // constructors and have no .prototype.
                        if (!super_free && obj) fn->set_home_object(obj);
                        if (fn->is_constructor()) {
                            fn->set_is_constructor(false);
                            fn->set_function_prototype(nullptr);
                        }
                        if (class_element) {
                            fn->set_is_strict(true);
                            if (obj) {
                                PropertyDescriptor d(acc,
                                    static_cast<PropertyAttributes>(
                                        PropertyAttributes::Writable |
                                        PropertyAttributes::Configurable));
                                obj->set_property_descriptor(key, d);
                            }
                        } else if (obj) {
                            define_own_cached(obj, key, acc, &chunk.feedback[fb_idx]);
                        }
                    } else {
                        // Getter (1) / Setter (2): spec 14.4.13/14.4.14 --
                        // GetterMethod/SetterMethod never had a .prototype to
                        // begin with (create_prototype=false at creation, same
                        // as a shorthand Method), so is_constructor() is
                        // already false here; skip the strip entirely instead
                        // of paying set_function_prototype's real (if no-op)
                        // descriptor-erase + Shape::find_slot + a linear scan
                        // over property_insertion_order_ on every getter/
                        // setter. define_accessor_cached handles the fetch-
                        // existing-descriptor-and-merge case internally, so a
                        // getter+setter pair sharing a key still installs
                        // correctly regardless of what else runs between them.
                        if (fn->is_constructor()) fn->set_function_prototype(nullptr);
                        if (class_element) {
                            fn->set_is_strict(true);
                            if (obj) fn->set_home_object(obj);
                            if (obj) {
                                // A getter and a setter written under one key
                                // are two instructions over one descriptor, so
                                // the second reads back what the first left.
                                PropertyDescriptor d;
                                if (obj->has_own_property(key)) {
                                    PropertyDescriptor existing = obj->get_property_descriptor(key);
                                    if (existing.is_accessor_descriptor()) d = existing;
                                }
                                if (kind == 1) d.set_getter(fn); else d.set_setter(fn);
                                d.set_enumerable(false);
                                d.set_configurable(true);
                                obj->set_property_descriptor(key, d);
                            }
                        } else if (obj) {
                            define_accessor_cached(obj, key, fn, kind == 1, &chunk.feedback[fb_idx]);
                        }
                    }
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Wide counterpart of h_gen_FinalizeStaticProperty -- see h_GetNamedWide's
// own comment. Identical body past the operand-read prologue; only fb_idx
// widens (raw_kind stays put, it sits before fb in both forms).
QUANTA_HANDLER Value h_FinalizeStaticPropertyWide(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint16_t key_name_idx = read_u16(code, pc + 2);
    uint16_t display_name_idx = read_u16(code, pc + 4);
    uint8_t raw_kind = code[pc + 6];
    uint8_t kind = raw_kind & 0x3;
    bool super_free = (raw_kind & 0x4) != 0;
    bool class_element = (raw_kind & 0x8) != 0;
    uint32_t fb_idx = read_u32(code, pc + 7);
    pc += 11;
    Object* obj = as_object_like(regs[obj_reg]);
    if (acc.is_function()) {
        Function* fn = acc.as_function();
        if (fn->get_name().empty() || fn->get_name() == "<arrow>") {
            fn->set_name(chunk.name_at(display_name_idx));
        }
        const std::string& key = chunk.name_at(key_name_idx);
        if (kind == 0) {
            if (!super_free && obj) fn->set_home_object(obj);
            if (fn->is_constructor()) {
                fn->set_is_constructor(false);
                fn->set_function_prototype(nullptr);
            }
            if (class_element) {
                fn->set_is_strict(true);
                if (obj) {
                    PropertyDescriptor d(acc,
                        static_cast<PropertyAttributes>(
                            PropertyAttributes::Writable |
                            PropertyAttributes::Configurable));
                    obj->set_property_descriptor(key, d);
                }
            } else if (obj) {
                define_own_cached(obj, key, acc, &chunk.feedback[fb_idx]);
            }
        } else {
            if (fn->is_constructor()) fn->set_function_prototype(nullptr);
            if (class_element) {
                fn->set_is_strict(true);
                if (obj) fn->set_home_object(obj);
                if (obj) {
                    PropertyDescriptor d;
                    if (obj->has_own_property(key)) {
                        PropertyDescriptor existing = obj->get_property_descriptor(key);
                        if (existing.is_accessor_descriptor()) d = existing;
                    }
                    if (kind == 1) d.set_getter(fn); else d.set_setter(fn);
                    d.set_enumerable(false);
                    d.set_configurable(true);
                    obj->set_property_descriptor(key, d);
                }
            } else if (obj) {
                define_accessor_cached(obj, key, fn, kind == 1, &chunk.feedback[fb_idx]);
            }
        }
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

// An object literal's computed property (not a class member, not a method): an anonymous function (kind 1) takes the key as its name if it has none, `raw`
// being the key as the literal wrote it and `key` the property key made of it; then the property is made on the object. False with an exception pending when
// either step threw. (The optimizing tier makes the two steps as two runtime calls.)
bool name_computed_literal(Context& ctx, const Value& value, const Value& raw, const Value& key) {
    if (!value.is_function()) return true;
    Function* fn = value.as_function();
    if (!fn->get_name().empty() && fn->get_name() != "<arrow>") return true;
    std::string func_name;
    if (raw.is_symbol()) {
        const std::string desc = raw.as_symbol()->get_description();
        func_name = desc.empty() ? "" : "[" + desc + "]";
    } else {
        func_name = key.to_property_key();
        if (ctx.has_exception()) return false;
    }
    fn->set_name(func_name);
    return true;
}
bool define_computed_literal(Context& ctx, const Value& objv, const Value& key, const Value& value) {
    Object* obj = as_object_like(objv);
    if (!obj) return true;
    const std::string k = key.to_property_key();
    if (ctx.has_exception()) return false;
    obj->create_own_data_property(k, value);
    return !ctx.has_exception();
}

QUANTA_HANDLER Value h_gen_FinalizeComputedProperty(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t obj_reg = code[pc];
                uint8_t key_reg = code[pc + 1];
                uint8_t raw_key_reg = code[pc + 2];
                uint8_t raw_kind = code[pc + 3];
                // See FinalizeStaticProperty's identical bit-0x4 comment.
                uint8_t kind = raw_kind & 0x3;
                bool super_free = (raw_kind & 0x4) != 0;
                pc += 4;
                Object* obj = as_object_like(regs[obj_reg]);
                if ((raw_kind & 0x8) == 0 && kind <= 1) {
                    // An object literal's value or anonymous function: the optimizing tier's way too.
                    if (kind == 1 && !name_computed_literal(ctx, acc, regs[raw_key_reg], regs[key_reg])) { CHECK_EXC(); break; }
                    define_computed_literal(ctx, regs[obj_reg], regs[key_reg], acc);
                    CHECK_EXC();
                    break;
                }
                if (kind != 0 && acc.is_function()) {
                    // ValueWithName (1) or Method (2): NamedEvaluation, computed
                    // at runtime since the key isn't known until now -- mirrors
                    // literals.cpp's is_symbol()-aware "[desc]" formatting.
                    Function* fn = acc.as_function();
                    // Only rename if currently unnamed (e.g. `{[k]: function named(){}}`
                    // keeps "named", matching literals.cpp's own guard).
                    if (fn->get_name().empty() || fn->get_name() == "<arrow>") {
                        const Value& raw_key = regs[raw_key_reg];
                        std::string func_name;
                        if (raw_key.is_symbol()) {
                            std::string desc = raw_key.as_symbol()->get_description();
                            func_name = desc.empty() ? "" : "[" + desc + "]";
                        } else {
                            func_name = regs[key_reg].to_property_key();
                            CHECK_EXC();
                        }
                        fn->set_name(func_name);
                    }
                }
                if (kind == 2 && acc.is_function()) {
                    // Method finalize (spec 14.3.9), same as FinalizeStaticProperty.
                    Function* fn = acc.as_function();
                    if (!super_free && obj) fn->set_home_object(obj);
                    if (fn->is_constructor()) {
                        fn->set_is_constructor(false);
                        fn->set_function_prototype(nullptr);
                    }
                }
                if (obj && (raw_kind & 0x8) != 0) {
                    // A class member: non-enumerable and strict, unlike an
                    // object literal's property.
                    std::string ckey = regs[key_reg].to_property_key();
                    CHECK_EXC();
                    // 15.7.14: a static member may not be written under the
                    // key the class's prototype already holds.
                    if ((raw_kind & 0x10) != 0 && ckey == "prototype") {
                        ctx.throw_type_error(
                            "Class may not have a static property named 'prototype'");
                        CHECK_EXC();
                        break;
                    }
                    if (acc.is_function()) acc.as_function()->set_is_strict(true);
                    PropertyDescriptor cd(acc, static_cast<PropertyAttributes>(
                        PropertyAttributes::Writable | PropertyAttributes::Configurable));
                    obj->set_property_descriptor(ckey, cd);
                } else if (obj) {
                    std::string key = regs[key_reg].to_property_key();
                    CHECK_EXC();
                    if (key == "__proto__") {
                        // Same fix as DefineOwnKeyed: computed __proto__ is a
                        // plain data property, never [[Prototype]] -- and
                        // create_own_data_property, not a Default-attribute
                        // descriptor, for the same reason (see there).
                        obj->create_own_data_property(key, acc);
                    } else {
                        obj->create_own_data_property(key, acc);
                    }
                }
                CHECK_EXC();
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_PushDisposeScope(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    pc += 1;
    ctx.push_dispose_scope();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_RegisterDisposable(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const bool is_await = code[pc + 1] != 0;
    pc += 2;
    register_disposable_resource(ctx, acc, is_await);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_LdaWith(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const std::string* key = chunk.names[read_u16(code, pc + 1)];
    const bool for_typeof = code[pc + 3] != 0;
    pc += 4;
    do {
        bool found = false;
        Environment* home = nullptr;
        Context* prev_cc = Object::current_context_;
        Object::current_context_ = &ctx;
        for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
            if (e->try_get_binding_interned(key, acc, &ctx)) { found = true; home = e; break; }
            if (ctx.has_exception()) break;
            // A dead-zone binding still ends the search: the name resolved, it
            // just cannot be read yet, and `typeof` does not excuse that. Only
            // a declarative environment has one, and asking a with environment
            // again would fire its HasBinding -- Proxy traps and all -- twice.
            if (!e->is_with_environment() && e->has_own_binding_interned(key)) { home = e; break; }
        }
        Object::current_context_ = prev_cc;
        if (ctx.has_exception()) break;
        if (home && home->binding_in_tdz(*key)) {
            acc = Value();
            ctx.throw_reference_error("Cannot access '" + *key + "' before initialization");
            break;
        }
        if (!found) {
            acc = Value();
            if (!for_typeof) ctx.throw_reference_error(*key + " is not defined");
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ResolveWithTarget(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const std::string& name = chunk.name_at(read_u16(code, pc + 1));
    pc += 3;
    acc = Value();
    Context* prev_cc = Object::current_context_;
    Object::current_context_ = &ctx;
    for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
        // HasBinding on a with environment is a HasProperty, which a Proxy can
        // trap and throw from.
        const bool has = e->has_own_binding(name);
        if (ctx.has_exception()) break;
        if (!has) continue;
        // Only a with object is worth remembering: an ordinary binding cannot
        // move or vanish while the right side runs, so the store can find it
        // again -- as long as it skips any with that gained the name meanwhile.
        if (e->is_with_environment()) {
            if (Object* obj = e->get_binding_object()) acc = Value(obj);
        }
        break;
    }
    Object::current_context_ = prev_cc;
    CHECK_EXC_TAIL();
    DISPATCH();
}

// The read half, for a compound assignment or an update: the same verdict
// decides where the old value comes from.
QUANTA_HANDLER Value h_gen_LdaWithResolved(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t target_reg = code[pc + 1];
    const std::string& name = chunk.name_at(read_u16(code, pc + 2));
    pc += 4;
    do {
        const Value& target = regs[target_reg];
        if (target.is_object()) {
            Context* prev_cc = Object::current_context_;
            Object::current_context_ = &ctx;
            // GetBindingValue asks HasProperty first (spec 9.1.1.2.6 step 2):
            // the property may be gone since the reference was bound.
            const bool still_exists = target.as_object()->has_property(name);
            if (!ctx.has_exception()) {
                if (still_exists) {
                    acc = target.as_object()->get_property(name);
                } else if (ctx.is_strict_mode()) {
                    ctx.throw_reference_error(name + " is not defined");
                } else {
                    acc = Value();
                }
            }
            Object::current_context_ = prev_cc;
            break;
        }
        for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
            if (e->is_with_environment()) continue;
            Value out;
            if (e->try_get_binding(name, out, &ctx)) { acc = out; break; }
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_StaWithResolved(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t target_reg = code[pc + 1];
    const std::string& name = chunk.name_at(read_u16(code, pc + 2));
    pc += 4;
    do {
        const Value& target = regs[target_reg];
        if (target.is_object()) {
            Context* prev_cc = Object::current_context_;
            Object::current_context_ = &ctx;
            // SetMutableBinding on an object environment asks HasProperty once
            // more before writing (spec 9.1.1.2.5 step 2): the right side may
            // have deleted the property, and in strict code that is a
            // ReferenceError rather than a fresh one.
            const bool still_exists = target.as_object()->has_property(name);
            if (!ctx.has_exception()) {
                if (!still_exists && ctx.is_strict_mode()) {
                    ctx.throw_reference_error(name + " is not defined");
                } else {
                    target.as_object()->set_property(name, acc);
                }
            }
            Object::current_context_ = prev_cc;
            break;
        }
        Environment* found = nullptr;
        for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
            if (e->is_with_environment()) continue;  // gained the name after the verdict
            if (e->has_own_binding(name)) { found = e; break; }
        }
        if (found) {
            if (found->binding_in_tdz(name)) {
                ctx.throw_reference_error("Cannot access '" + name + "' before initialization");
                break;
            }
            if (!found->set_binding_direct(name, acc, &ctx) &&
                (ctx.is_strict_mode() || found->is_const_binding(name))) {
                ctx.throw_type_error("Assignment to constant variable.");
            }
            break;
        }
        if (ctx.is_strict_mode()) {
            ctx.throw_reference_error(name + " is not defined");
            break;
        }
        if (Object* g = ctx.get_global_object()) g->set_property(name, acc);
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_PushWithEnv(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    if (f.call_info) {
        // A call that shares its caller's context keeps its own environment on the frame: the with scope is made on top of that one and stays on the frame, and the
        // context's field (the caller's) is put back untouched. (It was pushed on the caller's: a closure made in the `with` by the second call of a function did not see
        // the with object, and the caller's scope chain had an extra scope in it.)
        Environment* saved_lex = ctx.get_lexical_environment();
        EnvironmentRoot saved_root(&saved_lex);
        ctx.set_lexical_environment(frame_lexical_env(f));
        perform_with_push(ctx, acc);
        f.current_lexical_env = ctx.get_lexical_environment();
        ctx.set_lexical_environment(saved_lex);
    } else {
        perform_with_push(ctx, acc);
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DisposeScope(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const uint8_t mode = code[pc + 1];
    pc += 2;
    // Unwinding: the exception has to be pending again before the disposals
    // run, because that is how run_dispose_resources knows to wrap a disposal
    // failure and the body's own error together in a SuppressedError.
    if (mode == 1) ctx.throw_exception(acc, true);
    ctx.run_dispose_resources();
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_DeleteLookup(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    const std::string* name = chunk.names[read_u16(code, pc + 1)];
    const uint8_t mode = code[pc + 3];
    pc += 4;
    if (ctx.is_strict_mode()) {
        ctx.throw_syntax_error("Delete of an unqualified identifier in strict mode");
    } else if (mode == 1) {
        acc = Value(false);
    } else if (mode == 2) {
        // The frame local stands unless a with object nearer on the chain owns
        // the name; HasBinding there is a HasProperty a Proxy can throw from.
        acc = Value(false);
        Context* prev_cc = Object::current_context_;
        Object::current_context_ = &ctx;
        for (Environment* e = frame_lexical_env(f); e; e = e->get_outer()) {
            const bool has = e->has_own_binding(*name);
            if (ctx.has_exception()) break;
            if (!has) continue;
            if (e->is_with_environment()) acc = Value(e->delete_binding(*name));
            break;
        }
        Object::current_context_ = prev_cc;
    } else {
        acc = Value(ctx.delete_binding(*name));
    }
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetLiteralProto(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    uint8_t obj_reg = code[pc + 1];
    pc += 2;
    if (Object* obj = as_object_like(regs[obj_reg])) {
        // Anything that is neither an object nor null is ignored, not an error.
        if (acc.is_object()) {
            obj->initialize_prototype(acc.as_object());
        } else if (acc.is_null()) {
            obj->initialize_prototype(nullptr);
        }
    }
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_FinalizeComputedAccessor(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    uint8_t obj_reg = code[pc + 1];
    uint8_t key_reg = code[pc + 2];
    uint8_t raw_key_reg = code[pc + 3];
    uint8_t raw_kind = code[pc + 4];
    pc += 5;
    do {
        const uint8_t kind = raw_kind & 0x3;
        const bool super_free = (raw_kind & 0x4) != 0;
        Object* obj = as_object_like(regs[obj_reg]);
        if (!acc.is_function()) break;
        Function* fn = acc.as_function();
        std::string key = regs[key_reg].to_property_key();
        if (ctx.has_exception()) break;
        if (fn->get_name().empty() || fn->get_name() == "<arrow>") {
            const Value& raw_key = regs[raw_key_reg];
            std::string display;
            if (raw_key.is_symbol()) {
                std::string desc = raw_key.as_symbol()->get_description();
                display = desc.empty() ? "" : "[" + desc + "]";
            } else {
                display = key;
            }
            fn->set_name((kind == 1 ? "get " : "set ") + display);
        }
        if (!super_free && obj) fn->set_home_object(obj);
        if (fn->is_constructor()) fn->set_function_prototype(nullptr);
        // No feedback slot, unlike the static form: the transition cache is
        // keyed by shape alone, and this instruction sees a different key each
        // time it runs, so a learned transition would install another key's.
        if (obj && (raw_kind & 0x8) != 0) {
            // A class accessor: non-enumerable and strict, and the other half
            // of a pair under the same key reads back what this one leaves.
            if ((raw_kind & 0x10) != 0 && key == "prototype") {
                ctx.throw_type_error("Class may not have a static property named 'prototype'");
                break;
            }
            fn->set_is_strict(true);
            PropertyDescriptor d;
            if (obj->has_own_property(key)) {
                PropertyDescriptor existing = obj->get_property_descriptor(key);
                if (existing.is_accessor_descriptor()) d = existing;
            }
            if (kind == 1) d.set_getter(fn); else d.set_setter(fn);
            d.set_enumerable(false);
            d.set_configurable(true);
            obj->set_property_descriptor(key, d);
        } else if (obj) {
            define_accessor_cached(obj, key, fn, kind == 1, nullptr);
        }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_SetFunctionNameIfUnnamed(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t name_idx = read_u16(code, pc);
                pc += 2;
                if (acc.is_function()) {
                    Function* fn = acc.as_function();
                    if (fn->get_name().empty() || fn->get_name() == "<arrow>") {
                        fn->set_name(chunk.name_at(name_idx));
                    }
                }
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CreateObject(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                pc += 2;
                const uint16_t slot_hint = read_u16(code, pc - 2);
                // The literal says how many properties are coming, so the cell
                // is asked for room to hold them and the object never reaches
                // for a butterfly block of its own. Rounded up to the next
                // even count, not just to 4: the cell's cross-platform size
                // classes step by one Value-width pair in this range (32,
                // 48, 64...), so an odd slot_hint already pays for the next
                // even one -- rounding to 4 unconditionally overpaid for the
                // small literals that dominate real code (an object with 1
                // or 2 own properties), a measured 665,805 of them against
                // 15 that ever grew past their own literal's count.
                Object* obj;
                if (slot_hint <= 4) {
                    obj = ObjectFactory::create_object_with_slots((slot_hint + 1) & ~1u).release();
                } else {
                    obj = ObjectFactory::create_object().release();
                    obj->reserve_property_slots(slot_hint);
                }
                Engine::fixup_new_object_realm(obj, &ctx);
                acc = Value(obj);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

// Makes an object literal's object, with its final shape when the literal has learned it. The shape
// is learned from the literal's own property sites on its second evaluation: by then each has seen
// the transition it makes, and they form a chain from the empty shape that adds the keys in order,
// one slot each. That is checked here rather than assumed, so a literal with a repeated key, an index
// key or a site that went megamorphic is never templated and keeps the one-property-at-a-time form.
// 1: learned, 0: this literal never will be, 2: its sites have not run yet (a literal whose values are made by a recursive call is evaluated again before
// the first of them has finished: asked again at the next evaluation).
int learn_literal_template(const BytecodeChunk& chunk, BytecodeChunk::IcFeedback::LiteralTemplate& t) {
    if (t.sites.size() != t.count || t.count == 0) return 0;
    Shape* prev = Shape::root();
    for (uint32_t i = 0; i < t.count; i++) {
        const FeedbackBody* fb = chunk.feedback[t.sites[i]].peek();
        if (!fb || (!fb->transition_mega && fb->transition_count == 0)) return 2;
        if (fb->transition_mega || fb->transition_count != 1) return 0;
        const FeedbackSlot::TransitionEntry& te = fb->transitions[0];
        if (te.from_shape != prev || te.slot_index != i || te.to_shape->slot_count() != i + 1) return 0;
        prev = te.to_shape;
    }
    t.shape = prev;
    for (uint32_t i = 0; i < t.count; i++) {
        FeedbackBody* fb = chunk.feedback[t.sites[i]].peek();
        fb->rare().lit_shape = prev;
        fb->rare().lit_slot = i;
    }
    return 1;
}

QUANTA_HANDLER Value h_CreateObjectT(HANDLER_PARAMS);

// An object literal's object for a template that knows its shape: the object the template's image says, copied, or built and the image taken from it.
// Null when the template has no shape.
[[gnu::noinline]] static Object* new_literal_object_slow(const BytecodeChunk::IcFeedback::LiteralTemplate& t, Context* ctx) {
    if (!t.shape) return nullptr;
    Object* obj;
    if (t.count <= 16) {
        obj = ObjectFactory::create_object_with_slots((t.count + 1u) & ~1u).release();
    } else {
        obj = ObjectFactory::create_object().release();
        obj->reserve_property_slots(t.count);
    }
    obj->adopt_literal_shape(t.shape, t.count);
    Engine::fixup_new_object_realm(obj, ctx);
    if (t.count <= 16 && !Engine::multi_heap() && obj->butterfly_is_inline()) {
        const size_t bytes = sizeof(Object) + Object::inline_butterfly_bytes((t.count + 1u) & ~1u);
        if (bytes % 8 == 0) {
            t.image.assign(reinterpret_cast<const uint64_t*>(obj), reinterpret_cast<const uint64_t*>(obj) + bytes / 8);
            t.image_shape = t.shape;
            t.image_count = t.count;
            t.image_proto = obj->get_prototype();
        }
    }
    return obj;
}
inline Object* new_literal_object(const BytecodeChunk::IcFeedback::LiteralTemplate& t, Context* ctx) {
    if (LIKELY(t.image_shape == t.shape && t.image_count == t.count && t.shape && !Engine::multi_heap() &&
               t.image_proto == ObjectFactory::get_object_prototype())) {
        const size_t words = t.image.size();
        void* cell = Object::operator new(sizeof(Object), words * 8 - sizeof(Object), Object::PureTag{});
        const uint64_t* src = t.image.data();
        uint64_t* dst = static_cast<uint64_t*>(cell);
        std::memcpy(dst, src, words * 8);
        Object* copy = static_cast<Object*>(cell);
        copy->adopt_copied_inline_butterfly(sizeof(Object));
        return copy;
    }
    return new_literal_object_slow(t, ctx);
}

[[gnu::noinline]] QUANTA_HANDLER Value h_CreateObjectTSlow(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    BytecodeChunk::IcFeedback::LiteralTemplate& t = chunk.ic_feedback->literal_templates[read_u16(code, pc + 1)];
    if (!t.refused && ++t.runs >= 2) {
        const int learned = learn_literal_template(chunk, t);
        if (learned == 0 || (learned == 2 && t.runs >= 200)) t.refused = true;
    }
    if (t.shape) [[clang::musttail]] return h_CreateObjectT(f, pc, acc, regs, code);
    // The ordinary object, the way Op::CreateObject makes it; the properties arrive one by one.
    Object* obj;
    if (t.count <= 16) {
        obj = ObjectFactory::create_object_with_slots((t.count + 1u) & ~1u).release();
    } else {
        obj = ObjectFactory::create_object().release();
        obj->reserve_property_slots(t.count);
    }
    Engine::fixup_new_object_realm(obj, f.ctx);
    acc = Value(obj);
    pc += 3;
    DISPATCH();
}

QUANTA_HANDLER Value h_CreateObjectT(HANDLER_PARAMS) {
    const BytecodeChunk::IcFeedback::LiteralTemplate& t = f.chunk->ic_feedback->literal_templates[read_u16(code, pc + 1)];
    if (UNLIKELY(!t.shape)) [[clang::musttail]] return h_CreateObjectTSlow(f, pc, acc, regs, code);
    acc = Value(new_literal_object(t, f.ctx));
    pc += 3;
    DISPATCH();
}

QUANTA_HANDLER Value h_CreateArrayConst(HANDLER_PARAMS) {
    const uint32_t start = read_u16(code, pc + 1);
    const uint32_t count = read_u16(code, pc + 3);
    Object* arr;
    if (count) {
        arr = ObjectFactory::new_array_literal(count);
    } else {
        arr = ObjectFactory::create_array_with_room(0).release();
        arr->set_length(0);
        arr->reserve_elements(0);
    }
    arr->fill_new_array(f.chunk->constants.data() + start, count);
    Engine::fixup_new_array_realm(arr, f.ctx);
    acc = Value(arr);
    pc += 5;
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CreateArray(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint16_t n = read_u16(code, pc);
                pc += 2;
                Object* arr = ObjectFactory::new_array_literal(n);  // trailing holes count toward length
                Engine::fixup_new_array_realm(arr, &ctx);
                acc = Value(arr);
                break;
            }
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_CreateRestArray(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    std::span<const Value> args = f.args;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                {
                uint8_t start_index = code[pc];
                pc += 1;
                auto rest_array = ObjectFactory::create_array(0);
                // The count is known, so the length is set and the storage sized once,
                // the way CreateArray does, instead of every push re-deriving the
                // length and growing the elements by one.
                if (args.size() > start_index) {
                    const uint32_t n = static_cast<uint32_t>(args.size() - start_index);
                    rest_array->set_length(n);
                    rest_array->reserve_elements(n);
                    for (uint32_t j = 0; j < n; j++) rest_array->set_element(j, args[start_index + j]);
                }
                Engine::fixup_new_array_realm(rest_array.get(), &ctx);
                acc = Value(rest_array.release());
                break;
            }

            // Backward jumps are loop back-edges -- the VM's equivalent of the
            // tree-walker's once-per-statement Collector::safepoint() hook.
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_Throw(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                ctx.throw_exception(acc, /*raw=*/true);
                CHECK_EXC();
                break;
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

QUANTA_HANDLER Value h_gen_ReraiseGeneratorReturn(HANDLER_PARAMS) {
    const BytecodeChunk& chunk = *f.chunk;
    Context& ctx = *f.ctx;
    uint32_t& instr_pc = f.instr_pc;
    instr_pc = pc;
    pc += 1;
    do {
                throw GeneratorReturnException(acc);
    } while (0);
    CHECK_EXC_TAIL();
    DISPATCH();
}

#undef CHECK_EXC_TAIL
#undef BINARY_OP
#undef CHECK_EXC
#undef DISPATCH

// The table is 256 wide and the opcode enum is not, so a byte that is not an
// opcode at all needs somewhere to land.
QUANTA_HANDLER Value h_invalid(HANDLER_PARAMS) {
    (void)pc;
    (void)acc;
    f.ctx->throw_exception(Value(std::string("VM: invalid opcode")));
    return Value();
}

// The stop byte of a baseline-JIT step (Jit.inc): not an instruction, only a
// place for the handler chain to end so the generated code can take the frame
// back. Registered under an opcode value no Op uses.
QUANTA_HANDLER Value h_JitHalt(HANDLER_PARAMS) {
    f.jit_halted = true;
    f.pc = pc;
    f.acc = acc;
    return acc;
}

// The first instruction of a chunk's entry code (see opt_note_call): the frame is offered to the optimizing
// tier's function-entry unit. The frame goes back to the chunk's own bytes first, so whatever follows is the
// ordinary interpreter; a unit that runs the call to its end leaves the result in Frame::acc.
QUANTA_HANDLER Value h_OptEntry(HANDLER_PARAMS) {
    code = f.chunk->code.data();
    f.code = code;
    const int r = opt_fn_enter(f);
    if (r == 1) {
        acc = f.acc;
        if (UNLIKELY(f.ctx->has_exception())) [[clang::musttail]] return h_ExceptionAt(f, f.instr_pc, acc, regs, code);
        [[clang::musttail]] return h_Return(f, 0, acc, regs, code);
    }
    if (r == 3) { Frame* t = g_osr_target; [[clang::musttail]] return kHandlers[t->code[t->pc]](*t, t->pc, t->acc, t->regs, t->code); }
    if (r == 2) { pc = f.pc; acc = f.acc; }
    [[clang::musttail]] return kHandlers[code[pc]](f, pc, acc, regs, code);
}

constexpr std::array<Handler, 256> make_handler_table() {
    std::array<Handler, 256> t{};
    for (auto& e : t) e = &h_invalid;
    t[static_cast<uint8_t>(Op::Ldar)]          = &h_Ldar;
    t[kOptEntryOp] = &h_OptEntry;
    t[kJitResumeOp] = &h_JitResume;
    t[static_cast<uint8_t>(Op::Star)]          = &h_Star;
    t[static_cast<uint8_t>(Op::Mov)]           = &h_Mov;
    t[static_cast<uint8_t>(Op::LdarStar)]      = &h_LdarStar;
    t[static_cast<uint8_t>(Op::LdaSmiStar)]    = &h_LdaSmiStar;
    t[static_cast<uint8_t>(Op::LdaZeroStar)]   = &h_LdaZeroStar;
    t[static_cast<uint8_t>(Op::LdaConstStar)]  = &h_LdaConstStar;
    t[static_cast<uint8_t>(Op::YieldStar)]     = &h_gen_YieldStar;
    t[static_cast<uint8_t>(Op::SettleReturn)]  = &h_gen_SettleReturn;
    t[static_cast<uint8_t>(Op::LdaNewTarget)]  = &h_gen_LdaNewTarget;
    t[static_cast<uint8_t>(Op::LdaImportMeta)] = &h_gen_LdaImportMeta;
    t[static_cast<uint8_t>(Op::LdaThisStar)]   = &h_LdaThisFast<true>;
    t[static_cast<uint8_t>(Op::LdaEnvStar)] = &h_LdaEnvFast<true>;
    t[static_cast<uint8_t>(Op::LdaLookupStar)] = &h_LdaLookupFast<true>;
    t[static_cast<uint8_t>(Op::LdaEnvSlotStar)] = &h_LdaEnvSlotFast<true>;
    t[static_cast<uint8_t>(Op::GetNamedStar)] = &h_GetNamedFast<true>;
    t[static_cast<uint8_t>(Op::LdaZero)]       = &h_LdaZero;
    t[static_cast<uint8_t>(Op::LdaUndefined)]  = &h_LdaUndefined;
    t[static_cast<uint8_t>(Op::LdaNull)]       = &h_LdaNull;
    t[static_cast<uint8_t>(Op::LdaTrue)]       = &h_LdaTrue;
    t[static_cast<uint8_t>(Op::LdaFalse)]      = &h_LdaFalse;
    t[static_cast<uint8_t>(Op::LdaSmi)]        = &h_LdaSmi;
    t[static_cast<uint8_t>(Op::LdaConst)]      = &h_LdaConst;
    t[static_cast<uint8_t>(Op::Return)]        = &h_Return;
    t[static_cast<uint8_t>(Op::Jump)]          = &h_Jump;
    t[static_cast<uint8_t>(Op::JumpLong)]      = &h_JumpLong;
    t[static_cast<uint8_t>(Op::JumpIfFalse)]   = &h_JumpIf<false>;
    t[static_cast<uint8_t>(Op::JumpIfTrue)]    = &h_JumpIf<true>;
    t[static_cast<uint8_t>(Op::Add)]           = &h_Add;
    t[static_cast<uint8_t>(Op::Sub)]           = &h_Sub;
    t[static_cast<uint8_t>(Op::Mul)]           = &h_Mul;
    t[static_cast<uint8_t>(Op::TestLt)]        = &h_TestLt;
    t[static_cast<uint8_t>(Op::TestGt)]        = &h_TestGt;
    t[static_cast<uint8_t>(Op::TestLe)]        = &h_TestLe;
    t[static_cast<uint8_t>(Op::TestGe)]        = &h_TestGe;
    t[static_cast<uint8_t>(Op::TestEq)]        = &h_TestEq;
    t[static_cast<uint8_t>(Op::TestNe)]        = &h_TestNe;
    t[static_cast<uint8_t>(Op::TestStrictEq)]  = &h_TestStrictEq;
    t[static_cast<uint8_t>(Op::TestStrictNe)]  = &h_TestStrictNe;
    t[static_cast<uint8_t>(Op::Inc)]           = &h_Inc;
    t[static_cast<uint8_t>(Op::Dec)]           = &h_Dec;
    t[static_cast<uint8_t>(Op::LdaThis)] = &h_LdaThisFast<false>;
    t[static_cast<uint8_t>(Op::LdaTdz)] = &h_LdaTdz;
    t[static_cast<uint8_t>(Op::LdaTdzStar)] = &h_LdaTdzStar;
    t[static_cast<uint8_t>(Op::LdarChecked)] = &h_gen_LdarChecked;
    t[static_cast<uint8_t>(Op::StarChecked)] = &h_gen_StarChecked;
    t[static_cast<uint8_t>(Op::Div)] = &h_gen_Div;
    t[static_cast<uint8_t>(Op::Mod)] = &h_Mod;
    t[static_cast<uint8_t>(Op::Exp)] = &h_gen_Exp;
    t[static_cast<uint8_t>(Op::BitAnd)] = &h_BitAnd;
    t[static_cast<uint8_t>(Op::BitOr)] = &h_BitOr;
    t[static_cast<uint8_t>(Op::BitXor)] = &h_BitXor;
    t[static_cast<uint8_t>(Op::Shl)] = &h_Shl;
    t[static_cast<uint8_t>(Op::Sar)] = &h_Sar;
    t[static_cast<uint8_t>(Op::Shr)] = &h_Shr;
    t[static_cast<uint8_t>(Op::TestInstanceOf)] = &h_TestInstanceOf;
    t[static_cast<uint8_t>(Op::TestIn)] = &h_gen_TestIn;
    t[static_cast<uint8_t>(Op::ForInKeyPresent)] = &h_gen_ForInKeyPresent;
    t[static_cast<uint8_t>(Op::LdaArgLength)] = &h_LdaArgLength;
    t[static_cast<uint8_t>(Op::LdaFrameArgsMarker)] = &h_LdaFrameArgsMarker;
    t[static_cast<uint8_t>(Op::CreateArguments)] = &h_CreateArguments;
    t[static_cast<uint8_t>(Op::TestArrayMethod)] = &h_TestArrayMethod;
    t[static_cast<uint8_t>(Op::LdaArgAt)] = &h_LdaArgAt;
    t[static_cast<uint8_t>(Op::Neg)] = &h_gen_Neg;
    t[static_cast<uint8_t>(Op::LogicalNot)] = &h_LogicalNotFast;
    t[static_cast<uint8_t>(Op::BitNot)] = &h_BitNotFast;
    t[static_cast<uint8_t>(Op::TypeOf)] = &h_gen_TypeOf;
    t[static_cast<uint8_t>(Op::Yield)] = &h_gen_Yield;
    t[static_cast<uint8_t>(Op::Await)] = &h_gen_Await;
    t[static_cast<uint8_t>(Op::ToNumber)] = &h_gen_ToNumber;
    t[static_cast<uint8_t>(Op::ToNumeric)] = &h_ToNumericFast;
    t[static_cast<uint8_t>(Op::ToTemplateString)] = &h_gen_ToTemplateString;
    t[static_cast<uint8_t>(Op::BuildTemplateString)] = &h_gen_BuildTemplateString;
    t[static_cast<uint8_t>(Op::ToPropertyKey)] = &h_gen_ToPropertyKey;
    t[static_cast<uint8_t>(Op::CheckObjectCoercible)] = &h_CheckObjectCoercibleFast;
    t[static_cast<uint8_t>(Op::LdaLookup)] = &h_LdaLookupFast<false>;
    t[static_cast<uint8_t>(Op::LdaLookupTypeof)] = &h_gen_LdaLookupTypeof;
    t[static_cast<uint8_t>(Op::StaLookup)] = &h_StaLookupFast;
    t[static_cast<uint8_t>(Op::CheckLookupResolvable)] = &h_CheckLookupResolvableFast;
    t[static_cast<uint8_t>(Op::StaLookupChecked)] = &h_StaLookupCheckedFast;
    t[static_cast<uint8_t>(Op::LdaEnv)] = &h_LdaEnvFast<false>;
    t[static_cast<uint8_t>(Op::StaEnv)] = &h_gen_StaEnv;
    t[static_cast<uint8_t>(Op::StaEnvInit)] = &h_gen_StaEnvInit;
    t[static_cast<uint8_t>(Op::LdaEnvSlot)] = &h_LdaEnvSlotFast<false>;
    t[static_cast<uint8_t>(Op::StaEnvSlot)] = &h_StaEnvSlotFast;
    t[static_cast<uint8_t>(Op::StaEnvSlotInit)] = &h_gen_StaEnvSlotInit;
    t[static_cast<uint8_t>(Op::LdaEnvSlotAt)] = &h_LdaEnvSlotAtFast;
    t[static_cast<uint8_t>(Op::StaEnvSlotAt)] = &h_StaEnvSlotAtFast;
    t[static_cast<uint8_t>(Op::BindEnvLocals)] = &h_gen_BindEnvLocals;
    t[static_cast<uint8_t>(Op::EnterLoopEnv)] = &h_gen_EnterLoopEnv;
    t[static_cast<uint8_t>(Op::AdvanceLoopEnv)] = &h_gen_AdvanceLoopEnv;
    t[static_cast<uint8_t>(Op::ExitLoopEnv)] = &h_gen_ExitLoopEnv;
    t[static_cast<uint8_t>(Op::SaveEnv)] = &h_gen_SaveEnv;
    t[static_cast<uint8_t>(Op::RestoreEnv)] = &h_gen_RestoreEnv;
    t[static_cast<uint8_t>(Op::PopEnvSave)] = &h_gen_PopEnvSave;
    t[static_cast<uint8_t>(Op::GetIterator)] = &h_gen_GetIterator;
    t[static_cast<uint8_t>(Op::IteratorNextOrJump)] = &h_gen_IteratorNextOrJump;
    t[static_cast<uint8_t>(Op::IteratorClose)] = &h_gen_IteratorClose;
    t[static_cast<uint8_t>(Op::GetAsyncIterator)] = &h_gen_GetAsyncIterator;
    t[static_cast<uint8_t>(Op::AsyncIteratorNextOrJump)] = &h_gen_AsyncIteratorNextOrJump;
    t[static_cast<uint8_t>(Op::AsyncIteratorClose)] = &h_gen_AsyncIteratorClose;
    t[static_cast<uint8_t>(Op::FinalizeComputedAccessor)] = &h_gen_FinalizeComputedAccessor;
    t[static_cast<uint8_t>(Op::SetLiteralProto)] = &h_gen_SetLiteralProto;
    t[static_cast<uint8_t>(Op::DeleteLookup)] = &h_gen_DeleteLookup;
    t[static_cast<uint8_t>(Op::PushDisposeScope)] = &h_gen_PushDisposeScope;
    t[static_cast<uint8_t>(Op::RegisterDisposable)] = &h_gen_RegisterDisposable;
    t[static_cast<uint8_t>(Op::DisposeScope)] = &h_gen_DisposeScope;
    t[static_cast<uint8_t>(Op::PushWithEnv)] = &h_gen_PushWithEnv;
    t[static_cast<uint8_t>(Op::LdaWith)] = &h_gen_LdaWith;
    t[static_cast<uint8_t>(Op::ResolveWithTarget)] = &h_gen_ResolveWithTarget;
    t[static_cast<uint8_t>(Op::LdaWithResolved)] = &h_gen_LdaWithResolved;
    t[static_cast<uint8_t>(Op::StaWithResolved)] = &h_gen_StaWithResolved;
    t[static_cast<uint8_t>(Op::LdaConstWide)] = &h_LdaConstWide;
    t[static_cast<uint8_t>(Op::GetNamedWide)] = &h_GetNamedWide;
    t[static_cast<uint8_t>(Op::SetNamedWide)] = &h_SetNamedWide;
    t[static_cast<uint8_t>(Op::GetPrivateWide)] = &h_GetPrivateWide;
    t[static_cast<uint8_t>(Op::SetPrivateWide)] = &h_SetPrivateWide;
    t[static_cast<uint8_t>(Op::DefineOwnWide)] = &h_DefineOwnWide;
    t[static_cast<uint8_t>(Op::GetKeyedWide)] = &h_GetKeyedWide;
    t[static_cast<uint8_t>(Op::SetKeyedWide)] = &h_SetKeyedWide;
    t[static_cast<uint8_t>(Op::FinalizeStaticPropertyWide)] = &h_FinalizeStaticPropertyWide;
    t[static_cast<uint8_t>(Op::CallViaFunctionCallWide)] = &h_CallViaFunctionCallWide;
    t[static_cast<uint8_t>(Op::CallViaFunctionApplyWide)] = &h_CallViaFunctionApplyWide;
    t[static_cast<uint8_t>(Op::CreateClosureWide)] = &h_CreateClosureWide;
    t[static_cast<uint8_t>(Op::DeclareFunctionWide)] = &h_DeclareFunctionWide;
    t[static_cast<uint8_t>(Op::LdaLookupWide)] = &h_LdaLookupWide;
    t[static_cast<uint8_t>(Op::StaLookupWide)] = &h_StaLookupWide;
    t[static_cast<uint8_t>(Op::CallDirectEval)] = &h_gen_CallDirectEval;
    t[static_cast<uint8_t>(Op::ResolveBindingEnv)] = &h_gen_ResolveBindingEnv;
    t[static_cast<uint8_t>(Op::LdaResolvedEnv)] = &h_gen_LdaResolvedEnv;
    t[static_cast<uint8_t>(Op::StaResolvedEnv)] = &h_gen_StaResolvedEnv;
    t[static_cast<uint8_t>(Op::EnterParamEval)] = &h_gen_EnterParamEval;
    t[static_cast<uint8_t>(Op::SetDirectEval)] = &h_gen_SetDirectEval;
    t[static_cast<uint8_t>(Op::CreateForInKeys)] = &h_gen_CreateForInKeys;
    t[static_cast<uint8_t>(Op::TryCollectRestArray)] = &h_gen_TryCollectRestArray;
    t[static_cast<uint8_t>(Op::JumpIfNotNullish)] = &h_gen_JumpIfNotNullish;
    t[static_cast<uint8_t>(Op::JumpIfNullish)] = &h_gen_JumpIfNullish;
    t[static_cast<uint8_t>(Op::JumpIfNotUndefined)] = &h_gen_JumpIfNotUndefined;
    t[static_cast<uint8_t>(Op::JumpIfNotNumber)] = &h_gen_JumpIfNotNumber;
    t[static_cast<uint8_t>(Op::JumpIfNotString)] = &h_gen_JumpIfNotString;
    t[static_cast<uint8_t>(Op::JumpIfNotInt32)] = &h_gen_JumpIfNotInt32;
    t[static_cast<uint8_t>(Op::CreateClosure)] = &h_gen_CreateClosure;
    t[static_cast<uint8_t>(Op::DeclareFunction)] = &h_gen_DeclareFunction;
    t[static_cast<uint8_t>(Op::DefineClass)] = &h_gen_DefineClass;
    t[static_cast<uint8_t>(Op::BuildClass)] = &h_gen_BuildClass;
    t[static_cast<uint8_t>(Op::BindClassName)] = &h_gen_BindClassName;
    t[static_cast<uint8_t>(Op::LinkClassHeritage)] = &h_gen_LinkClassHeritage;
    t[static_cast<uint8_t>(Op::AddFieldInitializer)] = &h_gen_AddFieldInitializer;
    t[static_cast<uint8_t>(Op::RunStaticElement)] = &h_gen_RunStaticElement;
    t[static_cast<uint8_t>(Op::AddFieldInitializerKeyed)] = &h_gen_AddFieldInitializerKeyed;
    t[static_cast<uint8_t>(Op::DeclarePrivateName)] = &h_gen_DeclarePrivateName;
    t[static_cast<uint8_t>(Op::DefinePrivateMember)] = &h_gen_DefinePrivateMember;
    t[static_cast<uint8_t>(Op::LinkPrivateBrands)] = &h_gen_LinkPrivateBrands;
    t[static_cast<uint8_t>(Op::DefinePrivateStatic)] = &h_gen_DefinePrivateStatic;
    t[static_cast<uint8_t>(Op::SuperCallSpread)] = &h_gen_SuperCallSpread;
    t[static_cast<uint8_t>(Op::ThrowSuperDelete)] = &h_gen_ThrowSuperDelete;
    t[static_cast<uint8_t>(Op::LinkExports)] = &h_gen_LinkExports;
    t[static_cast<uint8_t>(Op::CopyRestProperties)] = &h_gen_CopyRestProperties;
    t[static_cast<uint8_t>(Op::Call)] = &h_CallLean;
    t[static_cast<uint8_t>(Op::CallResolved)] = &h_CallResolvedLean;
    if (g_stackless_osr_budget != INT32_MAX) {      // the optimizing tier is on: its profile phase listens to the call sites
        t[static_cast<uint8_t>(Op::Call)] = &h_CallLeanRec;
        t[static_cast<uint8_t>(Op::CallResolved)] = &h_CallResolvedLeanRec;
    }
    t[static_cast<uint8_t>(Op::CallViaFunctionCall)] = &h_gen_CallViaFunctionCall;
    if (g_stackless_osr_budget != INT32_MAX) t[static_cast<uint8_t>(Op::CallViaFunctionCall)] = &h_CallViaFunctionCallRec;
    t[static_cast<uint8_t>(Op::CallViaFunctionApply)] = &h_gen_CallViaFunctionApply;
    if (g_stackless_osr_budget != INT32_MAX) t[static_cast<uint8_t>(Op::CallViaFunctionApply)] = &h_CallViaFunctionApplyRec;
    t[static_cast<uint8_t>(Op::Construct)] = &h_ConstructLean;
    if (g_stackless_osr_budget != INT32_MAX) t[static_cast<uint8_t>(Op::Construct)] = &h_ConstructLeanRec;
    t[static_cast<uint8_t>(Op::CallSpread)] = &h_gen_CallSpread;
    t[static_cast<uint8_t>(Op::ConstructSpread)] = &h_gen_ConstructSpread;
    t[static_cast<uint8_t>(Op::CreateRegExp)] = &h_gen_CreateRegExp;
    t[static_cast<uint8_t>(Op::HasPrivate)] = &h_gen_HasPrivate;
    t[static_cast<uint8_t>(Op::LdaEngineHelper)] = &h_gen_LdaEngineHelper;
    t[static_cast<uint8_t>(Op::GetSuper)] = &h_gen_GetSuper;
    t[static_cast<uint8_t>(Op::SetSuper)] = &h_gen_SetSuper;
    t[static_cast<uint8_t>(Op::ResolveSuperBase)] = &h_gen_ResolveSuperBase;
    t[static_cast<uint8_t>(Op::GetSuperKeyed)] = &h_gen_GetSuperKeyed;
    t[static_cast<uint8_t>(Op::SetSuperKeyed)] = &h_gen_SetSuperKeyed;
    t[static_cast<uint8_t>(Op::SuperCall)] = &h_gen_SuperCall;
    t[static_cast<uint8_t>(Op::SpreadInto)] = &h_gen_SpreadInto;
    t[static_cast<uint8_t>(Op::ObjectSpreadInto)] = &h_gen_ObjectSpreadInto;
    t[static_cast<uint8_t>(Op::GetNamed)] = &h_GetNamedFast<false>;
    t[static_cast<uint8_t>(Op::SetNamed)] = &h_SetNamedFast;
    t[static_cast<uint8_t>(Op::GetPrivate)] = &h_gen_GetPrivate;
    t[static_cast<uint8_t>(Op::SetPrivate)] = &h_gen_SetPrivate;
    t[static_cast<uint8_t>(Op::GetKeyed)] = &h_GetKeyedFast;
    t[static_cast<uint8_t>(Op::SetKeyed)] = &h_SetKeyedFast;
    t[static_cast<uint8_t>(Op::DeleteNamed)] = &h_gen_DeleteNamed;
    t[static_cast<uint8_t>(Op::DeleteKeyed)] = &h_gen_DeleteKeyed;
    t[static_cast<uint8_t>(Op::DefineOwn)] = &h_DefineOwnFast;
    t[static_cast<uint8_t>(Op::DefineElement)] = &h_DefineElementFast;
    t[static_cast<uint8_t>(Op::ToPropertyKeyStrict)] = &h_gen_ToPropertyKeyStrict;
    t[static_cast<uint8_t>(Op::DefineOwnKeyed)] = &h_gen_DefineOwnKeyed;
    t[static_cast<uint8_t>(Op::FinalizeStaticProperty)] = &h_gen_FinalizeStaticProperty;
    t[static_cast<uint8_t>(Op::FinalizeComputedProperty)] = &h_gen_FinalizeComputedProperty;
    t[static_cast<uint8_t>(Op::SetFunctionNameIfUnnamed)] = &h_gen_SetFunctionNameIfUnnamed;
    t[static_cast<uint8_t>(Op::CreateObject)] = &h_gen_CreateObject;
    t[static_cast<uint8_t>(Op::CreateObjectT)] = &h_CreateObjectT;
    t[static_cast<uint8_t>(Op::CreateArray)] = &h_gen_CreateArray;
    t[static_cast<uint8_t>(Op::CreateArrayConst)] = &h_CreateArrayConst;
    t[static_cast<uint8_t>(Op::CreateRestArray)] = &h_gen_CreateRestArray;
    t[static_cast<uint8_t>(Op::Throw)] = &h_gen_Throw;
    t[static_cast<uint8_t>(Op::ReraiseGeneratorReturn)] = &h_gen_ReraiseGeneratorReturn;
    t[0xFF] = &h_JitHalt;
    return t;
}
const std::array<Handler, 256> kHandlers = make_handler_table();

// Entry point: run() hands the frame over, the table takes it from there.
Value run_dispatch(Frame& f) {
    return kHandlers[f.code[f.pc]](f, f.pc, f.acc, f.regs, f.code);
}

// A call from native code (generated code's helper) of a function the interpreter could run stackless: its frame is made in the arena like any stackless callee's but stands alone
// as the root of its own run, so the call costs what a stackless call does and not what a nested interpreter activation does (defined after run_with_regs, which has the loop it shares).
bool native_call_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out);

// Runs the frames that generated code's direct call made around `cf` (the callee's frame, which has no caller while this runs) until `cf` is the only one left. An exception that
// the frame running does not handle returns from the dispatch with that frame still listed as active: the search for a handler goes on in the frames between it and `cf`, each
// given back as it is passed, as run()'s loop does for the activation it owns (which this stands in for, there being no run() around the callee).
Value run_entered_frame(Frame& cf, Frame* start) {
    Context& ctx = *cf.ctx;
    Frame* const base = cf.base ? cf.base : &cf;
    auto give_back_above = [&] { while (base->active && base->active != &cf) inline_frame_pop(*base->active); };
    Frame* run_target = start;
    for (;;) {
        Value result;
        bool dispatched = false;
        try {
            result = run_dispatch(*run_target);
            dispatched = true;
        } catch (const YieldException&) {
            give_back_above();
            throw;
        } catch (const GeneratorReturnException&) {
            give_back_above();
            throw;
        } catch (const std::exception& e) {
            if (!ctx.has_exception()) ctx.throw_exception(Value(std::string(e.what())));
        } catch (...) {
            if (!ctx.has_exception()) ctx.throw_exception(Value(std::string("Error: Unknown error")));
        }
        Frame* const innermost = base->active;
        if (dispatched && (!ctx.has_exception() || innermost == &cf || !innermost)) return result;
        if (!ctx.has_exception()) {
            // (Only reachable if a catch left no exception pending: resume at the instruction that was executing.)
            Frame* cur = innermost ? innermost : &cf;
            cur->pc = cur->instr_pc;
            run_target = cur;
            continue;
        }
        Frame* cur = innermost ? innermost : &cf;
        for (;;) {
            int32_t handler_pc = -1;
            uint32_t best_width = UINT32_MAX;
            if (cur->chunk->handlers) for (const auto& h : *cur->chunk->handlers) {
                if (cur->instr_pc >= h.start_pc && cur->instr_pc < h.end_pc) {
                    const uint32_t width = h.end_pc - h.start_pc;
                    if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
                }
            }
            if (handler_pc >= 0) {
                cur->acc = ctx.get_exception();
                ctx.clear_exception();
                cur->pc = static_cast<uint32_t>(handler_pc);
                run_target = cur;
                break;
            }
            if (cur == &cf) return Value();
            Frame* const up = cur->caller;
            inline_frame_pop(*cur);
            cur = up;
        }
    }
}

#include "Jit.inc"

#ifndef QUANTA_JIT_ENABLED
// No baseline JIT for this target: every chunk stays with the interpreter.
QUANTA_HANDLER Value h_RunCompiledFrame(HANDLER_PARAMS) { [[clang::musttail]] return kHandlers[code[pc]](f, pc, acc, regs, code); }
QUANTA_HANDLER Value h_JitResume(HANDLER_PARAMS) { [[clang::musttail]] return kHandlers[f.chunk->code[pc]](f, pc, acc, regs, code); }
namespace jit {
inline void consider(const BytecodeChunk& chunk) noexcept { chunk.jit_state = 2; }
inline Value run(Frame& f, JitCode*) { return run_dispatch(f); }
inline void free_code(JitCode*) noexcept {}
inline void print_stats() {}
}
int osr_try(Frame& f, uint32_t, const Value&) { f.osr_budget = INT32_MAX; return 0; }
void opt_note_call(const BytecodeChunk& chunk, Frame&) { chunk.opt_entry = 2; }
int opt_fn_enter(Frame&) { return 0; }
#endif
void bl_consider(const BytecodeChunk& chunk) noexcept { jit::consider(chunk); }
#ifdef QUANTA_JIT_ENABLED
QUANTA_HANDLER Value h_RunCompiledFrame(HANDLER_PARAMS) { [[clang::musttail]] return jit::run_compiled_frame(f, pc, acc, regs, code); }
QUANTA_HANDLER Value h_JitResume(HANDLER_PARAMS) { [[clang::musttail]] return jit::resume_compiled_frame(f, pc, acc, regs, code); }
#endif
// See Embed::PrepareForFork.
#ifdef QUANTA_JIT_ENABLED
void opt_threads_quiesce_for_fork() noexcept { jit::opt::compile_threads_quiesce_for_fork(); }
void opt_threads_after_fork_child() noexcept { jit::opt::compile_threads_after_fork_child(); }
#else
void opt_threads_quiesce_for_fork() noexcept {}
void opt_threads_after_fork_child() noexcept {}
#endif

// Where a frame starts or resumes: in generated code when the chunk has any.
[[gnu::always_inline]] inline Value run_entry(Frame& f) {
    if (JitCode* jc = f.chunk->jit.get()) return jit::run(f, jc);
    return run_dispatch(f);
}

// What run() does once its register bank exists, whichever kind that is. Always
// inlined into the callers below so the hot one carries no extra call.
//
// `Fast` is the call a register-mode function gets from Function::call_gated: it has a
// CallInfo, an owner and a `this`, no initial accumulator, nowhere to report a final
// environment, and no environment of its own (that is what the register-mode gate
// means). Each of those is a runtime test in the general form -- the parameter binding
// block, the final-environment writer, the two environment roots, the ternaries for
// the accumulator, `this` and rootedness -- and about forty instructions of the
// ~200 a call spent here; as a template argument they are decided by the compiler.
template <bool Fast>
[[gnu::always_inline]] inline Value run_with_regs(
        const BytecodeChunk& chunk, Context& ctx, std::span<const Value> args,
        const Value* this_val, Function* owner, const Value* initial_acc,
        const CallInfo* call_info, Value* regs, Environment** final_lexical_env) {
    // Almost always one to three arguments: a plain loop. Left to itself the
    // vectorizer builds a four-wide body with a run-up test and a scalar tail,
    // a dozen instructions of setup for a copy that rarely reaches the second
    // vector.
    const size_t arg_copy = std::min<size_t>(chunk.parameter_count, args.size());
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
    for (size_t i = 0; i < arg_copy; i++) {
        regs[i] = args[i];
        // Keeps the loop from being turned into a memcpy call, which costs more
        // for these lengths than the copy itself.
        __asm__ volatile("" ::: "memory");
    }

    // Side-stack for Op::SaveEnv/RestoreEnv/PopEnvSave. Not a GC root:
    // Environment objects are already un-GC-managed, leaked with the Context.
    Environment* env_saves[64];
    uint8_t env_save_top = 0;
    Environment* resolved_envs[8] = {};

    // Tracks the environment this setup itself is building/opening, the same
    // thing frame_lexical_env(f) answers once a Frame exists -- there isn't
    // one yet, so push_block_scope_into (not frame_push_block_scope) takes
    // this local directly. When call_info is null this always equals
    // ctx.get_lexical_environment() at each point below (push_block_scope_into
    // re-reads it back after calling ctx's own push_block_scope), so nothing
    // here changes for the general/env_ctx-owning path.
    Environment* cur_lex = (Fast || call_info) ? call_info->lexical_environment_ : ctx.get_lexical_environment();
    if (!Fast && chunk.env_mode && chunk.env) {
        Environment* env = cur_lex;
        // Intern the chunk's binding names once instead of once per call; the
        // pointers are stable for the thread's lifetime.
        // The first call's scope was made before its chunk was compiled, with no count: one made again with the room it needs is laid out as every later call's
        // (its entries after it in its cell), and a closure it makes, which lives as long as the program does, finds its variables as fast. Nothing holds the
        // one it replaces but the context.
        if (!call_info && env == ctx.get_owned_env() && env == ctx.get_variable_environment() && !env->is_escaped() && env->needs_room_apart(chunk.env->env_slot_total)) {
            env = Environment::create(Environment::Type::Function, env->get_outer(), chunk.env->env_slot_total, 9);
            ctx.set_lexical_environment(env);
            ctx.set_variable_environment(env);
            ctx.set_owned_env(env);
            cur_lex = env;
        }
        env->reserve_slots(chunk.env->env_slot_total);
        if (!chunk.env->env_keys_ready) {
            auto& b = const_cast<BytecodeChunk::EnvBundle&>(*chunk.env);
            b.env_param_keys.reserve(b.env_params.size());
            for (const auto& p : b.env_params) b.env_param_keys.push_back(Shape::intern(p));
            b.env_local_keys.reserve(b.env_locals.size());
            for (const auto& l : b.env_locals) b.env_local_keys.push_back(Shape::intern(l.name));
            b.env_seed_plan.clear();
            // Keys are interned, so the pointer is the identity. A script body can hold thousands of names: an index keeps the
            // plan linear where a scan per name made it quadratic (a 6,000-name body cost ~120M instructions here).
            std::unordered_map<const std::string*, int> planned;
            planned.reserve(b.env_param_keys.size() + b.env_local_keys.size());
            auto find_planned = [&](const std::string* k) -> int {
                auto it = planned.find(k);
                return it == planned.end() ? -1 : it->second;
            };
            for (size_t i = 0; i < b.env_param_keys.size(); i++) {
                const int at = find_planned(b.env_param_keys[i]);
                if (at >= 0) b.env_seed_plan[at].param_index = static_cast<int16_t>(i);
                else {
                    planned.emplace(b.env_param_keys[i], static_cast<int>(b.env_seed_plan.size()));
                    b.env_seed_plan.push_back({b.env_param_keys[i], static_cast<int16_t>(i), 0});
                }
            }
            for (size_t i = 0; i < b.env_local_keys.size(); i++) {
                if (find_planned(b.env_local_keys[i]) >= 0) continue;
                const auto& l = b.env_locals[i];
                planned.emplace(b.env_local_keys[i], static_cast<int>(b.env_seed_plan.size()));
                b.env_seed_plan.push_back({b.env_local_keys[i], static_cast<int16_t>(-1),
                                           static_cast<uint8_t>((l.is_lexical ? 1 : 0) | (l.is_lexical && l.is_const ? 2 : 0))});
            }
            // The captured parameters the entry copies in after the locals: bound here, after them, holding their arguments (a `var` of the same name is that
            // binding, as it is when the copy finds it). The copy then stores the same value into an entry that is already there.
            static const bool late_off = std::getenv("QUANTA_NO_LATE_SEED") != nullptr;
            for (size_t i = 0; i < b.env_late_params.size() && !late_off; i++) {
                const std::string* k = Shape::intern(b.env_late_params[i].first);
                const int16_t idx = static_cast<int16_t>(b.env_late_params[i].second);
                const int at = find_planned(k);
                if (at >= 0) {
                    if (b.env_seed_plan[at].flags) continue;      // (a lexical name cannot be a parameter's; left as it was)
                    b.env_seed_plan[at].param_index = idx;
                } else {
                    planned.emplace(k, static_cast<int>(b.env_seed_plan.size()));
                    b.env_seed_plan.push_back({k, idx, 0});
                }
            }
            b.env_seed_ok = !chunk.env_params_tdz && !chunk.lex_scope_split;
            if (b.env_seed_ok) {
                std::vector<const std::string*> lkeys;
                std::vector<uint8_t> lflags;
                lkeys.reserve(b.env_seed_plan.size());
                lflags.reserve(b.env_seed_plan.size());
                for (const auto& se : b.env_seed_plan) {
                    lkeys.push_back(se.key);
                    const bool param = se.param_index >= 0;
                    lflags.push_back(static_cast<uint8_t>(((param || !(se.flags & 1)) ? 1 : 0) | ((param || !(se.flags & 2)) ? 2 : 0)));
                }
                b.layout_id = Environment::register_layout(std::move(lkeys), std::move(lflags));
            }
            b.env_keys_ready = true;
        }
        if (chunk.env->env_seed_ok && env->fresh_with_room(chunk.env->env_seed_plan.size())) {
            // The common case: a fresh call environment. Same bindings, same order and flags as
            // the generic path below, without a lookup per name.
            size_t at = 0;
            for (const auto& se : chunk.env->env_seed_plan) {
                Environment::BindingSlot slot{Value(), true, true, false};
                if (se.param_index >= 0) {
                    if (static_cast<size_t>(se.param_index) < args.size()) slot.value = args[se.param_index];
                } else {
                    slot.mutable_flag = (se.flags & 2) == 0;
                    slot.initialized = (se.flags & 1) == 0;
                    if (se.flags & 2) slot.const_binding = true;
                }
                env->seed_binding(at++, se.key, slot);
            }
            env->stamp_layout(chunk.env->layout_id);
        } else if (chunk.env->env_seed_ok && chunk.env->env_seed_plan.size() > Environment::SlotMap::kMaxReservedSlots && g_env_partial_seed &&
                   env->fresh_room() == Environment::SlotMap::kMaxReservedSlots) {
            // A scope of more names than a slot operand can name (an asm.js module's, of hundreds of functions and variables): the entries it has room for laid
            // down by index as above, the rest bound by name with the same flags, which is where they would be anyway. The layout then holds for every entry an
            // operand can name, and the optimizing tier can test it once instead of a key and flags at every read and write of the scope.
            const auto& plan = chunk.env->env_seed_plan;
            const size_t room = Environment::SlotMap::kMaxReservedSlots;
            for (size_t at = 0; at < plan.size(); at++) {
                const auto& se = plan[at];
                Environment::BindingSlot slot{Value(), true, true, false};
                if (se.param_index >= 0) {
                    if (static_cast<size_t>(se.param_index) < args.size()) slot.value = args[se.param_index];
                } else {
                    slot.mutable_flag = (se.flags & 2) == 0;
                    slot.initialized = (se.flags & 1) == 0;
                    if (se.flags & 2) slot.const_binding = true;
                }
                if (at < room) { env->seed_binding(at, se.key, slot); continue; }
                if (slot.initialized) env->create_binding_interned(se.key, slot.value, slot.mutable_flag);
                else {
                    env->create_uninitialized_binding_interned(se.key, slot.mutable_flag);
                    if (slot.const_binding) env->mark_const_binding(*se.key);
                }
            }
            env->stamp_layout(chunk.env->layout_id);
        } else if (chunk.env_params_tdz) {
            // Spec FDI ordering: params start uninitialized (their raw values
            // sit in registers), the entry bytecode initializes each one left
            // to right, and Op::BindEnvLocals creates the body's bindings
            // only after the whole parameter list resolved.
            for (const auto* k : chunk.env->env_param_keys) {
                env->create_uninitialized_binding_interned(k, true);
            }
        } else {
            for (size_t i = 0; i < chunk.env->env_param_keys.size(); i++) {
                Value v = i < args.size() ? args[i] : Value();
                // A repeated simple parameter name is one binding holding the
                // LAST argument of that name, and create refuses to redefine
                // what is already there -- so the repeat writes over it. The
                // arguments object still maps only the last occurrence, which
                // is what makes the two agree.
                if (!env->create_binding_interned(chunk.env->env_param_keys[i], v, true)) {
                    env->initialize_binding_interned(chunk.env->env_param_keys[i], v);
                }
            }
            Environment* lex_env = env;
            if (chunk.lex_scope_split) {
                for (size_t li = 0; li < chunk.env->env_locals.size(); li++) {
                    const auto& loc = chunk.env->env_locals[li];
                    if (loc.is_lexical) continue;
                    env->create_binding_interned(chunk.env->env_local_keys[li], Value(), true);
                }
                push_block_scope_into(ctx, call_info, cur_lex);
                lex_env = cur_lex;
            }
            for (size_t li = 0; li < chunk.env->env_locals.size(); li++) {
                const auto& loc = chunk.env->env_locals[li];
                const std::string* lk = chunk.env->env_local_keys[li];
                if (chunk.lex_scope_split && !loc.is_lexical) continue;
                if (loc.is_lexical) {
                        lex_env->create_uninitialized_binding_interned(lk, !loc.is_const);
                        // The "Assignment to constant variable" checks ask for the const mark, not just the cleared mutable
                        // flag, and every "Assignment to constant variable" check gates on
                        // it -- without this they are all inert in sloppy mode for a binding
                        // the VM created.
                        if (loc.is_const) lex_env->mark_const_binding(loc.name);
                    }
                else env->create_binding_interned(lk, Value(), true);
            }
        }
    }

    // The frame's own environment: per-call, so lookup_cache must never
    // point into it (outer captured envs are the cacheable ones). A script
    // frame's env is the persistent script env -- fully cacheable, so
    // LdaLookup/StaLookup's own env==entry_env exclusion is lifted for
    // chunk.script_mode (see both handlers below); this pointer stays the
    // real environment either way so the beyond_frame walk still starts
    // from the right place. cur_lex already reflects the prologue's own
    // lex_scope_split push above, same as re-reading ctx used to.
    Environment* entry_env = cur_lex;
    Environment* entry_var_env = (Fast || call_info) ? call_info->variable_environment_ : ctx.get_variable_environment();

    // A chunk may be shared across several Function instances created from the
    // same declaration site (see FunctionExecutable), each with its own
    // captured environment chain -- chunk.lookup_cache can't
    // be trusted in that case (it would bake in whichever instance resolved a
    // name first and serve that stale slot to every other instance forever).
    // Route through the calling Function's own per-instance cache instead;
    // owner is null only for the ownerless top-level script chunk, which is
    // inherently single-instance, so chunk.lookup_cache stays fine there.
    // Raw pointer, not vector<LookupCacheEntry>*: chunk.lookup_cache and
    // owner->instance_lookup_cache() use different allocators (the latter is
    // pooled -- see its declaration), so they're different vector types.
    // .data() returns the same LookupCacheEntry* either way. Safe to capture
    // once here and reuse for the whole call: chunk.lookup_cache is only
    // ever assigned at compile time (never resized during execution), and
    // instance_lookup_cache_ is resized at most once ever per instance
    // (chunk.names.size() is fixed for a given owner), always in this setup
    // code before that call's own bytecode -- including recursive self-calls
    // -- ever dispatches, so no reentrant call can invalidate this pointer.
    // Reaching for the instance cache is what MATERIALIZES a Function's
    // instance data, so a chunk with no LdaLookup/StaLookup must not ask: that
    // block is far larger than the cache it would hold, it is one per closure
    // rather than one per declaration site, and nothing in this frame will
    // read a single entry of it.
    BytecodeChunk::LookupCacheEntry* lookup_cache_data = chunk.lookup_cache.data();
    if (owner && chunk.uses_lookup_cache) {
        auto& instance_cache = owner->instance_lookup_cache();
        if (instance_cache.size() < chunk.names.size()) instance_cache.resize(chunk.names.size());
        lookup_cache_data = instance_cache.data();
    }

    // Same routing as lookup_cache_data above, for the same reason: a shared
    // chunk's GetPrivate/SetPrivate sites cache a resolved qualified key that
    // encodes the CALLING instance's own declaring brand (see PrivateFeedback's
    // doc comment), so every instance sharing the chunk needs its own copy.
    size_t chunk_private_feedback_size = chunk.ic_feedback ? chunk.ic_feedback->private_feedback.size() : 0;
    PrivateFeedback* private_feedback_data = chunk.ic_feedback ? chunk.ic_feedback->private_feedback.data() : nullptr;
    if (owner && chunk_private_feedback_size > 0) {
        auto& instance_pf = owner->instance_private_feedback();
        if (instance_pf.size() < chunk_private_feedback_size) instance_pf.resize(chunk_private_feedback_size);
        private_feedback_data = instance_pf.data();
    }

    // Op::LdaThis cache: `this`'s VALUE is immutable for the whole frame
    // (even in a derived constructor -- super() sets it once), so resolve
    // the binding at most once. Whether a read is ALLOWED yet is a separate,
    // per-read check (this-TDZ, see the opcode below).
    bool this_resolved = Fast || this_val != nullptr;
    Value this_value = (Fast || this_val) ? *this_val : Value();

    const uint8_t* code = chunk.code.data();
    const Value* constants = chunk.constants.data();

    // The try sits outside the dispatch loop AND outside its function: a
    // handler live at every throwing call keeps the compiler from holding the
    // loop's state in registers, and a landing pad in the same function does
    // that even with the try hoisted out of the loop itself. Recovery
    // re-enters run_dispatch with frame.pc moved instead of continuing.
    // compile_script is reached from run_script alone, and that is where the
    // chunk gets its root -- so script_mode is exactly "this chunk's caches
    // are traced".
    const bool feedback_rooted = Fast || owner != nullptr || chunk.script_mode;
    Frame frame{&chunk, &ctx, args, owner, feedback_rooted, regs, env_saves, resolved_envs,
                lookup_cache_data,
                private_feedback_data, code, constants, entry_env,
                this_value, (!Fast && initial_acc) ? *initial_acc : Value(), 0, 0, 0, this_resolved};
    FrameLinkScope frame_link(&chunk, &frame.instr_pc, owner);
    frame.call_info = call_info;
    // A function that is only ever called from native code (a forwarder's `apply`, a callback) never meets the stackless
    // call that decides what the optimizing tier may do with it; the verdict is asked for here instead.
    if (UNLIKELY(chunk.inline_state == 0) && owner && owner->get_executable()) inline_classify(*owner->get_executable(), chunk, owner);
    if (UNLIKELY(chunk.inline_state & kInlineHasOpt)) {
        if (!chunk.opt_loops) frame.osr_budget = 1;
        if (chunk.opt_entry != 2) opt_note_call(chunk, frame);
    }
    // Seeded even when call_info is null (frame_lexical_env/frame_variable_env
    // never read them in that case) -- keeping them accurate regardless costs
    // nothing here and avoids a stale pointer sitting on the frame.
    frame.current_lexical_env = entry_env;
    frame.current_variable_env = entry_var_env;
    // Whatever a call_info-bearing caller needs to release/survivor-pool once
    // this call returns -- ctx never held it, so returning it is the only way
    // out. Fires on every exit below (both returns), RAII rather than one
    // write per return site since the loop below has more than one.
    struct FinalEnvWriter {
        Frame* f; Environment** out;
        ~FinalEnvWriter() { if (out) *out = f->current_lexical_env; }
    } final_env_writer{&frame, Fast ? nullptr : final_lexical_env};
    // call_info means ctx is the caller's own shared Context, so ctx's own
    // gc_trace (lexical_environment_/variable_environment_) never reaches
    // whatever this call is actually using -- these two fields are the only
    // thing that does, and a fresh Environment (gc_seen_cycle_ == 0, never
    // yet traced) has a no-op write barrier (Collector::write_barrier_env)
    // until something roots it into a real trace. Null call_info skips this
    // entirely: ctx already covers it, same as before this existed.
    // Register-mode (!chunk.env_mode) needs none of this even with call_info
    // set: every block-scope opcode that can replace current_lexical_env with
    // a freshly allocated (not yet otherwise reachable) Environment is one of
    // the Env-suffixed opcodes (EnterLoopEnv/BindEnvLocals/...), and the
    // compiler only ever emits those into an env_mode chunk -- a register-mode
    // chunk's current_lexical_env starts at (and stays at) call_info's own
    // outer_env, which for fast_gate is the closure's own captured chain,
    // already reachable through the calling Function's own closure_environment_
    // (Function::trace_default visits it independently of this root). Gating
    // this on chunk.env_mode too turns a per-call cost that fast_gate -- by
    // far the larger of the two call_info-bearing buckets -- was paying for
    // nothing into a cost only fast_no_closures (which actually needs it) pays.
    // Not even declared in the register-mode form: an unengaged optional is still a flag
    // to clear on entry and test on every exit, twice.
    struct EnvRoots { std::optional<EnvironmentRoot> lex, var; };
    std::conditional_t<Fast, std::monostate, EnvRoots> env_roots;
    if constexpr (!Fast) {
        if (call_info && chunk.env_mode) {
            env_roots.lex.emplace(&frame.current_lexical_env);
            env_roots.var.emplace(&frame.current_variable_env);
        }
    }

    if (__builtin_expect(chunk.jit_state != 1, 0) && chunk.jit_state != 2) jit::consider(chunk);

    // Calls this activation makes may be stackless ones unless the baseline JIT is the one driving
    // it (see "Stackless calls" above). The guard gives back any such frame still running if the
    // activation is left by an exception that is not handled here.
    frame.inline_ok = !(chunk.jit && chunk.jit->entry && !chunk.jit->disabled) && inline_calls_enabled() && !g_track_positions;   // (code switched off is interpreted like none)
    struct InlineUnwind {
        Frame& f;
        ~InlineUnwind() { if (UNLIKELY(f.active != nullptr)) while (f.active) inline_frame_pop(*f.active); }
    } inline_unwind{frame};

    Frame* run_target = &frame;
    for (;;) {
      try {
        const Value result = run_target == &frame ? run_entry(frame) : run_dispatch(*run_target);
        // A handler that finds no catch clause covering an exception returns, whatever frame it
        // was running; if that was a stackless one it is still listed as active, and the search
        // continues below in the frames that called it.
        if (LIKELY(frame.active == nullptr)) return result;
      } catch (const YieldException&) {
            throw;
      } catch (const GeneratorReturnException& gen_ret) {
            // .return() resumed a suspended yield/await mid-try: skip any
            // catch clause (spec) and run the covering try/catch's finally,
            // same handler-table lookup as CHECK_EXC but keyed off
            // genreturn_pc -- Op::ReraiseGeneratorReturn re-throws once
            // finally is done, so an enclosing try's own handler picks it
            // up in turn.
            while (frame.active) inline_frame_pop(*frame.active);
            run_target = &frame;
            int32_t genreturn_pc = -1;
            uint32_t best_width = UINT32_MAX;
            if (chunk.handlers) for (const auto& h : *chunk.handlers) {
                if (h.genreturn_pc < 0) continue;
                if (frame.instr_pc >= h.start_pc && frame.instr_pc < h.end_pc) {
                    uint32_t width = h.end_pc - h.start_pc;
                    if (width < best_width) { best_width = width; genreturn_pc = h.genreturn_pc; }
                }
            }
            if (genreturn_pc < 0) throw;
            frame.acc = gen_ret.return_value;
            frame.pc = static_cast<uint32_t>(genreturn_pc);
            continue;
      } catch (const std::exception& e) {
            // A native call (e.g. Proxy invariant violation) threw a raw C++
            // exception; CHECK_EXC below routes it like a normal JS throw.
            if (!frame.ctx->has_exception()) frame.ctx->throw_exception(Value(std::string(e.what())));
      } catch (...) {
            if (!frame.ctx->has_exception()) frame.ctx->throw_exception(Value(std::string("Error: Unknown error")));
      }

      // The same handler search CHECK_EXC does, for an exception that arrived
      // as a C++ throw rather than through the context -- or that a stackless
      // frame gave up on. It starts at the innermost frame this activation has
      // running and works outward, giving each frame it passes back.
      Frame* cur = frame.active ? frame.active : &frame;
      if (frame.ctx->has_exception()) {
          for (;;) {
              int32_t handler_pc = -1;
              uint32_t best_width = UINT32_MAX;
              if (cur->chunk->handlers) for (const auto& h : *cur->chunk->handlers) {
                  if (cur->instr_pc >= h.start_pc && cur->instr_pc < h.end_pc) {
                      uint32_t width = h.end_pc - h.start_pc;
                      if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
                  }
              }
              if (handler_pc >= 0) {
                  cur->acc = frame.ctx->get_exception();
                  frame.ctx->clear_exception();
                  cur->pc = static_cast<uint32_t>(handler_pc);
                  run_target = cur;
                  break;
              }
              if (cur == &frame) return Value();
              Frame* const up = cur->caller;
              inline_frame_pop(*cur);
              cur = up;
          }
          continue;
      }
      // Only reachable if a catch above left no exception pending, which none
      // of them do; resume at the instruction that was executing.
      cur->pc = cur->instr_pc;
      run_target = cur;
    }
}

// See the declaration above run_dispatch's neighbours (before Jit.inc).
[[gnu::always_inline]] inline bool stackless_root(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out,
                                                  bool constructing) {
    if (UNLIKELY(!inline_calls_enabled() || g_track_positions || Function::is_borrowed_ctx(&ctx))) return false;
    Frame* root = nullptr;
    if (!inline_call_enter_p(nullptr, ctx, fn, argv, argc, this_value, 0, root, nullptr, false, constructing)) return false;
    // Whatever happens below -- a return, an exception nobody here handles, a C++ throw -- the frame and any stackless frames it still has running are given back.
    struct Giveback {
        Frame* root; Context* prev_context;
        ~Giveback() {
            if (UNLIKELY(root->active)) do inline_frame_pop(*root->active); while (root->active);
            // (The root has no caller to put back in order.)
            if (UNLIKELY(root->rare_pop)) inline_release_rare(*root);
            g_arena.top -= root->value_words;
            g_arena.depth--;
            CallStack::established().pop_frame_unchecked();
            Object::current_context_ = prev_context;
        }
    } giveback{root, Object::current_context_};
    Object::current_context_ = &ctx;
    Frame& frame = *root;
    frame.pc = 0;
    frame.acc = Value();
    frame.instr_pc = 0;
    frame.inline_ok = !(frame.chunk->jit && frame.chunk->jit->entry && !frame.chunk->jit->disabled);
    Frame* run_target = &frame;
    bool first = true;
    for (;;) {
        try {
            Value result;
            if (first) {
                first = false;
                result = run_entry(frame);
            } else {
                result = run_dispatch(*run_target);
            }
            if (LIKELY(frame.active == nullptr)) { out = result; return true; }
        } catch (const YieldException&) {
            throw;
        } catch (const GeneratorReturnException&) {
            throw;
        } catch (const std::exception& e) {
            if (!ctx.has_exception()) ctx.throw_exception(Value(std::string(e.what())));
        } catch (...) {
            if (!ctx.has_exception()) ctx.throw_exception(Value(std::string("Error: Unknown error")));
        }
        Frame* cur = frame.active ? frame.active : &frame;
        if (ctx.has_exception()) {
            for (;;) {
                int32_t handler_pc = -1;
                uint32_t best_width = UINT32_MAX;
                if (cur->chunk->handlers) for (const auto& h : *cur->chunk->handlers) {
                    if (cur->instr_pc >= h.start_pc && cur->instr_pc < h.end_pc) {
                        const uint32_t width = h.end_pc - h.start_pc;
                        if (width < best_width) { best_width = width; handler_pc = static_cast<int32_t>(h.handler_pc); }
                    }
                }
                if (handler_pc >= 0) {
                    cur->acc = ctx.get_exception();
                    ctx.clear_exception();
                    cur->pc = static_cast<uint32_t>(handler_pc);
                    run_target = cur;
                    break;
                }
                if (cur == &frame) { out = Value(); return true; }
                Frame* const up = cur->caller;
                inline_frame_pop(*cur);
                cur = up;
            }
            continue;
        }
        cur->pc = cur->instr_pc;
        run_target = cur;
    }
}

bool native_call_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out) {
    if (UNLIKELY(!fn->fast_callable() && !fn->maybe_env_callable())) return false;
    return stackless_root(ctx, fn, this_value, argv, argc, out, false);
}

RepeatCall::RepeatCall(Context& ctx, Function* fn, const Value& this_value) : ctx_(ctx), fn_(fn), this_value_(this_value) {
    if (!inline_calls_enabled() || g_track_positions || Function::is_borrowed_ctx(&ctx) || !fn->fast_callable()) return;
    const FunctionExecutable& exe = *fn->get_executable().get();
    const BytecodeChunk& chunk = *exe.bytecode_chunk;
    const bool strict = fn->is_strict() || exe.fast_strict;
    // The frame stays while the builtin runs, so the callee must read the context as the builtin does, and `this` must be the same object each time.
    if (ctx.is_strict_mode() != strict || ctx.this_needs_super() || !ctx.call_state().new_target.is_undefined() || fn->is_arrow() && fn->has_internal_slot(kArrowNewTarget)) return;
    if (!strict && exe.fast_uses_this && !fn->is_arrow() && !this_value.is_object() && !this_value.is_function() && !this_value.is_undefined()) return;
    if (const char* floor = current_stack_floor()) {
        const char probe = 0;
        if (&probe < floor) return;
    }
    if (thread_stack_low()) return;
    Frame* frame = nullptr;
    if (!inline_call_enter_p<false>(nullptr, ctx, fn, nullptr, 0, this_value, 0, frame)) return;
    if (frame->rare_pop) {
        inline_frame_pop(*frame);
        return;
    }
    frame_ = frame;
    outer_ = frame->entry_env;
    registers_ = std::max<uint32_t>(chunk.register_count, chunk.parameter_count);
}

RepeatCall::~RepeatCall() {
    if (!frame_) return;
    Frame& root = *static_cast<Frame*>(frame_);
    while (root.active) inline_frame_pop(*root.active);
    inline_frame_pop(root);
}

Value RepeatCall::operator()(std::span<const Value> args) {
    if (UNLIKELY(!frame_)) return fn_->call_register_args(ctx_, args, this_value_);
    Frame& frame = *static_cast<Frame*>(frame_);
    const BytecodeChunk& chunk = *frame.chunk;
    init_register_bank(reinterpret_cast<unsigned char*>(frame.regs), registers_);
    const uint32_t argc = static_cast<uint32_t>(args.size());
    const uint32_t copy = std::min<uint32_t>(chunk.parameter_count, argc);
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
    for (uint32_t i = 0; i < copy; i++) {
        frame.regs[i] = args[i];
        __asm__ volatile("" ::: "memory");
    }
    frame.args = args;
    frame.pc = 0;
    frame.acc = Value();
    frame.instr_pc = 0;
    frame.env_save_top = 0;
    frame.current_lexical_env = outer_;
    frame.current_variable_env = outer_;
    frame.code = chunk.code.data();
    if (UNLIKELY(chunk.opt_entry != 2) && g_stackless_osr_budget != INT32_MAX) opt_note_call(chunk, frame);
    frame.inline_ok = !(chunk.jit && chunk.jit->entry && !chunk.jit->disabled);
    Context* const prev_context = Object::current_context_;
    Object::current_context_ = &ctx_;
    Frame* run_target = &frame;
    Value out;
    bool first = true;
    // A body with a unit of its own runs in it, on this frame; the interpreter has what the unit does not finish.
    if (const BytecodeChunk::DirectCall* d = chunk.direct; d && chunk.opt_entry == 3 && (d->plain || d->fast) && d->owner == &jit::g_thread_marker) {
        JitRt* const rt = static_cast<JitRt*>(d->rt);
        rt->opt_runs++;
        frame.code = chunk.code.data();
        frame.inline_ok = false;
        const uint64_t status = reinterpret_cast<uint64_t (QUANTA_JIT_ABI *)(void*, JitRt*, const void*)>(d->entry)(&frame, rt, d->target);
        frame.inline_ok = true;
        if (LIKELY(status == jit::opt::kStatusFinished)) {
            Object::current_context_ = prev_context;
            return ctx_.has_exception() ? Value() : frame.acc;
        }
        const int r = jit::opt_unit_exit(frame, chunk, chunk.jit.get(), d->ix, 0, rt, status);
        if (r == 1) {
            Object::current_context_ = prev_context;
            return ctx_.has_exception() ? Value() : frame.acc;
        }
        if (r == 3) run_target = g_osr_target;
        first = false;
    }
    for (;;) {
        try {
            const Value result = first ? run_entry(frame) : run_dispatch(*run_target);
            first = false;
            if (LIKELY(frame.active == nullptr)) { out = result; break; }
        } catch (const YieldException&) {
            throw;
        } catch (const GeneratorReturnException&) {
            throw;
        } catch (const std::exception& e) {
            if (!ctx_.has_exception()) ctx_.throw_exception(Value(std::string(e.what())));
        } catch (...) {
            if (!ctx_.has_exception()) ctx_.throw_exception(Value(std::string("Error: Unknown error")));
        }
        first = false;
        Frame* cur = frame.active ? frame.active : &frame;
        if (!ctx_.has_exception()) {
            // (Only reachable if a catch left no exception pending: resume at the instruction that was executing.)
            cur->pc = cur->instr_pc;
            run_target = cur;
            continue;
        }
        bool handled = false;
        for (;;) {
            const int32_t handler_pc = jit::find_handler(*cur->chunk, cur->instr_pc);
            if (handler_pc >= 0) {
                cur->acc = ctx_.get_exception();
                ctx_.clear_exception();
                cur->pc = static_cast<uint32_t>(handler_pc);
                run_target = cur;
                handled = true;
                break;
            }
            if (cur == &frame) break;
            Frame* const up = cur->caller;
            inline_frame_pop(*cur);
            cur = up;
        }
        if (!handled) break;
    }
    Object::current_context_ = prev_context;
    return out;
}

bool construct_derived_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, Value& out) {
    Function* const body = fn->construct_body();
    if (!inline_calls_enabled() || g_track_positions || Function::is_borrowed_ctx(&ctx) || !this_value.is_object() || thread_stack_low()) return false;
    if (const char* floor = current_stack_floor()) {
        const char probe = 0;
        if (&probe < floor) return false;
    }
    Frame* root = nullptr;
    if (!inline_enter_class(nullptr, ctx, body, argv, argc, this_value.as_object(), ctx.get_new_target(), 0, root)) return false;
    struct Giveback {
        Frame* root; Context* prev_context;
        ~Giveback() {
            while (root->active) inline_frame_pop(*root->active);
            inline_frame_pop(*root);
            Object::current_context_ = prev_context;
        }
    };
    Value result;
    bool finished = false;
    {
        Giveback giveback{root, Object::current_context_};
        Object::current_context_ = &ctx;
        Frame& frame = *root;
        frame.pc = 0;
        frame.acc = Value();
        frame.instr_pc = 0;
        frame.inline_ok = !(frame.chunk->jit && frame.chunk->jit->entry && !frame.chunk->jit->disabled);
        Frame* run_target = &frame;
        bool first = true;
        for (;;) {
            try {
                const Value r = first ? run_entry(frame) : run_dispatch(*run_target);
                first = false;
                if (LIKELY(frame.active == nullptr)) { result = r; finished = !ctx.has_exception(); break; }
            } catch (const YieldException&) {
                throw;
            } catch (const GeneratorReturnException&) {
                throw;
            } catch (const std::exception& e) {
                if (!ctx.has_exception()) ctx.throw_exception(Value(std::string(e.what())));
            } catch (...) {
                if (!ctx.has_exception()) ctx.throw_exception(Value(std::string("Error: Unknown error")));
            }
            first = false;
            Frame* cur = frame.active ? frame.active : &frame;
            if (!ctx.has_exception()) {
                cur->pc = cur->instr_pc;
                run_target = cur;
                continue;
            }
            bool handled = false;
            for (;;) {
                const int32_t handler_pc = jit::find_handler(*cur->chunk, cur->instr_pc);
                if (handler_pc >= 0) {
                    cur->acc = ctx.get_exception();
                    ctx.clear_exception();
                    cur->pc = static_cast<uint32_t>(handler_pc);
                    run_target = cur;
                    handled = true;
                    break;
                }
                if (cur == &frame) break;
                Frame* const up = cur->caller;
                inline_frame_pop(*cur);
                cur = up;
            }
            if (!handled) break;
        }
        if (finished) finished = inline_construct_result(frame, result);
    }
    // What the construction around this one reads of the constructor it ran.
    if (finished) ctx.set_super_called(true);
    out = finished ? result : Value();
    return true;
}

bool gate_call_stackless(Context& ctx, Function* fn, const Value& this_value, const Value* argv, uint32_t argc, bool constructing, Value& out) {
    return stackless_root(ctx, fn, this_value, argv, argc, out, constructing);
}

// A chunk with more registers than the inline bank holds. Its own function so
// the vector that carries them, and the root it needs, are not constructed and
// destroyed by every call that has no use for either.
[[gnu::noinline]] Value run_spilled(const BytecodeChunk& chunk, Context& ctx,
                                    std::span<const Value> args, const Value* this_val,
                                    Function* owner, const Value* initial_acc,
                                    const CallInfo* call_info, Environment** final_lexical_env) {
    // Off the C++ stack, so the conservative scan cannot see it: rooted
    // explicitly for as long as this frame runs.
    std::vector<Value> spill_regs(chunk.register_count);
    struct SpillRoot {
        const std::vector<Value>* v;
        ~SpillRoot() { Collector::pop_value_vector(v); }
    } spill_root{&spill_regs};
    Collector::push_value_vector(&spill_regs);
    return run_with_regs<false>(chunk, ctx, args, this_val, owner, initial_acc, call_info,
                                spill_regs.data(), final_lexical_env);
}

constinit thread_local FrameLink* g_frame_links = nullptr;
constinit thread_local bool g_track_positions = false;
constinit thread_local bool g_exact_call_positions = false;

void set_position_tracking(bool on, bool exact_calls) { g_track_positions = on; g_exact_call_positions = on && exact_calls; }

Value run(const BytecodeChunk& chunk, Context& ctx, std::span<const Value> args,
          const Value* this_val, Function* owner, const Value* initial_acc,
          const CallInfo* call_info, Environment** final_lexical_env) {
    // Only the registers the chunk actually uses: a fixed 256 put the whole
    // bank on the C++ stack and zeroed it on every call, when the compiler
    // already knows the real count and it is small for most functions.
    // Zero-initialized either way, so leftover stack garbage in an unused slot
    // can't look like a live heap pointer to the conservative GC scan.
    constexpr uint16_t kInlineRegs = 32;
    if (__builtin_expect(chunk.register_count > kInlineRegs, 0)) {
        return run_spilled(chunk, ctx, args, this_val, owner, initial_acc, call_info, final_lexical_env);
    }
    // Only the chunk's own registers are initialized, two to a store. `= {}` on
    // the whole bank wrote all 32 on every call -- 32 scalar stores, since
    // `undefined` is not an all-zero pattern the compiler could memset -- when a
    // typical function uses a handful. The unwritten tail is never read by
    // bytecode (the compiler allocates registers densely below register_count)
    // and the conservative stack scan already tolerates stale words elsewhere in
    // the frame (env_saves below is left uninitialized for the same reason), so
    // the only cost of leaving it is a possible false retention.
    alignas(16) unsigned char bank[kInlineRegs * sizeof(Value)];      // (init_register_bank stores it with aligned 16-byte writes)
    Value* inline_regs = reinterpret_cast<Value*>(bank);
    // Parameters are copied into the first slots whether or not the chunk's own count
    // says it needs them.
    init_register_bank(bank, std::max<unsigned>(chunk.register_count, chunk.parameter_count));
    return run_with_regs<false>(chunk, ctx, args, this_val, owner, initial_acc, call_info, inline_regs, final_lexical_env);
}


// The stack is scanned conservatively (Collector.cpp, GcEntry), so a slot of a frame that its function never writes
// keeps whatever word was there before -- and the frame of a script's run lives as long as the script. Before it,
// compiling the script and freeing its tree ran deep on this same stretch of stack and left the addresses of the
// cells they used. Once such a cell is dead and its memory serves a new object, the stale word keeps that object and
// all it reaches: in Octane's Splay, a chain of unlinked tree nodes that grew from one collection to the next, and a
// peak of 380-530 MB in place of 252 in some runs. Zeroing the stretch the run is about to take leaves it nothing.
[[gnu::noinline]] static void scrub_stack_below(size_t bytes) {
    char* p = static_cast<char*>(__builtin_alloca(bytes));
    std::memset(p, 0, bytes);
    __asm__ volatile("" : : "r"(p) : "memory");
}

Value run_script(std::vector<std::unique_ptr<ASTNode>>& statements,
                 Context& ctx, bool& used_vm, bool track_completion, bool keep_ast) {
    used_vm = false;
    bool outer_with = false;
    for (Environment* e = ctx.get_lexical_environment(); e; e = e->get_outer()) {
        if (e->is_with_environment()) { outer_with = true; break; }
    }
    auto chunk = BytecodeCompiler::compile_script(statements, outer_with, track_completion);
    if (!chunk) return Value();
    used_vm = true;
    static const bool disasm = [] {
        const char* env = std::getenv("QUANTA_VM_DISASM");
        return env && env[0] == '1';
    }();
    if (disasm) {
        std::fprintf(stderr, "%s", disassemble_chunk(*chunk, "<script>").c_str());
    }
    // The tree has said everything it had to say: the run reads the chunk, not
    // the statements. Letting them go here rather than when the script ends is
    // the whole point -- a top level is where most of a file's nodes are, and
    // they would otherwise stand for the length of the program.
    if (!keep_ast && !chunk->keeps_ast_nodes()) {
        bool borrowed = false;
        if (chunk->closures) {
            for (const auto& t : *chunk->closures) {
                if (t.executable && t.executable->borrows_body()) { borrowed = true; break; }
            }
        }
        if (!borrowed) statements.clear();
    }

    ValueArrayRoot const_root(&chunk->constants);
    // The caches this chunk learns hold real cells and nothing else keeps them
    // alive: no function owns this chunk. Rooted for the run, they work here
    // the same as they do inside a function.
    ChunkFeedbackRoot feedback_root(chunk.get());
    // An eval runs with the this value its caller had, and so does module code,
    // whose own is undefined. A script's is the global object.
    Value script_this = (track_completion || ctx.get_type() == Context::Type::Module)
        ? ctx.get_this_value()
        : (ctx.get_global_this() ? Value(ctx.get_global_this()) : Value());
    HostHooks::ScriptEntry script_entry;
    // Only a script's or a module's run: an eval's is as short as its caller's own expression.
    if (!track_completion) scrub_stack_below(16 * 1024);
    return run(*chunk, ctx, {}, &script_this);
}

void run_pattern_binder(const Parameter* param, Context& ctx, const Value& source) {
    const ASTNode* pattern = param ? param->get_destructuring_pattern() : nullptr;
    if (!pattern) return;
    if (!param->pattern_chunk_tried()) {
        param->mark_pattern_chunk_tried();
        const auto* da = pattern->get_type() == ASTNode::Type::DESTRUCTURING_ASSIGNMENT
                             ? static_cast<const DestructuringAssignment*>(pattern)
                             : nullptr;
        param->set_pattern_chunk(BytecodeCompiler::compile_pattern_binder(
            da ? da->get_pattern_literal() : pattern));
    }
    BytecodeChunk* chunk = param->pattern_chunk();
    if (!chunk) {
        ctx.throw_type_error("Internal: parameter pattern could not be compiled");
        return;
    }
    run(*chunk, ctx, {}, nullptr, nullptr, &source);
}

Value run_default_value(const Parameter* param, Context& ctx) {
    if (!param || !param->get_default_value()) return Value();
    if (!param->default_chunk_tried()) {
        param->mark_default_chunk_tried();
        static const std::vector<std::unique_ptr<Parameter>> no_params;
        param->set_default_chunk(BytecodeCompiler::compile_default_value(
            param->get_default_value(),
            BytecodeCompiler::expression_suspends(param->get_default_value())));
    }
    BytecodeChunk* chunk = param->default_chunk();
    if (!chunk) {
        ctx.throw_type_error("Internal: parameter default could not be compiled");
        return Value();
    }
    // A `with` on the chain would make the reference ordering observable the
    // way it does anywhere else, and this chunk was built without knowing.
    for (Environment* e = ctx.get_lexical_environment(); e; e = e->get_outer()) {
        if (e->is_with_environment()) {
            bool ok = false;
            Value v = run_expression(param->get_default_value(), ctx, ok);
            if (!ok) ctx.throw_type_error("Internal: parameter default could not be compiled");
            return v;
        }
    }
    // The chunk-level lookup cache resolves a binding against one environment
    // chain, and this chunk is shared by every call -- a generator's parameter
    // scope is fresh each time. Dropping what the last call learned is what
    // keeps the name resolving where it is written rather than where it was
    // first seen.
    if (auto* entries = chunk->lookup_cache.data()) {
        for (uint32_t i = 0; i < chunk->lookup_cache.size(); i++) {
            entries[i] = BytecodeChunk::LookupCacheEntry{};
        }
    }
    return run(*chunk, ctx, {}, nullptr);
}

Value run_expression(const ASTNode* expr, Context& ctx, bool& ok) {
    ok = false;
    if (!expr) return Value();
    // A `with` on the chain makes write-reference ordering observable, which
    // the chunk has to be told about -- see Function::call.
    bool outer_with = false;
    for (Environment* e = ctx.get_lexical_environment(); e; e = e->get_outer()) {
        if (e->is_with_environment()) { outer_with = true; break; }
    }
    static const std::vector<std::unique_ptr<Parameter>> no_params;
    // A non-block body compiles as an implicit return, which is exactly an
    // expression's chunk. A computed class key written inside a generator can
    // hold a `yield`, and that has to suspend the fiber the class definition
    // is already running on -- so the chunk is built suspendable and the
    // opcode does the suspending, exactly as it would in the body itself.
    const bool suspends = BytecodeCompiler::expression_suspends(expr);
    auto chunk = BytecodeCompiler::compile(expr, ParamList::from_nodes(no_params), suspends,
                                           /*is_arrow=*/false, /*is_strict=*/false,
                                           /*env_bound=*/nullptr, outer_with);
    if (!chunk) return Value();
    // Nothing owns this chunk, so its constants and the caches it learns are
    // rooted for the run the way run_script's are.
    ValueArrayRoot const_root(&chunk->constants);
    ChunkFeedbackRoot feedback_root(chunk.get());
    ok = true;
    return run(*chunk, ctx, {}, nullptr);
}

std::unique_ptr<BytecodeChunk> compile_suspendable(const ASTNode* body,
                                                   const std::vector<std::string>& env_bound,
                                                   bool outer_with,
                                                   const EnvSlotHazards* env_slot_hazards) {
    if (!body) return nullptr;
    static const std::vector<std::unique_ptr<Parameter>> no_params;
    auto chunk = BytecodeCompiler::compile(body, ParamList::from_nodes(no_params), /*suspendable=*/true,
                                           /*is_arrow=*/false, /*is_strict=*/false, &env_bound,
                                           outer_with, /*allow_arguments=*/false, /*scope_info=*/nullptr,
                                           /*ancestor_chain=*/nullptr, /*needs_self_binding=*/false,
                                           env_slot_hazards);
    if (!chunk) return nullptr;
    static const bool disasm = [] {
        const char* env = std::getenv("QUANTA_VM_DISASM");
        return env && env[0] == '1';
    }();
    if (disasm) {
        std::fprintf(stderr, "%s", disassemble_chunk(*chunk, "<suspendable>").c_str());
    }
    return chunk;
}

Value run_suspendable_chunk(const BytecodeChunk& chunk, Context& ctx, Function* owner) {
    return run(chunk, ctx, {}, nullptr, owner);
}

}

void jit_free_code(JitCode* code) noexcept { VM::jit::free_code(code); }

void jit_forget_cells(JitCode* code) noexcept {
    // Only ever called with no generated code running (a realm or isolate is
    // being torn down on this thread), so resetting entries in place is safe.
    for (JitIC& ic : code->ics) ic = JitIC{};
}

void jit_forget_heap(const Heap* heap) noexcept { VM::jit::forget_thunks_of(heap); VM::jit::opt::forget_compiles(); }
void jit_forget_chunk(const BytecodeChunk* chunk) noexcept { VM::jit::opt::forget_compiles_of(chunk); }

void jit_trace(const JitCode* code, Visitor& v) {
    for (const JitIC& ic : code->ics) {
        if (ic.kind == JitIC::Empty || ic.kind == JitIC::Own) continue;
        v.visit_object(reinterpret_cast<Object*>(ic.proto_word));
        v.visit_object(ic.holder);
        v.visit(ic.value);
    }
    // The optimizing tier's property accesses through the runtime learn into the feedback of the function they were compiled in, an inlined callee's included: the unit keeps
    // those functions alive (and so the executables that hold the feedback, which is traced through them).
    // (Code compiled in a runtime that has been torn down stays where it is and never runs again; the functions it names are dead with their heap, and
    // tracing one would follow it into the contexts freed with that runtime.)
    auto keep = [&v](Object* fn) { if (fn && !HeapBlock::from_cell(fn)->heap()->retired()) v.visit_object(fn); };
    for (const auto& unit : code->opt_units)
        for (const auto& desc : unit.rtdescs)
            if (desc->owner) keep(static_cast<Object*>(desc->owner));
    for (const auto& unit : code->opt_units)
        for (Function* fn : unit.inl_keep) keep(reinterpret_cast<Object*>(fn));
    for (const auto& unit : code->opt_units)
        for (Object* o : unit.obj_keep) keep(o);
}
}

namespace Quanta::VM {
void jit_print_stats() {
#if defined(__linux__) && defined(__x86_64__)
    jit::prof::print();
#endif
    jit::print_stats();
#ifdef QUANTA_OPT_BACKEND
    jit::opt::print_unit_stats();
#endif
}

namespace {

enum LeafKind : uint8_t { kLeafUnknown = 0, kLeafNone, kLeafConstant, kLeafThis, kLeafThisProperty };

// Looks at the chunk's bytes once and files what the function is. Anything but the
// four shapes below -- and any chunk with a try region, which the shapes cannot
// have -- is "none" for good.
void analyze_leaf(const BytecodeChunk& chunk) {
    chunk.leaf_kind = kLeafNone;
    if (chunk.handlers && !chunk.handlers->empty()) return;
    const uint8_t* c = chunk.code.data();
    const size_t n = chunk.code.size();
    if (n < 2 || n > 16) return;
    const auto op_at = [&](size_t pc) { return pc < n ? static_cast<Op>(c[pc]) : Op::kCount; };
    uint64_t bits;
    switch (op_at(0)) {
        case Op::LdaUndefined: bits = std::bit_cast<uint64_t>(Value()); break;
        case Op::LdaNull: bits = std::bit_cast<uint64_t>(Value::null()); break;
        case Op::LdaTrue: bits = std::bit_cast<uint64_t>(Value(true)); break;
        case Op::LdaFalse: bits = std::bit_cast<uint64_t>(Value(false)); break;
        case Op::LdaZero: bits = std::bit_cast<uint64_t>(Value(0.0)); break;
        case Op::LdaSmi: bits = std::bit_cast<uint64_t>(Value(static_cast<double>(static_cast<int8_t>(c[1])))); break;
        case Op::LdaThis:
            if (op_at(1) == Op::Return) chunk.leaf_kind = kLeafThis;
            return;
        case Op::LdaThisStar: {
            // LdaThisStar r; GetNamed r name feedback; Return
            const uint8_t reg = c[1];
            if (op_at(2) == Op::GetNamed && c[3] == reg && op_at(8) == Op::Return) {
                chunk.leaf_name = read_u16(c, 4);
                chunk.leaf_feedback = read_u16(c, 6);
                chunk.leaf_kind = kLeafThisProperty;
            }
            return;
        }
        default: return;
    }
    if (op_at(1 + static_cast<size_t>(op_operand_bytes(op_at(0)))) == Op::Return) {
        chunk.leaf_bits = bits;
        chunk.leaf_kind = kLeafConstant;
    }
}

}  // namespace

bool leaf_candidate(const BytecodeChunk& chunk) {
    if (chunk.leaf_kind == kLeafUnknown) analyze_leaf(chunk);
    return chunk.leaf_kind != kLeafNone;
}

bool try_leaf_call(const BytecodeChunk& chunk, const Value& this_value, Value& out) {
    uint8_t kind = chunk.leaf_kind;
    if (kind == kLeafUnknown) { analyze_leaf(chunk); kind = chunk.leaf_kind; }
    switch (kind) {
    case kLeafConstant:
        out = std::bit_cast<Value>(chunk.leaf_bits);
        return true;
    case kLeafThis:
        // Only a receiver that is already an object: a sloppy function would hand
        // back undefined as the global object and a primitive boxed.
        if (!this_value.is_object() && !this_value.is_function()) return false;
        out = this_value;
        return true;
    case kLeafThisProperty: {
        // The read the body's GetNamed would do on its first, cheapest tier -- the
        // site's learned entries -- and nothing past that: a site that has not
        // learned this receiver, an accessor or an override simply makes the call,
        // which then learns it. Nothing here can throw or run script.
        if (!this_value.is_object()) return false;
        Object* obj = this_value.as_object();
        if (!shape_fast_path_ok(obj->get_type())) return false;
        const FeedbackBody& fb = chunk.feedback[chunk.leaf_feedback].read();
        Shape* shape = obj->get_shape();
        for (uint8_t k = 0; k < fb.count; k++) {
            const FeedbackSlot::Entry& e = fb.entries[k];
            if (e.shape() != shape) continue;
            if (!e.shape() || e.is_accessor || obj->has_any_descriptor_override()) return false;
            const Value* slot = obj->get_shape_slot_unchecked(e.slot_index);
            if (!slot) return false;
            out = *slot;
            return true;
        }
        return inherited_data_entry(fb, obj, out);
    }
    default:
        return false;
    }
}
}
