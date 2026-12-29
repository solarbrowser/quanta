#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <unordered_set>
#include <vector>

#include "quanta/lexer/Token.h"

#include "quanta/parser/FunctionExecutable.h"
#include "quanta/core/engine/Realm.h"

namespace Quanta {

class ASTNode;
class Parser;

// A set of NamePool ids, backed by a flat vector up to a small inline
// capacity and only then by a hash set. NameScope/BodyScopeInfo instances
// are built by the tens of thousands for a bundle-sized file and hold a
// handful of names each -- an unordered_set's bucket array plus a heap node
// per entry is overhead with nothing to amortize at that scale. But a
// script's OUTERMOST scope is a different animal: it accumulates every name
// any closure anywhere reaches for, which for a bundled file can run to
// tens of thousands -- a linear scan there is quadratic in the number of
// distinct names, measured to cost far more than the hash table it was
// trying to avoid. The threshold makes both ends of that range cheap.
class IdSet {
public:
    // Dispatches to whichever of the two backings is live, so a range-for
    // over an IdSet costs nothing extra once past the small-set case: the
    // branch predicts the same way every iteration of one loop.
    class const_iterator {
    public:
        using VecIt = std::vector<uint32_t>::const_iterator;
        using SetIt = std::unordered_set<uint32_t>::const_iterator;
        const_iterator() : is_vec_(true) {}
        explicit const_iterator(VecIt it) : vec_it_(it), is_vec_(true) {}
        explicit const_iterator(SetIt it) : set_it_(it), is_vec_(false) {}
        uint32_t operator*() const { return is_vec_ ? *vec_it_ : *set_it_; }
        const_iterator& operator++() { if (is_vec_) ++vec_it_; else ++set_it_; return *this; }
        bool operator!=(const const_iterator& o) const {
            return is_vec_ ? (vec_it_ != o.vec_it_) : (set_it_ != o.set_it_);
        }
    private:
        VecIt vec_it_{};
        SetIt set_it_{};
        bool is_vec_;
    };

    void insert(uint32_t id) {
        if (overflow_) { overflow_->insert(id); return; }
        for (uint32_t v : small_) { if (v == id) return; }
        // Straight to a few slots: growing one at a time through 1, 2 and 4
        // is three allocations for what is nearly always a handful of names.
        if (small_.capacity() == 0) small_.reserve(8);
        small_.push_back(id);
        if (small_.size() > kInlineCapacity) {
            // Moves in, not copies: past this point small_ holds nothing --
            // the whole reason for the cutover is to stop paying for both
            // representations of the same names at once.
            overflow_ = std::make_unique<std::unordered_set<uint32_t>>(small_.begin(), small_.end());
            small_.clear();
            small_.shrink_to_fit();
        }
    }
    size_t count(uint32_t id) const {
        if (overflow_) return overflow_->count(id);
        for (uint32_t v : small_) { if (v == id) return 1; }
        return 0;
    }
    const_iterator begin() const {
        return overflow_ ? const_iterator(overflow_->begin()) : const_iterator(small_.begin());
    }
    const_iterator end() const {
        return overflow_ ? const_iterator(overflow_->end()) : const_iterator(small_.end());
    }
    bool empty() const { return overflow_ ? overflow_->empty() : small_.empty(); }
    size_t size() const { return overflow_ ? overflow_->size() : small_.size(); }

    IdSet() = default;
    IdSet(const IdSet& other) : small_(other.small_) {
        if (other.overflow_) overflow_ = std::make_unique<std::unordered_set<uint32_t>>(*other.overflow_);
    }
    IdSet& operator=(const IdSet& other) {
        if (this == &other) return *this;
        small_ = other.small_;
        overflow_ = other.overflow_ ? std::make_unique<std::unordered_set<uint32_t>>(*other.overflow_) : nullptr;
        return *this;
    }
    IdSet(IdSet&&) = default;
    IdSet& operator=(IdSet&&) = default;

private:
    static constexpr size_t kInlineCapacity = 32;
    std::vector<uint32_t> small_;
    std::unique_ptr<std::unordered_set<uint32_t>> overflow_;
};

// An IdSet that will not change again, kept as one exact-size sorted array.
// A parse files three of these per function and a bundle has tens of thousands
// of functions, so what an IdSet spends on growth room, a hash table's buckets
// and a node per entry was the largest thing the parse kept once its trees
// went. Lookup is a binary search; an empty set holds nothing.
class FrozenIds {
public:
    FrozenIds() = default;
    explicit FrozenIds(const IdSet& set) {
        n_ = static_cast<uint32_t>(set.size());
        if (!n_) return;
        ids_ = std::make_unique<uint32_t[]>(n_);
        uint32_t* out = ids_.get();
        for (uint32_t id : set) *out++ = id;
        std::sort(ids_.get(), ids_.get() + n_);
    }
    FrozenIds(FrozenIds&&) = default;
    FrozenIds& operator=(FrozenIds&&) = default;
    FrozenIds(const FrozenIds& other) : n_(other.n_) {
        if (n_) {
            ids_ = std::make_unique<uint32_t[]>(n_);
            std::copy(other.ids_.get(), other.ids_.get() + n_, ids_.get());
        }
    }
    FrozenIds& operator=(const FrozenIds& other) {
        if (this != &other) { FrozenIds copy(other); *this = std::move(copy); }
        return *this;
    }

    const uint32_t* begin() const { return ids_.get(); }
    const uint32_t* end() const { return ids_.get() + n_; }
    size_t size() const { return n_; }
    bool empty() const { return n_ == 0; }
    size_t count(uint32_t id) const { return std::binary_search(begin(), end(), id) ? 1 : 0; }

private:
    std::unique_ptr<uint32_t[]> ids_;
    uint32_t n_ = 0;
};

// Owns one parse tree and keeps it alive for exactly as long as anything still
// points into it.
//
// A FunctionExecutable used to hold a private clone of its body because parse
// trees are locals: the Program tree, and every eval/new Function() parse, is
// destroyed the moment the call that ran it returns, while an executable can
// outlive that call inside an escaping closure. Cloning bought that safety by
// duplicating the tree -- and duplicating it per nesting level, since an inner
// function's body is copied again inside every ancestor's copy.
//
// A unit buys the same safety by reference instead: the executable holds a
// ScriptUnitRef, so the tree outlives it by construction and nothing is copied.
//
// Refcounted through ExecutableRef (the counter is deliberately non-atomic --
// see that template's comment) rather than shared_ptr: instantiating a closure
// copies the executable's refs on a hot path, and this build is -pthread, so a
// shared_ptr there would be two atomic read-modify-writes per closure.
// What one function body's parse learned about the names inside it.
struct BodyScopeInfo {
    // Every identifier that appears inside a function nested in this body, at
    // any depth. Such a name is reachable from a closure, so it has to stay in
    // the environment rather than take a register. Collecting a name that no
    // closure actually reads only costs it a register; missing one that a
    // closure does read would be wrong.
    //
    // Interned (NamePool) ids, not text -- a bundle-sized file keeps one of
    // these per function, tens of thousands of them, all pulling from the
    // same few thousand names, so an id set both dedupes across bodies and
    // costs a quarter the bytes per entry of a string in a hash set.
    FrozenIds captured;
    // Every identifier this body itself names, at its own top level or
    // nested inside it -- the superset `captured` folds into a caller's own
    // set when THIS body is the thing found nested (see collect_closure_names'
    // dropped-body fallback): a direct `return i;` here is not "captured"
    // from this body's own perspective (nothing nested in it reads `i`), but
    // it is exactly the reference a scan of an enclosing scope needs to see.
    FrozenIds all_names;
    // What summarize_free_names found for this body while it was still in
    // hand: the names it reads or writes without binding them, and whether the
    // scan met something it cannot see through. An enclosing function's own
    // scan reads this instead of walking a body that has been let go.
    // free_valid is false when the form that let the body go did not work it
    // out, and the reader then assumes the worst.
    FrozenIds free_names;
    bool free_valid = false;
    bool free_unknown = false;
    bool free_saw_eval = false;
    bool free_saw_class = false;
    // Whether a method body can reach `super` (method_body_references_super's
    // answer), filed while the body was in hand. Read only where a method's
    // [[HomeObject]] write is decided; false means "asked and no", and an
    // absent record means the write is kept.
    bool method_super_valid = false;
    bool method_references_super = true;
    // `eval` named anywhere in the body, nested or not: its text can reach any
    // binding here, so nothing may take a register.
    bool eval_anywhere = false;
    // `super` named anywhere in the body, which needs the environment bindings
    // that carry it.
    bool super_anywhere = false;
    // `eval` named inside something nested, which is the narrower question the
    // selective scan asks.
    bool eval_in_nested = false;
    // A class expression anywhere in the body. Its own body is a scope this
    // analysis does not enter, so the whole function falls back to keeping
    // every local in the environment rather than guessing.
    bool class_expression = false;
    // Where the body closes in the source, one past its `}`. Recorded so a
    // body read back later can be stepped over without being parsed: what a
    // skipped body would have said is already in this record.
    uint32_t body_end = 0;
    // Whether anything inside this body names something outside it -- the
    // answer closure_needs_outer_environment gives when it can see the body.
    // Recorded for the same reason as body_end: a body stepped over cannot be
    // asked, and a closure that reaches for nothing need not keep the scope it
    // was born in. Defaults to the safe answer, so a body whose parse never
    // wrote one down is treated as reaching outward.
    bool captures_outer = true;
    // Whether the body opens with a "use strict" directive. Recorded for the
    // same reason as body_end: a body stepped over cannot be asked.
    bool body_strict = false;
    // Made from the body's tokens, without parsing it (Parser::preparse_body): every name the body spells is in
    // captured, all_names and free_names alike, which says more than a parse would and never less. The body's own
    // compile wants better, so the parse that reads it back the first time it is called writes the record again
    // from what it read (Parser::parse_body_at).
    bool approximate = false;
};

class ScriptUnit {
public:
    static ExecutableRef<ScriptUnit> create(std::unique_ptr<ASTNode> root);

    void ref() const { ++ref_count_; }
    void unref() const { if (--ref_count_ == 0) delete this; }

    ASTNode* root() const { return root_.get(); }

    // The text the tree was parsed from. Function literals record a range into
    // it rather than each carrying its own copy of their own source: a nested
    // function's text is contained in every ancestor's, so copying meant the
    // same bytes stored once per nesting level.
    const std::string& source() const { return source_ ? *source_ : empty_source(); }
    // The name the script was given when it was run or compiled, which is what a frame of one of its functions
    // reports, wherever that function is called from. Empty until it has one.
    const std::string& filename() const { return filename_; }
    void set_filename(const std::string& name) { if (filename_.empty()) filename_ = name; }
    // The buffer itself, for a re-lex that must not copy it.
    const std::shared_ptr<const std::string>& source_ref() const { return source_; }

    // Whether a body can be rebuilt out of this unit. The source is what it is
    // rebuilt from, so a unit without one -- there is no path that makes a
    // deferred body without also recording the text it came from, but the
    // check costs nothing -- must keep its trees.
    bool can_reparse_bodies() const { return source_ && !source_->empty(); }
    void set_source(std::string src) { source_ = std::make_shared<const std::string>(std::move(src)); }
    // The buffer as it already is, for a caller that holds the same one.
    void set_source(std::shared_ptr<const std::string> src) { source_ = std::move(src); }
    std::string source_range(uint32_t start, uint32_t end) const {
        const std::string& s = source();
        if (start >= s.size() || end <= start) return std::string();
        if (end > s.size()) end = static_cast<uint32_t>(s.size());
        return s.substr(start, end - start);
    }
    // Only used to hand the tree over once the parse that BuildScope wrapped
    // has finished -- the unit must already exist for the stamping to work.
    void set_root(std::unique_ptr<ASTNode> root);

    // Open around parsing (or synthesising) a tree so the function-literal
    // nodes built inside it record which unit owns them. Stamping happens at
    // BUILD time, never at call time: a generator or async body resumes on a
    // separate execution path, so a "currently running unit" read at call time
    // would hand a literal the resumer's unit instead of its own.
    class BuildScope {
    public:
        explicit BuildScope(ScriptUnit* unit) : previous_(building_) { building_ = unit; }
        ~BuildScope() { building_ = previous_; }
        BuildScope(const BuildScope&) = delete;
        BuildScope& operator=(const BuildScope&) = delete;

    private:
        ScriptUnit* previous_;
    };

    // The unit being built right now, or null when a tree is built outside any
    // unit -- which is every path that has not been converted yet, and which
    // keeps taking its own clone.
    static ScriptUnit* building() { return building_; }

    // Re-parses one function body out of this unit's own SOURCE. Backs
    // FunctionExecutable's deferred bodies: a leaf body is dropped once its
    // analyses are cached and lexed back here the first time anything needs
    // the tree. Positions stay absolute -- the lexer is pointed at the same
    // buffer the whole script was parsed from and told where to stop -- so the
    // rebuilt tree reports the same lines the original did.
    std::unique_ptr<ASTNode> parse_body_from_source(const Position& start, uint32_t end_offset,
                                                    bool strict, bool is_generator, bool is_async,
                                                    bool concise = false);

    // The same idea, for one expression rather than a function body, and with
    // no owning unit at all: TapedExpression's own compile-time fallback,
    // when compile_tape_expr turns out not to support a tape it was
    // optimistically given (see TapedExpression's own comment). Static and
    // source-parameterized rather than an instance method, since a tape's
    // source range can never contain a nested function/class literal that
    // would need BuildScope/unit registration -- it needs nothing a
    // ScriptUnit instance would provide.
    static std::unique_ptr<ASTNode> parse_expression_from_source(
        std::shared_ptr<const std::string> source, const Position& start,
        uint32_t end_offset, bool strict, bool in_derived_constructor = false);

    // Where a function literal's executable is remembered. It used to live on
    // the literal's own node, which made the node's ADDRESS the key -- and a
    // body parsed back from the tokens comes back as different nodes, so the
    // executable was lost and a second one built for the same declaration.
    // The token the body opens at says the same thing and survives a rebuild,
    // so that is the key. A literal with no token range of its own (an arrow
    // with an expression body, a synthesized constructor) keeps its node-local
    // copy; there are a handful of those against thousands of these.
    // What the parser worked out about one function body while it was reading
    // it: the names anything nested inside it can see, which is what decides
    // whether a local may live in a register. Keyed the same way an executable
    // is, on where the body opens in the source, so a body parsed back later
    // finds the same entry.
    const std::unordered_map<uint32_t, BodyScopeInfo>& body_scopes() const { return body_scopes_; }
    const BodyScopeInfo* scope_info_at(uint32_t body_src) const {
        auto it = body_scopes_.find(body_src);
        return it == body_scopes_.end() ? nullptr : &it->second;
    }
    void set_scope_info_at(uint32_t body_src, BodyScopeInfo info) {
        body_scopes_[body_src] = std::move(info);
    }

    // Executables are kept per realm: a unit that several realms run (a Script compiled once and run in each)
    // would otherwise hand one realm's executable, and the feedback it learned, to another. The realm is the one
    // running, which is where a closure is instantiated.
    static uint64_t current_realm_id() { return g_current_realm ? g_current_realm->id() : 0; }
    // A node that keeps an executable of its own remembers which realm it was made for; this is that, cheaply.
    struct RealmStamp {
        const void* realm = nullptr;
        uint32_t epoch = 0;
        bool current() const { return realm == g_current_realm && epoch == Realm::death_epoch(); }
        void set() { realm = g_current_realm; epoch = Realm::death_epoch(); }
    };
    static uint64_t realm_key(uint32_t body_tok) {
        return (current_realm_id() << 32) | body_tok;
    }
    const ExecutableRef<FunctionExecutable>& executable_at(uint32_t body_tok) const {
        static const ExecutableRef<FunctionExecutable> kNone;
        auto it = executables_.find(realm_key(body_tok));
        return it == executables_.end() ? kNone : it->second;
    }
    void set_executable_at(uint32_t body_tok, ExecutableRef<FunctionExecutable> exe) {
        executables_[realm_key(body_tok)] = std::move(exe);
    }
    // A unit that several realms run (a compiled Script): the executables a node keeps for itself are then good for
    // one realm each, and the node checks. Off for every other unit, which has one run and pays nothing.
    bool shared() const { return shared_; }
    // Whether some body of this unit may have no record yet, or only one made from its tokens (BodyScopeInfo::approximate):
    // a parse that steps over bodies makes the missing ones from the tokens instead of reading them.
    bool lazy_records() const { return lazy_records_; }
    void set_lazy_records(bool on) { lazy_records_ = on; }
    // A body read back out of a shared unit (one more than one realm runs) is parsed by each realm's executable of its function, and by an executable
    // whose tree was let go after its compile and is asked for again. The tree is kept here from its first read and lent out: it is what its
    // source says, whoever reads it (what a node keeps for an executable or a template object is checked against the realm asking). Kept from
    // the first read rather than the second: a body is read again in the same realm often enough that keeping it costs less than reading it
    // twice, and the chunk compiled from it can then be lent to the next realm (ChunkDonor).
    // shared_body_at: the tree kept for the body that starts at `start`, or null.
    ASTNode* shared_body_at(uint32_t start);
    ASTNode* keep_shared_body(uint32_t start, std::unique_ptr<ASTNode> body);
    void mark_shared() { shared_ = true; }
    // Whether `body` is one of the trees this unit keeps for a body read more than once (keep_shared_body): such a tree lives as long as the
    // unit and is the one every realm's executable of its function reads.
    bool keeps_body(const ASTNode* body);

    // A compiled body other realms can copy instead of compiling it again (BytecodeChunk::copy_unrun). The bytecode a body compiles to does
    // not depend on the realm: only what the chunk learns as it runs does, and the executables of its closures. What is kept is a copy of the
    // chunk as its compile left it, with none of that (no executable, no cache that has learned anything), so it outlives the realm that
    // compiled it: the next page of a window, which comes after the last one is gone, copies it too. Kept per kept tree (keeps_body), and
    // checked against what the compile was given (`inputs`, and the chain of scopes around the function), which a copy must match. Its
    // constants are roots for as long as it is kept.
    struct ChunkDonor {
        std::unique_ptr<BytecodeChunk> chunk;
        std::string inputs;
        std::shared_ptr<const ClosureScopeChain> chain;
        ChunkDonor() = default;
        ChunkDonor(ChunkDonor&&) = default;
        ChunkDonor& operator=(ChunkDonor&&) = default;
        ~ChunkDonor();
    };
    // The donor kept for `body`, or null. Good until the unit goes.
    const ChunkDonor* chunk_donor(const ASTNode* body);
    void set_chunk_donor(const ASTNode* body, ChunkDonor donor);

    // A realm that is going: the executables made for it are let go.
    void drop_realm(uint64_t realm_id) {
        auto drop = [realm_id](auto& map) {
            for (auto it = map.begin(); it != map.end();) {
                if ((it->first >> 32) == realm_id) it = map.erase(it);
                else ++it;
            }
        };
        drop(executables_);
        drop(ctor_executables_);
    }
    // A class site has two: the class's own and the constructor it builds.
    const ExecutableRef<FunctionExecutable>& ctor_executable_at(uint32_t body_tok) const {
        static const ExecutableRef<FunctionExecutable> kNone;
        auto it = ctor_executables_.find(realm_key(body_tok));
        return it == ctor_executables_.end() ? kNone : it->second;
    }
    void set_ctor_executable_at(uint32_t body_tok, ExecutableRef<FunctionExecutable> exe) {
        ctor_executables_[realm_key(body_tok)] = std::move(exe);
    }

private:
    ScriptUnit() = default;
    ~ScriptUnit();

    std::unique_ptr<ASTNode> root_;
    std::shared_ptr<const std::string> source_;
    static const std::string& empty_source() { static const std::string e; return e; }
    // Built on the first deferred body this unit is asked for, then reused.
    // See executable_at.
    std::unordered_map<uint64_t, ExecutableRef<FunctionExecutable>> executables_;
    // See scope_info_at.
    std::unordered_map<uint32_t, BodyScopeInfo> body_scopes_;
    std::unordered_map<uint64_t, ExecutableRef<FunctionExecutable>> ctor_executables_;
    std::unordered_map<uint32_t, std::unique_ptr<ASTNode>> shared_bodies_;
    std::mutex shared_bodies_mu_;
    std::unordered_set<const ASTNode*> kept_bodies_;
    std::unordered_map<const ASTNode*, ChunkDonor> chunk_donors_;
    mutable uint32_t ref_count_ = 0;
    bool shared_ = false;
    bool lazy_records_ = false;
    std::string filename_;

    static constinit thread_local ScriptUnit* building_;
};

using ScriptUnitRef = ExecutableRef<ScriptUnit>;

}  // namespace Quanta
