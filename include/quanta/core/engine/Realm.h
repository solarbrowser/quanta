/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_ENGINE_REALM_H
#define QUANTA_ENGINE_REALM_H

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <string>
#include <unordered_map>

namespace Quanta {

class Object;
class Function;
class Engine;
class Visitor;
class Context;
class String;

// The intrinsics one realm owns. They used to be thread-wide statics, which made
// a second realm on the thread overwrite (or be overwritten by) the first; held
// here, each realm has its own, and the code that has no Context in hand -- the
// object factory, the interpreter's primitive property access -- finds them
// through the thread's current realm (g_current_realm, switched by RealmScope
// where execution enters a realm).
//
// Owned by the realm's Engine and reachable from its global Context
// (Context::realm()), which traces it, so nothing here needs a root of its own.
class Realm {
public:
    static constexpr size_t kPrimitiveKinds = 5;  // String, Number, Boolean, BigInt, Symbol

    explicit Realm(Engine* engine = nullptr) : engine_(engine), id_(next_id()) {}
    Realm(const Realm&) = delete;
    Realm& operator=(const Realm&) = delete;

    Engine* engine() const { return engine_; }
    // Never reused, unlike the address: what says which realm a thing was made for once the realm may be gone.
    uint64_t id() const { return id_; }
    // A realm the host let go of (a page that was left) but that is still in memory: no job is queued for it and none that was runs.
    bool dropped() const { return dropped_; }
    void set_dropped() { dropped_ = true; }
    // Bumped whenever a realm goes: a thing remembered for "the realm that was running" by address alone is
    // good only while this is what it was, since the address of a dead realm can be a new one's.
    static uint32_t death_epoch() { return death_epoch_; }

    // The realm's global Context. A native function made while this realm is current
    // keeps it as its closure context, which is how a call to it finds the realm to
    // run in.
    Context* global_ctx = nullptr;

    // Set once the realm's Engine is gone but its global Context lingers because a
    // live cell can still reach it (see Engine::retire_into).
    bool dead() const { return dead_; }
    void retire() {
        ++death_epoch_;
        dead_ = true;
        engine_ = nullptr;
        // Fast paths that trust these also trust the watch that clears them, and a
        // dead realm's watches are no longer consulted.
        regexp_proto_intact = false;
        promise_species_intact = false;
    }

    // ObjectFactory's prototypes, and the exact Function.prototype.call/apply a
    // call site may skip invoking (see ObjectFactory::set_pristine_function_call).
    Object* object_proto = nullptr;
    Object* array_proto = nullptr;
    Object* function_proto = nullptr;

    // The window proxy a host fronts the global with (WindowProxy): when set, it is what script sees as globalThis
    // and as the global `this`; the global object stays what names resolve against.
    Object* global_proxy = nullptr;
    Function* pristine_call = nullptr;
    Function* pristine_apply = nullptr;

    // %ThrowTypeError%: one per realm, shared by Function.prototype.caller/
    // .arguments and arguments.callee.
    Object* throw_type_error = nullptr;

    // %String.prototype% and friends, and %Promise%, captured once the builtins
    // are installed and still pristine (see Context::capture_primitive_prototypes).
    Object* primitive_protos[kPrimitiveKinds] = {};
    Function* intrinsic_promise = nullptr;

    // %IteratorPrototype% and the prototypes of the built-in iterators.
    Object* iterator_proto = nullptr;
    Object* array_iterator_proto = nullptr;
    Object* string_iterator_proto = nullptr;
    Object* map_iterator_proto = nullptr;
    Object* set_iterator_proto = nullptr;

    // %GeneratorPrototype%, %GeneratorFunction.prototype%, and the exact Function
    // installed as %GeneratorPrototype%.next.
    Object* generator_proto = nullptr;
    Object* generator_function_proto = nullptr;
    Function* generator_next_fn = nullptr;
    Object* async_generator_proto = nullptr;
    Object* async_generator_function_proto = nullptr;

    // Protector state (see Object.cpp): the objects whose mutation invalidates a
    // fast path, and the flags that fast path trusts until it does. Array iteration
    // and instanceof keep thread-wide flags instead, because their fast paths do not
    // check which realm an object came from.
    Object* watched_array_iterator_proto = nullptr;
    // %ArrayIteratorPrototype%, %IteratorPrototype%, %Array.prototype% and %Object.prototype%, once they were seen to hold no
    // "return" (see Object::array_close_is_noop): a write of that name to any of them clears the thread-wide flag.
    Object* return_watch[4] = {};
    // %StringIteratorPrototype% (string_iterator_proto) holds its own `next` and no `return`, as the realm made it: a for-of over a string may walk it by
    // index (ForOfStatement::get_iterator). Cleared for good by a write of either name to it.
    bool string_iter_intact = false;
    Object* watched_regexp_proto = nullptr;
    Object* watched_regexp_ctor = nullptr;      // %RegExp%: its Symbol.species is read by split (and watched with the prototype)
    // What the watched prototype holds under Symbol.match, matchAll, replace, search and split while regexp_proto_intact: a String method given a pattern reads these
    // from the realm instead of by name.
    Object* regexp_symbol_methods[5] = {};
    bool regexp_proto_intact = false;
    Object* watched_promise_proto = nullptr;
    Object* watched_promise_ctor = nullptr;
    bool promise_species_intact = false;

    // The keyed collections' and weak references' prototypes.
    Object* map_proto = nullptr;
    Object* set_proto = nullptr;
    Object* weakmap_proto = nullptr;
    Object* weakset_proto = nullptr;
    Object* weakref_proto = nullptr;
    // %ArrayBuffer.prototype%, which a typed array's own buffer is born with.
    Object* array_buffer_proto = nullptr;
    Object* finalization_registry_proto = nullptr;

    // The prototypes of the Intl constructors (IntlImpl::Kind): the intrinsics a constructor falls back to when its
    // newTarget comes from another realm, which a program cannot reach by reassigning Intl.NumberFormat and the like.
    static constexpr size_t kIntlKinds = 12;
    Object* intl_prototypes[kIntlKinds] = {};
    // %Intl%.[[FallbackSymbol]]: where a legacy-constructed NumberFormat or DateTimeFormat keeps the real one. Symbols
    // are not collected, so it is only a pointer.
    class Symbol* intl_fallback_symbol = nullptr;

    // What an embedder keeps per realm (Embed::SetRealmData). Not cells: the embedder
    // owns what these point at and must keep any cell they name alive another way.
    std::unordered_map<const void*, void*> embedder_data;

    // The legacy static properties of %RegExp% (Annex B: RegExp.$1 .. $9, input, lastMatch, lastParen, leftContext,
    // rightContext). A match only records where it was in the subject; the strings are cut out when one is asked for,
    // since nearly nothing ever reads them. Offsets are UTF-16 code units, like the matcher's.
    enum class LegacyRegExpSlot : uint8_t {
        Input, LastMatch, LastParen, LeftContext, RightContext,
        Paren1, Paren2, Paren3, Paren4, Paren5, Paren6, Paren7, Paren8, Paren9,
    };
    // `pairs` holds n_pairs (start, end) pairs, pair 0 being the whole match; SIZE_MAX (PCRE2_UNSET) marks a group that
    // did not take part. `cell` is the subject's string cell when the caller has one, so it need not be copied.
    static constexpr uint32_t kLegacyUnset = 0xFFFFFFFFu;
    void legacy_regexp_match(const std::string& subject, const String* cell,
                             const size_t* pairs, size_t n_pairs);
    // A match by a RegExp that has no legacy features (or from another realm) empties the properties: reading one
    // then throws until the next legacy match.
    void legacy_regexp_invalidate();
    // False when the slot is empty (invalidated), which the getter turns into a TypeError.
    bool legacy_regexp_get(LegacyRegExpSlot slot, std::string& out) const;
    void legacy_regexp_set_input(std::string value);

    void trace(Visitor& v) const;

private:
    struct LegacyRegExp {
        enum class State : uint8_t { Initial, Matched, Invalid } state = State::Initial;
        bool input_set = false;
        std::string input_value;
        String* subject_cell = nullptr;
        std::string subject_text;
        uint32_t caps[20] = {};          // pairs 0..9
        uint32_t last_pair[2] = {};      // the highest-numbered group, for lastParen
        uint32_t group_count = 0;        // groups, not counting the whole match
    } legacy_regexp_;

    Engine* engine_;
    uint64_t id_;
    bool dropped_ = false;
    static constinit thread_local uint32_t death_epoch_;
    static uint64_t next_id() {
        static std::atomic<uint64_t> counter{0};
        return ++counter;
    }
    bool dead_ = false;
};

// The realm the running code belongs to. Null before any engine exists.
inline constinit thread_local Realm* g_current_realm = nullptr;

// A realm with nothing in it, standing in where code asks for the current
// realm's intrinsics with no realm current (before the first engine, after the
// last): reads find nothing, as the statics this replaces did, and writes land
// somewhere harmless.
Realm& null_realm();

inline Realm& current_realm() {
    Realm* realm = g_current_realm;
    return realm ? *realm : null_realm();
}

// Makes `realm` current for a scope, restoring whatever was current before.
class RealmScope {
public:
    explicit RealmScope(Realm* realm) : previous_(g_current_realm) { g_current_realm = realm; }
    ~RealmScope() { g_current_realm = previous_; }

    // Leaves this scope's realm current once the scope ends, instead of restoring
    // the previous one.
    void commit() { previous_ = g_current_realm; }

    RealmScope(const RealmScope&) = delete;
    RealmScope& operator=(const RealmScope&) = delete;

private:
    Realm* previous_;
};

}

#endif
