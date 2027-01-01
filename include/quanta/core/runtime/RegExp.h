/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_REGEXP_H
#define QUANTA_REGEXP_H

#include "quanta/core/runtime/Value.h"
#include "quanta/core/runtime/Object.h"
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

namespace Quanta {

// WTF-8 <-> UTF-16 converters shared by the regexp engine and builtins: JS
// string indices are UTF-16 units and may fall inside a surrogate pair.
std::u16string wtf8_to_utf16(const std::string& s);
// Decodes into a caller's buffer that only ever grows and returns the number of units written
// (the buffer may be longer; the rest is stale). For a subject that is decoded once and dropped.
size_t wtf8_decode_into(const std::string& s, std::u16string& buffer);
std::string utf16_to_wtf8(const char16_t* p, size_t len);

class RegexBacktrackEngine;
class Context;

class RegExp {
private:
    std::string pattern_;
    // No separately-stored flags_ field: every flag character is already a
    // bool below (dgimsuvy, one each), so the flags string is fully
    // reconstructible on demand -- see flags_string(). The only subtlety is
    // 'v' also sets unicode_ as an internal PCRE2-compilation detail
    // (parse_flags), so reconstruction must suppress 'u' when unicode_sets_
    // is set, matching the existing get_unicode() && !get_unicode_sets()
    // convention already used for the JS-visible [[unicode]] slot
    // (RegExpBuiltin.cpp).
    void* code_;  // pcre2_code* -- raw view; code_owner_ keeps it alive
    std::shared_ptr<void> code_owner_;  // owns code_ (frees it via pcre2_code_free);
                                         // shared across every RegExp with the same
                                         // (pattern,flags) via the compiled-pattern cache
    // pcre2_match_data* scratch space for a match against code_, sized to its
    // capture count and reused call to call instead of allocated and freed
    // around every single test()/exec()/replace. Never shared with another
    // RegExp, even one cloned from the same compiled code: reentrant use of
    // ONE instance is safe (the ovector is always copied out before any JS
    // callback can run), sharing across two live instances would not be.
    // Freed and reset to null whenever code_ changes, since a different
    // pattern's capture count needs a differently-sized one.
    void* match_data_ = nullptr;
    // ensure_match_data's own lazy build, out of line: it is pcre2 API, kept
    // out of this header the same reason code_/code_owner_ already are.
    void* ensure_match_data();
    // Tells the realm's legacy statics where a successful match was, or empties them when this RegExp may not
    // update them. `pairs` are (start, end) code-unit offsets, one pair per group with the whole match first.
    void note_legacy_match(const std::string& subject, const class String* cell,
                           const size_t* pairs, size_t n_pairs) const;
    bool global_;
    bool ignore_case_;
    bool multiline_;
    bool unicode_;
    bool sticky_;
    // Annex B legacy features: RegExp.$1 and friends are updated by matches of an instance made by the realm's own
    // %RegExp% (not by a subclass's), run while that realm is current. The realm is recorded by (its low 16 bits) its
    // id, which is never reused. Packed with the flags: the size of this class is pinned.
    bool legacy_features_ = true;
    uint16_t realm_id_ = 0;
    // Set when a match ran out of what the limits allow. The answer is then
    // unknown, and "unknown" must not read as "no match" -- PCRE2 reports both
    // as a negative return code, and treating the two alike answered false for
    // a pattern that does match. Cleared at the start of every match.
    bool resource_exhausted_ = false;
    bool dotall_;
    bool unicode_sets_;
    bool has_indices_;
    int last_index_;
    // Named capture groups in source order: (original JS name, capture numbers).
    // PCRE2 restricts group names to ASCII \w, so JS names (Unicode, $, long or
    // duplicate names) are renamed to synthetic names before compilation and
    // resolved back through this table.
    std::vector<std::pair<std::string, std::vector<uint32_t>>> named_groups_;
    // Non-null when PCRE2's lookbehind is known to get this pattern wrong; test()/exec()
    // use it instead. shared_ptr (not unique_ptr): exec() is const/reentrant, so this is
    // safely shared across every RegExp with the same (pattern,flags) via the cache too.
    std::shared_ptr<RegexBacktrackEngine> backtrack_engine_;

public:
    RegExp(const std::string& pattern, const std::string& flags = "");
    ~RegExp();
    RegExp(const RegExp&) = delete;
    RegExp& operator=(const RegExp&) = delete;
    RegExp(RegExp&&) = delete;
    RegExp& operator=(RegExp&&) = delete;
    // A regex literal evaluates to a fresh object every time, and what it
    // matches is fixed by its source: the compiled program is shared, and this
    // makes the per-object part -- the flags, lastIndex and the rest of the
    // state a match moves -- a copy of an already-built one, with none of the
    // parsing, cache-key building or compilation a construction does.
    struct CloneTag {};
    RegExp(const RegExp& other, CloneTag);

    // `cell` is the subject's string cell when the caller has one. Passing it
    // lets the decoded units be kept for that cell instead of recognised by
    // comparing the bytes, which for a long subject costs as much as the match.
    bool test(const std::string& str, const class String* cell = nullptr);
    // True when the last test/exec could not finish within the limits, so its
    // answer means nothing. The caller has a Context and turns this into a
    // RangeError; RegExp itself has no way to throw.
    [[nodiscard]] bool last_match_exhausted() const { return resource_exhausted_; }
    bool legacy_features() const { return legacy_features_; }
    void set_legacy_features(bool v) { legacy_features_ = v; }
    uint16_t realm_id() const { return realm_id_; }
    // `precomputed_units` lets a caller that already decoded the subject for
    // its own reasons (a global replace/match/split loop, which needs the
    // units itself for slicing text between matches) hand that decode
    // straight in instead of paying for another one: decode_subject's own
    // cache only remembers a subject past a size floor, so a short subject
    // matched many times over -- the shape a global loop produces -- gets no
    // help from it and redecodes every call. Only ever the whole (str, cell)
    // pair's own units; a mismatched one there is a caller bug, not
    // something this can detect.
    // `realm_hint`: the realm the result array/groups/indices objects must be
    // created in (the RegExp instance's own realm, resolved by the caller via
    // Engine::find_realm_owning_object -- this class has no Context of its
    // own). Null falls back to the create-time default, correct in the
    // single/no-realm case.
    Value exec(const std::string& str, const class String* cell = nullptr,
               const std::u16string* precomputed_units = nullptr,
               Context* realm_hint = nullptr, bool discard = false);
    // `discard` (here and below): nobody reads the result, as the optimizing tier knows of a call whose value is dead. Everything observable is done -- lastIndex,
    // the legacy statics, running out of what the limits allow -- and true answers for a match, with no array and no strings made.
    // exec's path for an ASCII subject matched in its bytes by `c8_code` (see RegExp.cpp).
    static constexpr uint32_t kMaxGroups = 24;
    Value exec_ascii(const std::string& sbytes, const std::string& str, const class String* cell, void* c8_code, Context* realm_hint, bool discard = false);
    // A global replace whose replacement is a literal, done without building
    // anything JS-visible. exec's own matching half is all this needs, and the
    // result array it goes on to build -- one object per match, with index,
    // input and groups properties and their descriptors -- was the whole cost
    // of a replace. Same reasoning as test(), which was split off for it.
    // Only for a global, non-sticky pattern; the caller decides whether the
    // replacement can be taken literally. `first_only`: a non-global, non-sticky pattern instead, replaced at its first match from the start.
    // `out_units`, when given, is told the result's length in UTF-16 units (counted from the pieces, with no walk of the result).
    bool replace_all_literal(const std::string& str, const std::string& replacement,
                             std::string& out, const String* cell = nullptr, size_t* out_units = nullptr, bool first_only = false,
                             bool* no_match = nullptr, bool discard = false);   // (given: when nothing matched, true, and `out` is left empty -- the result is the subject)
    // What String.prototype.split(regexp) produces, with the pattern searched for rather than tried at every index
    // (the same pieces: the spec's sticky attempts at q = p, p+1, ... find the leftmost match from p, which is what a
    // search from p returns). `lim` caps the number of elements. False, with nothing to use, when the pattern is not
    // on the PCRE2 path or the match ran out of what the limits allow: the caller takes the general algorithm.
    // The texts of every match of a global, non-sticky pattern, in order (String.prototype.match with the g flag, when nothing observable is in between); false for a
    // pattern this does not take. lastIndex is left at zero, where the failing exec that ends the general path leaves it.
    // Every match (or the first, for a pattern without g) as pairs of UTF-16 offsets -- (captures + 1) pairs each, PCRE2_UNSET for a group that took no part --
    // for a pattern without named groups or the y flag; false for any other, with nothing done. `global`: from zero, to the end; lastIndex is left at zero.
    bool collect_matches(const std::string& str, std::vector<size_t>& pairs, uint32_t& captures);
    bool match_all_texts(const std::string& str, std::vector<std::string>& texts);
    // A piece is `text`, or, when `ranged`, the subject's bytes [from, from + len): a subject of one byte per unit (ASCII), whose pieces are cut by
    // whoever makes the strings, with no copy in between.
    struct SplitPiece { std::string text; bool undefined = false; bool ranged = false; size_t from = 0, len = 0; };
    // `cell`, when given, is the subject's own string cell (it knows whether it is ASCII without a walk of the bytes).
    bool split_all(const std::string& str, uint32_t lim, std::vector<SplitPiece>& pieces, const class String* cell = nullptr);
    void compile(const std::string& pattern, const std::string& flags = "");

    std::string get_source() const { return pattern_; }
    // Reconstructed in canonical ECMA-262 order (d,g,i,m,s,u,v,y) from the
    // bools below -- see the class doc comment above for the u/v subtlety.
    std::string get_flags() const { return flags_string(); }
    bool get_global() const { return global_; }
    bool get_ignore_case() const { return ignore_case_; }
    bool get_multiline() const { return multiline_; }
    bool get_unicode() const { return unicode_; }
    bool get_sticky() const { return sticky_; }
    bool get_dotall() const { return dotall_; }
    bool get_unicode_sets() const { return unicode_sets_; }
    bool get_has_indices() const { return has_indices_; }
    int get_last_index() const { return last_index_; }
    void set_last_index(int index) { last_index_ = index; }

    static bool is_valid_unicode_pattern(const std::string& pattern, const std::string& flags, std::string* why = nullptr);

private:
    void parse_flags(const std::string& flags);
    void do_compile();
    std::string preprocess_pattern(const std::string& pattern) const;
    std::string rename_named_groups(const std::string& pattern);
    std::string flags_string() const;
};

// The JS-visible object. Everything a regex knows about itself lives in the
// RegExp above; the object used to carry a copy of each flag as its own
// property under a [[name]] key, which cost a descriptor apiece on every
// construction and left them reachable through `in` and
// getOwnPropertyNames. Per spec an instance has exactly one own property,
// lastIndex.
class RegExpObject : public Object {
public:
    explicit RegExpObject(std::shared_ptr<RegExp> impl)
        : Object(ObjectType::RegExp), impl_(std::move(impl)) {}

    const std::shared_ptr<RegExp>& impl() const { return impl_; }
    void set_impl(std::shared_ptr<RegExp> impl) { impl_ = std::move(impl); }

    // The brand check every RegExp.prototype accessor needs, replacing the
    // `_isRegExp` own property it used to look for.
    static RegExpObject* from(Object* o) {
        return (o && o->get_type() == ObjectType::RegExp) ? static_cast<RegExpObject*>(o) : nullptr;
    }

private:
    std::shared_ptr<RegExp> impl_;
};

}

#endif
