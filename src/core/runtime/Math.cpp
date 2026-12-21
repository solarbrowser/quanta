/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <cstdlib>
#include "quanta/core/runtime/Math.h"
#include <span>
#include "quanta/core/engine/Context.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/parser/AST.h"
#include <cmath>
#include <algorithm>
#include <random>
#include <chrono>
#include <limits>
#include <iostream>

#ifdef __AVX2__
#include <immintrin.h>
#endif
#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace Quanta {

bool Math::random_initialized_ = false;


std::unique_ptr<Object> Math::create_math_object() {
    auto math_obj = std::make_unique<Object>();
    
    math_obj->set_property("E", Value(E));
    math_obj->set_property("LN2", Value(LN2));
    math_obj->set_property("LN10", Value(LN10));
    math_obj->set_property("LOG2E", Value(LOG2E));
    math_obj->set_property("LOG10E", Value(LOG10E));
    math_obj->set_property("PI", Value(PI));
    math_obj->set_property("SQRT1_2", Value(SQRT1_2));
    math_obj->set_property("SQRT2", Value(SQRT2));
    
    math_obj->set_property("abs", Value(std::string("function abs() { [native code] }")));
    math_obj->set_property("acos", Value(std::string("function acos() { [native code] }")));
    math_obj->set_property("asin", Value(std::string("function asin() { [native code] }")));
    math_obj->set_property("atan", Value(std::string("function atan() { [native code] }")));
    math_obj->set_property("atan2", Value(std::string("function atan2() { [native code] }")));
    math_obj->set_property("ceil", Value(std::string("function ceil() { [native code] }")));
    math_obj->set_property("cos", Value(std::string("function cos() { [native code] }")));
    math_obj->set_property("exp", Value(std::string("function exp() { [native code] }")));
    math_obj->set_property("floor", Value(std::string("function floor() { [native code] }")));
    math_obj->set_property("log", Value(std::string("function log() { [native code] }")));
    auto max_fn = ObjectFactory::create_native_function("max", Math::max);
    math_obj->set_property("max", Value(max_fn.release()));

    auto min_fn = ObjectFactory::create_native_function("min", Math::min);
    math_obj->set_property("min", Value(min_fn.release()));
    math_obj->set_property("pow", Value(std::string("function pow() { [native code] }")));
    math_obj->set_property("random", Value(std::string("function random() { [native code] }")));
    math_obj->set_property("round", Value(std::string("function round() { [native code] }")));
    math_obj->set_property("sin", Value(std::string("function sin() { [native code] }")));
    math_obj->set_property("sqrt", Value(std::string("function sqrt() { [native code] }")));
    math_obj->set_property("tan", Value(std::string("function tan() { [native code] }")));
    
    math_obj->set_property("trunc", Value(std::string("function trunc() { [native code] }")));
    math_obj->set_property("sign", Value(std::string("function sign() { [native code] }")));
    math_obj->set_property("cbrt", Value(std::string("function cbrt() { [native code] }")));
    math_obj->set_property("hypot", Value(std::string("function hypot() { [native code] }")));
    math_obj->set_property("clz32", Value(std::string("function clz32() { [native code] }")));
    math_obj->set_property("imul", Value(std::string("function imul() { [native code] }")));
    
    return math_obj;
}


Value Math::abs(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }

    double value = safe_to_number(args[0]);
    if (std::isinf(value)) {
        return Value::positive_infinity();
    }
    return Value(std::abs(value));
}

Value Math::acos(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::acos(value));
}

Value Math::asin(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::asin(value));
}

Value Math::atan(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::atan(value));
}

Value Math::atan2(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double y = safe_to_number(args[0]);
    double x = safe_to_number(args[1]);
    return Value(std::atan2(y, x));
}

Value Math::ceil(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::ceil(value));
}

Value Math::cos(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::cos(value));
}

Value Math::exp(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::exp(value));
}

Value Math::floor(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::floor(value));
}

Value Math::log(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::log(value));
}

Value Math::max(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value::negative_infinity();
    }

    double result = -std::numeric_limits<double>::infinity();
    for (const Value& arg : args) {
        if (arg.is_nan()) {
            return Value(std::numeric_limits<double>::quiet_NaN());
        }
        double value = safe_to_number(arg);
        if (std::isnan(value)) {
            return Value(std::numeric_limits<double>::quiet_NaN());
        }
        result = std::max(result, value);
    }
    return Value(result);
}

Value Math::min(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value::positive_infinity();
    }

    double result = std::numeric_limits<double>::infinity();
    for (const Value& arg : args) {
        if (arg.is_nan()) {
            return Value(std::numeric_limits<double>::quiet_NaN());
        }
        double value = safe_to_number(arg);
        if (std::isnan(value)) {
            return Value(std::numeric_limits<double>::quiet_NaN());
        }
        result = std::min(result, value);
    }
    return Value(result);
}

Value Math::pow(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double base = safe_to_number(args[0]);
    double exponent = safe_to_number(args[1]);
    return Value(std::pow(base, exponent));
}

Value Math::random(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    (void)args;
    
    if (!random_initialized_) {
        initialize_random();
    }
    
    static std::mt19937 gen([] { const char* e = std::getenv("QUANTA_RANDOM_SEED"); return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : std::random_device{}(); }());
    static std::uniform_real_distribution<double> dis(0.0, 1.0);
    
    return Value(dis(gen));
}

Value Math::round(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::round(value));
}

Value Math::sin(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::sin(value));
}

Value Math::sqrt(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::sqrt(value));
}

Value Math::tan(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::tan(value));
}


Value Math::trunc(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::trunc(value));
}

Value Math::sign(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    if (std::isnan(value)) return Value(std::numeric_limits<double>::quiet_NaN());
    if (value > 0) return Value(1.0);
    if (value < 0) return Value(-1.0);
    return Value(value);
}

Value Math::cbrt(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::cbrt(value));
}

Value Math::hypot(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(0.0);
    }
    
    double sum = 0.0;
    for (const Value& arg : args) {
        double value = safe_to_number(arg);
        if (std::isnan(value)) {
            return Value(std::numeric_limits<double>::quiet_NaN());
        }
        if (std::isinf(value)) {
            return Value(std::numeric_limits<double>::infinity());
        }
        sum += value * value;
    }
    return Value(std::sqrt(sum));
}

Value Math::clz32(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.empty()) {
        return Value(32.0);
    }
    
    double value = safe_to_number(args[0]);
    uint32_t x = static_cast<uint32_t>(value);
    
    if (x == 0) return Value(32.0);
    
    int count = 0;
    for (int i = 31; i >= 0; i--) {
        if ((x & (1U << i)) != 0) break;
        count++;
    }
    
    return Value(static_cast<double>(count));
}

Value Math::imul(Context& ctx, std::span<const Value> args, Value receiver) {
    if (args.size() < 2) {
        return Value(0.0);
    }
    
    int32_t a = static_cast<int32_t>(safe_to_number(args[0]));
    int32_t b = static_cast<int32_t>(safe_to_number(args[1]));
    
    return Value(static_cast<double>(a * b));
}


Value Math::sumPrecise(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(0.0);
    }
    
    double sum = 0.0;
    double compensation = 0.0;
    
    try {
        for (const auto& arg : args) {
            if (arg.is_undefined() || arg.is_null()) {
                continue;
            }
            
            double value = safe_to_number(arg);
            
            if (std::isnan(value)) {
                return Value(std::numeric_limits<double>::quiet_NaN());
            }
            
            if (std::isinf(value)) {
                return Value(value);
            }
            
            double y = value - compensation;
            double t = sum + y;
            compensation = (t - sum) - y;
            sum = t;
        }
    } catch (const std::exception& e) {
        std::cout << "Math.sumPrecise: Error in calculation - " << e.what() << std::endl;
        return Value(std::numeric_limits<double>::quiet_NaN());
    } catch (...) {
        std::cout << "Math.sumPrecise: Unknown error in calculation" << std::endl;
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    return Value(sum);
}

Value Math::f16round(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    if (!is_finite_number(value)) {
        return Value(value);
    }
    
    float f16_val = static_cast<float>(value);
    return Value(static_cast<double>(f16_val));
}

Value Math::log10(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::log10(value));
}

Value Math::log2(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::log2(value));
}

Value Math::log1p(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::log1p(value));
}

Value Math::expm1(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::expm1(value));
}

Value Math::acosh(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::acosh(value));
}

Value Math::asinh(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::asinh(value));
}

Value Math::atanh(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::atanh(value));
}

Value Math::cosh(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::cosh(value));
}

Value Math::sinh(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::sinh(value));
}

Value Math::tanh(Context& ctx, std::span<const Value> args, Value receiver) {
    (void)ctx;
    if (args.empty()) {
        return Value(std::numeric_limits<double>::quiet_NaN());
    }
    
    double value = safe_to_number(args[0]);
    return Value(std::tanh(value));
}


double Math::safe_to_number(const Value& value) {
    if (value.is_number()) {
        return value.to_number();
    }
    
    try {
        return value.to_number();
    } catch (...) {
        return std::numeric_limits<double>::quiet_NaN();
    }
}

bool Math::is_finite_number(double value) {
    return std::isfinite(value);
}

bool Math::is_integer(double value) {
    return std::floor(value) == value;
}

void Math::initialize_random() {
    random_initialized_ = true;
}

}
