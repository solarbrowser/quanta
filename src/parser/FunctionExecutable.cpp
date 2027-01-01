/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <cstdlib>
#include "quanta/parser/FunctionExecutable.h"
#include "quanta/parser/AST.h"
#include "quanta/parser/ScriptUnit.h"
#include "quanta/core/runtime/StackFloor.h"
#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#endif
#include "quanta/core/vm/Bytecode.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Heap.h"

namespace Quanta {

bool ClosureTemplate::needs_own_context() const {
    if (is_generator || is_async) return true;
    const ScriptUnit* unit = executable ? executable->script_unit() : nullptr;
    return !unit || unit->filename().empty();
}

// Bigger in-struct than a hash-set registry would need, but with no
// per-executable allocation at all: the intrusive links below cost less than
// a set node plus its share of the bucket array.
#if defined(__GLIBCXX__)
// Grew by a borrowed-body pointer and the ScriptUnitRef that keeps it alive.
// Paid once per function literal, against a body that is no longer copied.
// Then by the deferred-body state (a token index and the parse context the
// body needs rebuilding in): 16 bytes each, so ~190KB across a bundle's worth
// of literals, against the megabytes of parse tree those literals stop
// holding. See defer_body. The body's start position is here for the same
// trade in the same direction: eight more bytes per executable, so that
// nothing has to keep a whole tree alive just to say what line a function is
// on. And by where the literal's own text sits, for the same trade again:
// four bytes each against the copy of that text every declaration used to
// carry for a toString() almost none of them receives.
// Then by outer_scope_chain (a shared_ptr, 16 bytes): unlike the fields
// above, which are per-executable-instance costs multiplying with a whole
// program's function count, this one is a much smaller trade -- a decl site
// only ever gets ONE FunctionExecutable (shared by every instantiation), so
// the cost scales with source size, not with runtime closure-creation
// count, the way Function's own byte budget does. 224 and 240 were both
// exact Heap::kSizeClasses entries, landing cleanly on the next class rather
// than paying for slack an in-between size would waste.
// Then by gc_traced_epoch_/gc_feedback_dirty_ (2 bytes, but the existing
// mutable-bool cluster had only 1 spare byte before its own alignment
// boundary, so this crosses into a new one): lets trace_chunks_if_needed
// skip a chunk whose feedback hasn't changed since it was last traced this
// GC major epoch, instead of every live executable's chunk being walked on
// every single minor collection unconditionally -- see FunctionExecutable.h.
// Eight bytes per decl site is negligible next to that.
// Then by owner_realm_ (8 bytes): which realm's cells the chunks' feedback names.
static_assert(sizeof(FunctionExecutable) == 192);  // (the size class it was in already at 184; gc_minor_seen_ fills it)
#else
static_assert(sizeof(FunctionExecutable) <= 256);
#endif

constinit thread_local FunctionExecutable* FunctionExecutable::live_head_ = nullptr;
constinit thread_local FunctionExecutable* FunctionExecutable::settled_head_ = nullptr;
constinit thread_local FunctionExecutable* FunctionExecutable::walk_cursor_ = nullptr;
constinit thread_local bool FunctionExecutable::walk_active_ = false;

void FunctionExecutable::unlink_live() const {
    if (gc_detached_) return;
    if (walk_cursor_ == this) walk_cursor_ = live_next_;
    if (live_prev_) live_prev_->live_next_ = live_next_;
    else (gc_in_pending_ ? live_head_ : settled_head_) = live_next_;
    if (live_next_) live_next_->live_prev_ = live_prev_;
    live_next_ = live_prev_ = nullptr;
}

void FunctionExecutable::link_live(FunctionExecutable*& head) const {
    live_prev_ = nullptr;
    live_next_ = head;
    if (head) head->live_prev_ = const_cast<FunctionExecutable*>(this);
    head = const_cast<FunctionExecutable*>(this);
}

void FunctionExecutable::move_to_pending() const {
    if (gc_detached_) return;
    unlink_live();
    gc_in_pending_ = true;
    link_live(live_head_);
}

void FunctionExecutable::move_to_settled() const {
    if (gc_detached_) return;
    unlink_live();
    gc_in_pending_ = false;
    link_live(settled_head_);
}

void ParamNames::push_back(const std::string& name) {
    auto grown = std::make_unique<uint32_t[]>(count_ + 1);
    for (uint32_t i = 0; i < count_; ++i) grown[i] = ids_[i];
    grown[count_] = NamePool::intern(name);
    ids_ = std::move(grown);
    ++count_;
}

const std::vector<std::unique_ptr<Parameter>>& FunctionExecutable::no_parameter_nodes() {
    static const std::vector<std::unique_ptr<Parameter>> none;
    return none;
}

bool FunctionExecutable::has_parameter_chunks() const {
    for (const auto& p : parameter_objects()) {
        if (p && (p->default_chunk() || p->pattern_chunk())) return true;
    }
    return false;
}

FunctionExecutable::FunctionExecutable() : owner_realm_(g_current_realm) {
    if (const Heap* heap = Heap::active_or_null()) owner_heap_id_ = heap->id();
    gc_in_pending_ = true;
    link_live(live_head_);
}

FunctionExecutable::~FunctionExecutable() {
    unlink_live();
}

bool FunctionExecutable::param_has_default(size_t i) const {
    const Parameter* p = parameter_node(i);
    return p && p->has_default();
}

bool FunctionExecutable::param_has_pattern(size_t i) const {
    const Parameter* p = parameter_node(i);
    return p && p->has_destructuring();
}

size_t ParamList::size() const {
    return packed ? packed->size() : names ? names->size() : (nodes ? nodes->size() : 0);
}
const std::string& ParamList::name(size_t i) const {
    static const std::string kEmpty;
    if (packed) return (*packed)[i];
    if (names) return (*names)[i];
    const Parameter* p = node(i);
    return p && p->get_name() ? p->get_name()->get_name() : kEmpty;
}
bool ParamList::is_rest(size_t i) const {
    if (const Parameter* p = node(i)) return p->is_rest();
    return rest_last && i + 1 == size();
}
bool ParamList::has_default(size_t i) const {
    const Parameter* p = node(i);
    return p && p->has_default();
}
bool ParamList::has_pattern(size_t i) const {
    const Parameter* p = node(i);
    return p && p->has_destructuring();
}
const ASTNode* ParamList::default_value(size_t i) const {
    const Parameter* p = node(i);
    return p ? p->get_default_value() : nullptr;
}
const ASTNode* ParamList::pattern(size_t i) const {
    const Parameter* p = node(i);
    return p ? p->get_destructuring_pattern() : nullptr;
}

ParamList FunctionExecutable::param_list() const {
    ParamList l;
    l.nodes = &parameter_objects();
    l.packed = &parameters;
    l.rest_last = has_rest_param_;
    return l;
}

// Before a parameter is added: the list of nodes is made when the first one that has something to run comes, with a null for each parameter there is.
void FunctionExecutable::note_parameter_node(bool keep) {
    if (parameter_nodes_ || !keep) return;
    parameter_nodes_ = std::make_unique<std::vector<std::unique_ptr<Parameter>>>();
    for (size_t i = 0; i < parameters.size(); ++i) parameter_nodes_->push_back(nullptr);
}

void FunctionExecutable::add_parameter_owned(std::unique_ptr<Parameter> p) {
    if (!p) return;
    if (p->is_rest()) has_rest_param_ = true;
    const bool keep = p->has_default() || p->has_destructuring();
    note_parameter_node(keep);
    parameters.push_back(p->get_name() ? p->get_name()->get_name() : std::string());
    if (parameter_nodes_) parameter_nodes_->push_back(keep ? std::move(p) : nullptr);
}

void FunctionExecutable::add_parameter(const Parameter& p, bool copy) {
    if (p.is_rest()) has_rest_param_ = true;
    // Only a parameter with something to run keeps its node; a name and a bit
    // say everything about the rest of them.
    const bool keep = p.has_default() || p.has_destructuring();
    note_parameter_node(keep);
    parameters.push_back(p.get_name() ? p.get_name()->get_name() : std::string());
    if (parameter_nodes_) {
        parameter_nodes_->push_back(keep && copy ? std::unique_ptr<Parameter>(static_cast<Parameter*>(p.clone().release())) : std::unique_ptr<Parameter>());
    }
}

namespace {
std::vector<const FunctionExecutable*>& pinned_executables() {
    static thread_local auto* list = new std::vector<const FunctionExecutable*>();      // (never destroyed: the thread's heaps may still be closing)
    return *list;
}
}

void FunctionExecutable::pin_for_closures() const {
    if (pinned_) return;
    pinned_ = true;
    closure_reached_ = true;      // (made while a major is open, it is kept to the next)
    ref();
    pinned_executables().push_back(this);
}

void FunctionExecutable::forget_reached_pins() {
    for (const FunctionExecutable* exe : pinned_executables()) exe->closure_reached_ = false;
}

void FunctionExecutable::release_unreached_pins() {
    auto& list = pinned_executables();
    std::vector<const FunctionExecutable*> gone;
    std::erase_if(list, [&](const FunctionExecutable* exe) {
        if (exe->closure_reached_) return false;
        exe->pinned_ = false;
        gone.push_back(exe);
        return true;
    });
    for (const FunctionExecutable* exe : gone) exe->unref();      // (which can delete it, and with it others' templates)
}

void FunctionExecutable::detach_heap(const Heap& heap) {
    const uint32_t id = heap.id();
    for (FunctionExecutable** head : {&live_head_, &settled_head_}) {
        for (FunctionExecutable* exe = *head; exe;) {
            FunctionExecutable* next = exe->live_next_;
            if (exe->owner_heap_id_ == id) {
                exe->unlink_live();
                exe->gc_detached_ = true;
            }
            exe = next;
        }
    }
}

void FunctionExecutable::note_used_by_current_heap() const {
    if (!owner_heap_id_) return;
    const Heap* heap = Heap::active_or_null();
    if (!heap || heap->id() != owner_heap_id_) owner_heap_id_ = 0;
}

void FunctionExecutable::drop_feedback_of(const Realm* realm) {
    for (FunctionExecutable* head : {live_head_, settled_head_}) {
        for (FunctionExecutable* exe = head; exe; exe = exe->live_next_) {
            if (realm && exe->owner_realm_ != realm) continue;
            if (exe->bytecode_chunk) exe->bytecode_chunk->drop_feedback();
            if (exe->suspendable_chunk) exe->suspendable_chunk->drop_feedback();
            for (const auto& p : exe->parameter_objects()) {
                if (!p) continue;
                if (p->default_chunk()) p->default_chunk()->drop_feedback();
                if (p->pattern_chunk()) p->pattern_chunk()->drop_feedback();
            }
        }
    }
}

void FunctionExecutable::print_chunk_profile() {
    size_t n = 0, with_chunk = 0, jitted = 0, total = 0, parts[8] = {}, slots = 0, learned = 0;
    for (FunctionExecutable* head : {live_head_, settled_head_}) {
        for (FunctionExecutable* exe = head; exe; exe = exe->live_next_) {
            n++;
            if (exe->bytecode_chunk) { for (const auto& sl : exe->bytecode_chunk->feedback) { slots++; if (sl.peek()) learned++; } }
            if (exe->bytecode_chunk) { with_chunk++; if (exe->bytecode_chunk->jit) jitted++; total += exe->bytecode_chunk->approx_bytes(parts); }
        }
    }
    std::fprintf(stderr, "[gc-prof] feedback slots=%zu learned=%zu sizeof(slot)=%zu sizeof(body)=%zu\n", slots, learned, sizeof(FeedbackSlot), sizeof(FeedbackBody));
    std::fprintf(stderr, "[gc-prof] executables=%zu with_chunk=%zu jitted=%zu chunk_bytes=%zu KB (code+positions %zu, constants+names %zu, feedback %zu, caches %zu, jit %zu KB)\n", n, with_chunk, jitted, total / 1024, parts[0] / 1024, parts[1] / 1024, parts[2] / 1024, parts[3] / 1024, parts[4] / 1024);
}

void FunctionExecutable::gc_settled_walk_step(Visitor& v, std::chrono::steady_clock::time_point deadline, bool bounded) {
    size_t traced = 0;
    while (walk_cursor_) {
        FunctionExecutable* exe = walk_cursor_;
        walk_cursor_ = exe->live_next_;  // (before the tracing: it does not move anything between lists)
        exe->trace_chunks_if_needed(v);
        if (bounded && (++traced & 63) == 0 && std::chrono::steady_clock::now() >= deadline) break;
    }
    if (!walk_cursor_) walk_active_ = false;
}

void FunctionExecutable::gc_trace_roots(Visitor& v, bool settled_incrementally) {
    // A new major epoch means every chunk is to be traced once more (and the marks it left on cells are gone); within the epoch, only what changed.
    static constinit thread_local uint8_t walked_epoch = 0;
    const uint8_t epoch = Collector::current_major_epoch();
    if (epoch != walked_epoch) {
        walked_epoch = epoch;
        if (settled_incrementally) {
            walk_cursor_ = settled_head_;
            walk_active_ = walk_cursor_ != nullptr;
        } else {
            for (FunctionExecutable* exe = settled_head_; exe; exe = exe->live_next_) exe->trace_chunks_if_needed(v);
        }
    }
    for (FunctionExecutable* exe = live_head_; exe;) {
        FunctionExecutable* next = exe->live_next_;
        exe->trace_chunks_if_needed(v);
        // Traced and nothing to come back for: off the list a minor walks. (One with parameter chunks has no signal of change, so it stays.)
        if (!exe->has_parameter_chunks()) exe->move_to_settled();
        exe = next;
    }
}

// Parameter default/pattern chunks always run with owner == nullptr
// (run_default_value/run_pattern_binder never pass one) and rooted == false
// (their chunks never set script_mode), so none of the GC-cell-bearing
// learn_* paths in Interpreter.cpp populate them. They carry no per-write
// dirty signal, so both trace methods below always retrace them, exactly as
// gc_trace_roots did before this change. A suspendable function's
// parameter defaults are chunks of their own, reached from nothing else.
static void trace_parameter_chunks(const std::vector<std::unique_ptr<Parameter>>& parameter_objects, Visitor& v) {
    for (const auto& p : parameter_objects) {
        if (!p) continue;
        if (p->default_chunk()) p->default_chunk()->trace(v);
        if (p->pattern_chunk()) p->pattern_chunk()->trace(v);
    }
}

void FunctionExecutable::trace_chunks_if_needed(Visitor& v) const {
    const uint8_t epoch = Collector::current_major_epoch();
    if (gc_traced_epoch_ != epoch || gc_feedback_dirty_) {
        if (bytecode_chunk) bytecode_chunk->trace(v);
        if (suspendable_chunk) suspendable_chunk->trace(v);
        gc_traced_epoch_ = epoch;
        gc_feedback_dirty_ = false;
    }
    trace_parameter_chunks(parameter_objects(), v);
}

void FunctionExecutable::trace_chunks_unconditional(Visitor& v) const {
    // Every closure of this code asks: in one minor collection the first answer covers them all (the chunks are the code's, not the closure's).
    if (const uint32_t serial = Collector::atomic_trace_serial()) {
        if (gc_minor_seen_ == serial) return;
        gc_minor_seen_ = serial;
    }
    if (bytecode_chunk) bytecode_chunk->trace(v);
    if (suspendable_chunk) suspendable_chunk->trace(v);
    trace_parameter_chunks(parameter_objects(), v);
}

// Both body setters funnel through here: the directive is a fact about the
// tree, so it is read while the tree is certainly in hand rather than on the
// first call, which is what used to make Function::call reach for it.
static bool opens_with_use_strict(const ASTNode* node) {
    return node && node->get_type() == ASTNode::Type::BLOCK_STATEMENT &&
           static_cast<const BlockStatement*>(node)->has_use_strict_directive();
}

void FunctionExecutable::adopt_body_from(std::unique_ptr<ASTNode> node,
                                        const ExecutableRef<ScriptUnit>& unit) {
    adopt_body(std::move(node));
    unit_ = unit;
}

void FunctionExecutable::adopt_body(std::unique_ptr<ASTNode> node) {
    owned_body_ = std::move(node);
    unit_ = ExecutableRef<ScriptUnit>();
    body_ = owned_body_.get();
    if (body_) { body_start_ = body_->get_start(); body_end_offset_ = body_->get_end().offset; }
    body_has_use_strict = opens_with_use_strict(body_);
}

void FunctionExecutable::defer_body(const ExecutableRef<ScriptUnit>& unit,
                                   bool strict, bool is_generator, bool is_async,
                                   bool concise) {
    owned_body_.reset();
    unit_ = unit;
    body_ = nullptr;
    body_deferred_ = true;
    deferred_strict_ = strict;
    deferred_generator_ = is_generator;
    deferred_async_ = is_async;
    deferred_concise_ = concise;
    body_has_use_strict = strict;
}

bool FunctionExecutable::release_rebuilt_body() const {
    if (!rebuilt_from_range_ || !owned_body_ || !unit_ || body_end_offset_ <= body_start_.offset) return false;
    rebuilt_from_range_ = false;
    owned_body_.reset();
    body_ = nullptr;
    body_deferred_ = true;
    return true;
}

namespace {

// Reads a body back on a stack of its own. A fiber's stack is a couple of
// megabytes, and a body read back while one runs is read back over there; a
// long minified function does not fit in what is left of it.
struct BigStackRead {
    ScriptUnit* unit;
    const Position* start;
    uint32_t end;
    bool strict, generator, async, concise;
    std::unique_ptr<ASTNode> result;
};

std::unique_ptr<ASTNode> parse_body_on_big_stack(BigStackRead& job) {
#if defined(__unix__) || defined(__APPLE__)
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return nullptr;
    pthread_attr_setstacksize(&attr, size_t{256} << 20);
    pthread_t thread;
    auto entry = [](void* arg) -> void* {
        auto* j = static_cast<BigStackRead*>(arg);
        j->result = j->unit->parse_body_from_source(*j->start, j->end, j->strict, j->generator,
                                                    j->async, j->concise);
        return nullptr;
    };
    const int rc = pthread_create(&thread, &attr, entry, &job);
    pthread_attr_destroy(&attr);
    if (rc != 0) return nullptr;
    pthread_join(thread, nullptr);
    return std::move(job.result);
#else
    (void)job;
    return nullptr;
#endif
}

}  // namespace

ASTNode* FunctionExecutable::ensure_body() const {
    if (body_) return body_;
    if (!body_is_deferred() || !unit_) return nullptr;
    // Deliberately not adopt_body: that clears unit_, and the unit still backs
    // the source text this executable reports. The tree is owned outright from
    // here on -- the token range has done its job.
    // Lexed back out of the source it came from, using the range recorded when
    // the body was attached. The token stream that produced it does not have to
    // still exist -- which is the point: for a multi-megabyte script it ran to
    // tens of megabytes and was kept for the life of the program.
    // A shared unit lends the tree of a body read before (see ScriptUnit::shared_body_at).
    static const bool share_bodies = [] { const char* e = std::getenv("QUANTA_SHARE_BODIES"); return !e || e[0] != '0'; }();
    const bool share = share_bodies && unit_->shared();
    const uint32_t share_key = body_start_.offset;
    if (share) {
        if (ASTNode* kept = unit_->shared_body_at(share_key)) {
            owned_body_.reset();
            body_ = kept;
            body_start_ = body_->get_start();
            body_end_offset_ = body_->get_end().offset;
            body_deferred_ = false;
            rebuilt_from_range_ = false;
            return body_;
        }
    }
    auto parsed = unit_->parse_body_from_source(body_start_, body_end_offset_, deferred_strict_,
                                                deferred_generator_, deferred_async_,
                                                deferred_concise_);
    if (!parsed && current_stack_floor()) {
        BigStackRead job{unit_.get(), &body_start_, body_end_offset_, deferred_strict_,
                         deferred_generator_, deferred_async_, deferred_concise_, nullptr};
        parsed = parse_body_on_big_stack(job);
    }
    if (!parsed) {
        // Left deferred on purpose. A rebuild that did not finish is not the
        // same thing as a function without a body, and whoever asked has to be
        // able to tell them apart -- clearing the flag here made a failed
        // rebuild look like an empty function, which then quietly returned
        // undefined. Staying deferred also lets a later call try again, which
        // matters because the one way this fails is running out of stack, and
        // how much there is depends on where the call came from.
        return nullptr;
    }
    if (share) {
        owned_body_.reset();
        body_ = unit_->keep_shared_body(share_key, std::move(parsed));
        body_start_ = body_->get_start();
        body_end_offset_ = body_->get_end().offset;
        body_deferred_ = false;
        rebuilt_from_range_ = false;
        return body_;
    }
    owned_body_ = std::move(parsed);
    body_ = owned_body_.get();
    if (body_) { body_start_ = body_->get_start(); body_end_offset_ = body_->get_end().offset; }
    body_deferred_ = false;
    rebuilt_from_range_ = true;
    return body_;
}

bool FunctionExecutable::body_in_shared_unit() const {
    return body_ && !owned_body_ && unit_ && unit_->shared() && unit_->keeps_body(body_);
}

void FunctionExecutable::borrow_body(const ExecutableRef<ScriptUnit>& unit, ASTNode* node) {
    owned_body_.reset();
    unit_ = unit;
    body_ = node;
    if (node) { body_start_ = node->get_start(); body_end_offset_ = node->get_end().offset; }
    body_has_use_strict = opens_with_use_strict(body_);
}

// Cut on demand: a declaration site knows where its own text is, and asking
// for it is rare enough that keeping a copy of every function's source cost
// more than the bytecode compiled out of it.
const std::string& FunctionExecutable::source_text() const {
    if (source_end_ > source_start_ && unit_) {
        source_text_cut_ = std::make_unique<std::string>(unit_->source_range(source_start_, source_end_));
        source_end_ = source_start_;
    }
    static const std::string none;
    return source_text_cut_ ? *source_text_cut_ : none;
}

const BodyScopeInfo* FunctionExecutable::body_scope_info() const {
    if (!unit_) return nullptr;
    return unit_->scope_info_at(body_start_.offset);
}


// The body a class without a written constructor gets: `constructor() {}`.
// Built per class rather than shared, so the class's own text -- which is what
// its constructor reports -- has somewhere to live.
ExecutableRef<FunctionExecutable> make_default_class_constructor_executable() {
    auto exe = make_executable_ref();
    exe->adopt_body(std::make_unique<BlockStatement>(
        std::vector<std::unique_ptr<ASTNode>>{}, Position{0, 0}, Position{0, 0}));
    return exe;
}

}  // namespace Quanta
