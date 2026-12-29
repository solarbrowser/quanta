#include "quanta/parser/ScriptUnit.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/vm/Bytecode.h"
#include "quanta/core/engine/Realm.h"
#include "quanta/parser/Parser.h"
#include "quanta/lexer/Lexer.h"

#include "quanta/parser/AST.h"

namespace Quanta {

constinit thread_local ScriptUnit* ScriptUnit::building_ = nullptr;

ScriptUnit::~ScriptUnit() = default;

ExecutableRef<ScriptUnit> ScriptUnit::create(std::unique_ptr<ASTNode> root) {
    auto* unit = new ScriptUnit();
    ExecutableRef<ScriptUnit> ref(unit);
    unit->root_ = std::move(root);
    return ref;
}

ASTNode* ScriptUnit::shared_body_at(uint32_t start) {
    std::lock_guard<std::mutex> lock(shared_bodies_mu_);
    auto it = shared_bodies_.find(start);
    return it == shared_bodies_.end() ? nullptr : it->second.get();
}

ASTNode* ScriptUnit::keep_shared_body(uint32_t start, std::unique_ptr<ASTNode> body) {
    std::lock_guard<std::mutex> lock(shared_bodies_mu_);
    auto& slot = shared_bodies_[start];
    if (!slot) {
        slot = std::move(body);
        kept_bodies_.insert(slot.get());
    }
    return slot.get();
}

bool ScriptUnit::keeps_body(const ASTNode* body) {
    std::lock_guard<std::mutex> lock(shared_bodies_mu_);
    return body && kept_bodies_.count(body) != 0;
}

ScriptUnit::ChunkDonor::~ChunkDonor() {
    if (chunk) Collector::pop_value_array(&chunk->constants);
}

const ScriptUnit::ChunkDonor* ScriptUnit::chunk_donor(const ASTNode* body) {
    std::lock_guard<std::mutex> lock(shared_bodies_mu_);
    auto it = chunk_donors_.find(body);
    return it == chunk_donors_.end() ? nullptr : &it->second;
}

void ScriptUnit::set_chunk_donor(const ASTNode* body, ChunkDonor donor) {
    if (!donor.chunk) return;
    std::lock_guard<std::mutex> lock(shared_bodies_mu_);
    if (chunk_donors_.count(body)) return;
    Collector::push_value_array(&donor.chunk->constants);
    chunk_donors_.emplace(body, std::move(donor));
}

void ScriptUnit::set_root(std::unique_ptr<ASTNode> root) {
    root_ = std::move(root);
}

std::unique_ptr<ASTNode> ScriptUnit::parse_body_from_source(const Position& start,
                                                            uint32_t end_offset, bool strict,
                                                            bool is_generator, bool is_async,
                                                            bool concise) {
    if (!source_ || end_offset <= start.offset || end_offset > source_->size()) return nullptr;
    Lexer::LexerOptions opts;
    opts.strict_mode = strict;
    opts.reparsing_accepted_source = true;
    // Pumped as the parse asks for it rather than laid out first: a body read
    // back can be most of a file, and the whole token run was peak memory paid
    // to hand back a tree.
    TokenSequence toks = Lexer::stream_range(source_, start, end_offset, opts);
    if (toks.lexed_count() <= 1 && toks.size() != SIZE_MAX) return nullptr;
    Parser parser(std::move(toks));
    parser.set_source(source_);
    BuildScope scope(this);
    return concise ? parser.parse_concise_body_at(0, strict, is_generator, is_async)
                   : parser.parse_body_at(0, strict, is_generator, is_async);
}

std::unique_ptr<ASTNode> ScriptUnit::parse_expression_from_source(
    std::shared_ptr<const std::string> source, const Position& start,
    uint32_t end_offset, bool strict, bool in_derived_constructor) {
    if (!source || end_offset <= start.offset || end_offset > source->size()) return nullptr;
    Lexer::LexerOptions opts;
    opts.strict_mode = strict;
    opts.reparsing_accepted_source = true;
    TokenSequence toks = Lexer::stream_range(source, start, end_offset, opts);
    // parse_body_from_source's own guard above uses `<= 1`, correct for a
    // function body (never fewer than the `{`/`}` pair) -- an expression's
    // minimum is exactly ONE token (a bare identifier or literal), so only
    // a truly empty lex is a broken range here.
    if (toks.lexed_count() == 0 && toks.size() != SIZE_MAX) return nullptr;
    Parser parser(std::move(toks));
    parser.set_source(std::move(source));
    return parser.parse_expression_at(0, strict, in_derived_constructor);
}


}  // namespace Quanta
