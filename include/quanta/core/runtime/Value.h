/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_VALUE_H
#define QUANTA_VALUE_H

#include "quanta/core/runtime/Types.h"
#include <string>
#include <memory>
#include <cstdint>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <span>
#include <vector>

struct BigIntTypeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct BigIntRangeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#ifdef _WIN32
    #define PLATFORM_POINTER_COMPRESSION 0
#else 
    #define PLATFORM_POINTER_COMPRESSION 0
#endif

namespace Quanta {
    class OptimizedArray;
}
#include <iostream>
#include <bit>

namespace Quanta {

class Object;
class String;
class Function;
class BigInt;
class Context;

/**
 * JavaScript value representation using NaN-boxing
 * for 64-bit systems with pointer tagging
 */
class Value {
public:
    enum class Type : uint8_t {
        Undefined = 0,
        Null,
        Boolean,
        Number,
        String,
        Symbol,
        BigInt,
        Object,
        Function,
        OptimizedArray
    };

private:
    #if PLATFORM_POINTER_COMPRESSION
    static constinit thread_local uintptr_t heap_base_;
    static void set_heap_base(void* base) { heap_base_ = reinterpret_cast<uintptr_t>(base); }
    static uint64_t compress_pointer(void* ptr) {
        if (!ptr) return 0;
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        if (heap_base_ == 0) {
            heap_base_ = addr & ~0x7FFFFFFFULL;
            if (heap_base_ == 0) heap_base_ = addr & ~0xFFFFFFFFULL;
        }
        
        uint64_t offset = addr - heap_base_;
        if (offset > 0x7FFFFFFFULL) {
            return addr & PAYLOAD_MASK;
        }
        return offset;
    }
    static void* decompress_pointer(uint64_t compressed) {
        if (compressed == 0) return nullptr;
        
        if (compressed > 0x7FFFFFFFULL && heap_base_ != 0) {
            return reinterpret_cast<void*>(compressed);
        }
        
        return reinterpret_cast<void*>(heap_base_ + compressed);
    }
    #endif
    static constexpr uint64_t SIGN_MASK     = 0x8000000000000000ULL;
    static constexpr uint64_t EXPONENT_MASK = 0x7FF0000000000000ULL;
    static constexpr uint64_t MANTISSA_MASK = 0x000FFFFFFFFFFFFFULL;
    static constexpr uint64_t QUIET_NAN     = 0x7FF0000000000000ULL;
    static constexpr uint64_t TAG_MASK      = 0x000F000000000000ULL;
    static constexpr uint64_t PAYLOAD_MASK  = 0x0000FFFFFFFFFFFFULL;
    
    static constexpr uint64_t TAG_UNDEFINED = 0x0000000000000000ULL;
    static constexpr uint64_t TAG_NULL      = 0x0001000000000000ULL;
    static constexpr uint64_t TAG_FALSE     = 0x0002000000000000ULL;
    static constexpr uint64_t TAG_TRUE      = 0x0003000000000000ULL;
    static constexpr uint64_t TAG_STRING    = 0x0004000000000000ULL;
    static constexpr uint64_t TAG_SYMBOL    = 0x0005000000000000ULL;
    static constexpr uint64_t TAG_BIGINT    = 0x0006000000000000ULL;
    static constexpr uint64_t TAG_OBJECT    = 0x0007000000000000ULL;
    static constexpr uint64_t TAG_FUNCTION  = 0x0009000000000000ULL;
    static constexpr uint64_t TAG_NAN       = 0x0008000000000000ULL;
    static constexpr uint64_t TAG_NEG_INF   = 0x000A000000000000ULL;
    static constexpr uint64_t TAG_POS_INF   = 0x000B000000000000ULL;
    // VM-internal only: marks a let/const register still in TDZ. Never
    // returned to JS -- Op::LdarChecked converts it to a ReferenceError.
    static constexpr uint64_t TAG_VM_TDZ    = 0x000C000000000000ULL;

    uint64_t bits_;

    static constexpr uint64_t double_to_bits(double d) noexcept {
        return std::bit_cast<uint64_t>(d);
    }
    static constexpr double bits_to_double(uint64_t b) noexcept {
        return std::bit_cast<double>(b);
    }

public:
    Value() : bits_(QUIET_NAN | TAG_UNDEFINED) {}

    // GC conservative scanner: decode raw 64-bit stack words. Returns the
    // payload pointer when the bits carry a heap-cell tag, else nullptr.
    static void* gc_payload_of_bits(uint64_t bits) {
        if ((bits & EXPONENT_MASK) != QUIET_NAN) return nullptr;
        uint64_t tag = bits & TAG_MASK;
        if (tag == TAG_STRING || tag == TAG_SYMBOL || tag == TAG_BIGINT ||
            tag == TAG_OBJECT || tag == TAG_FUNCTION) {
            #if PLATFORM_POINTER_COMPRESSION
            return decompress_pointer(bits & PAYLOAD_MASK);
            #else
            return reinterpret_cast<void*>(bits & PAYLOAD_MASK);
            #endif
        }
        return nullptr;
    }

    static Value null() {
        Value v;
        v.bits_ = QUIET_NAN | TAG_NULL;
        return v;
    }
    
    static Value nan() {
        Value v;
        v.bits_ = QUIET_NAN | TAG_NAN;
        return v;
    }
    
    static Value positive_infinity() {
        Value v;
        v.bits_ = QUIET_NAN | TAG_POS_INF;
        return v;
    }
    
    static Value negative_infinity() {
        Value v;
        v.bits_ = QUIET_NAN | TAG_NEG_INF;
        return v;
    }

    static Value vm_tdz_sentinel() {
        Value v;
        v.bits_ = QUIET_NAN | TAG_VM_TDZ;
        return v;
    }
    [[nodiscard]] inline bool is_vm_tdz_sentinel() const noexcept {
        return has_tag_(TAG_VM_TDZ);
    }

    explicit Value(bool b) : bits_(QUIET_NAN | (b ? TAG_TRUE : TAG_FALSE)) {}

    // Prevent const char* from being implicitly converted to bool
    explicit Value(const char* str) : Value(std::string(str)) {}

    explicit Value(double d) {
        bits_ = double_to_bits(d);
        uint64_t exponent = (bits_ >> 52) & 0x7FF;
        uint64_t mantissa = bits_ & 0xFFFFFFFFFFFFFULL;
        if (exponent == 0x7FF) {
            if (mantissa != 0) {
                bits_ = QUIET_NAN | TAG_NAN;
            } else {
                bits_ = (bits_ & 0x8000000000000000ULL)
                    ? (QUIET_NAN | TAG_NEG_INF)
                    : (QUIET_NAN | TAG_POS_INF);
            }
        }
    }
    explicit Value(int32_t i) : bits_(double_to_bits(static_cast<double>(i))) {}
    explicit Value(uint32_t i) : bits_(double_to_bits(static_cast<double>(i))) {}
    explicit Value(int64_t i) : bits_(double_to_bits(static_cast<double>(i))) {}
    
    explicit Value(String* str) {
        #if PLATFORM_POINTER_COMPRESSION
        uint64_t compressed = compress_pointer(str);
        bits_ = QUIET_NAN | TAG_STRING | (compressed & PAYLOAD_MASK);
        #else
        bits_ = QUIET_NAN | TAG_STRING | (reinterpret_cast<uint64_t>(str) & PAYLOAD_MASK);
        #endif
    }
    explicit Value(const std::string& str);
    
    explicit Value(class Symbol* sym) {
        #if PLATFORM_POINTER_COMPRESSION
        uint64_t compressed = compress_pointer(sym);
        bits_ = QUIET_NAN | TAG_SYMBOL | (compressed & PAYLOAD_MASK);
        #else
        bits_ = QUIET_NAN | TAG_SYMBOL | (reinterpret_cast<uint64_t>(sym) & PAYLOAD_MASK);
        #endif
    }
    
    explicit Value(class BigInt* bigint) {
        #if PLATFORM_POINTER_COMPRESSION
        uint64_t compressed = compress_pointer(bigint);
        bits_ = QUIET_NAN | TAG_BIGINT | (compressed & PAYLOAD_MASK);
        #else
        bits_ = QUIET_NAN | TAG_BIGINT | (reinterpret_cast<uint64_t>(bigint) & PAYLOAD_MASK);
        #endif
    }
    
    explicit Value(Object* obj);
    
    explicit Value(Function* func) {
        #if PLATFORM_POINTER_COMPRESSION
        uint64_t compressed = compress_pointer(func);
        bits_ = QUIET_NAN | TAG_FUNCTION | (compressed & PAYLOAD_MASK);
        #else
        bits_ = QUIET_NAN | TAG_FUNCTION | (reinterpret_cast<uint64_t>(func) & PAYLOAD_MASK);
        #endif
    }

    Value(const Value& other) = default;
    Value(Value&& other) noexcept = default;
    Value& operator=(const Value& other) = default;
    Value& operator=(Value&& other) noexcept = default;

    // Whether the value carries exactly this tag. Compares the top sixteen bits
    // (sign, exponent, tag) after a shift, not under a 64-bit mask: the mask
    // needs its constant in a register, the shift does not, and in a handler
    // that tests two or three types that is an instruction or two each time.
    // Same answer as masking off the sign: a double whose exponent is all ones
    // is turned into a tagged NaN or infinity with a clear sign by every
    // constructor, so no value has both the sign and an all-ones exponent.
    [[nodiscard]] inline bool has_tag_(uint64_t tag) const noexcept {
        return (bits_ >> 48) == ((QUIET_NAN | tag) >> 48);
    }
    // What kind of cell, if any, this value points at, for the collector's mark loop: one range
    // test dismisses every number (the common value in a data-heavy heap), and a small table
    // classifies the rest. 0 none, 1 object (or function), 2 string, 3 symbol, 4 bigint.
    [[nodiscard]] inline unsigned gc_edge_kind() const noexcept {
        const uint32_t d = static_cast<uint32_t>(bits_ >> 48) - static_cast<uint32_t>((QUIET_NAN | TAG_STRING) >> 48);
        // String, Symbol, BigInt, Object are consecutive tags; NaN sits between them and Function.
        if (d > 5u || d == 4u) return 0;
        constexpr uint8_t kKind[6] = {2, 3, 4, 1, 0, 1};
        return kKind[d];
    }
    // One range test, no table: true for every value gc_edge_kind() can classify as a cell,
    // and also for NaN, which sits inside the same range and is not worth a second compare.
    // A caller that gets false has proved the value points at nothing; true only means
    // "ask gc_edge_kind()". Four of these OR-ed together let the mark loop step over a run
    // of numbers without a branch per element.
    [[nodiscard]] inline bool may_hold_cell() const noexcept {
        return static_cast<uint32_t>(bits_ >> 48) - static_cast<uint32_t>((QUIET_NAN | TAG_STRING) >> 48) <= 5u;
    }
    [[nodiscard]] inline bool is_undefined() const noexcept { return has_tag_(TAG_UNDEFINED); }
    [[nodiscard]] inline bool is_null() const noexcept { return has_tag_(TAG_NULL); }
    // False and true are adjacent tags (2 and 3), so one compare after clearing
    // the low bit of the top sixteen answers for both.
    [[nodiscard]] inline bool is_boolean() const noexcept {
        return ((bits_ >> 48) & ~uint64_t{1}) == ((QUIET_NAN | TAG_FALSE) >> 48);
    }
    [[nodiscard]] inline bool is_number() const noexcept {
        return (bits_ & EXPONENT_MASK) != EXPONENT_MASK ||
               has_tag_(TAG_NAN) ||
               has_tag_(TAG_NEG_INF) ||
               has_tag_(TAG_POS_INF);
    }
    [[nodiscard]] inline bool is_nan() const noexcept {
        return has_tag_(TAG_NAN);
    }
    [[nodiscard]] inline bool is_positive_infinity() const noexcept { return has_tag_(TAG_POS_INF); }
    [[nodiscard]] inline bool is_negative_infinity() const noexcept { return has_tag_(TAG_NEG_INF); }
    [[nodiscard]] inline bool is_string() const noexcept { return has_tag_(TAG_STRING); }
    [[nodiscard]] inline bool is_symbol() const noexcept { return has_tag_(TAG_SYMBOL); }
    [[nodiscard]] inline bool is_bigint() const noexcept { return has_tag_(TAG_BIGINT); }
    [[nodiscard]] inline bool is_object() const noexcept { return has_tag_(TAG_OBJECT); }
    [[nodiscard]] inline bool is_function() const noexcept { return has_tag_(TAG_FUNCTION); }
    
    inline bool is_primitive() const { 
        return is_undefined() || is_null() || is_boolean() || is_number() || is_string() || is_symbol() || is_bigint();
    }
    // Undefined and null are adjacent tags (0 and 1): one compare, as for booleans.
    inline bool is_nullish() const { return ((bits_ >> 48) & ~uint64_t{1}) == (QUIET_NAN >> 48); }
    inline bool is_numeric() const { return is_number() || is_bigint(); }
    
    inline bool is_object_like() const { return is_object() || is_function(); }
    // The value as an object, or null when it is a primitive. This is the
    // shape a receiver is wanted in by most builtins, which used to ask the
    // context for it before the receiver started travelling with the call.
    inline Object* as_object_or_null() const { return is_object_like() ? as_object() : nullptr; }

    Type get_type() const;

    inline bool as_boolean() const {
        return has_tag_(TAG_TRUE);
    }
    // A finite double is the whole of arithmetic's fast path, and it is one
    // test: NaN and both infinities are given NaN-box tags of their own, so
    // they share the reserved exponent with every non-number tag and are
    // excluded by the same comparison. is_number()/as_number() together ask
    // seven questions to answer what these two answer in one, because they
    // must also accept the three tagged forms.
    [[nodiscard]] inline bool is_finite_double() const noexcept {
        return (bits_ & EXPONENT_MASK) != EXPONENT_MASK;
    }
    // Only valid once is_finite_double() has said yes: no tag can reach here,
    // so the bits are the double.
    [[nodiscard]] inline double as_finite_double() const noexcept {
        return bits_to_double(bits_);
    }

    [[nodiscard]] inline double as_number() const noexcept {
        if (is_nan()) return std::numeric_limits<double>::quiet_NaN();
        if (is_positive_infinity()) return std::numeric_limits<double>::infinity();
        if (is_negative_infinity()) return -std::numeric_limits<double>::infinity();
        return bits_to_double(bits_);
    }
    inline String* as_string() const { 
        #if PLATFORM_POINTER_COMPRESSION
        return static_cast<String*>(decompress_pointer(bits_ & PAYLOAD_MASK));
        #else
        return reinterpret_cast<String*>(bits_ & PAYLOAD_MASK);
        #endif
    }
    inline class Symbol* as_symbol() const { 
        #if PLATFORM_POINTER_COMPRESSION
        return static_cast<class Symbol*>(decompress_pointer(bits_ & PAYLOAD_MASK));
        #else
        return reinterpret_cast<class Symbol*>(bits_ & PAYLOAD_MASK);
        #endif
    }
    inline Object* as_object() const { 
        #if PLATFORM_POINTER_COMPRESSION
        return static_cast<Object*>(decompress_pointer(bits_ & PAYLOAD_MASK));
        #else
        return reinterpret_cast<Object*>(bits_ & PAYLOAD_MASK);
        #endif
    }
    inline class BigInt* as_bigint() const { 
        #if PLATFORM_POINTER_COMPRESSION
        return static_cast<class BigInt*>(decompress_pointer(bits_ & PAYLOAD_MASK));
        #else
        return reinterpret_cast<class BigInt*>(bits_ & PAYLOAD_MASK);
        #endif
    }
    inline Function* as_function() const { 
        #if PLATFORM_POINTER_COMPRESSION
        return static_cast<Function*>(decompress_pointer(bits_ & PAYLOAD_MASK));
        #else
        return reinterpret_cast<Function*>(bits_ & PAYLOAD_MASK);
        #endif
    }

    bool to_boolean() const;
    double to_number() const;
    // NOT ToString: an object is described rather than asked (see
    // Object::describe), and this never throws.
    std::string to_string() const;
    // Number::toString(10) of `num` into `out`, which has room for kNumberCharsMax bytes: the length. Allocates nothing.
    static constexpr size_t kNumberCharsMax = 40;
    static size_t number_to_chars(double num, char* out);
    // ToString as the spec defines it: an object goes through its own
    // @@toPrimitive, toString or valueOf, and a Symbol is a TypeError. Returns
    // false with an exception pending on `ctx` when the conversion is abrupt.
    bool to_string_checked(Context& ctx, std::string& out) const;
    // ToNumber, the same way: an object goes through its own conversion methods
    // with a number hint, a Symbol is a TypeError.
    bool to_number_checked(Context& ctx, double& out) const;
    std::string to_property_key() const;
    // Corrected ToPropertyKey for object-literal computed keys: unlike
    // to_property_key() above, this throws TypeError (GetMethod semantics)
    // when @@toPrimitive is present but not callable, instead of silently
    // falling through to toString/valueOf. Mirrors literal_to_property_key
    // (literals.cpp) and computed_key_to_property_key (language.cpp) exactly.
    std::string to_property_key_strict(Context& ctx) const;
    Object* to_object() const;

    bool strict_equals(const Value& other) const;
    bool loose_equals(const Value& other) const;
    bool same_value(const Value& other) const;
    int compare(const Value& other) const;
    bool instanceof_check(const Value& constructor) const;
    
    Value add(const Value& other) const;
    Value subtract(const Value& other) const;
    Value multiply(const Value& other) const;
    Value divide(const Value& other) const;
    Value modulo(const Value& other) const;
    Value power(const Value& other) const;
    
    Value bitwise_and(const Value& other) const;
    Value bitwise_or(const Value& other) const;
    Value bitwise_xor(const Value& other) const;
    Value bitwise_not() const;
    Value left_shift(const Value& other) const;
    Value right_shift(const Value& other) const;
    Value unsigned_right_shift(const Value& other) const;
    
    Value unary_plus() const;
    Value unary_minus() const;
    Value logical_not() const;
    Value typeof_op() const;
    // typeof's eight answers, one cell each for the thread's life (undefined, object, function, boolean, number, string, symbol, bigint): what the optimizing
    // tier's inline typeof reads its answer from.
    static const Value* typeof_names();
    
    bool operator==(const Value& other) const { return strict_equals(other); }
    bool operator!=(const Value& other) const { return !strict_equals(other); }
    bool operator<(const Value& other) const { return compare(other) < 0; }
    bool operator<=(const Value& other) const { return compare(other) <= 0; }
    bool operator>(const Value& other) const { return compare(other) > 0; }
    bool operator>=(const Value& other) const { return compare(other) >= 0; }
    
    Value operator+(const Value& other) const { return add(other); }
    Value operator-(const Value& other) const { return subtract(other); }
    Value operator*(const Value& other) const { return multiply(other); }
    Value operator/(const Value& other) const { return divide(other); }
    Value operator%(const Value& other) const { return modulo(other); }
    
    Value operator&(const Value& other) const { return bitwise_and(other); }
    Value operator|(const Value& other) const { return bitwise_or(other); }
    Value operator^(const Value& other) const { return bitwise_xor(other); }
    Value operator~() const { return bitwise_not(); }
    Value operator<<(const Value& other) const { return left_shift(other); }
    Value operator>>(const Value& other) const { return right_shift(other); }
    
    Value operator+() const { return unary_plus(); }
    Value operator-() const { return unary_minus(); }
    Value operator!() const { return logical_not(); }

    std::string debug_string() const;
    size_t hash() const;
    
    void mark_referenced_objects() const;
    
    static const Value UNDEFINED;
    static const Value NULL_VALUE;
    static const Value TRUE_VALUE;
    static const Value FALSE_VALUE;
    static const Value ZERO;
    static const Value ONE;
    static const Value NAN_VALUE;
    static const Value INFINITY_VALUE;
    static const Value NEGATIVE_INFINITY_VALUE;

private:
    static bool is_canonical_nan(uint64_t bits);
    static double number_from_string(const std::string& str);
    static std::string number_to_string(double num);
};

// OrdinaryHasInstance(C, V) -- what Function.prototype[Symbol.hasInstance]
// itself runs. Shared so the builtin and `instanceof`'s own fast path (taken
// when Object::has_instance_protector_intact() says nothing anywhere has
// shadowed Symbol.hasInstance, so resolving and calling it would only ever
// reach this) can't drift.
bool ordinary_has_instance(Context& ctx, const Value& c, const Value& v);

// ToInt32 / ToUint32 (ES 7.1.6, 7.1.7) for an operand already known to be a
// number. Inline and shared: the interpreter's bitwise opcodes take a direct
// path for two numbers while Value::bitwise_* handles everything else, and
// the two must not drift.
// The order matters -- truncate toward zero FIRST, then reduce modulo 2^32.
// Reducing first turns a fractional operand into the wrong integer (2^31+0.5
// came out one short).
inline int32_t js_to_int32(double number) {
    // Anything already representable in int32 needs only the truncation,
    // which is what the cast does.
    if (number >= -2147483648.0 && number <= 2147483647.0) {
        return static_cast<int32_t>(number);
    }
    if (!std::isfinite(number)) return 0;
    double d = std::fmod(std::trunc(number), 4294967296.0);
    if (d >= 2147483648.0) d -= 4294967296.0;
    else if (d < -2147483648.0) d += 4294967296.0;
    return static_cast<int32_t>(d);
}

inline uint32_t js_to_uint32(double number) {
    return static_cast<uint32_t>(js_to_int32(number));
}

// JS `%` (ES 6.1.6.1.6 Number::remainder), for two operands already known to
// be numbers. Inline and shared for the same reason as js_to_int32 above:
// the interpreter's Mod opcode takes a direct path while
// BinaryExpression::apply_operator handles everything else, and the two must
// not drift. When both operands are exact integers that fit in int32 and the
// divisor isn't 0 or -1 (the one signed-division input pair that can
// overflow: INT32_MIN / -1), a hardware integer remainder answers exactly
// what fmod's general argument-reduction algorithm would -- except that an
// exact-multiple result loses the dividend's sign (int has no negative zero,
// so plain `-6 % 3` would come back 0 instead of the -0 JS requires), which
// the same-sign check below restores.
inline double js_modulo(double l, double r) {
    if (r != 0.0 && r != -1.0 && l == std::trunc(l) && r == std::trunc(r) &&
        l >= -2147483648.0 && l <= 2147483647.0 &&
        r >= -2147483648.0 && r <= 2147483647.0) {
        int32_t li = static_cast<int32_t>(l);
        int32_t ri = static_cast<int32_t>(r);
        int32_t rem = li % ri;
        if (rem != 0) return static_cast<double>(rem);
        return std::signbit(l) ? -0.0 : 0.0;
    }
    return std::fmod(l, r);
}

namespace ValueFactory {
    inline Value undefined() { return Value(); }
    inline Value null() { return Value::null(); }
    inline Value boolean(bool b) { return Value(b); }
    inline Value number(double d) { return Value(d); }
    inline Value string(const std::string& s) { return Value(s); }
    Value create_function(std::unique_ptr<class Function> function_obj);
    inline Value function_placeholder(const std::string& name) { 
        return Value("[Function: " + name + "]"); 
    }
    
    inline Value zero() { return Value(0.0); }
    inline Value one() { return Value(1.0); }
    inline Value nan() { return Value(std::numeric_limits<double>::quiet_NaN()); }
    inline Value infinity() { return Value(std::numeric_limits<double>::infinity()); }
    inline Value negative_infinity() { return Value(-std::numeric_limits<double>::infinity()); }
}

}

namespace std {
    template<>
    struct hash<Quanta::Value> {
        size_t operator()(const Quanta::Value& v) const {
            return v.hash();
        }
    };
}

namespace Quanta {
    // C++20: span-based args view type (zero-copy, future migration target)
    using NativeArgs = std::span<const Value>;
}

#endif
