/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_FUNCTION_EXECUTABLE_H
#define QUANTA_FUNCTION_EXECUTABLE_H

#include "quanta/core/vm/Bytecode.h"
#include "quanta/parser/NamePool.h"
#include "quanta/lexer/Token.h"
#include <chrono>
#include <memory>
#include <string_view>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Quanta {

struct BodyScopeInfo;
struct ClosureScopeChain;

class ASTNode;
class ScriptUnit;
class Parameter;
class Visitor;
class FunctionExecutable;

// Lightweight intrusive-refcounted smart pointer for FunctionExecutable --
// replaces std::shared_ptr<FunctionExecutable> (16 bytes: object pointer +
// separate control-block pointer) with a single 8-byte pointer, since every
// FunctionExecutable already has somewhere to keep its own count. Single-
// threaded, non-atomic refcount -- same "main thread only" model as the
// rest of the GC/heap machinery (see Heap's own single-writer comment).
// Deliberately narrow (not a general-purpose utility): only the operations
// Function::executable_/the AST nodes' cached_executable_ fields actually
// use, including the one-way FunctionExecutable -> const FunctionExecutable
// converting constructor those two need between them.
template <typename T>
class ExecutableRef {
public:
    ExecutableRef() = default;
    explicit ExecutableRef(T* p) : ptr_(p) { if (ptr_) ptr_->ref(); }
    ExecutableRef(const ExecutableRef& other) : ptr_(other.ptr_) { if (ptr_) ptr_->ref(); }
    ExecutableRef(ExecutableRef&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    template <typename U>
    ExecutableRef(const ExecutableRef<U>& other) : ptr_(other.get()) { if (ptr_) ptr_->ref(); }
    ~ExecutableRef() { if (ptr_) ptr_->unref(); }

    ExecutableRef& operator=(const ExecutableRef& other) {
        if (other.ptr_) other.ptr_->ref();
        if (ptr_) ptr_->unref();
        ptr_ = other.ptr_;
        return *this;
    }
    ExecutableRef& operator=(ExecutableRef&& other) noexcept {
        if (this != &other) {
            if (ptr_) ptr_->unref();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    T& operator*() const { return *ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }
    bool operator==(std::nullptr_t) const { return ptr_ == nullptr; }
    bool operator!=(std::nullptr_t) const { return ptr_ != nullptr; }
    // A pointer that takes no reference, and letting go of one without giving any back (FunctionExecutable::pin_for_closures).
    void adopt_uncounted(T* p) { ptr_ = p; }
    void forget_uncounted() { ptr_ = nullptr; }

private:
    T* ptr_ = nullptr;
    template <typename U> friend class ExecutableRef;
};

inline ExecutableRef<FunctionExecutable> make_executable_ref();

// Shared, decl-site-scoped data for every Function instance built from one
// function-literal/declaration/method AST node -- body/parameter_objects/
// parameters never change after construction (a durable clone made once,
// not borrowed: Program trees, and eval/new Function() parses, are
// destroyed the moment the statement that ran them returns, so nothing
// else keeps a borrowed subtree alive). bytecode_chunk/vm_incompatible/the
// four *_state fields are lazily populated at most once (on first CALL of
// any instance sharing this executable) and idempotent if ever recomputed
// (pure functions of body/params), so sharing them across every Function
// instance from the same site is safe even though they're written after
// construction. Nested function literals inside this body get their own
// separate FunctionExecutable, cached directly on their own AST node (see
// FunctionExpression::cached_executable_) -- so unlike the old per-outer-
// instance nested_chunk_cache_ this replaced, there's nothing to cache here
// about them.
// One function's parameters as the compiler needs to see them: a name and
// three questions each, plus the node for the few that carry something to run.
// A literal hands over its own nodes, all of them present; an executable hands
// over what it kept, which for a parameter that is only a name is nothing.
// The names of a function's parameters, kept in the name pool: four bytes for each and one pointer for the list, where a vector of strings was twenty-four bytes, the
// block for it, and thirty-two for each name (a function of a large page has one or two, and there are a hundred thousand of them).
class ParamNames {
public:
    ParamNames() = default;
    ParamNames(const ParamNames&) = delete;
    ParamNames& operator=(const ParamNames&) = delete;
    size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    const std::string& operator[](size_t i) const { return NamePool::text(ids_[i]); }
    void push_back(const std::string& name);
    ParamNames& operator=(const std::vector<std::string>& names) {
        ids_.reset();
        count_ = 0;
        for (const std::string& n : names) push_back(n);
        return *this;
    }
    class const_iterator {
    public:
        const_iterator(const ParamNames* list, size_t at) : list_(list), at_(at) {}
        const std::string& operator*() const { return (*list_)[at_]; }
        const_iterator& operator++() { ++at_; return *this; }
        bool operator!=(const const_iterator& o) const { return at_ != o.at_; }
        bool operator==(const const_iterator& o) const { return at_ == o.at_; }
    private:
        const ParamNames* list_;
        size_t at_;
    };
    const_iterator begin() const { return {this, 0}; }
    const_iterator end() const { return {this, count_}; }
private:
    std::unique_ptr<uint32_t[]> ids_;
    uint32_t count_ = 0;
};

struct ParamList {
    const std::vector<std::unique_ptr<Parameter>>* nodes = nullptr;
    const std::vector<std::string>* names = nullptr;  // null when nodes carry them
    const ParamNames* packed = nullptr;               // the names of an executable (instead of `names`)
    bool rest_last = false;

    size_t size() const;
    const std::string& name(size_t i) const;
    bool is_rest(size_t i) const;
    bool has_default(size_t i) const;
    bool has_pattern(size_t i) const;
    const ASTNode* default_value(size_t i) const;
    const ASTNode* pattern(size_t i) const;
    const Parameter* node(size_t i) const {
        return nodes && i < nodes->size() && (*nodes)[i] ? (*nodes)[i].get() : nullptr;
    }
    bool empty() const { return size() == 0; }

    // A literal hands over its own nodes, every one of them present.
    static ParamList from_nodes(const std::vector<std::unique_ptr<Parameter>>& v) {
        ParamList l;
        l.nodes = &v;
        return l;
    }
};

class FunctionExecutable {
public:
    FunctionExecutable();
    ~FunctionExecutable();
    FunctionExecutable(const FunctionExecutable&) = delete;
    FunctionExecutable& operator=(const FunctionExecutable&) = delete;

private:
    // mutable for the same reason bytecode_chunk and the *_state fields are:
    // a deferred body is populated on first use and the result is a pure
    // function of what was already recorded, so materializing it does not
    // change what this executable means.
    mutable std::unique_ptr<ASTNode> owned_body_;  // set only by adopt_body/ensure_body
    ExecutableRef<ScriptUnit> unit_;           // set only by borrow_body
    mutable ASTNode* body_ = nullptr;
    // Where the body ENDS in unit_'s source. Its start is body_start_ below,
    // recorded for its own reasons; the two together are what a deferred body
    // is rebuilt from. This used to be an index into the unit's token stream,
    // which meant that stream had to be kept for the life of the program --
    // tens of megabytes for a large script, against the few bytes the source
    // range costs.
    mutable uint32_t body_end_offset_ = 0;
    // Where the body begins in the source. Recorded when the body is attached
    // rather than read back off it, so a stack frame can say where a function
    // is without the tree still being there to ask -- which is the one thing
    // that kept every compiled body's AST alive for the whole run.
    mutable Position body_start_{1, 1, 0};

public:
    // Backs ExecutableRef<T> above -- intentionally not atomic, see that
    // template's own doc comment.
    void ref() const { ++ref_count_; }
    // (Where generated code finds the count: the optimizing tier takes a reference for each closure it makes in place.)
    static size_t jit_ref_count_offset() { return offsetof(FunctionExecutable, ref_count_); }
    void unref() const { if (--ref_count_ == 0) delete this; }
    // The closures a template makes one after another take no reference each: a dead one would have to be found and destroyed for the count alone, where a cell
    // that owns nothing is freed by its block's bitmap. One reference stands for all of them, taken by the first (pin_for_closures) and given back by the
    // first major collection that traces none (release_unreached_pins, after its sweep; what Function::trace_default reaches is noted here).
    void pin_for_closures() const;
    bool pinned() const { return pinned_; }
    void note_closure_reached() const { if (pinned_ && !__atomic_load_n(&closure_reached_, __ATOMIC_RELAXED)) __atomic_store_n(&closure_reached_, true, __ATOMIC_RELAXED); }
    static void forget_reached_pins();       // (a major cycle opens)
    static void release_unreached_pins();    // (and ends)
    static size_t jit_pinned_offset() { return offsetof(FunctionExecutable, pinned_); }

    // Field order below is deliberately grouped widest-first (pointers and
    // containers, then 4-byte counters, then the 1-byte flags last) so the
    // small members share one tail block instead of each forcing its own
    // alignment padding before the next 8-byte-aligned field.
    // The body is reached through body(). It is either owned outright
    // (adopt_body, for a tree nobody else keeps) or borrowed from the
    // ScriptUnit held alongside it (borrow_body). That is why the pointer is
    // private: there is no way to aim this at a node without also saying what
    // keeps that node alive, so a later eval-like path cannot quietly leave a
    // dangling body behind.
    // Where a body sits when there is no node to read it off: a literal whose
    // body was stepped over knows its own range and nothing else does.
    void set_body_range(const Position& start, uint32_t end_offset) {
        body_start_ = start;
        body_end_offset_ = end_offset;
    }
    // Whether this executable is reading a body out of a tree it does not
    // own, and so needs that tree kept.
    bool borrows_body() const { return body_ && !owned_body_; }
    void adopt_body(std::unique_ptr<ASTNode> node);
    // Owns the body and keeps the unit it was copied out of alive, so a
    // literal inside it can still report its own source text.
    void adopt_body_from(std::unique_ptr<ASTNode> node, const ExecutableRef<ScriptUnit>& unit);
    void borrow_body(const ExecutableRef<ScriptUnit>& unit, ASTNode* node);
    // Third form: keep the unit and the source range the body occupies in it,
    // but not the body. Only ever used for a LEAF body -- one holding no
    // nested literal -- because materializing rebuilds the subtree, and a
    // rebuilt inner literal would be a different node from the one its
    // executable is cached on.
    // The range comes from the body that is being dropped: adopt_body and
    // borrow_body both record it, so it is already known by the time anyone
    // decides to let the tree go.
    void defer_body(const ExecutableRef<ScriptUnit>& unit,
                    bool strict, bool is_generator, bool is_async, bool concise = false);
    // Reads the body, parsing it back from the unit's tokens if it was
    // deferred. Every consumer that needs a tree must come through here;
    // body() stays the raw accessor for the paths that only test for one.
    ASTNode* ensure_body() const;
    ASTNode* body() const { return body_; }
    const Position& body_start() const { return body_start_; }
    // What the parse worked out about the names in this body, if the tree it
    // came from is still around to have recorded it.
    const BodyScopeInfo* body_scope_info() const;
    bool has_body() const { return body_ != nullptr; }
    bool body_is_deferred() const { return body_deferred_ && body_ == nullptr; }
    // Lets go of a body that was read back, once it has become bytecode. A
    // body is deferred to save the tree, then read for the one thing that
    // needed it, and keeping it after that pays the read AND the memory.
    // Reading it again costs the same as the first time, and after compiling
    // almost nothing asks.
    bool release_rebuilt_body() const;

    // A parameter that is only a name needs no node: its name is in
    // `parameters` and everything else about it is one of these bits. The node
    // is kept only where there is something to run -- a default or a pattern --
    // which on a real script is a few hundred parameters out of tens of
    // thousands. Both vectors stay the same length so an index means the same
    // thing in either.
    // (Made when the first parameter with something to run comes: of a hundred thousand functions of a large page a few hundred have one, and an empty vector is twenty-four
    // bytes and, with a null for each name, a block of its own.) When it is there it has a place for each parameter.
    std::unique_ptr<std::vector<std::unique_ptr<Parameter>>> parameter_nodes_;
    ParamNames parameters;
    const std::vector<std::unique_ptr<Parameter>>& parameter_objects() const {
        return parameter_nodes_ ? *parameter_nodes_ : no_parameter_nodes();
    }
    const Parameter* parameter_node(size_t i) const {
        return parameter_nodes_ && i < parameter_nodes_->size() ? (*parameter_nodes_)[i].get() : nullptr;
    }
    static const std::vector<std::unique_ptr<Parameter>>& no_parameter_nodes();
    void note_parameter_node(bool keep);

    size_t param_count() const { return parameters.size(); }
    const std::string& param_name(size_t i) const { return parameters[i]; }
    // A rest parameter can only be the last one, so one bit says which
    // parameter is it rather than one bit per parameter.
    bool param_is_rest(size_t i) const {
        return has_rest_param_ && i + 1 == parameters.size();
    }
    // A node is kept only where there is something to run, so its presence is
    // the answer to both of these. Out of line: Parameter is only named here.
    bool param_has_default(size_t i) const;
    bool param_has_pattern(size_t i) const;
    // Adds one parameter, keeping the node only when it carries something to
    // run. `take` says whether this executable may own the node it is given.
    void add_parameter(const Parameter& p, bool copy);
    // Takes the node the caller already owns, keeping it only if it carries
    // something to run.
    void add_parameter_owned(std::unique_ptr<Parameter> p);
    // What the compiler is handed for this function's parameters.
    ParamList param_list() const;

    // unique_ptr, not shared_ptr: nothing ever co-owns a chunk. Both are
    // assigned once from a factory that already returns
    // unique_ptr<BytecodeChunk> (BytecodeCompiler::compile /
    // VM::compile_suspendable) and every reader takes a raw
    // `const BytecodeChunk*` out via .get(), so the second control-block
    // pointer shared_ptr carries was pure overhead.
    mutable std::unique_ptr<const BytecodeChunk> bytecode_chunk;

    // Generator/AsyncFunction/AsyncGeneratorFunction's own compiled form
    // (VM::compile_suspendable, not the plain call bytecode above -- it
    // supports mid-function suspend/resume) -- mirrors bytecode_chunk/
    // vm_incompatible exactly, just for the suspendable calling convention.
    // Lazily populated on first call of any instance sharing this executable,
    // idempotent if recomputed (pure function of body), so sharing across
    // every instance from the same decl site is safe. Plain (non-suspendable)
    // Function instances never touch these.
    mutable std::unique_ptr<const BytecodeChunk> suspendable_chunk;

    // Set once, in instantiate_closure, from the ClosureTemplate this
    // executable was built from -- same decl-site-constant, set-once-
    // shared-by-every-instance rationale as bytecode_chunk. Read back by
    // Function::call_default_impl's own lazy BytecodeCompiler::compile call,
    // which is the only place bytecode_chunk above is actually built. See
    // ClosureTemplate::outer_scope_chain's own comment.
    mutable std::shared_ptr<const ClosureScopeChain> outer_scope_chain;

private:
    // Intrusive list of every live executable, walked front-to-back by
    // gc_trace_roots(). Two inline pointers and no allocation, where a hash
    // set would cost a node plus a malloc per construction and a hash+erase
    // per destruction. Doubly linked so unlinking stays O(1): executables die
    // in arbitrary order, not LIFO.
    //
    // Two lists, not one: the executables a collection has something to look at (new ones, ones whose feedback changed since they were traced, ones with parameter
    // chunks, which have no signal of change) are on the pending list, and every other is on the settled list. A minor walks the pending list alone; a major, which opens a
    // new epoch and traces every chunk once, walks both. With the one list a minor walked every executable of the program (some 30000 for a large script) to find the
    // few that had changed.
    static constinit thread_local FunctionExecutable* live_head_;      // pending
    static constinit thread_local FunctionExecutable* settled_head_;
    // The next settled executable the incremental walk of a major has to trace. unlink_live moves it on when that executable leaves the list, so it never names one that is gone.
    static constinit thread_local FunctionExecutable* walk_cursor_;
    static constinit thread_local bool walk_active_;
    mutable FunctionExecutable* live_next_ = nullptr;
    mutable FunctionExecutable* live_prev_ = nullptr;
    void unlink_live() const;
    void link_live(FunctionExecutable*& head) const;
    void move_to_pending() const;
    void move_to_settled() const;
    bool has_parameter_chunks() const;
    // The realm that was running when this was made, which is whose cells its
    // chunks' feedback comes to name.
    class Realm* owner_realm_;

public:
    // Decl-site defaults for Function's own lazy "length"/toString() sources:
    // both are pure functions of body/params (source_text is the literal's own
    // source slice, declared_length is the ES6 spec length -- params before
    // the first rest/default), so every instance sharing this executable
    // wants the identical value. Mutable so callers holding an
    // ExecutableRef<const FunctionExecutable> (every Function instance) can
    // still populate them once. Native functions have no executable at all,
    // so their own per-instance equivalents live in NativeFunctionData
    // instead (see Function::native_data()).
    // Cut from the unit's source the first time anything asks, not when the
    // declaration is compiled. Every function carries the text of itself for
    // a toString() almost none of them receives, and on a real script that
    // came to more than the bytecode did.
    // (A pointer, made when something asks: of two hundred thousand executables on a large page none but a handful has one, and a string is 32 bytes.)
    mutable std::unique_ptr<std::string> source_text_cut_;
    mutable uint32_t source_start_ = 0;
    mutable uint32_t source_end_ = 0;

    // const for the same reason set_source_text is: both write the mutable
    // decl-site fields below, and every Function instance holds its executable
    // through an ExecutableRef<const FunctionExecutable>.
    void set_source_range(uint32_t start, uint32_t end) const {
        source_start_ = start;
        source_end_ = end;
    }
    const std::string& source_text() const;
    void set_source_text(std::string s) const {
        source_text_cut_ = std::make_unique<std::string>(std::move(s));
        source_end_ = source_start_;  // no longer wants cutting
    }

    // Decl-site default name -- almost always identical for every instance
    // sharing this executable (the constructor parameter or the static
    // binding/property-key NamedEvaluation infers), same sharing rationale
    // as source_text. The rare exception (a computed object-literal/class
    // property key whose runtime value differs across separate evaluations
    // of the same literal) is handled by Function's own per-instance
    // InstanceOverrides, not here -- see Function::set_name.
    // (Kept in the name pool, as the identifiers of the source are: four bytes where a string is thirty-two, and most functions of a page are called by a few hundred names.)
    class Name {
    public:
        Name() = default;
        Name& operator=(const std::string& text) { id_ = NamePool::intern(text); return *this; }
        Name& operator=(std::string_view text) { id_ = NamePool::intern(text); return *this; }
        Name& operator=(const char* text) { id_ = NamePool::intern(text); return *this; }
        operator const std::string&() const { return NamePool::text(id_); }
        const std::string& str() const { return NamePool::text(id_); }
        bool empty() const { return id_ == 0; }
        size_t size() const { return str().size(); }
        const char* c_str() const { return str().c_str(); }
        const char* data() const { return str().data(); }
        friend bool operator==(const Name& a, const std::string& b) { return a.str() == b; }
        friend bool operator==(const Name& a, const char* b) { return a.str() == b; }
        friend bool operator==(const Name& a, const Name& b) { return a.id_ == b.id_; }
    private:
        uint32_t id_ = 0;
    };
    mutable Name name;

    // uint32_t, not size_t: this is a formal parameter count (the compiler
    // itself refuses anything past 64 params). set_declared_length()/
    // get_declared_length() still take and return size_t.
    mutable uint32_t declared_length = 0;
    // Class field count for pre-sizing new instances' shape slots -- fixed by
    // the class body, so identical for every evaluation of the same class
    // declaration/expression (only ever set on a class constructor's own
    // executable; plain functions leave this at 0).
    mutable uint16_t construct_slot_hint = 0;
    mutable bool pinned_ = false;              // (see pin_for_closures)
    mutable bool closure_reached_ = false;
    mutable bool construct_seen = false;       // one object of it has been finished: a hint of 0 means that they have no properties
    mutable bool vm_incompatible = false;
    mutable bool suspendable_incompatible = false;
    // Set together with the token range below, describing the context the body
    // was originally parsed in -- a body's grammar depends on it, since yield
    // and await are identifiers or operators according to the enclosing kind.
    bool deferred_strict_ = false;
    // A concise arrow's body is one expression, so reading it back parses an
    // expression rather than a block.
    bool deferred_concise_ = false;
    bool deferred_generator_ = false;
    bool deferred_async_ = false;
    mutable bool body_deferred_ = false;
    // Whether the body now held was read back out of the source by ensure_body. Only such a body can be
    // let go again: any other tree (a class field's initializer, say) is not a range of the source that
    // reads back as a function body.
    mutable bool rebuilt_from_range_ = false;
    // Whether the body opens with a "use strict" directive. Read once, at the
    // moment the body is attached, so that resolving strict_directive_state
    // below never has to reach for the tree -- which is the whole point: a
    // ScriptUnit's tree is kept alive by any executable still needing it, so a
    // claim that outlives compilation keeps the entire parse tree resident.
    bool body_has_use_strict = false;

    // -1 unknown, 0 no, 1 yes -- see Function::call_default's own doc
    // comments on the fields these replace.
    mutable int8_t strict_directive_state = -1;
    mutable int8_t closure_props_state = -1;
    // -1 unknown, 0 body never names itself, 1 it does and needs a binding
    // for that name, 2 it does but the captured chain already carries one
    // (a same-named function declaration in an enclosing scope). Read by
    // call_tree_walker alone now: the register/env-mode paths reach a
    // named function expression's own self-reference the same way they
    // reach any other captured name, through outer_env -- instantiate_closure
    // already seeded that chain with a dedicated binding for exactly this
    // case (see needs_self_binding/closure_environment_ in language.cpp),
    // before either fast path ever asks. No gate term needed it.
    mutable int8_t self_name_state = -1;
    mutable int8_t super_marker_state = -1;
    // Whether this body can observe its own `arguments` object. The register
    // path already asks the chunk (needs_arguments); the tree-walker had no
    // equivalent and materialized one on every call, so a function that never
    // names `arguments` still paid for an Arguments object, its butterfly and
    // the descriptor map that retyping `length` forces.
    mutable int8_t needs_arguments_state = -1;

    // Every term of Function::call_default's register-mode gate that lives on
    // this executable, ANDed once. The gate used to read six fields across two
    // objects on every call, following a pointer into the chunk to ask one
    // question of it; this answers all of them from the line the executable is
    // already on. Recomputed by every write to an input rather than cached on
    // the calling Function: the inputs are shared by every instance of this
    // declaration site, so an instance-side cache would go stale when a
    // sibling changed one.
    mutable bool fast_gate = false;
    // Read on the register-mode path immediately after the gate, and both were
    // reached by chasing a pointer for a single bit: the strict flag one load
    // into the executable, uses_this two -- executable, then chunk. Cached
    // beside the gate so that path loads the executable once and answers all
    // three from the same line. Maintained here rather than at the reads for
    // the same reason the gate is: every write to an input already recomputes.
    mutable bool fast_strict = false;
    mutable bool fast_uses_this = false;
    mutable bool fast_uses_super = false;
    // Whether the body is nothing but a return of a constant, `this` or `this.name`
    // (VM::leaf_candidate). Kept here rather than read off the chunk so that a call
    // to any other function pays one test of a byte beside fast_gate, which that
    // call has just loaded, and not two dependent loads through the chunk.
    mutable bool fast_leaf = false;
    // Whether the last parameter is a rest one; see param_is_rest.
    bool has_rest_param_ = false;
    // The same question for the functions the compiler put in environment
    // mode. They cannot use the register-mode path -- their bindings live in a
    // real Environment, which the context has to own -- but everything the
    // general path does around that is decl-site constant, so it is answered
    // here once instead of per call.
    mutable bool fast_env_gate = false;
    // Set once, in instantiate_closure, from the ClosureTemplate this
    // executable was built from -- same decl-site-constant, set-once-
    // shared-by-every-instance rationale as outer_scope_chain above, and
    // read back by the same lazy BytecodeCompiler::compile call: a named
    // function expression's own instantiate_closure gives it a fresh
    // Environment holding only its own name (NamedEvaluation, spec 15.2.5),
    // set as its closure_environment_ in place of the scope it actually
    // closed over -- so a body compiled for this executable that reads an
    // outer name through the ancestor chain has one more hop to cross than
    // find_ancestor_slot's default math assumes. Grouped with the other
    // mutable bools just above rather than beside outer_scope_chain, where
    // it would pad the struct out past its own heap size class.
    mutable bool needs_self_binding = false;
    // Mirrors bytecode_chunk->has_nested_closures, cached beside the other
    // per-chunk bits this executable already answers from one line instead
    // of chasing the chunk pointer at every call. Read by call_default_impl's
    // fast_ctx/env_ctx paths to skip marking the outer environment chain
    // escaped: a chunk that never emits Op::CreateClosure on any branch can
    // never make that chain outlive the call, no matter which branch runs.
    mutable bool fast_no_closures = false;
    // The wider question fast_no_closures is a special case of: a call into
    // this chunk may run on its caller's Context (BytecodeChunk::
    // shares_caller_context). Closures it creates still escape the call, which
    // is why fast_no_closures is kept for the outer-environment escape mark.
    mutable bool fast_shared_ctx = false;
    // GC retrace staleness tracking (see trace_chunks_if_needed): 0 means
    // never traced -- Collector::current_major_epoch() never returns 0, so a
    // fresh executable always forces its first trace regardless of the dirty
    // flag below.
    mutable uint8_t gc_traced_epoch_ = 0;
    mutable bool gc_feedback_dirty_ = false;
    mutable uint32_t gc_minor_seen_ = 0;   // the minor collection (Collector::atomic_trace_serial) that traced the chunks last
    // On the pending list (see live_head_) rather than the settled one.
    mutable bool gc_in_pending_ = false;
    // Off both lists for good (detach_heap): unlink_live and the moves between the lists leave it where it is.
    mutable bool gc_detached_ = false;
    void recompute_fast_gate() const {
        fast_gate = !vm_incompatible && bytecode_chunk && !bytecode_chunk->env_mode &&
                    strict_directive_state >= 0 && closure_props_state == 0;
        fast_env_gate = !vm_incompatible && bytecode_chunk && bytecode_chunk->env_mode &&
                        strict_directive_state >= 0 &&
                        closure_props_state == 0;
        fast_strict = strict_directive_state == 1;
        fast_uses_this = bytecode_chunk && bytecode_chunk->uses_this;
        fast_uses_super = bytecode_chunk && bytecode_chunk->uses_super;
        fast_leaf = fast_gate && bytecode_chunk && VM::leaf_candidate(*bytecode_chunk);
        fast_no_closures = bytecode_chunk && !bytecode_chunk->has_nested_closures;
        fast_shared_ctx = bytecode_chunk && bytecode_chunk->shares_caller_context();
    }

    // GC-roots every live executable's compiled chunk, every cycle (minor
    // and major) -- called from Collector.cpp alongside Symbol::gc_trace_roots
    // and trace_atomics_gc_roots, the same "always-live global root" pattern.
    // Necessary despite executable ownership being plain C++ (intrusive)
    // refcounting, not GC-managed: an executable can outlive every Function
    // instance that ever shared it (cached forever on its owning AST node),
    // and bytecode_chunk's embedded constants are GC-managed cells that
    // would otherwise only be traced through some currently-LIVE Function
    // instance's trace(). If every sharer dies while the executable itself
    // survives, nothing would mark those constants and they'd be swept out
    // from under a still-alive, still-referencing chunk the next time some
    // new instance reuses it -- exactly the dangling-constant corruption
    // this registry prevents.
    // `settled_incrementally`: a new major epoch does not walk every settled executable here, in one go (a page of two hundred thousand of them made the first slice of a major seventeen
    // milliseconds, and up to thirty-five); it sets the walk up, and gc_settled_walk_step does it in the slices, and the cycle cannot end before it has been done.
    static void gc_trace_roots(Visitor& v, bool settled_incrementally = false);
    static bool gc_settled_walk_pending() { return walk_active_; }
    // QUANTA_GC_PROFILE: how many executables there are and what their compiled chunks hold.
    static void print_chunk_profile();
    // Traces settled executables until `deadline` (all that are left when `bounded` is false).
    static void gc_settled_walk_step(Visitor& v, std::chrono::steady_clock::time_point deadline, bool bounded);
    // Forgets what the chunks of `realm`'s executables (every executable, for null)
    // learned about cells. Feedback is a cache and is learned again; but these live as
    // long as the program text does, which is longer than the realm, and while they
    // name its cells the collector counts them as roots.
    static void drop_feedback_of(const class Realm* realm);
    // A heap that is retired (Collector::retire_heap): the executables made while it was the thread's heap leave both lists for good, so that no later
    // collection traces their chunks. Their constants and feedback name cells of that heap only, which the retirement frees, and functions among them
    // name Contexts its Isolate frees: a settled walk of a later Isolate's collection reached one (embed-test's frame-files test crashed in its last
    // collection). An executable a later heap's code has asked for (a function literal's cached one, ensure_shared_executable) is no longer the old heap's.
    static void detach_heap(const class Heap& heap);
    void note_used_by_current_heap() const;
    // The realm that parsed this, and so the one its functions belong to.
    class Realm* owner_realm() const { return owner_realm_; }
    // The unit whose tree this function was written in; none for one built another way (eval, new Function).
    const ScriptUnit* script_unit() const { return unit_.get(); }
    // The tree this function's body is read from belongs to a unit several realms run (the unit's own tree, or the one it keeps for a body
    // read more than once): it lives as long as the unit, and every realm's executable of this function reads that same tree.
    bool body_in_shared_unit() const;

    // Retraces this executable's chunks only if something could have changed
    // since the last time THIS METHOD traced them this major epoch: constants
    // are frozen at compile time (see BytecodeChunk::constants' doc comment)
    // and never need a second look, and feedback only changes via a learn_*
    // call that already reaches mark_feedback_dirty() alongside its existing
    // write_barrier(owner). Called ONLY from gc_trace_roots (below) -- NOT
    // from Function::trace_default (see trace_chunks_unconditional for that).
    // Sharing this one stamp between both callers was tried and reverted: a
    // burst of freshly-marked closures all sharing one executable (e.g. an
    // arrow literal re-created on every call of a hot recursive function)
    // each call trace_chunks_if_needed once per mark_step drain, and the
    // first one to run stamps epoch/dirty for the whole group -- starving
    // the rest of a chance to individually re-affirm reachability for
    // whatever THEY were about to newly mark. Two independent traces (one
    // gated, one not) is simpler to reason about than one shared stamp two
    // unrelated callers race to consume.
    void trace_chunks_if_needed(Visitor& v) const;
    // Same walk, unconditional -- used by Function::trace_default, which is
    // already gated by the sticky mark bit on the Function cell itself (only
    // runs for a freshly-marked-or-remembered instance this cycle), so it
    // does not need a second, independent skip on top of that.
    void trace_chunks_unconditional(Visitor& v) const;
    void mark_feedback_dirty() const {
        gc_feedback_dirty_ = true;
        if (!gc_in_pending_) move_to_pending();
    }

private:
    mutable uint32_t ref_count_ = 0;
    // Heap::id of the thread's heap when this was made (0: none, or used by the code of more than one heap since).
    mutable uint32_t owner_heap_id_ = 0;
};

// The `constructor() {}` a class without a written one runs.
ExecutableRef<FunctionExecutable> make_default_class_constructor_executable();

inline ExecutableRef<FunctionExecutable> make_executable_ref() {
    return ExecutableRef<FunctionExecutable>(new FunctionExecutable());
}

// One name a compiled function exposes to closures nested inside it: the
// same (slot, depth) BytecodeCompiler::EnvSlotInfo already computes for its
// own LdaEnvSlot/LdaEnvSlotAt reads, duplicated here (rather than shared
// with the compiler's private nested type) so this header does not need the
// compiler class definition. Only names with global_decl_count_ == 1 are
// ever collected into one of these maps -- sibling_safe_names_ entries are
// deliberately left out, since their (slot, depth) is only valid for reads
// that stay inside the one function that proved the disjointness, a proof
// this header has no way to redo for a nested closure crossing out of it.
struct ClosureSlotInfo { uint8_t slot; int depth; };

// One function's worth of ClosureSlotInfo, plus how to reach it from a
// closure nested directly inside it -- one link in the chain a compiled
// function hands to every closure literal it creates, so that closure's own
// compile (however much later that runs; see bytecode_chunk above) can
// resolve an outer read with Op::LdaEnvSlotAt instead of Op::LdaLookup.
//
// `outer` is this function's OWN chain (what it was given when it was
// itself compiled), reused as-is -- an ancestor's `slots` is shared, never
// copied, so building a child's chain costs exactly one new map (this
// function's own names) no matter how deep the nesting already is.
//
// A read walks the chain accumulating `entry_hop`s until a layer's `slots`
// has the name, then answers with (running total) - depth. `entry_hop`
// exists because Function::closure_environment_ captures exactly the
// Environment active at CreateClosure time -- one hop from a closure's own
// entry_env always lands exactly there, and from there the ordinary intra-
// function hop count (that layer's own env_depth_ at creation minus the
// target's recorded depth) takes over. See BytecodeCompiler::build_child_
// chain for where `entry_hop` (1 + the creation-time env_depth_) is set.
//
// `ambiguous` is every OTHER name this layer's own function declares --
// present but left out of `slots` because global_decl_count_ found more
// than one declaration and nothing here re-proves disjointness for a
// closure escaping the function (see ClosureSlotInfo). A layer whose
// function declares `x` at all -- exposed or not -- is exactly where a
// read of `x` written INSIDE that function has to resolve, so finding the
// name in `ambiguous` has to stop the walk (fall back to Op::LdaLookup),
// never skip to an unrelated same-named declaration further out. Without
// this, two functions that happen to reuse a short name (every minifier's
// output) could make a nested closure's `x` resolve to a completely
// different `x` several scopes out.
// The two name sets of a layer (`slots` and `ambiguous` above) in one table: the names packed in one string and a
// sorted 12-byte record for each, in place of a hash node per name (about 70 bytes each) and a bucket array.
struct ClosureNameTable {
    struct Entry { uint32_t offset; uint16_t length; uint8_t slot; uint8_t exposed; int32_t depth; };
    std::string chars;
    std::vector<Entry> entries;  // sorted by name
    // Adds a name: exposed ones carry (slot, depth), the others only stop the walk. Call Finish() after the last.
    void Add(const std::string& name, bool exposed, ClosureSlotInfo info);
    void Finish();
    // Null when the layer's function does not declare the name at all.
    const Entry* Find(std::string_view name) const;
};

struct ClosureScopeChain {
    std::shared_ptr<const ClosureScopeChain> outer;
    std::shared_ptr<const ClosureNameTable> names;
    int entry_hop = 0;
    // The function this layer was built for is a named function expression, so
    // its closure environment is a wrapper holding only its own name, one hop
    // between its own scope and the layer outside it. A reader that is that
    // function accounts for the wrapper itself; a reader further in has to cross
    // it on the way to any layer past this one.
    bool child_has_self_name_wrapper = false;
    // The function that built this layer runs in an environment of its own. A
    // register-mode one has none (its calls point the context at its closure
    // environment), so the next layer out's entry_hop, whose "+1" crosses from
    // that function's own entry environment into its closure environment,
    // overcounts by one for it. A read that walked one hop too far could land on
    // an unrelated environment that happens to hold the same name at the same
    // slot -- every minified function's first parameter `e` sits in slot 0.
    bool owner_has_env = true;
    // This layer's function, or one further out, can have its scopes changed while it runs: a direct eval of its own (which can declare a name
    // in its scope), or a `with`. A closure below it cannot take its lookups for ones every closure of it answers alike.
    bool dynamic = false;
};

// Everything instantiating a function literal needs that is fixed by the
// literal's own source text: computed once per decl site, cached on the AST
// node, shared by every instantiation. The other half of instantiation reads
// the Context (the enclosing `this`/new.target an arrow captures, strict-mode
// inheritance, the self-reference Environment a named function expression
// gets) and stays in instantiate_closure.
//
// This is what Op::CreateClosure holds instead of an ASTNode*, so a compiled
// function no longer needs its own AST alive just to build its closures
// (V8's CreateClosure reads a SharedFunctionInfo the same way).
struct ClosureTemplate {
    // Which literal form this stands in for. The four differ in small fixed
    // ways -- only the declaration and the sync arrow link Function.prototype
    // explicitly, only a function expression installs the strict
    // caller/arguments throwers, only the sync arrow captures new.target --
    // so the form is carried rather than unified. Merging them would be a
    // behavior change wearing a refactor's clothes.
    enum class Form : uint8_t { FunctionExpr, Arrow, AsyncFunctionExpr, Declaration };

    ExecutableRef<FunctionExecutable> executable;
    std::string name;
    Form form = Form::FunctionExpr;
    bool is_async = false;
    bool is_generator = false;
    bool is_arrow = false;
    bool is_method_shorthand = false;  // spec 14.3.9: no .prototype, not a constructor
    bool needs_self_binding = false;   // named function expression: immutable self-reference
    // A class's constructor, method, field initializer or static block: the class definition gives it its private names.
    bool is_class_element = false;
    // Set only where closure_needs_outer_environment actually ran and said no
    // -- not where a form simply reproduces what it used to do. That is the
    // difference between "we know nothing is captured" and "this form never
    // pinned anything anyway", and only the first may drop the scope.
    bool capture_free = false;
    bool needs_outer_env = true;       // closure_needs_outer_environment, or the
                                       // unconditional pin the other forms always took
    bool body_is_strict = false;       // "use strict" directive in the body itself
    // Annex B.3.3 for a function declared in a block of sloppy code: CopyOut also assigns the function to the
    // enclosing var of the same name when the block is entered; BlockOnly (the extension would collide with a
    // lexical binding) leaves it in the block. None is every other declaration.
    enum class AnnexB : uint8_t { None, CopyOut, BlockOnly };
    AnnexB annexb = AnnexB::None;
    bool has_direct_eval = false;
    uint32_t declared_length = 0;
    // What the enclosing function's own compile pass exposes of its outer-
    // reachable names, for this literal's own (later, possibly much later --
    // see bytecode_chunk) compile to resolve captures through LdaEnvSlotAt
    // instead of LdaLookup. Null for a capture_free template (walks straight
    // to the outermost environment, so no intermediate layer's slots apply)
    // or one built somewhere static resolution is not sound (with/eval on
    // the path -- see the closure_template_for call sites). Copied onto
    // the executable in instantiate_closure, since that is where compile()
    // is eventually invoked from.
    std::shared_ptr<const ClosureScopeChain> outer_scope_chain;
    // How a chunk copied for another realm (BytecodeChunk::copy_unrun) makes this template's executable again, so each realm's closures
    // get that realm's own. None: it cannot, and the chunk is not copied. Literal: closure_template_for(literal). ClassConstructor: the
    // same, then given the class's text. DefaultConstructor: an empty one carrying the class's text. OwnedBody: a function of its own
    // around a copy of `literal` (a field's initializer, a static block). `klass` is the class (a ClassDeclaration) for the last three.
    enum class Remake : uint8_t { None, Literal, ClassConstructor, DefaultConstructor, OwnedBody };
    Remake remake = Remake::None;
    const ASTNode* literal = nullptr;
    const ASTNode* klass = nullptr;

    // Whether the closure this describes has to hold the Context that created
    // it. A plain function, method or arrow reaches everything it needs through
    // the environment it captures; a generator or async body is resumed through
    // that Context, and a function with no file of its own reads the file it was
    // running from it (CallStackFrame::file).
    bool needs_own_context() const;
    // Function::make_plain_closure's own answer to whether this is its kind: 0 not yet asked, 1 it is, 2 it is not.
    mutable uint8_t plain_closure_state = 0;
    // A copy of the first closure make_plain_closure made from this template, for the optimizing tier to make the next ones in place (Function::kClosureImageWords
    // words: the function's own bytes with is_strict_ clear, then the realm it belongs to). Made once, on the thread that runs the code, and never changed: null
    // until then, and for a template whose closures take the context that makes them or walk to the outermost scope.
    mutable std::unique_ptr<uint64_t[]> jit_image;
    // The same for a sync arrow (make_plain_arrow's first one): its `this` and its context are the maker's, written over the copy when one is made.
    mutable std::unique_ptr<uint64_t[]> jit_arrow_image;
};

}

#endif
