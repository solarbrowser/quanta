/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_TOKEN_H
#define QUANTA_TOKEN_H

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Quanta {

// uint8_t: comfortably under 256 values, and every Token carries one --
// the four bytes a plain-int enum defaults to are paid a few million times
// over for a large script.
enum class TokenType : uint8_t {
    EOF_TOKEN = 0,
    IDENTIFIER,
    NUMBER,
    STRING,
    TEMPLATE_LITERAL,
    BOOLEAN,
    NULL_LITERAL,
    BIGINT_LITERAL,
    UNDEFINED,
    
    BREAK,
    CASE,
    CATCH,
    CLASS,
    CONST,
    CONTINUE,
    DEBUGGER,
    DEFAULT,
    DELETE,
    DO,
    ELSE,
    EXPORT,
    EXTENDS,
    FINALLY,
    FOR,
    FUNCTION,
    IF,
    IMPORT,
    IN,
    INSTANCEOF,
    LET,
    NEW,
    RETURN,
    SUPER,
    SWITCH,
    THIS,
    THROW,
    TRY,
    TYPEOF,
    VAR,
    VOID,
    WHILE,
    WITH,
    YIELD,
    ENUM,

    ASYNC,
    AWAIT,
    FROM,
    OF,
    STATIC,
    TARGET,
    
    PLUS,
    MINUS,
    MULTIPLY,
    DIVIDE,
    MODULO,
    EXPONENT,
    
    ASSIGN,
    PLUS_ASSIGN,
    MINUS_ASSIGN,
    MULTIPLY_ASSIGN,
    DIVIDE_ASSIGN,
    MODULO_ASSIGN,
    EXPONENT_ASSIGN,
    
    INCREMENT,
    DECREMENT,
    
    EQUAL,
    NOT_EQUAL,
    STRICT_EQUAL,
    STRICT_NOT_EQUAL,
    LESS_THAN,
    GREATER_THAN,
    LESS_EQUAL,
    GREATER_EQUAL,
    
    LOGICAL_AND,
    LOGICAL_OR,
    LOGICAL_NOT,
    
    BITWISE_AND,
    BITWISE_OR,
    BITWISE_XOR,
    BITWISE_NOT,
    LEFT_SHIFT,
    RIGHT_SHIFT,
    UNSIGNED_RIGHT_SHIFT,
    
    BITWISE_AND_ASSIGN,
    BITWISE_OR_ASSIGN,
    BITWISE_XOR_ASSIGN,
    LEFT_SHIFT_ASSIGN,
    RIGHT_SHIFT_ASSIGN,
    UNSIGNED_RIGHT_SHIFT_ASSIGN,
    
    LEFT_PAREN,
    RIGHT_PAREN,
    LEFT_BRACE,
    RIGHT_BRACE,
    LEFT_BRACKET,
    RIGHT_BRACKET,
    
    SEMICOLON,
    COMMA,
    DOT,
    COLON,
    QUESTION,
    HASH,
    AT,
    
    ARROW,
    ELLIPSIS,
    
    OPTIONAL_CHAINING,
    NULLISH_COALESCING,
    NULLISH_ASSIGN,
    LOGICAL_AND_ASSIGN,
    LOGICAL_OR_ASSIGN,
    
    TEMPLATE_START,
    TEMPLATE_MIDDLE,
    TEMPLATE_END,
    
    NEWLINE,
    WHITESPACE,
    COMMENT,
    REGEX,
    
    JSX_ELEMENT_START,
    JSX_ELEMENT_END,
    JSX_SELF_CLOSE,
    JSX_TEXT,
    
    INVALID
};

/**
 * Token position information
 */
struct Position {
    // 32-bit, not size_t: a token carries two of these, and a large script
    // turns into over a million tokens, so the eight bytes each field does
    // not need are paid a few million times over. The widths bound the
    // source at 4GB, which is not a source.
    uint32_t line;
    uint32_t column;
    uint32_t offset;

    Position(uint32_t l = 1, uint32_t c = 1, uint32_t o = 0)
        : line(l), column(c), offset(o) {}
    
    std::string to_string() const;
};

// A token does not carry its own text. Almost every token's text is bytes that
// are already in the source -- an identifier is its span, a string literal is
// its span minus the quotes -- so a token records where its text is instead of
// holding a private copy of it. The few tokens whose text is not in the source
// (a cooked string literal with escapes, a template's cooked/raw pair) keep it
// in a side table owned by the TokenSequence, and the same two fields address
// that table instead. Reading the text therefore needs the sequence the token
// came from: see TokenSequence::text_of.
class Token {
private:
    Position start_;
    // end_'s column is never read anywhere (grep-verified) -- every reader of
    // a position's column asks a token's own start_, or a function's
    // body-start position, never an end. end_'s line IS read, frequently
    // (same-line restrictions like `async`/`function`, `let`/`[`), so only
    // column drops here, saving 4 bytes without touching either.
    uint32_t end_line_;
    uint32_t end_offset_;
    // Byte range in the source, (index, 0) into the sequence's owned-value
    // side table when kValueIsOwned is set, or (index, 0) into its
    // numeric-value side table when kHasNumericValue is set. A NUMBER
    // token's own text is never a rewrite -- it is always exactly
    // [start_.offset, end_.offset), which the two Positions above already
    // carry -- so value_off_ holding a table index instead of a span costs
    // this class nothing it was not already storing.
    uint32_t value_off_;
    uint32_t value_len_;
    TokenType type_;
    uint8_t flags_;

    enum Flag : uint8_t {
        kHasNumericValue     = 1u << 0,
        kEscapedKeyword      = 1u << 1,
        kStringHasEscapes    = 1u << 2,
        kStringHasLegacyOctal = 1u << 3,
        kValueIsOwned        = 1u << 4
    };

    void set_flag(Flag f, bool on) { flags_ = static_cast<uint8_t>(on ? (flags_ | f) : (flags_ & ~f)); }

public:
    Token()
        : end_line_(0), end_offset_(0), value_off_(0), value_len_(0),
          type_(TokenType::EOF_TOKEN), flags_(0) {}
    Token(TokenType type, const Position& pos)
        : start_(pos), end_line_(pos.line), end_offset_(pos.offset),
          value_off_(0), value_len_(0), type_(type), flags_(0) {}
    Token(TokenType type, const Position& start, const Position& end)
        : start_(start), end_line_(end.line), end_offset_(end.offset),
          value_off_(0), value_len_(0), type_(type), flags_(0) {}

    TokenType get_type() const { return type_; }
    const Position& get_start() const { return start_; }
    // By value, not by reference: end_ no longer stores a full Position, so
    // this rebuilds one on the fly (column always 0 -- see end_line_'s doc
    // comment, nothing reads it). Every existing caller already binds this to
    // a value or a const&, both of which work identically against a
    // temporary; only taking its address would not, and nothing does
    // (grep-verified).
    Position get_end() const { return Position(end_line_, 0, end_offset_); }

    uint32_t value_offset() const { return value_off_; }
    uint32_t value_length() const { return value_len_; }
    bool value_is_owned() const { return (flags_ & kValueIsOwned) != 0; }
    void set_source_value(uint32_t offset, uint32_t length) {
        value_off_ = offset;
        value_len_ = length;
        set_flag(kValueIsOwned, false);
    }
    void set_owned_value(uint32_t index) {
        value_off_ = index;
        value_len_ = 0;
        set_flag(kValueIsOwned, true);
    }

    // The value itself lives in whichever TokenSequence's numeric-value side
    // table this index names -- see TokenSequence::numeric_value_of, the
    // counterpart to text_of. A Token alone cannot answer this, the same way
    // it cannot answer text_of an owned value alone.
    uint32_t numeric_value_index() const { return value_off_; }
    bool has_numeric_value() const { return (flags_ & kHasNumericValue) != 0; }
    void set_numeric_value_index(uint32_t index) {
        value_off_ = index;
        value_len_ = 0;
        set_flag(kHasNumericValue, true);
    }
    bool has_escaped_keyword() const { return (flags_ & kEscapedKeyword) != 0; }
    void set_escaped_keyword(bool v) { set_flag(kEscapedKeyword, v); }
    bool string_has_escapes() const { return (flags_ & kStringHasEscapes) != 0; }
    void set_string_has_escapes(bool v) { set_flag(kStringHasEscapes, v); }
    bool string_has_legacy_octal() const { return (flags_ & kStringHasLegacyOctal) != 0; }
    void set_string_has_legacy_octal(bool v) { set_flag(kStringHasLegacyOctal, v); }

    bool is_keyword() const;
    bool is_operator() const;
    bool is_literal() const;
    bool is_punctuation() const;
    bool is_identifier() const { return type_ == TokenType::IDENTIFIER; }
    bool is_eof() const { return type_ == TokenType::EOF_TOKEN; }
    
    std::string to_string() const;
    std::string type_name() const;
    size_t length() const { return end_offset_ - start_.offset; }
    
    static std::string token_type_name(TokenType type);
    static bool is_assignment_operator(TokenType type);
    static bool is_binary_operator(TokenType type);
    static bool is_unary_operator(TokenType type);
    static bool is_comparison_operator(TokenType type);
    static int get_precedence(TokenType type);
    static bool is_right_associative(TokenType type);
};


// The one place that knows how a token's two fields turn back into text. The
// lexer needs it while it is still building the sequence; TokenSequence needs
// it afterwards.
std::string_view token_value_text(const Token& token, const std::string& source,
                                  const std::vector<std::string>& owned_values);

// Owns the tokens together with the text they address: the source they were
// lexed from, and the side table of the few values that had to be rewritten.
// Holding the source here rather than beside the sequence is what makes an
// offset safe to store in a token -- a token cannot outlive its text, because
// the thing that holds the token holds the text as well.
class Lexer;

class TokenSequence {
private:
    // Blocks, not one growing array. A large script makes hundreds of thousands
    // of tokens, and a doubling vector holds the old array and the new one at
    // the same time while it copies between them -- for a three-megabyte
    // script that is forty megabytes of tokens with another forty alive beside
    // them at the moment it grows, which is most of what a parse peaks at.
    // Blocks never move, so nothing is ever copied; each later one is large
    // enough to be its own mapping and goes back to the system when the
    // sequence dies, rather than into a heap that cannot shrink past it.
    //
    // Block sizes double. A fixed size cannot serve both ends: most sequences
    // are tiny -- a REPL line, a `new Function` body, one function body lexed
    // back on demand, and there are thousands of that last kind -- while the
    // ones that matter for memory run to hundreds of thousands of tokens.
    // Doubling gives the small ones a small first block and the large ones a
    // handful of allocations, and because blocks never move it costs none of
    // the copying that doubling an array would.
    static constexpr size_t kFirstShift = 5;
    static constexpr size_t kFirstBlock = size_t{1} << kFirstShift;   // 32
    static constexpr size_t kMaxShift = 12;
    static constexpr size_t kMaxBlock = size_t{1} << kMaxShift;       // 4096
    static constexpr size_t kRamp = kMaxShift - kFirstShift;          // blocks 0..kRamp double
    static constexpr size_t kRampTotal = kFirstBlock * ((size_t{1} << (kRamp + 1)) - 1);
    std::vector<std::unique_ptr<Token[]>> blocks_;
    size_t count_ = 0;
    // The block the next token goes into, so appending one is a compare and a
    // store; push_back_slow finds or makes the next block when it fills.
    Token* tail_block_ = nullptr;
    size_t tail_first_ = 0;
    size_t tail_cap_ = 0;
    void push_back_slow(const Token& token);

    // Streaming: the tokens are pulled from here as they are asked for, and
    // the blocks the parser has moved past are handed back. A script's tokens
    // outweigh everything else a parse holds, and a parser only ever looks a
    // little way around where it is -- measured, a few hundred forward and a
    // few dozen back -- so keeping the whole file's worth of them was paying
    // for a window that never moves.
    //
    // Null on a sequence that was tokenized in full, which is every sequence
    // small enough not to matter: a template substitution, a body lexed back
    // on demand.
    std::shared_ptr<Lexer> lexer_;
    bool eof_seen_ = false;
    bool strict_directive_seen_ = false;
    size_t cursor_ = 0;
    // How far behind the parser's position tokens are kept. The measured
    // reach backwards is under forty; this is orders above that, and still
    // bounded, which is the whole point.
    static constexpr size_t kKeepBehind = 8192;
    // The next cursor position worth checking at, so the common step past a
    // token costs one compare.
    size_t release_check_at_ = kKeepBehind * 2;
    size_t released_blocks_ = 0;

    void pump_to(size_t index);
    void release_behind();
    const Token& at_slow(size_t index) const;
    // The block operator[] last resolved. Cleared whenever a block is handed
    // back, so it never addresses one that is gone.
    mutable const Token* window_ = nullptr;
    mutable size_t window_first_ = 0;
    mutable size_t window_len_ = 0;
    // Per block, how many callers are holding it. A held block is not handed
    // back when the parser moves past it, and goes back at once if it is
    // released after the parser is already well beyond.
    std::vector<uint32_t> pin_counts_;

    // Doubling while the blocks are small, then a fixed size. Doubling alone
    // over-allocates a large sequence to the next power of two -- megabytes of
    // it -- and a fixed size alone makes every one of the thousands of tiny
    // sequences pay a large block. Neither end pays for the other this way.
    static void locate(size_t index, size_t& block, size_t& slot) {
        if (index < kRampTotal) {
            const size_t nth = (index >> kFirstShift) + 1;
            const size_t k = 63 - static_cast<size_t>(__builtin_clzll(nth));
            block = k;
            slot = index - (kFirstBlock << k) + kFirstBlock;
            return;
        }
        const size_t rest = index - kRampTotal;
        block = kRamp + 1 + (rest >> kMaxShift);
        slot = rest & (kMaxBlock - 1);
    }
    static size_t block_capacity(size_t block) {
        return block <= kRamp ? (kFirstBlock << block) : kMaxBlock;
    }
    std::shared_ptr<const std::string> source_;
    std::vector<std::string> owned_values_;
    // A NUMBER token's cooked value, keyed by Token::numeric_value_index() --
    // moved here rather than kept on the token itself so every OTHER token
    // (the overwhelming majority) does not pay for a field it never uses.
    // Same shape as owned_values_, filled the same way (appended as the
    // lexer produces tokens, streamed in incrementally by pump_to for a
    // streaming sequence).
    std::vector<double> numeric_values_;
    size_t position_;

public:
    TokenSequence();
    // Only the lexer builds a populated sequence, and it always has all three
    // parts: there is deliberately no way to construct tokens without the text
    // they address.
    TokenSequence(std::vector<Token> tokens,
                  std::shared_ptr<const std::string> source,
                  std::vector<std::string> owned_values,
                  std::vector<double> numeric_values = {});
    // The form the lexer uses: it pushes tokens in as it reads them, so they
    // are never gathered into an array first only to be moved out of it.
    TokenSequence(std::shared_ptr<const std::string> source);
    void set_owned_values(std::vector<std::string> v) { owned_values_ = std::move(v); }
    void set_numeric_values(std::vector<double> v) { numeric_values_ = std::move(v); }

    // The cooked value of a NUMBER token -- see Token::numeric_value_index's
    // own doc comment. 0.0 for an out-of-range index, which cannot happen
    // for a token this sequence actually produced.
    double numeric_value_of(const Token& token) const {
        uint32_t index = token.numeric_value_index();
        return index < numeric_values_.size() ? numeric_values_[index] : 0.0;
    }

    // The text of a token, which is either a slice of the source or, for the
    // handful the lexer had to rewrite, an entry in the side table.
    std::string_view text_of(const Token& token) const;
    const std::string& source() const;

    const Token& current() const;
    const Token& peek(size_t offset = 1) const;
    const Token& previous() const;
    void advance();
    void retreat();
    bool at_end() const;
    
    size_t position() const { return position_; }
    void set_position(size_t pos);
    // While streaming, the end is not known until it is reached, and every
    // reader of this is asking "is there more" before an index. Answering
    // with what has been lexed so far would end a scan early; answering
    // beyond the end makes the scan ask for the next token, which lexes it
    // and, at the end of the file, settles this to the truth.
    size_t size() const {
        return (lexer_ && !eof_seen_) ? SIZE_MAX : count_;
    }
    size_t lexed_count() const { return count_; }
    // Whatever the lexer has run into so far. While streaming that is only
    // what has been reached, so it is asked after the parse rather than
    // before it.
    const std::vector<std::string>* lex_errors() const;
    
    // The parser reads a token within a few places of the last one it read, so
    // the block that answered last time answers this time: one range compare
    // and an index, with the block lookup left to the call that leaves it.
    const Token& operator[](size_t index) const {
        if (index - window_first_ < window_len_ && index < count_) {
            return window_[index - window_first_];
        }
        return at_slow(index);
    }
    // Streaming only: the lexer goes on from the `}` at `brace`, and what lies before it is never tokenized. For a body read once already, once every token
    // lexed so far is behind the caller. False, with nothing done, when this sequence cannot.
    bool skip_source_to(size_t brace);
    // Streaming only: takes ownership of the lexer that produces the rest.
    void stream_from(std::shared_ptr<Lexer> lexer);
    // The parser's common step: true, with the type of the token at index,
    // when that token is lexed, in the block the last read resolved, and no
    // hand-back is due at it; then it also stands for advance_cursor(index).
    // False, with nothing done, otherwise.
    bool step_to(size_t index, TokenType& type) {
        if (index - window_first_ < window_len_ && index < count_ && (index < release_check_at_ || !lexer_)) {
            cursor_ = index;
            type = window_[index - window_first_].get_type();
            return true;
        }
        return false;
    }
    // Where the parser is, so what it has passed can be handed back.
    void advance_cursor(size_t index) {
        if (!lexer_) return;
        cursor_ = index;
        if (index >= release_check_at_) release_behind();
    }
    // Keeps the blocks holding tokens [first, last) until unpin() with the
    // same range. For a caller that will come back to tokens it has already
    // read, after reading on far enough past them that the window would
    // otherwise have let them go.
    void pin(size_t first, size_t last);
    void unpin(size_t first, size_t last);
    void push_back(const Token& token) {
        const size_t rel = count_ - tail_first_;
        if (rel < tail_cap_) {
            tail_block_[rel] = token;
            ++count_;
            return;
        }
        push_back_slow(token);
    }
    
    std::string to_string() const;
    
private:
    static const Token EOF_TOKEN_INSTANCE;
};

}

#endif
