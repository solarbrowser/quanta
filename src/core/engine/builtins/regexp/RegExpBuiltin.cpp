/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "quanta/core/runtime/ShapeCaches.h"
#include "quanta/core/engine/builtins/RegExpBuiltin.h"
#include <span>
#include "quanta/core/engine/Context.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/core/engine/Engine.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/runtime/Object.h"
#include "quanta/core/runtime/RegExp.h"
#include "quanta/core/runtime/String.h"
#include "quanta/core/runtime/Symbol.h"
#include "quanta/core/runtime/Iterator.h"
#include <sstream>
#include "quanta/parser/AST.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace Quanta {

// GetSubstitution: match_start/match_end are UTF-16 offsets into str16 so $`/$'
// slice correctly even when a match boundary falls inside a surrogate pair.
// Returns false when a property get or coercion threw.
static bool regexp_get_substitution(Context& ctx, const std::string& replacement, const std::u16string& str16,
        size_t match_start, size_t match_end, const std::string& matched, const std::vector<std::string>& captures,
        const Value& named_groups, std::string& result) {
    for (size_t i = 0; i < replacement.size(); i++) {
        if (result.size() > String::kMaxBytes) { ctx.throw_range_error("Invalid string length"); return false; }
        if (replacement[i] != '$' || i + 1 >= replacement.size()) { result += replacement[i]; continue; }
        char next = replacement[i + 1];
        if (next == '$') { result += '$'; i++; }
        else if (next == '&') { result += matched; i++; }
        else if (next == '`') { result += utf16_to_wtf8(str16.data(), match_start); i++; }
        else if (next == '\'') { result += utf16_to_wtf8(str16.data() + match_end, str16.size() - match_end); i++; }
        else if (next == '<' && !named_groups.is_undefined()) {
            size_t close = replacement.find('>', i + 2);
            if (close != std::string::npos) {
                std::string name = replacement.substr(i + 2, close - i - 2);
                Value val;
                if (named_groups.is_object() || named_groups.is_function()) {
                    Object* ng = named_groups.is_function()
                        ? static_cast<Object*>(named_groups.as_function()) : named_groups.as_object();
                    val = ng->get_property(name);
                    if (ctx.has_exception()) return false;
                } else if (named_groups.is_string()) {
                    // ToObject(string) wrapper emulation: only length and index props exist.
                    std::string gs = named_groups.to_string();
                    if (name == "length") {
                        size_t js_len = 0;
                        for (size_t b = 0; b < gs.size(); ) {
                            unsigned char c = (unsigned char)gs[b];
                            size_t adv = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
                            js_len += (adv == 4) ? 2 : 1;
                            b += adv;
                        }
                        val = Value(static_cast<double>(js_len));
                    }
                }
                if (!val.is_undefined()) {
                    if (val.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return false; }
                    if (val.is_object() || val.is_function()) {
                        std::string s = val.to_property_key();
                        if (ctx.has_exception()) return false;
                        result += s;
                    } else {
                        result += val.to_string();
                    }
                }
                i = close;
            } else { result += replacement[i]; }
        }
        else if (next >= '0' && next <= '9') {
            size_t n = next - '0';
            if (i + 2 < replacement.size() && replacement[i+2] >= '0' && replacement[i+2] <= '9') {
                size_t n2 = n * 10 + (replacement[i+2] - '0');
                if (n2 >= 1 && n2 <= captures.size()) { result += captures[n2-1]; i += 2; continue; }
            }
            if (n >= 1 && n <= captures.size()) { result += captures[n-1]; i++; }
            else result += replacement[i];
        } else { result += replacement[i]; }
    }
    return true;
}

// EncodeForRegExpEscape + RegExp.escape main loop over code points. The input is
// WTF-8, so lone surrogates decode naturally and get \uXXXX-escaped.
static std::string regexp_escape_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    static const char* syntax_chars = "^$\\.*+?()[]{}|/";
    static const char* other_punctuators = ",-=<>#&!%:;@~'`\"";
    size_t i = 0;
    bool first = true;
    auto hex2 = [&](uint32_t v) {
        char buf[8];
        snprintf(buf, sizeof(buf), "\\x%02x", v);
        out += buf;
    };
    auto unicode_escape = [&](uint32_t unit) {
        char buf[12];
        snprintf(buf, sizeof(buf), "\\u%04x", unit);
        out += buf;
    };
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
        for (size_t k = 1; k < len && i + k < s.size(); k++)
            cp = (cp << 6) | ((unsigned char)s[i+k] & 0x3F);
        i += len;

        if (first && ((cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z'))) {
            hex2(cp);
            first = false;
            continue;
        }
        first = false;
        if (cp < 0x80 && strchr(syntax_chars, (char)cp)) {
            out += '\\';
            out += (char)cp;
            continue;
        }
        switch (cp) {
            case '\t': out += "\\t"; continue;
            case '\n': out += "\\n"; continue;
            case 0x0B: out += "\\v"; continue;
            case '\f': out += "\\f"; continue;
            case '\r': out += "\\r"; continue;
        }
        bool is_other_punct = cp < 0x80 && strchr(other_punctuators, (char)cp);
        bool is_ws = cp == 0x20 || cp == 0xA0 || cp == 0x1680 ||
                     (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 ||
                     cp == 0x202F || cp == 0x205F || cp == 0x3000 || cp == 0xFEFF;
        bool is_surrogate = cp >= 0xD800 && cp <= 0xDFFF;
        if (is_other_punct || is_ws || is_surrogate) {
            if (cp <= 0xFF) hex2(cp);
            else if (cp <= 0xFFFF) unicode_escape(cp);
            else {
                unicode_escape(0xD800 + ((cp - 0x10000) >> 10));
                unicode_escape(0xDC00 + ((cp - 0x10000) & 0x3FF));
            }
            continue;
        }
        // UTF16EncodeCodePoint: append the code point as-is (original UTF-8 bytes).
        out.append(s, i - len, len);
    }
    return out;
}

// "lastIndex is the one own property an instance has" (its own construction
// site's words): a data property whose {writable:true, enumerable:false,
// configurable:false} attributes live in the descriptor map, but whose VALUE
// -- like any other data property carrying an attribute override -- still
// lives in the shape slot; get_own_property reads the slot first and only
// falls to the descriptor's own copy of the value for a property that has
// none. Every exec/test call reads "lastIndex" and (global or sticky) writes
// it back, and both went through the general get_property/set_property
// dispatch: a multi-way type switch before ever reaching the shape-slot
// read/write this always was.
// The realm a match result's arrays and objects belong to, for the fixup_new_*_realm calls that
// give them that realm's prototypes. Every one of those does nothing unless more than one engine
// is alive, but the answer is a walk of all engines with two named-property reads each, and it was
// being worked out for every exec -- a tenth of a regex-heavy run -- only to be thrown away.
static Context* regexp_realm_hint(Object* r) {
    return Engine::multi_engine() ? Engine::find_realm_owning_object(r, "RegExp") : nullptr;
}

// Where a shape keeps "lastIndex" as a plain data slot, or -1 (absent, or an accessor). A shape fixes
// its object's whole set of own names and which of them are accessors, and never changes, so the
// answer is the shape's for good; the last one asked about is remembered because nearly every
// RegExp in a program was built the same way and so shares it. Asking costs a string built from the
// literal and a hash probe, twice, on every exec -- which is what this replaces.
static thread_local Shape* g_last_index_shape = nullptr;
static thread_local int32_t g_last_index_slot = -1;
[[gnu::noinline]] static int32_t last_index_slot_of_slow(Shape* s) {
    static thread_local const bool registered = ShapeCaches::on_forget([] { g_last_index_shape = nullptr; g_last_index_slot = -1; });
    (void)registered;
    int32_t idx = s->find_slot("lastIndex");
    if (idx >= 0 && s->is_accessor_slot("lastIndex")) idx = -1;
    g_last_index_shape = s;
    g_last_index_slot = idx;
    return idx;
}
static inline int32_t last_index_slot_of(Shape* s) {
    if (s == g_last_index_shape) return g_last_index_slot;
    return last_index_slot_of_slow(s);
}

static bool regexp_read_last_index(Object* r, Value& out) {
    if (r->get_type() != Object::ObjectType::RegExp) return false;
    Shape* s = r->get_shape();
    if (!s) return false;
    int32_t idx = last_index_slot_of(s);
    if (idx < 0) return false;
    const Value* slot = r->get_shape_slot_unchecked(static_cast<uint32_t>(idx));
    if (!slot) return false;
    out = *slot;
    return true;
}
// *ok reports the outcome (matching set_property's own bool return) once this
// returns true; false means the general path should handle the write itself
// -- not a genuine RegExp instance's own "lastIndex" (no shape slot for it,
// or one turned into an accessor), neither of which this object's own
// construction ever produces.
static bool regexp_write_last_index(Object* r, double value, bool& ok) {
    if (r->get_type() != Object::ObjectType::RegExp) return false;
    Shape* s = r->get_shape();
    if (!s) return false;
    int32_t idx = last_index_slot_of(s);
    if (idx < 0) return false;
    Value* slot = r->get_shape_slot_unchecked(static_cast<uint32_t>(idx));
    if (!slot) return false;
    // The attribute override -- specifically {writable:false} from a
    // defineProperty after construction -- lives only in the descriptor;
    // the shape slot itself carries no notion of it. And when a descriptor
    // entry exists at all (every RegExp instance's own "lastIndex" has one,
    // for its non-default enumerable/configurable), it carries its own copy
    // of the value too -- get_property_descriptor() (Object.getOwnPropertyDescriptor,
    // propertyIsEnumerable's cousins) reads that copy first, same as
    // set_property_default's own shape+descriptor sync does. Skipping this
    // update is exactly the split-brain that made the shape slot alone the
    // wrong fix the first time around.
    if (PropertyDescriptor* d = r->find_descriptor_override("lastIndex")) {
        if (d->has_writable() && !d->is_writable()) { ok = false; return true; }
        if (d->is_data_descriptor()) {
            // Only a cache that holds a copy of the value (note_descriptor_value_cached) needs the
            // epoch moved, as in the general write path. Moving it for every global exec retired
            // every descriptor-keyed cache in the program each time.
            if (d->value_cached()) { Object::bump_descriptor_epoch(); d->retire_value_cached(); }
            d->set_value(Value(value));
        }
    }
    *slot = Value(value);
    ok = true;
    return true;
}

// Set(rx, "lastIndex", n, true) for a number the builtins computed. A regex
// that has never had its attributes looked at takes the write straight into the
// slot; anything else -- a frozen one, a subclass, an exotic receiver -- goes
// the general way, which also asks the attributes and so writes them out.
static bool regexp_set_last_index(Object* r, double value) {
    bool ok = false;
    if (regexp_write_last_index(r, value, ok)) return ok;
    return r->set_property("lastIndex", Value(value));
}

// RegExpBuiltinExec: the match itself, with lastIndex read and written around
// it. Shared by RegExp.prototype.exec and by the abstract operation below,
// which needs it when a user has replaced exec with something uncallable.
Value regexp_builtin_exec(Context& ctx, Object* r, const std::string& str, const String* cell = nullptr,
                          const std::u16string* precomputed_units = nullptr, const Value* known_last_index = nullptr, bool discard = false) {
    RegExpObject* reo = RegExpObject::from(r);
    if (!reo || !reo->impl()) {
        ctx.throw_type_error("RegExp.prototype.exec called on incompatible receiver");
        return Value();
    }
    const std::shared_ptr<RegExp>& re = reo->impl();

    double li;
    if (known_last_index) {
        li = known_last_index->as_number();      // (a number the caller read from the slot: ToLength runs nothing)
    } else {
        Value lastIndex_val;
        if (!regexp_read_last_index(r, lastIndex_val)) {
            lastIndex_val = r->get_property("lastIndex");
            if (ctx.has_exception()) return Value();
        }
        li = lastIndex_val.to_number();
        if (ctx.has_exception()) return Value();
    }
    if (std::isnan(li) || li < 0) li = 0;
    re->set_last_index(li > static_cast<double>(std::numeric_limits<int>::max())
                           ? std::numeric_limits<int>::max() : static_cast<int>(li));

    // The match result (and its .groups/.indices) must be created in the
    // RegExp instance's OWN realm (RegExpBuiltinExec's own "current realm"),
    // not the ambient caller's -- see RegExp::exec's own doc comment.
    Context* realm_hint = regexp_realm_hint(r);
    Value result = re->exec(str, cell, precomputed_units, realm_hint, discard);
    // A match that ran out of its budget has no answer, and null would read as
    // one. Every engine has some ceiling here and the spec names none, so the
    // choice is only between a wrong answer and an error.
    if (re->last_match_exhausted()) {
        ctx.throw_range_error("Regular expression match exceeded the step limit");
        return Value();
    }

    int new_last = re->get_last_index();
    if (re->get_global() || re->get_sticky()) {
        bool li_ok;
        if (!regexp_write_last_index(r, static_cast<double>(new_last), li_ok)) {
            li_ok = regexp_set_last_index(r, static_cast<double>(new_last));
        }
        if (!li_ok || ctx.has_exception()) {
            if (!ctx.has_exception()) ctx.throw_type_error("Cannot assign to read only property 'lastIndex'");
            return Value();
        }
    }
    return result;
}

// RegExpBuiltinExec's sibling for callers that only need "did it match".
// Same lastIndex ceremony as regexp_builtin_exec above -- read it, hand it to
// the engine, write it back for a global or sticky regexp, and fail the same
// way if the write is refused -- but RegExp::test does the match without
// building the result array, whose index/input/groups properties and their
// descriptors were the whole cost of RegExp.prototype.test. RegExp::test and
// RegExp::exec move last_index_ identically (both gate on global || sticky),
// so the two paths cannot disagree about where the next match starts.
bool regexp_builtin_test(Context& ctx, Object* r, const std::string& str, bool& ok, const String* cell = nullptr,
                         const Value* known_last_index = nullptr) {
    ok = false;
    RegExpObject* reo = RegExpObject::from(r);
    if (!reo || !reo->impl()) {
        ctx.throw_type_error("RegExp.prototype.test called on incompatible receiver");
        return false;
    }
    const std::shared_ptr<RegExp>& re = reo->impl();

    double li;
    if (known_last_index) {
        li = known_last_index->as_number();
    } else {
        Value lastIndex_val;
        if (!regexp_read_last_index(r, lastIndex_val)) {
            lastIndex_val = r->get_property("lastIndex");
            if (ctx.has_exception()) return false;
        }
        li = lastIndex_val.to_number();
        if (ctx.has_exception()) return false;
    }
    if (std::isnan(li) || li < 0) li = 0;
    re->set_last_index(li > static_cast<double>(std::numeric_limits<int>::max())
                           ? std::numeric_limits<int>::max() : static_cast<int>(li));

    bool found = re->test(str, cell);
    if (re->last_match_exhausted()) {
        ctx.throw_range_error("Regular expression match exceeded the step limit");
        return false;
    }

    if (re->get_global() || re->get_sticky()) {
        bool li_ok;
        if (!regexp_write_last_index(r, static_cast<double>(re->get_last_index()), li_ok)) {
            li_ok = regexp_set_last_index(r, static_cast<double>(re->get_last_index()));
        }
        if (!li_ok || ctx.has_exception()) {
            if (!ctx.has_exception()) ctx.throw_type_error("Cannot assign to read only property 'lastIndex'");
            return false;
        }
    }
    ok = true;
    return found;
}

// RegExpExec abstract operation: use a callable "exec" property when present,
// otherwise RegExpBuiltinExec -- replacing RegExp.prototype.exec with a
// non-callable is legal and must not stop a real RegExp from matching.
// An own entry under any of these hides what RegExp.prototype would have
// answered, and the flags getter reads all eight of the flag accessors by
// name -- so an own `global` is enough to make a global pattern behave as a
// non-global one, which the shortcut below would never see.
//
// Shape identity is a sound shortcut for the ten-name scan: shape fixes an
// object's whole set of own property names, so once one instance's shape has
// been walked and found to carry none of the ten, any other instance sharing
// that exact shape -- the overwhelmingly common case, since almost every
// RegExp is built the same way -- carries the same guarantee without walking
// again. Defining any of the ten on a given instance can only ever transition
// it to a different shape, never mutate this one in place, so a shape proven
// clean here stays clean for as long as the process runs; the memo is a
// single slot rather than a small cache because collapsing straight back to
// one shape after a rarer, differently-shaped instance is the common case
// too, not a false miss.
static thread_local Shape* g_regexp_no_override_shape = nullptr;
static bool regexp_has_shortcut_override(Object* r) {
    static thread_local const bool registered = ShapeCaches::on_forget([] { g_regexp_no_override_shape = nullptr; });
    Shape* s = r->get_shape();
    if (s && s == g_regexp_no_override_shape) return false;
    static const char* const kNames[] = {
        "exec", "flags", "hasIndices", "global", "ignoreCase",
        "multiline", "dotAll", "unicode", "unicodeSets", "sticky",
        "\xFF" "Symbol.match", "\xFF" "Symbol.matchAll", "\xFF" "Symbol.replace", "\xFF" "Symbol.search", "\xFF" "Symbol.split", "constructor",
    };
    for (const char* n : kNames) {
        if (r->has_own_property(n)) return true;
    }
    if (s) g_regexp_no_override_shape = s;
    return false;
}

// ToString(Get(rx, "flags")) for a pattern whose flags getter and every flag accessor it calls are still the engine's (the protector, the prototype and
// no own shadowing of any of them): the same string, in the getter's own order, read off the impl without the nine named lookups and eight calls the
// getter makes. False when the receiver is not such a pattern; the caller then reads the property as before.
static bool regexp_fast_flags(Object* r, std::string& out) {
    if (!Object::regexp_proto_protector_intact() || r->get_prototype() != Object::watched_regexp_prototype() || regexp_has_shortcut_override(r)) return false;
    RegExpObject* reo = RegExpObject::from(r);
    if (!reo || !reo->impl()) return false;
    const RegExp& re = *reo->impl();
    out.clear();
    // (Each letter exactly as its getter answers it: hasIndices reads the flags, and a v-mode pattern is not `unicode`.)
    if (re.get_flags().find('d') != std::string::npos) out += 'd';
    if (re.get_global()) out += 'g';
    if (re.get_ignore_case()) out += 'i';
    if (re.get_multiline()) out += 'm';
    if (re.get_dotall()) out += 's';
    if (re.get_unicode() && !re.get_unicode_sets()) out += 'u';
    if (re.get_unicode_sets()) out += 'v';
    if (re.get_sticky()) out += 'y';
    return true;
}

// `obj[Symbol.<name>]` as a String method reads it: for a pattern whose prototype is the engine's, with none of the watched entries shadowed anywhere reachable, the
// method is the one the prototype was armed with (no lookup by name); anything else is read as before. `which`: 0 match, 1 matchAll, 2 replace, 3 search, 4 split.
Value regexp_symbol_method(Object* obj, int which, const std::string& key) {
    if (Object::regexp_proto_protector_intact() && obj->get_prototype() == Object::watched_regexp_prototype() && !regexp_has_shortcut_override(obj)) {
        if (Object* m = Object::watched_regexp_symbol_method(which)) return Value(static_cast<Function*>(static_cast<Object*>(m)));
    }
    return obj->get_property(key);
}

// A match result RegExp::exec built (index, then input, then groups added
// in that order; captures live as elements, never shape-resident) carries
// the same shape regardless of which pattern or subject produced it, so the
// slot indices for "index" and "groups" -- read once per match by every
// global replace/matchAll loop -- are worth remembering instead of hashed
// by name every time. "length" needs no lookup at all here: for a genuine,
// unmodified match array it IS the element count.
// Only trusted for that exact shape on a genuine Array with no descriptor
// of its own -- RegExpExec is user-overridable and can hand back any object
// carrying the right property names, which falls through to the caller's
// own get_property path unchanged.
static bool match_result_fast_fields(Object* m, Value& idx_v, Value& grps_v) {
    static thread_local Shape* memo_shape = nullptr;
    static thread_local uint32_t memo_idx_slot = 0;
    static thread_local uint32_t memo_groups_slot = 0;
    static thread_local const bool registered = ShapeCaches::on_forget([] { memo_shape = nullptr; });
    if (m->get_type() != Object::ObjectType::Array || m->has_any_descriptor_override()) return false;
    Shape* s = m->get_shape();
    if (!s) return false;
    if (s != memo_shape) {
        int32_t idx_slot = s->find_slot("index");
        int32_t groups_slot = s->find_slot("groups");
        if (idx_slot < 0 || groups_slot < 0 ||
            s->is_accessor_slot("index") || s->is_accessor_slot("groups")) {
            return false;
        }
        memo_shape = s;
        memo_idx_slot = static_cast<uint32_t>(idx_slot);
        memo_groups_slot = static_cast<uint32_t>(groups_slot);
    }
    const Value* iv = m->get_shape_slot_unchecked(memo_idx_slot);
    const Value* gv = m->get_shape_slot_unchecked(memo_groups_slot);
    if (!iv || !gv) return false;
    idx_v = *iv;
    grps_v = *gv;
    return true;
}

// `cell` is the subject's own string cell when the caller has one. It matters
// twice over: a cell rebuilt from the bytes copies the whole subject on every
// call, and the decoded units are remembered per cell -- so rebuilding one
// turned a loop of matches over one subject into a fresh decode of that
// subject for every match.
static bool regexp_exec_abstract(Context& ctx, Object* r, const std::string& str, Value& out,
                                 const String* cell = nullptr,
                                 const std::u16string* precomputed_units = nullptr) {
    // Same guard as the two [Symbol.replace] shortcuts above: a real RegExp
    // whose prototype is still the one the engine installed, with none of
    // exec/flags/the flag accessors shadowed anywhere reachable, has "exec"
    // resolve to exactly the built-in below -- reachable here without ever
    // reading the property. This call runs once per MATCH (every global
    // replace/match/matchAll loop calls it in a while loop), so the lookup it
    // replaces -- a prototype-chain walk ending in RegExp.prototype's own
    // dictionary, which holds far more than four entries -- was the hottest
    // one left in a global replace.
    if (Object::regexp_proto_protector_intact() &&
        r->get_prototype() == Object::watched_regexp_prototype() &&
        !regexp_has_shortcut_override(r)) {
        if (RegExpObject* reo = RegExpObject::from(r); reo && reo->impl()) {
            out = regexp_builtin_exec(ctx, r, str, cell, precomputed_units);
            if (ctx.has_exception()) return false;
            return true;
        }
    }
    Value exec_fn = r->get_property("exec");
    if (ctx.has_exception()) return false;
    if (!exec_fn.is_function()) {
        if (!RegExpObject::from(r)) {
            ctx.throw_type_error("RegExpExec requires a RegExp or an object with a callable exec");
            return false;
        }
        out = regexp_builtin_exec(ctx, r, str, cell, precomputed_units);
        if (ctx.has_exception()) return false;
        return true;
    }
    out = exec_fn.as_function()->call(
        ctx, {cell ? Value(const_cast<String*>(cell)) : Value(str)}, Value(r));
    if (ctx.has_exception()) return false;
    if (!out.is_null() && !out.is_object() && !out.is_function()) {
        ctx.throw_type_error("RegExpExec: exec must return Object or null");
        return false;
    }
    return true;
}

// A piece split_all found, as a string value: its text, or the subject's bytes it names (ASCII: one shared cell for one character, a copy for a
// short piece, a slice of the subject's own cell for a long one).
static Value split_piece_value(const RegExp::SplitPiece& piece, const std::string& subject, const String* cell) {
    if (piece.undefined) return Value();
    if (!piece.ranged) return Value(piece.text);
    const size_t n = piece.len;
    if (n == 0) return Value(String::make_flat_known(std::string(), 0, true));
    if (n == 1)
        if (String* one = String::single_char(static_cast<unsigned char>(subject[piece.from]))) return Value(one);
    if (n <= 256 || !cell) {
        if (String* flat = String::make_flat_ascii(subject.data() + piece.from, n)) return Value(flat);
        return Value(String::make_flat_known(subject.substr(piece.from, n), n, true));
    }
    return Value(String::make_slice(const_cast<String*>(cell), piece.from, n));
}

bool regexp_call_intrinsic(Context& ctx, Object* rx, const String* subject, bool test_only, Value& out, bool discard) {
    if (!rx || !subject || rx->get_type() != Object::ObjectType::RegExp) return false;
    // ToLength(lastIndex) of a number runs nothing; any other value is the general path's.
    Value li;
    if (!regexp_read_last_index(rx, li) || !li.is_number()) return false;
    // test calls this.exec: the engine's own only for an ordinary pattern.
    if (test_only && !(Object::regexp_proto_protector_intact() && rx->get_prototype() == Object::watched_regexp_prototype() &&
                       !regexp_has_shortcut_override(rx)))
        return false;
    static const std::string kNoBytes;
    Context* const prev_context = Object::current_context_;
    Object::current_context_ = &ctx;
    if (test_only) {
        bool ok = false;
        const bool found = regexp_builtin_test(ctx, rx, kNoBytes, ok, subject, &li);
        out = ok ? Value(found) : Value();
    } else {
        out = regexp_builtin_exec(ctx, rx, kNoBytes, subject, nullptr, &li, discard);
    }
    Object::current_context_ = prev_context;
    return true;
}

// RegExp.prototype[Symbol.replace] for an ordinary pattern and a replacement string with no $ in it: the two
// shortcuts that cut the result from the matches without building a match object for each. True with `out` set
// when one applied; false when the caller takes the general path, or when an exception is pending (the caller
// checks). String.prototype.replace comes here directly for such a pattern: GetMethod(rx, @@replace) is then the
// engine's own function, and its ToString of the subject and of the replacement run nothing for string values,
// so calling it would only add the call.
bool regexp_literal_replace(Context& ctx, Object* this_obj, const std::string& subj, const String* subject_cell,
                            const std::string& replace_str, Value& out, bool discard) {
    if (replace_str.find('$') != std::string::npos) return false;
    // Everything below reads the match back out of an object it just built, one per match, with index/input/groups and their descriptors -- and for
    // a literal replacement none of it is observable. Taking the shortcut needs the whole shape to be ordinary, so the conditions are listed rather
    // than the exceptions ruled out: a real RegExp whose prototype is still the one the engine installed, with exec and flags still on it and no own
    // copy of either, not sticky, and a replacement string with no $ substitution in it.
    if (!Object::regexp_proto_protector_intact() || this_obj->get_prototype() != Object::watched_regexp_prototype() ||
        regexp_has_shortcut_override(this_obj))
        return false;
    RegExpObject* reo = RegExpObject::from(this_obj);
    if (!reo || !reo->impl() || reo->impl()->get_sticky()) return false;
    RegExp& impl = *reo->impl();
    const bool global = impl.get_global();
    if (global) {
        // Step 12 either way: the general path's own exec writes it back to zero when it finally fails to match.
        bool li_ok = regexp_set_last_index(this_obj, 0.0);
        if (ctx.has_exception()) return false;
        if (!li_ok) {
            ctx.throw_type_error("Cannot assign to read only property 'lastIndex' of regexp");
            return false;
        }
    } else {
        // The same for a pattern that is not global: one match from the start, the text before and after it around the replacement, with no match
        // object made and the subject not decoded a second time. Its exec reads lastIndex (ToLength), which only a number answers without running anything.
        Value li;
        if (!regexp_read_last_index(this_obj, li) || !li.is_number()) return false;
    }
    std::string replaced;
    size_t units = SIZE_MAX;
    bool no_match = false;
    if (!impl.replace_all_literal(subj, replace_str, replaced, subject_cell, &units, !global, subject_cell ? &no_match : nullptr, discard)) return false;
    if (!global && impl.last_match_exhausted()) { ctx.throw_range_error("Regular expression match exceeded the step limit"); return false; }
    // Nothing matched: the result is the subject's text, which the subject's own cell already is.
    if (discard) { out = Value(); return true; }
    if (no_match) { out = Value(const_cast<String*>(subject_cell)); return true; }
    // (The result knows its length: `s.replace(re, '').length` does not walk it again.)
    const bool ascii = units == replaced.size();   // (every byte one unit: none of them past 0x7F)
    out = Value(String::make_flat_known(std::move(replaced), units, ascii));
    return true;
}

void register_regexp_builtins(Context& ctx) {
    // A native accessor throws using ITS OWN realm (10.2.1 [[Call]]: calleeContext.Realm
    // = F.[[Realm]]), which can differ from both the caller's and the receiver's realm --
    // see e.g. RegExp/prototype/dotAll/cross-realm.js. Captured once here, at registration
    // time, and threaded into the flag getters below via Context::throw_type_error_as.
    Context* home_ctx = &ctx;
    auto regexp_prototype = ObjectFactory::create_object();

    // Annex B.2.4.1 RegExp.prototype.compile: re-initialises the receiver in place.
    auto compile_fn = ObjectFactory::create_native_function("compile",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* this_obj = receiver.as_object_or_null();
            RegExpObject* ro = RegExpObject::from(this_obj);
            if (!ro || !ro->impl()) {
                ctx.throw_type_error("RegExp.prototype.compile called on incompatible receiver");
                return Value();
            }
            const std::shared_ptr<RegExp>& re = ro->impl();
            // Only an instance the current realm's own %RegExp% made may be recompiled (not a subclass's, not
            // another realm's).
            if (!re->legacy_features() || re->realm_id() != static_cast<uint16_t>(current_realm().id())) {
                ctx.throw_type_error("RegExp.prototype.compile called on an incompatible RegExp");
                return Value();
            }
            const Value pattern = args.size() > 0 ? args[0] : Value();
            const Value flags = args.size() > 1 ? args[1] : Value();
            std::string pattern_text, flags_text;
            if (RegExpObject* other = (pattern.is_object() ? RegExpObject::from(pattern.as_object()) : nullptr)) {
                if (!flags.is_undefined()) {
                    ctx.throw_type_error("Cannot supply flags when constructing one RegExp from another");
                    return Value();
                }
                pattern_text = other->impl()->get_source();
                flags_text = other->impl()->get_flags();
            } else {
                if (!pattern.is_undefined() && !pattern.to_string_checked(ctx, pattern_text)) return Value();
                if (!flags.is_undefined() && !flags.to_string_checked(ctx, flags_text)) return Value();
            }
            try {
                re->compile(pattern_text, flags_text);
            } catch (const std::exception& e) {
                ctx.throw_syntax_error(e.what());
                return Value();
            }
            // Set(O, "lastIndex", 0, true): a lastIndex that cannot be written is a TypeError.
            if (!regexp_set_last_index(this_obj, 0.0)) {
                if (!ctx.has_exception()) ctx.throw_type_error("Cannot assign to read only property 'lastIndex'");
                return Value();
            }
            return Value(this_obj);
        }, 2);
    regexp_prototype->set_property("compile", Value(compile_fn.release()), PropertyAttributes::BuiltinFunction);

    Object* regexp_proto_ptr = regexp_prototype.get();

    // The constructor itself, for the one test a lambda built before it exists cannot make directly: whether
    // NewTarget is %RegExp% (RegExpAlloc's [[LegacyFeaturesEnabled]]).
    auto regexp_constructor_slot = std::make_shared<Function*>(nullptr);
    auto regexp_constructor = ObjectFactory::create_native_constructor_with_new_target("RegExp",
        [regexp_constructor_slot](Context& ctx, std::span<const Value> args, Value receiver, bool is_construct, Value new_target) -> Value {
            (void)is_construct;
            // ES6: Check IsRegExp(pattern) via Symbol.match
            bool pattern_is_regexp = false;
            std::string pattern = "";
            std::string flags = "";
            if (args.size() > 1 && !args[1].is_undefined()) {
                if (args[1].is_object() || args[1].is_function()) {
                    Object* fo = args[1].is_object() ? args[1].as_object() : static_cast<Object*>(args[1].as_function());
                    Value ts = fo->get_property("toString");
                    if (ctx.has_exception()) return Value();
                    bool ts_ok = false;
                    if (ts.is_function()) {
                        Value r = ts.as_function()->call(ctx, {}, args[1]);
                        if (ctx.has_exception()) return Value();
                        if (!r.is_object() && !r.is_function()) { flags = r.to_string(); ts_ok = true; }
                    }
                    if (!ts_ok) {
                        Value vof = fo->get_property("valueOf");
                        if (ctx.has_exception()) return Value();
                        if (vof.is_function()) {
                            Value r2 = vof.as_function()->call(ctx, {}, args[1]);
                            if (ctx.has_exception()) return Value();
                            if (!r2.is_object() && !r2.is_function()) flags = r2.to_string();
                        }
                    }
                } else {
                    flags = args[1].to_string();
                }
            }

            if (!args.empty() && (args[0].is_object() || args[0].is_function())) {
                Object* pat_obj = args[0].is_object() ? args[0].as_object() : args[0].as_function();
                // IsRegExp: check Symbol.match (fires get trap on Proxy)
                Value sym_match = pat_obj->get_property(Symbol::MATCH);
                if (!sym_match.is_undefined()) {
                    pattern_is_regexp = sym_match.to_boolean();
                } else {
                    // Fallback: the object's own internal slot.
                    pattern_is_regexp = RegExpObject::from(pat_obj) != nullptr;
                }

                if (pattern_is_regexp) {
                    // Get constructor to check if it matches current RegExp
                    Value ctor = pat_obj->get_property("constructor");  // fires get("constructor") on Proxy
                    Value current_regexp = ctx.get_binding("RegExp");
                    bool ctor_matches = false;
                    if (ctor.is_function() && current_regexp.is_function()) {
                        ctor_matches = (ctor.as_function() == current_regexp.as_function());
                    }
                    bool flags_undefined = (args.size() < 2 || args[1].is_undefined());
                    if (ctor_matches && flags_undefined) {
                        // Same constructor and no flags override: return pattern as-is
                        return args[0];
                    }
                    // Different constructor or flags provided: get source and flags
                    Value src = pat_obj->get_property("source");  // fires get("source") on Proxy
                    if (ctx.has_exception()) return Value();
                    pattern = src.is_undefined() ? "" : src.to_string();
                    if (flags_undefined) {
                        Value fl = pat_obj->get_property("flags");  // fires get("flags") on Proxy
                        if (ctx.has_exception()) return Value();
                        flags = fl.is_undefined() ? "" : fl.to_string();
                    }
                } else {
                    // Non-IsRegExp object: ToPrimitive(obj, "string") -- toString then valueOf
                    Value ts = pat_obj->get_property("toString");
                    if (ctx.has_exception()) return Value();
                    bool ts_ok = false;
                    if (ts.is_function()) {
                        Value r = ts.as_function()->call(ctx, {}, args[0]);
                        if (ctx.has_exception()) return Value();
                        if (!r.is_object() && !r.is_function()) { pattern = r.to_string(); ts_ok = true; }
                    }
                    if (!ts_ok) {
                        Value vof = pat_obj->get_property("valueOf");
                        if (ctx.has_exception()) return Value();
                        if (vof.is_function()) {
                            Value r2 = vof.as_function()->call(ctx, {}, args[0]);
                            if (ctx.has_exception()) return Value();
                            if (!r2.is_object() && !r2.is_function()) pattern = r2.to_string();
                        }
                    }
                }
            } else if (!args.empty() && !args[0].is_undefined()) {
                pattern = args[0].to_string();
            }

            if (flags.find('u') != std::string::npos && flags.find('v') != std::string::npos) {
                ctx.throw_syntax_error("Regex flags 'u' and 'v' are mutually exclusive");
                return Value();
            }

            try {
                // ObjectType::RegExp so toString's internal-slot tag and String.prototype's
                // is_native_regexp checks (match/replace/split) see this the same as regex literals.
                auto regexp_impl = std::make_shared<RegExp>(pattern, flags);
                regexp_impl->set_legacy_features(
                    new_target.is_undefined() ||
                    (new_target.is_function() && new_target.as_function() == *regexp_constructor_slot));
                // Every flag used to be copied onto the object under a [[name]]
                // key; the prototype accessors read them off the impl instead,
                // so lastIndex is the one own property an instance has.
                auto regex_obj = std::make_unique<RegExpObject>(regexp_impl);
                regex_obj->init_regexp_last_index(Value(static_cast<double>(regexp_impl->get_last_index())));
                
                Object* regex_raw = regex_obj.release();
                if (!new_target.is_undefined()) {
                    Object* nt_obj = new_target.is_function()
                        ? static_cast<Object*>(new_target.as_function())
                        : new_target.is_object() ? new_target.as_object() : nullptr;
                    if (nt_obj) {
                        Value nt_proto = nt_obj->get_property("prototype");
                        if (nt_proto.is_object()) regex_raw->initialize_prototype(nt_proto.as_object());
                    }
                } else {
                    Value regexp_ctor = ctx.get_binding("RegExp");
                    if (regexp_ctor.is_function()) {
                        Value proto = regexp_ctor.as_function()->get_property("prototype");
                        if (proto.is_object()) regex_raw->initialize_prototype(proto.as_object());
                    }
                }
                return Value(regex_raw);

            } catch (const std::exception& e) {
                ctx.throw_syntax_error(std::string(e.what()));
                return Value();
            }
        });

    // ES6: RegExp.prototype.toString is generic - works on any object with source/flags
    auto regexp_toString = ObjectFactory::create_native_function("toString",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            (void)args;
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) {
                ctx.throw_type_error("RegExp.prototype.toString called on incompatible receiver");
                return Value();
            }
            Value source_val = this_obj->get_property("source");
            Value flags_val = this_obj->get_property("flags");
            std::string source = source_val.is_undefined() ? "(?:)" : source_val.to_string();
            std::string flags = flags_val.is_undefined() ? "" : flags_val.to_string();
            return Value("/" + source + "/" + flags);
        }, 0);
    regexp_prototype->set_property("toString", Value(regexp_toString.release()), PropertyAttributes::BuiltinFunction);

    PropertyDescriptor regexp_constructor_desc(Value(regexp_constructor.get()),
        PropertyAttributes::BuiltinFunction);
    regexp_prototype->set_property_descriptor("constructor", regexp_constructor_desc);

    // ES2015+: flag properties are ACCESSOR getters on RegExp.prototype (not own data on instances). Each getter throws TypeError for non-RegExp this (including RegExp.prototype itself), else reads flag from [[name]] internal slot on the instance.
    {
        using FlagReader = bool (*)(const RegExp&);
        auto make_flag_getter = [regexp_proto_ptr, home_ctx](const char* getter_name, FlagReader read) {
            return ObjectFactory::create_native_function(getter_name,
                [regexp_proto_ptr, home_ctx, read](Context& ctx, std::span<const Value>, Value receiver) -> Value {
                    Object* self = receiver.as_object_or_null();
                    if (!self) { ctx.throw_type_error_as(*home_ctx, "RegExp flag getter requires a RegExp"); return Value(); }
                    if (self == regexp_proto_ptr) return Value(); // spec: return undefined for RegExp.prototype
                    RegExpObject* re = RegExpObject::from(self);
                    if (!re || !re->impl()) { ctx.throw_type_error_as(*home_ctx, "RegExp flag getter requires a RegExp"); return Value(); }
                    return Value(read(*re->impl()));
                }, 0);
        };
        auto make_flag_desc = [](std::unique_ptr<Function> getter_fn) {
            PropertyDescriptor d;
            d.set_getter(getter_fn.release());
            d.set_enumerable(false);
            d.set_configurable(true);
            return d;
        };
        regexp_prototype->set_property_descriptor("hasIndices", make_flag_desc(make_flag_getter("get hasIndices", [](const RegExp& r){ return r.get_flags().find('d') != std::string::npos; })));
        regexp_prototype->set_property_descriptor("global",     make_flag_desc(make_flag_getter("get global",     [](const RegExp& r){ return r.get_global(); })));
        regexp_prototype->set_property_descriptor("ignoreCase", make_flag_desc(make_flag_getter("get ignoreCase", [](const RegExp& r){ return r.get_ignore_case(); })));
        regexp_prototype->set_property_descriptor("multiline",  make_flag_desc(make_flag_getter("get multiline",  [](const RegExp& r){ return r.get_multiline(); })));
        regexp_prototype->set_property_descriptor("dotAll",     make_flag_desc(make_flag_getter("get dotAll",     [](const RegExp& r){ return r.get_dotall(); })));
        regexp_prototype->set_property_descriptor("unicode",    make_flag_desc(make_flag_getter("get unicode",    [](const RegExp& r){ return r.get_unicode() && !r.get_unicode_sets(); })));
        regexp_prototype->set_property_descriptor("sticky",     make_flag_desc(make_flag_getter("get sticky",     [](const RegExp& r){ return r.get_sticky(); })));
        // source accessor: empty pattern renders as "(?:)" and slashes in pattern are escaped.
        regexp_prototype->set_property_descriptor("source", make_flag_desc(
            ObjectFactory::create_native_function("get source",
                [regexp_proto_ptr, home_ctx](Context& ctx, std::span<const Value>, Value receiver) -> Value {
                    Object* self = receiver.as_object_or_null();
                    if (!self) { ctx.throw_type_error_as(*home_ctx, "get source requires a RegExp"); return Value(); }
                    if (self == regexp_proto_ptr) return Value(std::string("(?:)")); // spec: return "(?:)" for RegExp.prototype
                    RegExpObject* sre = RegExpObject::from(self);
                    if (!sre || !sre->impl()) { ctx.throw_type_error_as(*home_ctx, "get source requires a RegExp"); return Value(); }
                    std::string s = sre->impl()->get_source();
                    if (s.empty()) return Value(std::string("(?:)"));
                    // EscapeRegExpPattern: escape '/' and line terminators so the result
                    // round-trips through a regex literal.
                    std::string escaped;
                    bool in_class = false;   // (a '/' between '[' and ']' ends no literal: it stays as it is)
                    for (size_t i = 0; i < s.size(); i++) {
                        if (s[i] == '\\' && i + 1 < s.size() && s[i+1] != '\n' && s[i+1] != '\r' && static_cast<unsigned char>(s[i+1]) != 0xE2) {
                            escaped += s[i]; escaped += s[++i]; continue;
                        }
                        if (s[i] == '[') in_class = true;
                        else if (s[i] == ']') in_class = false;
                        if (s[i] == '/' && !in_class) { escaped += "\\/"; continue; }
                        if (s[i] == '\n') { escaped += "\\n"; continue; }
                        if (s[i] == '\r') { escaped += "\\r"; continue; }
                        if ((unsigned char)s[i] == 0xE2 && i + 2 < s.size() &&
                            (unsigned char)s[i+1] == 0x80 &&
                            ((unsigned char)s[i+2] == 0xA8 || (unsigned char)s[i+2] == 0xA9)) {
                            escaped += ((unsigned char)s[i+2] == 0xA8) ? "\\u2028" : "\\u2029";
                            i += 2;
                            continue;
                        }
                        escaped += s[i];
                    }
                    return Value(escaped);
                }, 0)));
    }

    // ES2022: RegExp.prototype.flags accessor (reads flag props via get_property for Proxy support)
    {
        auto flags_getter_fn = ObjectFactory::create_native_function("get flags",
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                (void)args;
                Value raw_this_fl = receiver;
                if (!raw_this_fl.is_object() && !raw_this_fl.is_function()) {
                    ctx.throw_type_error("RegExp.prototype.flags getter called on non-object");
                    return Value();
                }
                Object* this_obj = receiver.as_object_or_null();
                if (!this_obj) {
                    ctx.throw_type_error("RegExp.prototype.flags getter called on incompatible receiver");
                    return Value();
                }
                // Check flags in ES2022 canonical order: d, g, i, m, s, u, v, y. Each flag is an accessor on the prototype that throws TypeError for non-regex `this` -- propagate that if any getter throws.
                std::string result;
                auto add_flag = [&](const char* prop, char ch) -> bool {
                    Value v = this_obj->get_property(prop);
                    if (ctx.has_exception()) return false;
                    if (v.to_boolean()) result += ch;
                    return !ctx.has_exception();
                };
                if (!add_flag("hasIndices", 'd')) return Value();
                if (!add_flag("global",     'g')) return Value();
                if (!add_flag("ignoreCase", 'i')) return Value();
                if (!add_flag("multiline",  'm')) return Value();
                if (!add_flag("dotAll",     's')) return Value();
                if (!add_flag("unicode",    'u')) return Value();
                if (!add_flag("unicodeSets",'v')) return Value();
                if (!add_flag("sticky",     'y')) return Value();
                return Value(result);
            });
        PropertyDescriptor flags_desc;
        flags_desc.set_getter(flags_getter_fn.release());
        flags_desc.set_enumerable(false);
        flags_desc.set_configurable(true);
        regexp_prototype->set_property_descriptor("flags", flags_desc);
    }

    // ES2024: RegExp.prototype.unicodeSets accessor (regexp-v-flag)
    {
        auto unicode_sets_getter_fn = ObjectFactory::create_native_function("get unicodeSets",
            [regexp_proto_ptr, home_ctx](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                (void)args;
                Object* this_obj = receiver.as_object_or_null();
                if (!this_obj) {
                    ctx.throw_type_error_as(*home_ctx, "RegExp.prototype.unicodeSets getter called on incompatible receiver");
                    return Value();
                }
                if (this_obj == regexp_proto_ptr) return Value();
                RegExpObject* ure = RegExpObject::from(this_obj);
                if (!ure || !ure->impl()) {
                    ctx.throw_type_error_as(*home_ctx, "RegExp.prototype.unicodeSets getter called on incompatible receiver");
                    return Value();
                }
                return Value(ure->impl()->get_unicode_sets());
            });
        PropertyDescriptor unicode_sets_desc;
        unicode_sets_desc.set_getter(unicode_sets_getter_fn.release());
        unicode_sets_desc.set_enumerable(false);
        unicode_sets_desc.set_configurable(true);
        regexp_prototype->set_property_descriptor("unicodeSets", unicode_sets_desc);
    }

    // RegExp.prototype.exec - delegates to the instance's [[exec]] internal slot
    auto regexp_exec_proto_fn = ObjectFactory::create_native_function("exec",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* this_obj = receiver.as_object_or_null();
            if (!RegExpObject::from(this_obj)) {
                ctx.throw_type_error("RegExp.prototype.exec called on incompatible receiver");
                return Value();
            }
            // ToString(string): spec treats no-arg as exec("undefined"), not early null.
            Value arg0 = args.empty() ? Value() : args[0];
            std::string owned;
            // Borrowed when the subject is already a string: a global regex is
            // driven one exec per match, and copying the subject per call costs
            // its whole length every time.
            const String* cell = arg0.is_string() ? arg0.as_string() : nullptr;
            if (arg0.is_symbol()) {
                ctx.throw_type_error("Cannot convert Symbol to string");
                return Value();
            } else if (arg0.is_object() || arg0.is_function()) {
                // ToPrimitive(arg, "string"): go through JS-level toString/valueOf.
                owned = arg0.to_property_key();
                if (ctx.has_exception()) return Value();
            } else if (!cell) {
                owned = arg0.to_string();
            }
            // Not cell->str(): the bytes are only needed when there is no
            // cell to read the subject from, and asking a slice for them
            // flattens it -- the copy the cell is here to avoid.
            static const std::string kNoBytes;
            return regexp_builtin_exec(ctx, this_obj, cell ? kNoBytes : owned, cell);
        }, 1);
    // Kept for identity only, never dereferenced: RegExp.prototype.exec is
    // reachable from the prototype for as long as this realm lives, and test
    // below needs to tell "still the built-in" from "user replaced it".
    regexp_exec_proto_fn->set_intrinsic(kRegExpExecIntrinsic);
    Function* builtin_regexp_exec = regexp_exec_proto_fn.get();
    regexp_prototype->set_property("exec", Value(regexp_exec_proto_fn.release()), PropertyAttributes::BuiltinFunction);

    // ES6: RegExp.prototype.test - generic function that calls this.exec
    auto regexp_test_fn = ObjectFactory::create_native_function("test",
        [builtin_regexp_exec](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Object* this_obj = receiver.as_object_or_null();
            if (!RegExpObject::from(this_obj)) {
                ctx.throw_type_error("RegExp.prototype.test called on incompatible receiver");
                return Value();
            }
            Value arg0_t = args.empty() ? Value() : args[0];
            std::string owned_t;
            const String* cell_t = arg0_t.is_string() ? arg0_t.as_string() : nullptr;
            if (arg0_t.is_symbol()) {
                ctx.throw_type_error("Cannot convert Symbol to string");
                return Value();
            }
            if (arg0_t.is_object() || arg0_t.is_function()) { owned_t = arg0_t.to_property_key(); if (ctx.has_exception()) return Value(); }
            else if (!cell_t) { owned_t = arg0_t.to_string(); }
            // A real RegExp whose prototype is the engine's, with none of exec/flags/the flag accessors shadowed anywhere reachable, finds the built-in exec:
            // the property is not read (a prototype-chain walk by name, once per call).
            const bool pristine = Object::regexp_proto_protector_intact() && this_obj->get_prototype() == Object::watched_regexp_prototype() &&
                                  !regexp_has_shortcut_override(this_obj);
            Value exec_fn = pristine ? Value(static_cast<Function*>(builtin_regexp_exec)) : this_obj->get_property("exec");
            // Whitelist: a real RegExp still carrying the built-in exec. A
            // replaced exec has to be CALLED, and its result is observable, so
            // everything else keeps the path it always had.
            if (exec_fn.is_function() && exec_fn.as_function() == builtin_regexp_exec) {
                bool ok = false;
                // Not cell_t->str(): the bytes are only needed when there is no
                // cell to read the subject from, and asking a slice for them
                // flattens it -- the copy the cell is here to avoid.
                static const std::string kNoBytes;
                bool found = regexp_builtin_test(ctx, this_obj,
                                                 cell_t ? kNoBytes : owned_t, ok, cell_t);
                if (!ok) return Value();
                return Value(found);
            }
            // A replaced exec is CALLED with the subject, so this path does
            // need the bytes.
            const std::string& str = cell_t ? cell_t->str() : owned_t;
            // Everything else goes through RegExpExec, which calls a replaced
            // exec and otherwise falls back to RegExpBuiltinExec -- returning
            // false for a non-callable exec skipped the match entirely.
            Value result;
            if (!regexp_exec_abstract(ctx, this_obj, str, result, cell_t)) return Value();
            return Value(!result.is_null() && !result.is_undefined());
        }, 1);
    regexp_test_fn->set_intrinsic(kRegExpTestIntrinsic);
    regexp_prototype->set_property("test", Value(regexp_test_fn.release()), PropertyAttributes::BuiltinFunction);

    // ES6: RegExp.prototype[Symbol.match/replace/search/split]
    auto regexp_sym_match = ObjectFactory::create_native_function("[Symbol.match]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Value raw_this_m = receiver;
            if (!raw_this_m.is_object() && !raw_this_m.is_function()) {
                ctx.throw_type_error("RegExp.prototype[Symbol.match] called on non-object");
                return Value();
            }
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) { ctx.throw_type_error("RegExp.prototype[Symbol.match] requires an object this value"); return Value(); }
            Value arg0_m = args.empty() ? Value() : args[0];
            // Borrowed so the matching below runs against the subject's own
            // cell rather than a copy rebuilt from its bytes.
            const String* subject_cell = arg0_m.is_string() ? arg0_m.as_string() : nullptr;
            std::string str;
            if (arg0_m.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
            else if (arg0_m.is_object() || arg0_m.is_function()) { str = arg0_m.to_property_key(); if (ctx.has_exception()) return Value(); }
            else if (!subject_cell) { str = arg0_m.to_string(); }
            // Not copied while the subject is a cell: a match against it reads the cell, and the
            // copy cost the subject's whole length on every call (a lexer that matches the rest of
            // its input against a dozen patterns for each token paid it ~10 times a token).
            static const std::string kNoBytes;
            auto subject_bytes = [&]() -> const std::string& {
                if (subject_cell && str.empty()) str = subject_cell->str();
                return str;
            };
            const std::string& match_str = subject_cell ? kNoBytes : str;
            // An ordinary global pattern: the matches are the pattern's own, and nothing in between can be observed (no exec to replace, no flags to read).
            if (Object::regexp_proto_protector_intact() && this_obj->get_prototype() == Object::watched_regexp_prototype() && !regexp_has_shortcut_override(this_obj)) {
                if (RegExpObject* reo = RegExpObject::from(this_obj); reo && reo->impl() && reo->impl()->get_global() && !reo->impl()->get_sticky()) {
                    bool li_ok = regexp_set_last_index(this_obj, 0.0);
                    if (ctx.has_exception()) return Value();
                    if (!li_ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
                    std::vector<std::string> texts;
                    if (reo->impl()->match_all_texts(subject_bytes(), texts)) {
                        if (texts.empty()) return Value::null();
                        auto fast_array = ObjectFactory::create_array();
                        Engine::fixup_new_array_realm(fast_array.get(), regexp_realm_hint(this_obj));
                        uint32_t n = 0;
                        // Appended to room made up front, and a one-character match is the shared cell: set_element
                        // looked "length" up by name for every match (a line counter matching /\n/g over a prefix of
                        // its text made a string and a lookup per newline).
                        fast_array->reserve_elements(static_cast<uint32_t>(texts.size()));
                        for (const std::string& t : texts) {
                            const Value v = t.size() == 1 && static_cast<unsigned char>(t[0]) < 0x80
                                ? Value(String::single_char(static_cast<unsigned char>(t[0]))) : Value(t);
                            if (!fast_array->store_dense_element(n, v)) fast_array->set_element(n, v);
                            n++;
                        }
                        fast_array->set_length(n);
                        return Value(fast_array.release());
                    }
                }
            }
            // Spec step 4: Let flags = ToString(Get(rx, "flags"))
            std::string flags_str;
            const bool fast_flags = regexp_fast_flags(this_obj, flags_str);
            Value flags_v = fast_flags ? Value() : this_obj->get_property("flags");
            if (ctx.has_exception()) return Value();
            if (fast_flags) {
            } else if (flags_v.is_object() || flags_v.is_function()) {
                // ToPrimitive(flags, "string")
                Object* fobj = flags_v.is_object() ? flags_v.as_object() : static_cast<Object*>(flags_v.as_function());
                Value tp = fobj->get_property(Symbol::TO_PRIMITIVE);
                if (ctx.has_exception()) return Value();
                if (tp.is_function()) {
                    Value r = tp.as_function()->call(ctx, {Value(std::string("string"))}, flags_v);
                    if (ctx.has_exception()) return Value();
                    flags_str = r.is_object() ? "" : r.to_string();
                } else {
                    Value ts = fobj->get_property("toString");
                    if (ctx.has_exception()) return Value();
                    if (ts.is_function()) {
                        Value r = ts.as_function()->call(ctx, {}, flags_v);
                        if (ctx.has_exception()) return Value();
                        flags_str = r.is_object() ? "" : r.to_string();
                    } else {
                        flags_str = flags_v.to_string();
                    }
                }
            } else {
                flags_str = flags_v.to_string();
            }
            if (ctx.has_exception()) return Value();
            bool is_global = flags_str.find('g') != std::string::npos;
            bool full_unicode_m = flags_str.find('u') != std::string::npos || flags_str.find('v') != std::string::npos;
            if (!is_global) {
                // Non-global: RegExpExec once
                Value res;
                if (!regexp_exec_abstract(ctx, this_obj, match_str, res, subject_cell)) return Value();
                return res;
            }
            // Global: Set(rx, "lastIndex", 0, true) -- strict
            {
                bool ok = regexp_set_last_index(this_obj, 0.0);
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
            }
            auto result_array = ObjectFactory::create_array();
            Engine::fixup_new_array_realm(result_array.get(), regexp_realm_hint(this_obj));
            size_t match_count = 0;
            while (true) {
                Value match;
                if (!regexp_exec_abstract(ctx, this_obj, match_str, match, subject_cell)) return Value();
                if (match.is_null() || match.is_undefined()) break;
                Object* m_obj = match.is_function() ? static_cast<Object*>(match.as_function()) : match.as_object();
                Value matched_v = m_obj->get_element(0);
                if (ctx.has_exception()) return Value();
                std::string matched_str;
                if (matched_v.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                else if (matched_v.is_object() || matched_v.is_function()) { matched_str = matched_v.to_property_key(); if (ctx.has_exception()) return Value(); }
                else { matched_str = matched_v.to_string(); if (ctx.has_exception()) return Value(); }
                result_array->set_element(match_count++, Value(matched_str));
                if (matched_str.empty()) {
                    // Per spec step 5.g.iv.5: thisIndex = ToLength(Get(rx, "lastIndex")).
                    // Must call Get/ToLength for coercion side effects (e.g. coerce-lastindex tests).
                    Value li_v = this_obj->get_property("lastIndex");
                    if (ctx.has_exception()) return Value();
                    li_v.to_number(); // invoke ToLength coercion; throw propagates via ctx
                    if (ctx.has_exception()) return Value();
                    // Use match result index as AdvanceStringIndex base to avoid
                    // double-advance when built-in exec already updated lastIndex.
                    Value idx_v = m_obj->get_property("index");
                    if (ctx.has_exception()) return Value();
                    double idx_d = idx_v.to_number();
                    if (ctx.has_exception()) return Value();
                    if (std::isnan(idx_d) || idx_d < 0) idx_d = 0;
                    size_t match_pos = static_cast<size_t>(idx_d);
                    size_t nextIdx = match_pos + 1;
                    if (full_unicode_m) {
                        std::u16string s16 = wtf8_to_utf16(subject_bytes());
                        if (match_pos < s16.size() && s16[match_pos] >= 0xD800 && s16[match_pos] <= 0xDBFF)
                            nextIdx = match_pos + 2;
                    }
                    bool ok = regexp_set_last_index(this_obj, static_cast<double>(nextIdx));
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
                }
            }
            if (match_count == 0) return Value::null();
            result_array->set_length(static_cast<uint32_t>(match_count));
            return Value(result_array.release());
        }, 1);
    regexp_prototype->set_property(Symbol::MATCH, Value(regexp_sym_match.release()), PropertyAttributes::BuiltinFunction);

    auto regexp_sym_replace = ObjectFactory::create_native_function("[Symbol.replace]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Value raw_this_r = receiver;
            if (!raw_this_r.is_object() && !raw_this_r.is_function()) {
                ctx.throw_type_error("RegExp.prototype[Symbol.replace] called on non-object");
                return Value();
            }
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) { ctx.throw_type_error("RegExp.prototype[Symbol.replace] requires an object this value"); return Value(); }
            // Step 3: ToString(string)
            Value arg0_r = args.size() > 0 ? args[0] : Value();
            // Borrowed so the matching below runs against the subject's own
            // cell rather than a copy rebuilt from its bytes.
            const String* subject_cell = arg0_r.is_string() ? arg0_r.as_string() : nullptr;
            std::string str;
            if (arg0_r.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
            else if (arg0_r.is_object() || arg0_r.is_function()) { str = arg0_r.to_property_key(); if (ctx.has_exception()) return Value(); }
            else if (!subject_cell) { str = arg0_r.to_string(); }
            Value replace_val = args.size() > 1 ? args[1] : Value();
            // Step 5: functionalReplace = IsCallable(replaceValue)
            bool is_fn_replace = replace_val.is_function();
            // Step 6: if not functional, ToString(replaceValue)
            std::string replace_str;
            if (!is_fn_replace) {
                if (replace_val.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                else if (replace_val.is_object() || replace_val.is_function()) { replace_str = replace_val.to_property_key(); if (ctx.has_exception()) return Value(); }
                else { replace_str = replace_val.to_string(); }
            }
            // A string subject's bytes are read in place by the two literal shortcuts below, which run no script; the paths after them, which can, take a copy.
            const std::string& subj = subject_cell ? subject_cell->str() : str;
            {
                Value literal_result;
                if (!is_fn_replace && regexp_literal_replace(ctx, this_obj, subj, subject_cell, replace_str, literal_result)) return literal_result;
                if (ctx.has_exception()) return Value();
            }
            if (subject_cell) str = subject_cell->str();
            // An ordinary pattern without named groups, whose replacement has to be built (a template with $ in it, or a function): the matches are collected first, as the
            // spec's loop collects its results, and the replacements built from them -- no match object per match, no property read by name.
            if (Object::regexp_proto_protector_intact() && this_obj->get_prototype() == Object::watched_regexp_prototype() && !regexp_has_shortcut_override(this_obj)) {
                RegExpObject* reo_fast = RegExpObject::from(this_obj);
                RegExp* impl_fast = reo_fast ? reo_fast->impl().get() : nullptr;
                if (impl_fast && !impl_fast->get_sticky() && (is_fn_replace || replace_str.find('$') != std::string::npos)) {
                    const bool global_fast = impl_fast->get_global();
                    if (global_fast) {
                        bool li_ok = regexp_set_last_index(this_obj, 0.0);
                        if (ctx.has_exception()) return Value();
                        if (!li_ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex' of regexp"); return Value(); }
                    }
                    std::vector<size_t> pairs;
                    uint32_t ncap = 0;
                    if (impl_fast->collect_matches(str, pairs, ncap)) {
                        const size_t stride = (ncap + 1) * 2;
                        const bool ascii_fast = subject_cell ? subject_cell->is_ascii() : utf8_is_ascii(str);
                        std::u16string str16_fast;
                        if (!ascii_fast) str16_fast = wtf8_to_utf16(str);
                        auto cut = [&](size_t from, size_t to) -> std::string {
                            return ascii_fast ? str.substr(from, to - from) : utf16_to_wtf8(str16_fast.data() + from, to - from);
                        };
                        std::string result;
                        size_t last_end = 0;
                        for (size_t k = 0; k + stride <= pairs.size(); k += stride) {
                            const size_t ms = pairs[k], me = pairs[k + 1];
                            std::string matched = cut(ms, me);
                            std::string repl;
                            if (is_fn_replace) {
                                std::vector<Value> fn_args;
                                fn_args.push_back(Value(matched));
                                for (uint32_t c = 1; c <= ncap; c++) {
                                    if (pairs[k + 2 * c] == static_cast<size_t>(~size_t(0))) fn_args.push_back(Value());
                                    else fn_args.push_back(Value(cut(pairs[k + 2 * c], pairs[k + 2 * c + 1])));
                                }
                                fn_args.push_back(Value(static_cast<double>(ms)));
                                fn_args.push_back(subject_cell ? Value(const_cast<String*>(subject_cell)) : Value(str));
                                Value r = replace_val.as_function()->call(ctx, fn_args, Value());
                                if (ctx.has_exception()) return Value();
                                if (r.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                                else if (r.is_object() || r.is_function()) { repl = r.to_property_key(); if (ctx.has_exception()) return Value(); }
                                else { repl = r.to_string(); if (ctx.has_exception()) return Value(); }
                            } else {
                                std::vector<std::string> caps;
                                for (uint32_t c = 1; c <= ncap; c++)
                                    caps.push_back(pairs[k + 2 * c] == static_cast<size_t>(~size_t(0)) ? std::string() : cut(pairs[k + 2 * c], pairs[k + 2 * c + 1]));
                                std::u16string str16_t;
                                if (replace_str.find("$`") != std::string::npos || replace_str.find("$'") != std::string::npos)
                                    str16_t = ascii_fast ? wtf8_to_utf16(str) : str16_fast;
                                if (!regexp_get_substitution(ctx, replace_str, str16_t, ms, me, matched, caps, Value(), repl)) return Value();
                            }
                            if (ms >= last_end) {
                                if (result.size() + repl.size() + str.size() > String::kMaxBytes) { ctx.throw_range_error("Invalid string length"); return Value(); }
                                result += cut(last_end, ms);
                                result += repl;
                                last_end = me;
                            }
                        }
                        const size_t total = ascii_fast ? str.size() : str16_fast.size();
                        if (last_end < total) result += cut(last_end, total);
                        return Value(result);
                    }
                }
            }
            // Steps 7-9: global/unicode, the only two flags this function itself
            // branches on. The general path reads the "flags" string (which
            // itself calls all eight per-flag getters) and rescans it for 'g'
            // and 'u'/'v' -- nine named lookups, none of them cacheable from
            // C++, for two booleans. The protector guard above already proved
            // this receiver's flags getter (and each flag accessor it would
            // call) still answers what its own RegExp impl would -- reading
            // global/unicode/unicodeSets off that impl directly is the same
            // answer without the nine lookups.
            bool is_global, full_unicode;
            RegExpObject* reo_flags = (Object::regexp_proto_protector_intact() &&
                                        this_obj->get_prototype() == Object::watched_regexp_prototype() &&
                                        !regexp_has_shortcut_override(this_obj))
                                           ? RegExpObject::from(this_obj) : nullptr;
            if (reo_flags && reo_flags->impl()) {
                is_global = reo_flags->impl()->get_global();
                full_unicode = reo_flags->impl()->get_unicode() || reo_flags->impl()->get_unicode_sets();
            } else {
                Value flags_v = this_obj->get_property("flags");
                if (ctx.has_exception()) return Value();
                std::string flags_str;
                if (flags_v.is_object() || flags_v.is_function()) {
                    flags_str = flags_v.to_property_key();
                    if (ctx.has_exception()) return Value();
                } else {
                    flags_str = flags_v.to_string();
                }
                is_global = flags_str.find('g') != std::string::npos;
                full_unicode = flags_str.find('u') != std::string::npos || flags_str.find('v') != std::string::npos;
            }

            if (!is_global) {
                // Non-global: RegExpExec once
                Value match;
                if (!regexp_exec_abstract(ctx, this_obj, str, match, subject_cell)) return Value();
                if (match.is_null() || match.is_undefined()) return Value(str);
                if (!match.is_object()) return Value(str);
                Object* m = match.as_object();
                // Get matched (element 0), ToString it
                Value matched_v = m->get_element(0);
                if (ctx.has_exception()) return Value();
                std::string matched_str;
                if (matched_v.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                else if (matched_v.is_object() || matched_v.is_function()) { matched_str = matched_v.to_property_key(); if (ctx.has_exception()) return Value(); }
                else { matched_str = matched_v.to_string(); }
                // Get index
                Value idx_v = m->get_property("index");
                if (ctx.has_exception()) return Value();
                double idx_d = idx_v.to_number();
                if (ctx.has_exception()) return Value();
                if (std::isnan(idx_d) || idx_d < 0) idx_d = 0;
                int idx_js = static_cast<int>(idx_d);
                std::u16string str16 = wtf8_to_utf16(str);
                size_t pos = std::min(static_cast<size_t>(idx_js), str16.size());
                size_t end_pos = std::min(pos + utf16_length(matched_str), str16.size());
                // Get nCaptures
                Value len_v = m->get_property("length");
                if (ctx.has_exception()) return Value();
                double len_d = len_v.to_number();
                if (ctx.has_exception()) return Value();
                int nCap = (std::isnan(len_d) || len_d < 1) ? 0 : static_cast<int>(len_d) - 1;
                if (nCap < 0) nCap = 0;
                std::string replacement;
                if (is_fn_replace) {
                    // fn(matchedStr, cap1..., position, S [, groups])
                    std::vector<Value> fn_a;
                    fn_a.push_back(Value(matched_str));
                    for (int ci = 1; ci <= nCap; ci++) {
                        Value cv = m->get_element(ci);
                        if (ctx.has_exception()) return Value();
                        fn_a.push_back(cv);
                    }
                    fn_a.push_back(Value(static_cast<double>(idx_js)));
                    fn_a.push_back(Value(str));
                    Value grps_v = m->get_property("groups");
                    if (ctx.has_exception()) return Value();
                    if (!grps_v.is_undefined()) fn_a.push_back(grps_v);
                    Value r = replace_val.as_function()->call(ctx, fn_a, Value());
                    if (ctx.has_exception()) return Value();
                    if (r.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                    else if (r.is_object() || r.is_function()) { replacement = r.to_property_key(); if (ctx.has_exception()) return Value(); }
                    else { replacement = r.to_string(); if (ctx.has_exception()) return Value(); }
                } else {
                    std::vector<std::string> caps;
                    for (int ci = 1; ci <= nCap; ci++) {
                        Value cv = m->get_element(ci);
                        if (ctx.has_exception()) return Value();
                        if (cv.is_undefined()) caps.push_back("");
                        else if (cv.is_symbol()) caps.push_back("");
                        else if (cv.is_object() || cv.is_function()) { std::string cs = cv.to_property_key(); if (ctx.has_exception()) return Value(); caps.push_back(cs); }
                        else caps.push_back(cv.to_string());
                    }
                    Value grps_v = m->get_property("groups");
                    if (ctx.has_exception()) return Value();
                    if (grps_v.is_null()) { ctx.throw_type_error("Cannot convert null to object"); return Value(); }
                    if (!regexp_get_substitution(ctx, replace_str, str16, pos, end_pos, matched_str, caps, grps_v, replacement))
                        return Value();
                }
                return Value(utf16_to_wtf8(str16.data(), pos) + replacement +
                             utf16_to_wtf8(str16.data() + end_pos, str16.size() - end_pos));
            }
            // Global: Set(rx, "lastIndex", 0, true)
            bool set_ok = regexp_set_last_index(this_obj, 0.0);
            if (ctx.has_exception()) return Value();
            if (!set_ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex' of regexp"); return Value(); }
            // cap_start/cap_count index into all_values below; groups sits at
            // all_values[cap_start + cap_count], one slot past this match's
            // own captures.
            struct MatchRecord { int js_idx; std::string matched; size_t cap_start; size_t cap_count; };
            std::vector<MatchRecord> matches;
            // Every match's captures used to be its own std::vector<Value>,
            // freshly heap-allocated on every single match -- and, since
            // ValueVectorRoot can't walk into a vector<MatchRecord>'s nested
            // vectors, each Value inside it was mirrored again into a second,
            // flat vector just so it had something rootable to survive from
            // collection here through the replacement loop below (which may
            // run long after, and allocate a lot, under GC_STRESS). One
            // growing vector serves both jobs: it is what MatchRecord indexes
            // into, and it is what gets rooted, so a match's captures (and
            // its one groups value, appended right after them) are stored --
            // and grow -- exactly once.
            std::vector<Value> all_values;
            ValueVectorRoot all_values_root(&all_values);
            // Decoded once for the whole call, not once per match: every
            // iteration below hands this straight to regexp_exec_abstract,
            // which needs the same units for its own PCRE2 match and would
            // otherwise decode the subject over again on every one -- a short
            // subject matched many times, exactly this loop's shape, gets no
            // help from decode_subject's own cache, which only remembers a
            // subject past a size floor. A call that never matches still pays
            // for exactly this one decode either way, since the loop below
            // always runs at least once and that call decodes the subject
            // itself when it isn't handed this.
            std::u16string str16 = wtf8_to_utf16(str);
            size_t safety = 0;
            const size_t max_iter = str.length() + 2;
            while (safety++ < max_iter) {
                Value match;
                if (!regexp_exec_abstract(ctx, this_obj, str, match, subject_cell, &str16)) return Value();
                if (match.is_null()) break;
                Object* m = match.is_function() ? static_cast<Object*>(match.as_function()) : match.as_object();
                Value idx_v, grps_v;
                int mlen;
                bool fast = match_result_fast_fields(m, idx_v, grps_v);
                if (fast) {
                    mlen = static_cast<int>(m->element_count());
                } else {
                    idx_v = m->get_property("index");
                    if (ctx.has_exception()) return Value();
                }
                double idx_d = idx_v.to_number();
                if (ctx.has_exception()) return Value();
                int idx_js = (std::isnan(idx_d) || idx_d < 0) ? 0 : static_cast<int>(idx_d);
                Value el0 = m->get_element(0);
                if (ctx.has_exception()) return Value();
                std::string matched_s;
                if (el0.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                else if (el0.is_object() || el0.is_function()) { matched_s = el0.to_property_key(); if (ctx.has_exception()) return Value(); }
                else { matched_s = el0.is_undefined() ? "undefined" : el0.to_string(); }
                if (!fast) {
                    Value len_v = m->get_property("length");
                    if (ctx.has_exception()) return Value();
                    double len_d = len_v.to_number();
                    if (ctx.has_exception()) return Value();
                    mlen = (std::isnan(len_d) || len_d < 1) ? 1 : static_cast<int>(len_d);
                }
                size_t cap_start = all_values.size();
                for (int ci = 1; ci < mlen; ci++) {
                    Value cv = m->get_element(ci);
                    if (ctx.has_exception()) return Value();
                    if (!is_fn_replace && !cv.is_undefined()) {
                        // For string replace, convert captures to string
                        if (cv.is_symbol()) cv = Value(std::string(""));
                        else if (cv.is_object() || cv.is_function()) { std::string cs = cv.to_property_key(); if (ctx.has_exception()) return Value(); cv = Value(cs); }
                        else cv = Value(cv.to_string());
                    }
                    all_values.push_back(cv);
                }
                size_t cap_count = all_values.size() - cap_start;
                if (!fast) {
                    grps_v = m->get_property("groups");
                    if (ctx.has_exception()) return Value();
                }
                all_values.push_back(grps_v);
                matches.push_back({idx_js, matched_s, cap_start, cap_count});
                if (matched_s.empty()) {
                    // ToLength(Get(rx, "lastIndex")) then AdvanceStringIndex
                    Value cur_li = this_obj->get_property("lastIndex");
                    if (ctx.has_exception()) return Value();
                    double thisIdx = cur_li.to_number();
                    if (ctx.has_exception()) return Value();
                    if (std::isnan(thisIdx) || thisIdx < 0) thisIdx = 0;
                    if (thisIdx > 9007199254740991.0) thisIdx = 9007199254740991.0;
                    size_t thisIdxSz = static_cast<size_t>(thisIdx);
                    size_t nextIdx = thisIdxSz + 1;
                    if (full_unicode) {
                        if (thisIdxSz < str16.size() && str16[thisIdxSz] >= 0xD800 && str16[thisIdxSz] <= 0xDBFF)
                            nextIdx = thisIdxSz + 2;
                    }
                    bool adv_ok = regexp_set_last_index(this_obj, static_cast<double>(nextIdx));
                    if (ctx.has_exception()) return Value();
                    if (!adv_ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
                }
            }
            if (matches.empty()) return Value(str);
            // Every callback gets the same subject S. Rebuilding it per match
            // allocated a second copy of the whole string each time; when the
            // argument arrived as a string its own cell already is S.
            Value subject_value = arg0_r.is_string() ? arg0_r : Value(str);
            // One argument list for all the matches: cleared and refilled
            // rather than allocated per call, and rooted, which its per-match
            // predecessor was not -- a vector's elements sit in malloc'd
            // storage the conservative stack scan never walks.
            std::vector<Value> fn_a;
            ValueVectorRoot fn_a_root(&fn_a);
            std::string result;
            // The subject's own byte length is a reasonable stand-in for the
            // output's: most replacements are close in size to what they
            // replace, and this only has to save the small, repeated
            // reallocations std::string's own doubling growth would do as
            // result += grows past each threshold -- a bad guess here still
            // ends correct, just back to that same growth past this point.
            result.reserve(str.size());
            size_t last_end = 0;
            for (auto& mr : matches) {
                size_t mi = static_cast<size_t>(mr.js_idx >= 0 ? mr.js_idx : 0);
                if (mi > str16.size()) mi = str16.size();
                // Spec: skip match if position moved backwards (position < nextSourcePosition)
                if (mi < last_end) continue;
                // Asked once: the two places below that need where this match
                // ends were each converting the matched text to UTF-16 in full
                // to read a length off it.
                const size_t matched_units = utf16_length(mr.matched);
                if (mi > last_end) result += utf16_to_wtf8(str16.data() + last_end, mi - last_end);
                std::string repl;
                // This match's captures sit at all_values[cap_start,
                // cap_start+cap_count), with its one groups value right
                // after them -- see the collection loop above.
                const Value* caps_data = all_values.data() + mr.cap_start;
                const Value& groups_v = all_values[mr.cap_start + mr.cap_count];
                if (is_fn_replace) {
                    fn_a.clear();
                    fn_a.push_back(Value(mr.matched));
                    for (size_t ci = 0; ci < mr.cap_count; ci++) fn_a.push_back(caps_data[ci]);
                    fn_a.push_back(Value(static_cast<double>(mr.js_idx)));
                    fn_a.push_back(subject_value);
                    if (!groups_v.is_undefined()) fn_a.push_back(groups_v);
                    Value r = replace_val.as_function()->call(ctx, fn_a, Value());
                    if (ctx.has_exception()) return Value();
                    if (r.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                    else if (r.is_object() || r.is_function()) { repl = r.to_property_key(); if (ctx.has_exception()) return Value(); }
                    else { repl = r.to_string(); if (ctx.has_exception()) return Value(); }
                } else {
                    std::vector<std::string> caps_str;
                    caps_str.reserve(mr.cap_count);
                    for (size_t ci = 0; ci < mr.cap_count; ci++) caps_str.push_back(caps_data[ci].is_undefined() ? "" : caps_data[ci].to_string());
                    if (groups_v.is_null()) { ctx.throw_type_error("Cannot convert null to object"); return Value(); }
                    size_t m_end = std::min(mi + matched_units, str16.size());
                    if (!regexp_get_substitution(ctx, replace_str, str16, mi, m_end, mr.matched, caps_str, groups_v, repl))
                        return Value();
                }
                if (result.size() + repl.size() > String::kMaxBytes) { ctx.throw_range_error("Invalid string length"); return Value(); }
                result += repl;
                last_end = std::min(mi + matched_units, str16.size());
            }
            if (last_end <= str16.size())
                result += utf16_to_wtf8(str16.data() + last_end, str16.size() - last_end);
            return Value(result);
        }, 2);
    regexp_prototype->set_property(Symbol::REPLACE, Value(regexp_sym_replace.release()), PropertyAttributes::BuiltinFunction);

    auto regexp_sym_search = ObjectFactory::create_native_function("[Symbol.search]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            // Step 1: If Type(rx) is not Object, throw TypeError
            Value raw_this_s = receiver;
            if (!raw_this_s.is_object() && !raw_this_s.is_function()) {
                ctx.throw_type_error("RegExp.prototype[Symbol.search] called on non-object");
                return Value();
            }
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) { ctx.throw_type_error("RegExp.prototype[Symbol.search] requires an object this value"); return Value(); }
            Value arg0_s = args.empty() ? Value() : args[0];
            // Borrowed so the matching below runs against the subject's own
            // cell rather than a copy rebuilt from its bytes.
            const String* subject_cell = arg0_s.is_string() ? arg0_s.as_string() : nullptr;
            std::string str;
            if (arg0_s.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
            else if (arg0_s.is_object() || arg0_s.is_function()) { str = arg0_s.to_property_key(); if (ctx.has_exception()) return Value(); }
            else { str = arg0_s.to_string(); }
            // Step 4: previousLastIndex = Get(rx, "lastIndex")
            Value prev_last_index = this_obj->get_property("lastIndex");
            if (ctx.has_exception()) return Value();
            // Step 5: If SameValue(previousLastIndex, 0) is false, Set(rx, "lastIndex", 0, true)
            auto same_value_zero = [](const Value& v) -> bool {
                if (!v.is_number()) return false;
                double d = v.to_number();
                return d == 0.0 && !std::signbit(d);
            };
            if (!same_value_zero(prev_last_index)) {
                bool ok = regexp_set_last_index(this_obj, 0.0);
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
            }
            // Step 6: result = RegExpExec(rx, S)
            Value result_val;
            if (!regexp_exec_abstract(ctx, this_obj, str, result_val)) return Value();
            // Step 7: currentLastIndex = Get(rx, "lastIndex")
            Value cur_last_index = this_obj->get_property("lastIndex");
            if (ctx.has_exception()) return Value();
            // Step 8: SameValue(currentLastIndex, previousLastIndex): use signbit for -0 vs +0
            auto same_value = [](const Value& a, const Value& b) -> bool {
                if (a.is_number() && b.is_number()) {
                    double da = a.to_number(), db = b.to_number();
                    if (std::isnan(da) && std::isnan(db)) return true;
                    return da == db && std::signbit(da) == std::signbit(db);
                }
                return false; // simplified for non-numeric case
            };
            if (!same_value(cur_last_index, prev_last_index)) {
                bool ok = this_obj->set_property("lastIndex", prev_last_index);
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
            }
            // Steps 9+: return
            if (result_val.is_null() || result_val.is_undefined()) return Value(-1.0);
            if (result_val.is_object() || result_val.is_function()) {
                Object* ro = result_val.is_function() ? static_cast<Object*>(result_val.as_function()) : result_val.as_object();
                Value idx = ro->get_property("index");
                if (ctx.has_exception()) return Value();
                return idx;
            }
            return Value(-1.0);
        }, 1);
    regexp_prototype->set_property(Symbol::SEARCH, Value(regexp_sym_search.release()), PropertyAttributes::BuiltinFunction);

    auto regexp_sym_split = ObjectFactory::create_native_function("[Symbol.split]",
        [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
            Value raw_this_sp = receiver;
            if (!raw_this_sp.is_object() && !raw_this_sp.is_function()) {
                ctx.throw_type_error("RegExp.prototype[Symbol.split] called on non-object");
                return Value();
            }
            Object* this_obj = receiver.as_object_or_null();
            if (!this_obj) { ctx.throw_type_error("RegExp.prototype[Symbol.split] requires an object this value"); return Value(); }
            Value arg0_sp = args.size() > 0 ? args[0] : Value();
            // Borrowed so the matching below runs against the subject's own
            // cell rather than a copy rebuilt from its bytes.
            const String* subject_cell = arg0_sp.is_string() ? arg0_sp.as_string() : nullptr;
            std::string str;
            if (arg0_sp.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
            else if (arg0_sp.is_object() || arg0_sp.is_function()) { str = arg0_sp.to_property_key(); if (ctx.has_exception()) return Value(); }
            else if (!subject_cell) { str = arg0_sp.to_string(); }
            // A string subject is read in place by the shortcut below (which runs no script); the general path after it takes a copy.
            const std::string& subj_sp = subject_cell ? subject_cell->str() : str;
            // An ordinary pattern (the prototype the engine's, none of the watched entries shadowed, %RegExp%[Symbol.species] and RegExp.prototype.constructor as they were made):
            // flags, the species constructor and the splitter it would build say nothing the pattern itself does not, and the pieces are the ones the pattern's own split makes.
            if (!subj_sp.empty() && Object::regexp_proto_protector_intact() && this_obj->get_prototype() == Object::watched_regexp_prototype() &&
                !regexp_has_shortcut_override(this_obj)) {
                RegExpObject* reo = RegExpObject::from(this_obj);
                const Value limit_fast = args.size() > 1 ? args[1] : Value();
                if (reo && reo->impl() && (limit_fast.is_undefined() || limit_fast.is_number())) {      // (a limit with a valueOf is read once, by the general path)
                    uint32_t lim_fast;
                    if (limit_fast.is_undefined()) lim_fast = 0xFFFFFFFFu;
                    else {
                        double lim_d = limit_fast.to_number();
                        if (ctx.has_exception()) return Value();
                        if (std::isnan(lim_d) || std::isinf(lim_d)) lim_fast = 0;
                        else { double m = std::fmod(std::trunc(lim_d), 4294967296.0); if (m < 0) m += 4294967296.0; lim_fast = static_cast<uint32_t>(m); }
                    }
                    static thread_local std::vector<RegExp::SplitPiece> pieces;     // (the thread's: its room stays from one split to the next)
                    pieces.clear();
                    if (lim_fast != 0 && reo->impl()->split_all(subj_sp, lim_fast, pieces, subject_cell)) {
                        auto result_fast = ObjectFactory::create_array();
                        Engine::fixup_new_array_realm(result_fast.get(), regexp_realm_hint(this_obj));
                        uint32_t n = 0;
                        // Appended to room made up front: set_element looked "length" up by name for each piece.
                        result_fast->reserve_elements(static_cast<uint32_t>(pieces.size()));
                        for (const RegExp::SplitPiece& piece : pieces) {
                            const Value v = split_piece_value(piece, subj_sp, subject_cell);
                            if (!result_fast->store_dense_element(n, v)) result_fast->set_element(n, v);
                            n++;
                        }
                        result_fast->set_length(n);
                        return Value(result_fast.release());
                    }
                }
            }
            if (subject_cell) str = subject_cell->str();     // (the general path below can run script, which could not change a string, but takes its own copy as before)
            // Step 5: flags = ToString(Get(rx, "flags"))
            std::string flags;
            const bool fast_flags = regexp_fast_flags(this_obj, flags);
            Value flags_v = fast_flags ? Value() : this_obj->get_property("flags");
            if (ctx.has_exception()) return Value();
            if (fast_flags) {
            } else if (flags_v.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
            else if (flags_v.is_object() || flags_v.is_function()) {
                flags = flags_v.to_property_key();
                if (ctx.has_exception()) return Value();
            } else {
                flags = flags_v.is_undefined() ? "" : flags_v.to_string();
            }
            bool unicode_matching = flags.find('u') != std::string::npos || flags.find('v') != std::string::npos;
            // Steps 7-8: newFlags = flags + "y" if absent
            std::string new_flags = flags;
            if (new_flags.find('y') == std::string::npos) new_flags += 'y';
            // Steps 3-4 + 9: C = SpeciesConstructor(rx, %RegExp%), splitter = Construct(C, «rx, newFlags»)
            Value ctor_val = this_obj->get_property("constructor");
            if (ctx.has_exception()) return Value();
            if (!ctor_val.is_undefined() && !ctor_val.is_object() && !ctor_val.is_function()) {
                ctx.throw_type_error("constructor property is not an object");
                return Value();
            }
            Function* species_ctor = nullptr;
            if (ctor_val.is_object() || ctor_val.is_function()) {
                Object* ctor_obj = ctor_val.is_function() ? static_cast<Object*>(ctor_val.as_function()) : ctor_val.as_object();
                Symbol* species_sym = Symbol::get_well_known(Symbol::SPECIES);
                if (species_sym) {
                    Value species_val = ctor_obj->get_property(species_sym->to_property_key());
                    if (ctx.has_exception()) return Value();
                    if (!species_val.is_null() && !species_val.is_undefined()) {
                        if (!species_val.is_function()) { ctx.throw_type_error("Species constructor is not a constructor"); return Value(); }
                        species_ctor = species_val.as_function();
                    }
                }
            }
            if (!species_ctor) {
                Object* re_ctor = ctx.get_built_in_object("RegExp");
                if (re_ctor && re_ctor->is_function()) species_ctor = static_cast<Function*>(re_ctor);
            }
            Object* splitter = nullptr;
            if (species_ctor) {
                Value sv = species_ctor->construct(ctx, { Value(this_obj), Value(new_flags) });
                if (ctx.has_exception()) return Value();
                if (sv.is_object()) splitter = sv.as_object();
                else if (sv.is_function()) splitter = static_cast<Object*>(sv.as_function());
            }
            if (!splitter) { ctx.throw_type_error("could not construct splitter"); return Value(); }

            // Step 13: lim = limit undefined ? 2^32-1 : ToUint32(limit)
            Value limit_v = args.size() > 1 ? args[1] : Value();
            uint32_t lim;
            if (limit_v.is_undefined()) {
                lim = 0xFFFFFFFFu;
            } else {
                double lim_d = limit_v.to_number();
                if (ctx.has_exception()) return Value();
                if (std::isnan(lim_d) || std::isinf(lim_d)) {
                    lim = 0;
                } else {
                    double m = std::fmod(std::trunc(lim_d), 4294967296.0);
                    if (m < 0) m += 4294967296.0;
                    lim = static_cast<uint32_t>(m);
                }
            }
            auto result = ObjectFactory::create_array();
            Engine::fixup_new_array_realm(result.get(), regexp_realm_hint(this_obj));
            uint32_t length_a = 0;
            if (lim == 0) { result->set_length(0); return Value(result.release()); }

            auto to_object_ptr = [](const Value& v) -> Object* {
                return v.is_function() ? static_cast<Object*>(v.as_function()) : v.as_object();
            };

            // Step 15: size = length of S in UTF-16 code units
            std::u16string str16 = wtf8_to_utf16(str);
            size_t size = str16.size();

            // Step 16: empty string: single exec decides between [] and [""]
            if (size == 0) {
                Value z;
                if (!regexp_exec_abstract(ctx, splitter, str, z, subject_cell)) return Value();
                if (!z.is_null()) { result->set_length(0); return Value(result.release()); }
                result->set_element(0, Value(std::string("")));
                result->set_length(1);
                return Value(result.release());
            }

            // An ordinary RegExp (nothing on it or its prototype changed since the engine made it) does not need the
            // spec's attempt at every index: the pieces are the same when the pattern is searched for.
            if (Object::regexp_proto_protector_intact() && splitter->get_prototype() == Object::watched_regexp_prototype() &&
                !regexp_has_shortcut_override(splitter)) {
                if (RegExpObject* reo = RegExpObject::from(splitter); reo && reo->impl()) {
                    std::vector<RegExp::SplitPiece> pieces;
                    if (reo->impl()->split_all(str, lim, pieces)) {
                        for (const RegExp::SplitPiece& piece : pieces) {
                            result->set_element(length_a++, split_piece_value(piece, str, nullptr));
                        }
                        result->set_length(length_a);
                        return Value(result.release());
                    }
                }
            }

            auto advance_index = [&](size_t q) -> size_t {
                if (!unicode_matching) return q + 1;
                if (q < str16.size() && str16[q] >= 0xD800 && str16[q] <= 0xDBFF) return q + 2;
                return q + 1;
            };
            auto substring_js = [&](size_t from, size_t to) -> std::string {
                return utf16_to_wtf8(str16.data() + from, to - from);
            };

            // Steps 17-19: p = q = 0; loop while q < size
            size_t p = 0, q = 0;
            while (q < size) {
                bool ok = regexp_set_last_index(splitter, static_cast<double>(q));
                if (ctx.has_exception()) return Value();
                if (!ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
                Value z;
                if (!regexp_exec_abstract(ctx, splitter, str, z, subject_cell)) return Value();
                if (z.is_null()) {
                    q = advance_index(q);
                    continue;
                }
                Object* m = to_object_ptr(z);
                // e = min(ToLength(Get(splitter, "lastIndex")), size)
                Value li_v = splitter->get_property("lastIndex");
                if (ctx.has_exception()) return Value();
                double e_d = li_v.to_number();
                if (ctx.has_exception()) return Value();
                if (std::isnan(e_d) || e_d < 0) e_d = 0;
                size_t e = e_d >= static_cast<double>(size) ? size : static_cast<size_t>(e_d);
                if (e == p) {
                    q = advance_index(q);
                    continue;
                }
                result->set_element(length_a++, Value(substring_js(p, q)));
                if (length_a == lim) { result->set_length(length_a); return Value(result.release()); }
                p = e;
                Value len_v = m->get_property("length");
                if (ctx.has_exception()) return Value();
                double len_d = len_v.to_number();
                if (ctx.has_exception()) return Value();
                int64_t ncap = (std::isnan(len_d) || len_d < 1) ? 0 : static_cast<int64_t>(len_d) - 1;
                for (int64_t ci = 1; ci <= ncap; ci++) {
                    Value cv = m->get_element(static_cast<uint32_t>(ci));
                    if (ctx.has_exception()) return Value();
                    result->set_element(length_a++, cv);
                    if (length_a == lim) { result->set_length(length_a); return Value(result.release()); }
                }
                q = p;
            }
            // Step 20-22: trailing substring
            result->set_element(length_a++, Value(substring_js(p, size)));
            result->set_length(length_a);
            return Value(result.release());
        }, 2);
    regexp_prototype->set_property(Symbol::SPLIT, Value(regexp_sym_split.release()), PropertyAttributes::BuiltinFunction);

    // %RegExpStringIteratorPrototype%: shared prototype for RegExp.prototype[Symbol.matchAll] results.
    // Per-instance state lives in "[[RegExpStringIterator*]]" own properties (checked by has_own_property
    // in `next` so Object.create(iter) -- which inherits but doesn't own them -- correctly TypeErrors).
    Object* regexp_string_iter_proto = nullptr;
    {
        auto proto = ObjectFactory::create_object();
        proto->initialize_prototype(Iterator::s_iterator_prototype_());
        Symbol* tag_sym = Symbol::get_well_known(Symbol::TO_STRING_TAG);
        if (tag_sym) {
            PropertyDescriptor tag_desc(Value(std::string("RegExp String Iterator")),
                static_cast<PropertyAttributes>(PropertyAttributes::Configurable));
            proto->set_property_descriptor(tag_sym->to_property_key(), tag_desc);
        }
        auto next_fn = ObjectFactory::create_native_function("next",
            [](Context& ctx, std::span<const Value>, Value receiver) -> Value {
                Object* self = receiver.as_object_or_null();
                if (!self || !self->has_own_property("[[RegExpStringIteratorRegExp]]")) {
                    ctx.throw_type_error("%RegExpStringIteratorPrototype%.next called on incompatible receiver");
                    return Value();
                }
                auto make_result = [self](const Value& value, bool done) {
                    Value stored_re = self->get_own_property("[[RegExpStringIteratorRegExp]]");
                    Object* stored_re_obj = stored_re.is_function()
                        ? static_cast<Object*>(stored_re.as_function()) : stored_re.as_object_or_null();
                    return Iterator::create_iterator_result(value, done, regexp_realm_hint(stored_re_obj));
                };
                if (self->get_own_property("[[RegExpStringIteratorDone]]").to_boolean()) {
                    return make_result(Value(), true);
                }
                Value r_v = self->get_own_property("[[RegExpStringIteratorRegExp]]");
                Object* r_obj = r_v.is_function() ? static_cast<Object*>(r_v.as_function()) : r_v.as_object();
                // The subject's own cell, not a copy of it: a copy cost its whole length at every match, and a fresh decode of it.
                const Value subject = self->get_own_property("[[RegExpStringIteratorString]]");
                const String* cell = subject.is_string() ? subject.as_string() : nullptr;
                static const std::string kNoBytes;
                bool global = self->get_own_property("[[RegExpStringIteratorGlobal]]").to_boolean();
                bool full_unicode = self->get_own_property("[[RegExpStringIteratorUnicode]]").to_boolean();

                Value match;
                if (!regexp_exec_abstract(ctx, r_obj, kNoBytes, match, cell)) return Value();
                if (match.is_null() || match.is_undefined()) {
                    self->set_property("[[RegExpStringIteratorDone]]", Value(true));
                    return make_result(Value(), true);
                }
                if (!global) {
                    self->set_property("[[RegExpStringIteratorDone]]", Value(true));
                    return make_result(match, false);
                }
                Object* m_obj = match.is_function() ? static_cast<Object*>(match.as_function()) : match.as_object();
                Value m0 = m_obj->get_property("0");
                if (ctx.has_exception()) return Value();
                std::string match_str;
                if (m0.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                else if (m0.is_object() || m0.is_function()) { match_str = m0.to_property_key(); if (ctx.has_exception()) return Value(); }
                else { match_str = m0.to_string(); }
                if (match_str.empty()) {
                    Value li_v = r_obj->get_property("lastIndex");
                    if (ctx.has_exception()) return Value();
                    double this_idx = li_v.to_number();
                    if (ctx.has_exception()) return Value();
                    if (std::isnan(this_idx) || this_idx < 0) this_idx = 0;
                    size_t idx_sz = static_cast<size_t>(this_idx);
                    size_t next_idx = idx_sz + 1;
                    if (full_unicode) {
                        std::u16string s16 = wtf8_to_utf16(subject.to_string());
                        if (idx_sz < s16.size() && s16[idx_sz] >= 0xD800 && s16[idx_sz] <= 0xDBFF) next_idx = idx_sz + 2;
                    }
                    bool ok = regexp_set_last_index(r_obj, static_cast<double>(next_idx));
                    if (ctx.has_exception()) return Value();
                    if (!ok) { ctx.throw_type_error("Cannot assign to read only property 'lastIndex'"); return Value(); }
                }
                return make_result(match, false);
            }, 0);
        proto->set_property("next", Value(next_fn.release()), PropertyAttributes::BuiltinFunction);
        regexp_string_iter_proto = proto.release();
        // regexp_string_iter_proto is otherwise reachable only through the raw
        // pointer captured by [Symbol.matchAll]'s closure below (invisible to
        // the collector) until some live iterator instance's own prototype_
        // field keeps it reachable transitively -- but nothing creates such an
        // instance until user code actually calls matchAll, so it can be swept
        // between here and then. Pin it onto RegExp.prototype (definitely
        // GC-reachable via the RegExp global) since, per spec, this prototype
        // is intentionally not exposed via any other named property.
        regexp_proto_ptr->set_property("[[StringIteratorProto]]", Value(regexp_string_iter_proto), PropertyAttributes::None);
    }

    // RegExp.prototype[Symbol.matchAll]: per-spec, creates a matcher via SpeciesConstructor then returns iterator.
    {
        auto regexp_sym_matchAll = ObjectFactory::create_native_function("[Symbol.matchAll]",
            [regexp_string_iter_proto](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                // Step 1: If Type(R) is not Object, throw TypeError.
                Value raw_this_ma = receiver;
                if (!raw_this_ma.is_object() && !raw_this_ma.is_function()) {
                    ctx.throw_type_error("RegExp.prototype[Symbol.matchAll] called on non-object");
                    return Value();
                }
                Object* this_obj = receiver.as_object_or_null();
                if (!this_obj) { ctx.throw_type_error("RegExp.prototype[Symbol.matchAll] requires an object this value"); return Value(); }
                // Step 2: S = ToString(string)
                Value arg0_ma = args.empty() ? Value() : args[0];
                Value subject_ma = arg0_ma;
                if (arg0_ma.is_symbol()) { ctx.throw_type_error("Cannot convert Symbol to string"); return Value(); }
                else if (arg0_ma.is_object() || arg0_ma.is_function()) { subject_ma = Value(arg0_ma.to_property_key()); if (ctx.has_exception()) return Value(); }
                else if (!arg0_ma.is_string()) { subject_ma = Value(arg0_ma.to_string()); }
                // Step 3: C = SpeciesConstructor(rx, %RegExp%)
                Object* spec_ctor = nullptr;
                Value ctor_v = this_obj->get_property("constructor");
                if (ctx.has_exception()) return Value();
                // SpeciesConstructor step 3: if C is not undefined and not an Object, throw TypeError
                if (!ctor_v.is_undefined() && !ctor_v.is_object() && !ctor_v.is_function()) {
                    ctx.throw_type_error("constructor property is not an object");
                    return Value();
                }
                if (ctor_v.is_object() || ctor_v.is_function()) {
                    Object* ctor_obj = ctor_v.is_function() ? static_cast<Object*>(ctor_v.as_function()) : ctor_v.as_object();
                    Symbol* species_sym = Symbol::get_well_known(Symbol::SPECIES);
                    if (species_sym) {
                        Value sp = ctor_obj->get_property(species_sym->to_property_key());
                        if (ctx.has_exception()) return Value();
                        if (sp.is_function()) spec_ctor = static_cast<Object*>(sp.as_function());
                        else if (!sp.is_null() && !sp.is_undefined()) { ctx.throw_type_error("Species is not a constructor"); return Value(); }
                    }
                }
                // Step 4: flags = ToString(Get(rx, "flags"))
                std::string flags;
                const bool fast_flags = regexp_fast_flags(this_obj, flags);
                Value flags_v = fast_flags ? Value() : this_obj->get_property("flags");
                if (ctx.has_exception()) return Value();
                if (fast_flags) {
                } else if (flags_v.is_object() || flags_v.is_function()) {
                    flags = flags_v.to_property_key();
                    if (ctx.has_exception()) return Value();
                } else {
                    flags = flags_v.is_undefined() ? "" : flags_v.to_string();
                }
                // Step 5: matcher = Construct(C, [rx, flags])
                Value matcher_val;
                if (spec_ctor) {
                    std::vector<Value> ctor_args = { Value(this_obj), Value(flags) };
                    matcher_val = static_cast<Function*>(spec_ctor)->construct(ctx, ctor_args);
                    if (ctx.has_exception()) return Value();
                } else {
                    // Default: %RegExp%(rx, flags) -- creates new regexp with the flags string
                    Object* default_re_ctor = ctx.get_built_in_object("RegExp");
                    if (default_re_ctor && default_re_ctor->is_function()) {
                        std::vector<Value> ctor_args = { Value(this_obj), Value(flags) };
                        matcher_val = static_cast<Function*>(default_re_ctor)->construct(ctx, ctor_args);
                        if (ctx.has_exception()) return Value();
                    } else {
                        matcher_val = Value(this_obj);
                    }
                }
                Value matcher_obj_v = matcher_val;
                // Step 6-7: global, fullUnicode from flags string (not from matcher properties)
                bool global_ma = flags.find('g') != std::string::npos;
                bool full_unicode_ma = flags.find('u') != std::string::npos || flags.find('v') != std::string::npos;
                // Step 8: Set(matcher, "lastIndex", ToLength(Get(rx, "lastIndex")), true)
                Value li_v = this_obj->get_property("lastIndex");
                if (ctx.has_exception()) return Value();
                double li_d = li_v.to_number();
                if (ctx.has_exception()) return Value();
                if (std::isnan(li_d) || li_d < 0) li_d = 0;
                if (matcher_obj_v.is_object() || matcher_obj_v.is_function()) {
                    Object* m_obj = matcher_obj_v.is_function() ? static_cast<Object*>(matcher_obj_v.as_function()) : matcher_obj_v.as_object();
                    m_obj->set_property("lastIndex", Value(li_d));
                    if (ctx.has_exception()) return Value();
                }

                auto iterator = ObjectFactory::create_object();
                iterator->initialize_prototype(regexp_string_iter_proto);
                iterator->set_property_descriptor("[[RegExpStringIteratorRegExp]]", PropertyDescriptor(matcher_obj_v, PropertyAttributes::None));
                iterator->set_property_descriptor("[[RegExpStringIteratorString]]", PropertyDescriptor(subject_ma, PropertyAttributes::None));
                iterator->set_property_descriptor("[[RegExpStringIteratorGlobal]]", PropertyDescriptor(Value(global_ma), PropertyAttributes::None));
                iterator->set_property_descriptor("[[RegExpStringIteratorUnicode]]", PropertyDescriptor(Value(full_unicode_ma), PropertyAttributes::None));
                iterator->set_property_descriptor("[[RegExpStringIteratorDone]]", PropertyDescriptor(Value(false), PropertyAttributes::Writable));
                return Value(iterator.release());
            }, 1);
        Symbol* matchAll_sym = Symbol::get_well_known(Symbol::MATCH_ALL);
        regexp_prototype->set_property(matchAll_sym ? matchAll_sym->to_property_key() : Symbol::MATCH_ALL,
            Value(regexp_sym_matchAll.release()), PropertyAttributes::BuiltinFunction);
    }

    // Armed only now: every set_property above would otherwise have cleared it
    // on the way in. See Object::regexp_proto_protector_intact.
    Object::watch_regexp_prototype(regexp_prototype.get(), regexp_constructor.get());
    *regexp_constructor_slot = regexp_constructor.get();
    regexp_constructor->set_property("prototype", Value(regexp_prototype.release()), PropertyAttributes::None);

    // Annex B legacy static properties of %RegExp%: RegExp.$1 .. $9, input, lastMatch, lastParen, leftContext and
    // rightContext (B.2.4.2). Each is an accessor that works only with %RegExp% itself as the receiver, and reads the
    // state the home realm's legacy matches left behind.
    {
        Realm* home_realm = ctx.realm() ? ctx.realm() : &current_realm();
        Function* ctor_ptr = regexp_constructor.get();
        auto define_legacy = [&](const char* name, const char* alias, Realm::LegacyRegExpSlot slot, bool settable) {
            auto make_getter = [&](const char* key) {
                return ObjectFactory::create_native_function(std::string("get ") + key,
                    [ctor_ptr, home_realm, slot](Context& ctx, std::span<const Value>, Value receiver) -> Value {
                        if (!receiver.is_function() || receiver.as_function() != ctor_ptr) {
                            ctx.throw_type_error("RegExp legacy static property read with a receiver that is not %RegExp%");
                            return Value();
                        }
                        std::string out;
                        if (!home_realm->legacy_regexp_get(slot, out)) {
                            ctx.throw_type_error("RegExp legacy static property is not available after this match");
                            return Value();
                        }
                        return Value(std::move(out));
                    }, 0);
            };
            auto make_setter = [&](const char* key) {
                return ObjectFactory::create_native_function(std::string("set ") + key,
                    [ctor_ptr, home_realm](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                        if (!receiver.is_function() || receiver.as_function() != ctor_ptr) {
                            ctx.throw_type_error("RegExp legacy static property set with a receiver that is not %RegExp%");
                            return Value();
                        }
                        std::string text;
                        if (!(args.empty() ? Value() : args[0]).to_string_checked(ctx, text)) return Value();
                        home_realm->legacy_regexp_set_input(std::move(text));
                        return Value();
                    }, 1);
            };
            for (const char* key : {name, alias}) {
                PropertyDescriptor d;
                d.set_getter(make_getter(key).release());
                if (settable) d.set_setter(make_setter(key).release());
                d.set_enumerable(false);
                d.set_configurable(true);
                regexp_constructor->set_property_descriptor(key, d);
            }
        };
        using Slot = Realm::LegacyRegExpSlot;
        define_legacy("input", "$_", Slot::Input, true);
        define_legacy("lastMatch", "$&", Slot::LastMatch, false);
        define_legacy("lastParen", "$+", Slot::LastParen, false);
        define_legacy("leftContext", "$`", Slot::LeftContext, false);
        define_legacy("rightContext", "$'", Slot::RightContext, false);
        static const char* const kParenNames[9] = {"$1", "$2", "$3", "$4", "$5", "$6", "$7", "$8", "$9"};
        for (int i = 0; i < 9; i++) {
            define_legacy(kParenNames[i], kParenNames[i],
                          static_cast<Slot>(static_cast<int>(Slot::Paren1) + i), false);
        }
    }

    {
        PropertyDescriptor len_desc(Value(2.0), PropertyAttributes::Configurable);
        len_desc.set_enumerable(false);
        len_desc.set_writable(false);
        regexp_constructor->set_property_descriptor("length", len_desc);
    }

    // ES2025 RegExp.escape: only accepts strings, no coercion.
    {
        auto escape_fn = ObjectFactory::create_native_function("escape",
            [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                Value arg = args.empty() ? Value() : args[0];
                if (!arg.is_string()) {
                    ctx.throw_type_error("RegExp.escape requires a string argument");
                    return Value();
                }
                return Value(regexp_escape_string(arg.to_string()));
            }, 1);
        regexp_constructor->set_property("escape", Value(escape_fn.release()), PropertyAttributes::BuiltinFunction);
    }

    {
        Symbol* species_sym = Symbol::get_well_known(Symbol::SPECIES);
        if (species_sym) {
            auto regexp_species_getter = ObjectFactory::create_native_function("get [Symbol.species]",
                [](Context& ctx, std::span<const Value> args, Value receiver) -> Value {
                    (void)args;
                    Object* self = receiver.as_object_or_null();
                    return self ? Value(self) : Value();
                });
            PropertyDescriptor regexp_species_desc;
            regexp_species_desc.set_getter(regexp_species_getter.release());
            regexp_species_desc.set_enumerable(false);
            regexp_species_desc.set_configurable(true);
            regexp_constructor->set_property_descriptor(species_sym->to_property_key(), regexp_species_desc);
        }
    }

    ctx.register_built_in_object("RegExp", regexp_constructor.release());
    ctx.set_regexp_prototype(regexp_proto_ptr);
}

} // namespace Quanta
