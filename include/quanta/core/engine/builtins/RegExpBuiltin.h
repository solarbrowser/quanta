/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#pragma once
#include "quanta/core/engine/Context.h"
#include <string>

namespace Quanta {

void register_regexp_builtins(Context& ctx);

// obj[Symbol.match|matchAll|replace|search|split] (which: 0..4) without a lookup by name when obj is an ordinary pattern.
Value regexp_symbol_method(Object* obj, int which, const std::string& key);

// RegExp.prototype[Symbol.replace](subject, replacement) for an ordinary pattern and a replacement with no $ in it,
// without a match object per match: true with `out` set when it applied, false when the general path has to run
// (or an exception is pending).
// The intrinsic ids of RegExp.prototype.exec and RegExp.prototype.test (Function::intrinsic()).
constexpr uint8_t kRegExpExecIntrinsic = 30;
constexpr uint8_t kRegExpTestIntrinsic = 31;
// String.prototype.replace: `s.replace(re, t)` with a string `t` is answered by regexp_literal_replace when that applies.
constexpr uint8_t kStringReplaceIntrinsic = 32;

// rx.exec(subject) / rx.test(subject) for a string subject, answered without the native call around it, when nothing in
// it can run script: rx a real RegExp whose lastIndex is a number held in its own slot (and for test, whose exec is
// still the engine's). True with `out` set (or an exception pending); false, with nothing done, when the call has to
// be made.
bool regexp_call_intrinsic(Context& ctx, Object* rx, const String* subject, bool test_only, Value& out, bool discard = false);

bool regexp_literal_replace(Context& ctx, Object* rx, const std::string& subject, const String* subject_cell,
                            const std::string& replacement, Value& out, bool discard = false);

} // namespace Quanta
