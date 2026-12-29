/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <algorithm>
#include "quanta/lexer/Lexer.h"
#include <array>
#include <cctype>
#include <cstring>
#include <string_view>
#include <cstdlib>
#include <cstdint>
#include <cmath>
#include <iostream>
#include <unordered_set>

namespace Quanta {

// Every reserved and contextual word the lexer classifies, grouped by length.
// An identifier is looked up on every one of the millions of identifiers a
// large script has, and almost all of them are not keywords: the length bucket
// rejects most at once and the first-letter compare rejects most of the rest,
// so the common miss costs a couple of byte compares instead of a hash of the
// whole name plus a bucket walk.
namespace {
struct KeywordEntry { const char* text; TokenType type; };
constexpr KeywordEntry kKeywords2[] = {
    {"do", TokenType::DO}, {"if", TokenType::IF}, {"in", TokenType::IN}, {"of", TokenType::OF},
};
constexpr KeywordEntry kKeywords3[] = {
    {"for", TokenType::FOR}, {"let", TokenType::LET}, {"new", TokenType::NEW},
    {"try", TokenType::TRY}, {"var", TokenType::VAR},
};
constexpr KeywordEntry kKeywords4[] = {
    {"case", TokenType::CASE}, {"else", TokenType::ELSE}, {"enum", TokenType::ENUM},
    {"from", TokenType::FROM}, {"null", TokenType::NULL_LITERAL}, {"this", TokenType::THIS},
    {"true", TokenType::BOOLEAN}, {"void", TokenType::VOID}, {"with", TokenType::WITH},
};
constexpr KeywordEntry kKeywords5[] = {
    {"async", TokenType::ASYNC}, {"await", TokenType::AWAIT}, {"break", TokenType::BREAK},
    {"catch", TokenType::CATCH}, {"class", TokenType::CLASS}, {"const", TokenType::CONST},
    {"false", TokenType::BOOLEAN}, {"super", TokenType::SUPER}, {"throw", TokenType::THROW},
    {"while", TokenType::WHILE}, {"yield", TokenType::YIELD},
};
constexpr KeywordEntry kKeywords6[] = {
    {"delete", TokenType::DELETE}, {"export", TokenType::EXPORT}, {"import", TokenType::IMPORT},
    {"return", TokenType::RETURN}, {"static", TokenType::STATIC}, {"switch", TokenType::SWITCH},
    {"typeof", TokenType::TYPEOF},
};
constexpr KeywordEntry kKeywords7[] = {
    {"default", TokenType::DEFAULT}, {"extends", TokenType::EXTENDS}, {"finally", TokenType::FINALLY},
};
constexpr KeywordEntry kKeywords8[] = {
    {"continue", TokenType::CONTINUE}, {"debugger", TokenType::DEBUGGER},
    {"function", TokenType::FUNCTION},
};
constexpr KeywordEntry kKeywords9[] = {{"undefined", TokenType::UNDEFINED}};
constexpr KeywordEntry kKeywords10[] = {{"instanceof", TokenType::INSTANCEOF}};

template <size_t N>
TokenType find_keyword(const KeywordEntry (&bucket)[N], std::string_view word) {
    for (const KeywordEntry& entry : bucket) {
        if (entry.text[0] == word[0] && std::memcmp(entry.text, word.data(), word.size()) == 0) {
            return entry.type;
        }
    }
    return TokenType::IDENTIFIER;
}

TokenType keyword_type(std::string_view word) {
    switch (word.size()) {
        case 2: return find_keyword(kKeywords2, word);
        case 3: return find_keyword(kKeywords3, word);
        case 4: return find_keyword(kKeywords4, word);
        case 5: return find_keyword(kKeywords5, word);
        case 6: return find_keyword(kKeywords6, word);
        case 7: return find_keyword(kKeywords7, word);
        case 8: return find_keyword(kKeywords8, word);
        case 9: return find_keyword(kKeywords9, word);
        case 10: return find_keyword(kKeywords10, word);
        default: return TokenType::IDENTIFIER;
    }
}

// ASCII identifier characters, by table: the scan of a name is the hottest
// loop in the lexer, and a lookup here replaces two locale-aware ctype calls
// per byte.
constexpr uint8_t kIdStart = 1;
constexpr uint8_t kIdPart = 2;
constexpr std::array<uint8_t, 256> make_ident_table() {
    std::array<uint8_t, 256> table{};
    for (int c = 'a'; c <= 'z'; c++) table[c] = table[c - 'a' + 'A'] = kIdStart | kIdPart;
    for (int c = '0'; c <= '9'; c++) table[c] = kIdPart;
    table[static_cast<unsigned char>('_')] = table[static_cast<unsigned char>('$')] = kIdStart | kIdPart;
    return table;
}
constexpr std::array<uint8_t, 256> kIdentTable = make_ident_table();

// The characters that are a whole token by themselves, whatever follows them,
// mapped to that token; INVALID for every other byte.
constexpr std::array<TokenType, 256> make_single_table() {
    std::array<TokenType, 256> t{};
    for (auto& e : t) e = TokenType::INVALID;
    t['('] = TokenType::LEFT_PAREN;    t[')'] = TokenType::RIGHT_PAREN;
    t['{'] = TokenType::LEFT_BRACE;    t['}'] = TokenType::RIGHT_BRACE;
    t['['] = TokenType::LEFT_BRACKET;  t[']'] = TokenType::RIGHT_BRACKET;
    t[';'] = TokenType::SEMICOLON;     t[','] = TokenType::COMMA;
    t[':'] = TokenType::COLON;         t['~'] = TokenType::BITWISE_NOT;
    t['@'] = TokenType::AT;
    return t;
}
constexpr std::array<TokenType, 256> kSingleTable = make_single_table();
}  // namespace


Lexer::Lexer(const std::string& source)
    : source_ref_(std::make_shared<const std::string>(source)), position_(0),
      current_position_(1, 1, 0), last_token_type_(TokenType::EOF_TOKEN) {
    options_.skip_whitespace = true;
    options_.skip_comments = true;
    options_.track_positions = true;
    options_.allow_reserved_words = false;
    options_.strict_mode = false;
    
    // A Position addresses the source with 32 bits (see Position), so a source
    // this long would wrap an offset and silently mis-locate every token past
    // the boundary. Say so instead: nothing that reaches a lexer is this big,
    // and the check is once per lexer rather than once per token.
    if (source.size() > 0xFFFFFFFFull) {
        add_error("SyntaxError: source exceeds the maximum supported length");
    }

    if (source.size() >= 3 &&
        static_cast<unsigned char>(source[0]) == 0xEF &&
        static_cast<unsigned char>(source[1]) == 0xBB &&
        static_cast<unsigned char>(source[2]) == 0xBF) {
        position_ = 3;
        current_position_.offset = 3;
    }
}

Lexer::Lexer(std::shared_ptr<const std::string> source, const LexerOptions& options)
    : source_ref_(std::move(source)), position_(0),
      current_position_(1, 1, 0), options_(options), last_token_type_(TokenType::EOF_TOKEN) {
    if (source_ref_ && source_ref_->size() >= 3) {
        const std::string& text = *source_ref_;
        if (static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            position_ = 3;
            current_position_.offset = 3;
        }
    }
}

Lexer::Lexer(const std::string& source, const LexerOptions& options)
    : source_ref_(std::make_shared<const std::string>(source)), position_(0),
      current_position_(1, 1, 0), options_(options), last_token_type_(TokenType::EOF_TOKEN) {
    if (source.size() >= 3 &&
        static_cast<unsigned char>(source[0]) == 0xEF &&
        static_cast<unsigned char>(source[1]) == 0xBB &&
        static_cast<unsigned char>(source[2]) == 0xBF) {
        position_ = 3;
        current_position_.offset = 3;
    }
}

Position Lexer::position_at_offset(const std::string& source, Position from, size_t to_offset) {
    to_offset = std::min(to_offset, source.size());
    for (size_t at = from.offset; at < to_offset; ++at) {
        const char ch = source[at];
        if (ch == '\n' || (ch == '\r' && !(at + 1 < source.size() && source[at + 1] == '\n'))) {
            from.line++;
            from.column = 1;
        } else {
            from.column++;
        }
    }
    from.offset = static_cast<uint32_t>(to_offset);
    return from;
}

void Lexer::reset_to(const Position& at) {
    position_ = std::min(static_cast<size_t>(at.offset), source().length());
    current_position_ = at;
    current_position_.offset = static_cast<uint32_t>(position_);
}

TokenSequence Lexer::tokenize_range(const Position& from, size_t end_offset) {
    reset_to(from);
    TokenSequence tokens(source_ref_);
    tokens_so_far_ = &tokens;
    // No directive scan and no strict detection: this is a rebuild of a body
    // whose mode was already decided when the script was first parsed, and the
    // caller sets it on the parser.
    while (position_ < end_offset && !at_end()) {
        Token token = next_token();
        if (token.get_type() != TokenType::WHITESPACE &&
            token.get_type() != TokenType::COMMENT &&
            token.get_type() != TokenType::NEWLINE) {
            last_token_type_ = token.get_type();
        }
        if ((options_.skip_whitespace && token.get_type() == TokenType::WHITESPACE) ||
            (options_.skip_comments && token.get_type() == TokenType::COMMENT)) {
            continue;
        }
        tokens.push_back(token);
        if (token.get_type() == TokenType::EOF_TOKEN) break;
    }
    tokens_so_far_ = nullptr;
    if (tokens.size() == 0 || tokens[tokens.size() - 1].get_type() != TokenType::EOF_TOKEN) {
        tokens.push_back(Token(TokenType::EOF_TOKEN, current_position_));
    }
    tokens.set_owned_values(std::move(owned_values_));
    tokens.set_numeric_values(std::move(numeric_values_));
    return tokens;
}

TokenSequence Lexer::stream(std::shared_ptr<const std::string> source,
                            const LexerOptions& options) {
    auto lexer = std::make_shared<Lexer>(std::move(source), options);
    TokenSequence tokens(lexer->source_ref());
    tokens.stream_from(std::move(lexer));
    return tokens;
}

TokenSequence Lexer::stream_range(std::shared_ptr<const std::string> source,
                                  const Position& from, size_t end_offset,
                                  const LexerOptions& options) {
    auto lexer = std::make_shared<Lexer>(std::move(source), options);
    lexer->reset_to(from);
    lexer->set_stop_offset(end_offset);
    TokenSequence tokens(lexer->source_ref());
    tokens.stream_from(std::move(lexer));
    return tokens;
}

TokenSequence Lexer::tokenize() {
    TokenSequence tokens(source_ref_);
    bool strict_mode_detected = false;
    tokens_so_far_ = &tokens;

    while (!at_end()) {
        Token token = next_token();

        if (token.get_type() != TokenType::WHITESPACE &&
            token.get_type() != TokenType::COMMENT &&
            token.get_type() != TokenType::NEWLINE) {
            last_token_type_ = token.get_type();
        }

        if (!strict_mode_detected && tokens.size() == 0 &&
            token.get_type() == TokenType::STRING &&
            text_of(token) == "use strict") {
            options_.strict_mode = true;
            strict_mode_detected = true;
        }
        
        if ((options_.skip_whitespace && token.get_type() == TokenType::WHITESPACE) ||
            (options_.skip_comments && token.get_type() == TokenType::COMMENT)) {
            continue;
        }
        
        tokens.push_back(token);
        
        if (token.get_type() == TokenType::EOF_TOKEN) {
            break;
        }
    }
    
    if (tokens.size() == 0 || tokens[tokens.size() - 1].get_type() != TokenType::EOF_TOKEN) {
        tokens.push_back(Token(TokenType::EOF_TOKEN, current_position_));
    }
    tokens.set_owned_values(std::move(owned_values_));
    tokens.set_numeric_values(std::move(numeric_values_));
    return tokens;
}

Token Lexer::next_token() {
    // A name is most of what a script is made of, and an ASCII letter, `$` or
    // `_` can start nothing else, so it goes straight to the scan -- here,
    // before the frame the rest of the lexer needs.
    Token token;
    if (read_plain_identifier(token)) return token;
    // Likewise a delimiter that is a token by itself.
    const std::string& src = source();
    if (position_ < stop_offset_ && position_ < src.size()) {
        const char ch = src[position_];
        TokenType single = kSingleTable[static_cast<unsigned char>(ch)];
        // A `.` or `=` is a token of one character unless the next one makes
        // it more (`...`, `.5`, `==`, `=>`); anything else is left below.
        if (ch == '.' || ch == '=') {
            const char next = position_ + 1 < src.size() ? src[position_ + 1] : '\0';
            if (ch == '.' && next != '.' && !(next >= '0' && next <= '9')) single = TokenType::DOT;
            else if (ch == '=' && next != '=' && next != '>') single = TokenType::ASSIGN;
        }
        if (single != TokenType::INVALID) {
            const Position start = current_position_;
            position_++;
            current_position_.offset = static_cast<uint32_t>(position_);
            current_position_.column += 1;
            return Token(single, start, current_position_);
        }
    }
    return next_token_general();
}

Token Lexer::next_token_general() {
  for (;;) {
    if (at_end()) {
        return Token(TokenType::EOF_TOKEN, current_position_);
    }

    const char ch = source()[position_];
    if (kIdentTable[static_cast<unsigned char>(ch)] & kIdStart) {
        return read_identifier();
    }
    Position start = current_position_;
    // The single-character delimiters come next for the same reason; `#` is
    // left below, where a hashbang is looked for first.
    switch (ch) {
        case '(': advance(); return create_token(TokenType::LEFT_PAREN, start);
        case ')': advance(); return create_token(TokenType::RIGHT_PAREN, start);
        case '{': advance(); return create_token(TokenType::LEFT_BRACE, start);
        case '}': advance(); return create_token(TokenType::RIGHT_BRACE, start);
        case '[': advance(); return create_token(TokenType::LEFT_BRACKET, start);
        case ']': advance(); return create_token(TokenType::RIGHT_BRACKET, start);
        case ';': advance(); return create_token(TokenType::SEMICOLON, start);
        case ',': advance(); return create_token(TokenType::COMMA, start);
        case ':': advance(); return create_token(TokenType::COLON, start);
        case '~': advance(); return create_token(TokenType::BITWISE_NOT, start);
        case '@': advance(); return create_token(TokenType::AT, start);
        default: break;
    }

    // Hashbang comment: #! at the very beginning of the source (offset 0)
    if (ch == '#' && position_ == 0 && position_ + 1 < source().size() && source()[1] == '!') {
        while (!at_end() && !is_line_terminator(current_char())) advance();
        return create_token(TokenType::COMMENT, start);
    }
    
    // A carriage return alone is a line terminator, and the parser learns of
    // a line break from a NEWLINE token, so only the one that leads into a
    // line feed (whose own token stands for the pair) is whitespace here.
    if (is_whitespace(ch) && !(ch == '\r' && peek_char() != '\n')) {
        if (options_.skip_whitespace) {
            skip_whitespace();
            continue;
        } else {
            skip_whitespace();
            return create_token(TokenType::WHITESPACE, start);
        }
    }
    
    if (is_line_terminator(ch)) {
        int ltb = utf8_line_terminator_bytes();
        if (ltb > 0) {
            for (int i = 0; i < ltb; i++) advance();
            current_position_.line++;
            current_position_.column = 1;
        } else {
            advance();
        }
        return create_token(TokenType::NEWLINE, start);
    }
    
    if (ch == '/') {
        char next = peek_char();
        if (next == '/') {
            return read_single_line_comment();
        } else if (next == '*') {
            return read_multi_line_comment();
        } else if (can_be_regex_literal()) {
            return read_regex();
        }
    }

    // HTML-style comments (<!-- and --> at the start of a line) are a thing of scripts: in module code they are not recognized, and what is left of them
    // is tokens that mean what they say (x-->0 is x-- > 0), or an error where they are not valid.
    if (!options_.source_type_module) {
        if (ch == '<' && peek_char() == '!' && peek_char(2) == '-' && peek_char(3) == '-') return read_single_line_comment();
        if (ch == '-' && peek_char() == '-' && peek_char(2) == '>' && (current_position_.column == 1 || is_at_line_start())) return read_single_line_comment();
    }

    if (is_digit(ch) || (ch == '.' && is_digit(peek_char()))) {
        return read_number();
    }
    
    if (ch == '"' || ch == '\'') {
        return read_string(ch);
    }
    
    if (ch == '`') {
        return read_template_literal();
    }
    
    if (is_identifier_start(ch)) {
        return read_identifier();
    }
    
    if (ch == '#') { advance(); return create_token(TokenType::HASH, start); }

    return read_operator();
  }
}

void Lexer::reset(size_t position) {
    position_ = std::min(position, source().length());
    current_position_ = Position(1, 1, position_);
    
    for (size_t i = 0; i < position_; ++i) {
        if (source()[i] == '\n') {
            current_position_.line++;
            current_position_.column = 1;
        } else if (source()[i] == '\r') {
            if (i + 1 < source().length() && source()[i + 1] == '\n') {
                continue;
            } else {
                current_position_.line++;
                current_position_.column = 1;
            }
        } else {
            current_position_.column++;
        }
    }
}

char Lexer::current_char() const {
    if (at_end()) return '\0';
    return source()[position_];
}

char Lexer::peek_char(size_t offset) const {
    size_t peek_pos = position_ + offset;
    if (peek_pos >= source().length()) return '\0';
    return source()[peek_pos];
}

char Lexer::advance() {
    if (at_end()) return '\0';
    
    char ch = source()[position_++];
    advance_position(ch);
    return ch;
}

void Lexer::skip_whitespace() {
    while (!at_end()) {
        char ch = current_char();
        if (ch == ' ' || ch == '\t' || ch == '\v' || ch == '\f') {
            // None of these moves the line, so a run is one column update.
            const std::string& src = source();
            const size_t limit = std::min(stop_offset_, src.size());
            size_t end = position_ + 1;
            while (end < limit && (src[end] == ' ' || src[end] == '\t' ||
                                   src[end] == '\v' || src[end] == '\f')) {
                end++;
            }
            current_position_.column += static_cast<uint32_t>(end - position_);
            position_ = end;
            current_position_.offset = static_cast<uint32_t>(end);
            continue;
        }
        if (ch == '\r') {
            if (peek_char() != '\n') break;
            advance();
            continue;
        }
        int wb = utf8_whitespace_bytes();
        if (wb > 0) {
            for (int i = 0; i < wb; i++) advance();
            continue;
        }
        break;
    }
}

void Lexer::advance_position(char ch) {
    current_position_.offset = position_;
    
    if (ch == '\n') {
        current_position_.line++;
        current_position_.column = 1;
    } else if (ch == '\r') {
        if (position_ < source().length() && source()[position_] == '\n') {
            current_position_.column++;
        } else {
            current_position_.line++;
            current_position_.column = 1;
        }
    } else {
        current_position_.column++;
    }
}

Token Lexer::create_token(TokenType type, const Position& start) const {
    return Token(type, start, current_position_);
}

// The slack a token's own delimiters can put between its span and its text:
// two quotes around a string, `/*` and `*/` around a block comment, the `n`
// after a BigInt. Bounding the search this way keeps it a fixed number of
// comparisons per token, and anything outside the bound simply takes the side
// table -- a memory choice, never a correctness one, because the span is only
// used when its bytes are equal to the value the lexer computed.
static constexpr size_t kMaxDelimiterSlack = 4;

Token Lexer::create_token(TokenType type, const std::string& value, const Position& start) {
    Token token(type, start, current_position_);
    if (value.empty()) return token;

    const std::string& src = source();
    uint32_t span_start = start.offset;
    uint32_t span_end = current_position_.offset;
    if (span_end > span_start && span_end <= src.size()) {
        size_t span_length = span_end - span_start;
        if (value.size() <= span_length && span_length - value.size() <= kMaxDelimiterSlack) {
            std::string_view span(src.data() + span_start, span_length);
            size_t at = span.find(value);
            if (at != std::string_view::npos) {
                token.set_source_value(span_start + static_cast<uint32_t>(at),
                                       static_cast<uint32_t>(value.size()));
                return token;
            }
        }
    }

    owned_values_.push_back(value);
    token.set_owned_value(static_cast<uint32_t>(owned_values_.size() - 1));
    return token;
}

Token Lexer::create_token(TokenType type, double numeric_value, const Position& start) {
    Token token(type, start, current_position_);
    // The literal's own text is exactly [start, end) -- token_value_text
    // answers it straight from these two Positions for a has_numeric_value
    // token, so nothing else needs recording here (see Token::numeric_value_
    // index's doc comment). It used to be the double formatted back out,
    // which is a different string for anything but a plain decimal, and
    // nothing read it except the "unexpected token" message -- which is
    // better off quoting what the program actually wrote regardless.
    numeric_values_.push_back(numeric_value);
    token.set_numeric_value_index(static_cast<uint32_t>(numeric_values_.size() - 1));
    return token;
}

std::string_view Lexer::text_of(const Token& token) const {
    return token_value_text(token, source(), owned_values_);
}

static uint32_t decode_utf8_at(const std::string& src, size_t pos);
static bool is_unicode_id_start(uint32_t cp);
static bool is_invalid_id_start_cp(uint32_t cp);
static bool is_invalid_id_continue_cp(uint32_t cp);

// A plain ASCII name -- nearly every identifier in real code -- is scanned
// in place and never copied: its text is exactly its source span, so the
// token points at the span and the keyword lookup reads it as a view. A
// backslash or a non-ASCII byte right after the run may continue the name
// as an escape or a Unicode letter, and those are the slow path's job.
bool Lexer::read_plain_identifier(Token& out) {
    const std::string& src = source();
    const char* base = src.data();
    const size_t limit = std::min(stop_offset_, src.size());
    const size_t begin = position_;
    size_t end = begin;
    if (end < limit && (kIdentTable[static_cast<unsigned char>(base[end])] & kIdStart)) {
        do {
            end++;
        } while (end < limit && (kIdentTable[static_cast<unsigned char>(base[end])] & kIdPart));
        const unsigned char after = end < limit ? static_cast<unsigned char>(base[end]) : 0;
        if (after < 0x80 && after != '\\') {
            const Position start = current_position_;
            const size_t length = end - begin;
            position_ = end;
            current_position_.offset = static_cast<uint32_t>(end);
            current_position_.column += static_cast<uint32_t>(length);
            out = Token(keyword_type(std::string_view(base + begin, length)), start, current_position_);
            out.set_source_value(start.offset, static_cast<uint32_t>(length));
            return true;
        }
    }
    return false;
}

Token Lexer::read_identifier() {
    {
        Token token;
        if (read_plain_identifier(token)) return token;
    }
    Position start = current_position_;

    std::string value;
    bool contains_unicode_escapes = false;
    
    char first = current_char();
    if (std::isdigit(first)) {
        add_error("Invalid identifier: identifier cannot start with a digit");
        return create_token(TokenType::INVALID, value, start);
    }
    
    if (current_char() == '\\' && peek_char() == 'u') {
        contains_unicode_escapes = true;
        advance();
        advance();
        
        if (current_char() == '{') {
            advance();
            std::string hex_digits;
            while (!at_end() && current_char() != '}' && hex_digits.length() < 6) {
                if (is_hex_digit(current_char())) {
                    hex_digits += current_char();
                    advance();
                } else {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            }
            if (current_char() != '}') {
                add_error("Invalid unicode escape sequence in identifier");
                return create_token(TokenType::INVALID, value, start);
            }
            advance();
            
            if (hex_digits == "61") value += 'a';
            else if (hex_digits == "6C") value += 'l';
            else if (hex_digits == "73") value += 's';
            else if (hex_digits == "65") value += 'e';
            else if (hex_digits == "6F") value += 'o';
            else {
                unsigned long codepoint = std::strtoul(hex_digits.c_str(), nullptr, 16);
                if (is_invalid_id_start_cp((uint32_t)codepoint)) {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
                if (codepoint <= 0x7F) {
                    value += static_cast<char>(codepoint);
                } else if (codepoint <= 0x7FF) {
                    value += static_cast<char>(0xC0 | (codepoint >> 6));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else if (codepoint <= 0xFFFF) {
                    value += static_cast<char>(0xE0 | (codepoint >> 12));
                    value += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else if (codepoint <= 0x10FFFF) {
                    value += static_cast<char>(0xF0 | (codepoint >> 18));
                    value += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
                    value += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else {
                    add_error("Invalid unicode codepoint in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            }
        } else {
            std::string hex_digits;
            for (int i = 0; i < 4 && !at_end(); i++) {
                if (is_hex_digit(current_char())) {
                    hex_digits += current_char();
                    advance();
                } else {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            }
            
            if (hex_digits == "0061") value += 'a';
            else if (hex_digits == "006C") value += 'l';
            else if (hex_digits == "0073") value += 's';
            else if (hex_digits == "0065") value += 'e';
            else {
                unsigned long codepoint = std::strtoul(hex_digits.c_str(), nullptr, 16);
                if (is_invalid_id_start_cp((uint32_t)codepoint)) {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
                if (codepoint <= 0x7F) {
                    value += static_cast<char>(codepoint);
                } else if (codepoint <= 0x7FF) {
                    value += static_cast<char>(0xC0 | (codepoint >> 6));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else if (codepoint <= 0xFFFF) {
                    value += static_cast<char>(0xE0 | (codepoint >> 12));
                    value += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else {
                    add_error("Invalid unicode codepoint in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            }
        }
    } else {
        value += advance();
    }
    
    while (!at_end() && (is_identifier_part(current_char()) || 
                        (current_char() == '\\' && peek_char() == 'u'))) {
        if (current_char() == '\\' && peek_char() == 'u') {
            contains_unicode_escapes = true;
            advance();
            advance();
            
            if (current_char() == '{') {
                advance();
                std::string hex_digits;
                while (!at_end() && current_char() != '}' && hex_digits.length() < 6) {
                    if (is_hex_digit(current_char())) {
                        hex_digits += current_char();
                        advance();
                    } else {
                        add_error("Invalid unicode escape sequence in identifier");
                        return create_token(TokenType::INVALID, value, start);
                    }
                }
                if (current_char() != '}') {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
                advance();
                
                unsigned long codepoint = std::strtoul(hex_digits.c_str(), nullptr, 16);
                if (is_invalid_id_continue_cp((uint32_t)codepoint)) {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
                if (codepoint <= 0x7F) {
                    value += static_cast<char>(codepoint);
                } else if (codepoint <= 0x7FF) {
                    value += static_cast<char>(0xC0 | (codepoint >> 6));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else if (codepoint <= 0xFFFF) {
                    value += static_cast<char>(0xE0 | (codepoint >> 12));
                    value += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else if (codepoint <= 0x10FFFF) {
                    value += static_cast<char>(0xF0 | (codepoint >> 18));
                    value += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
                    value += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else {
                    add_error("Invalid unicode codepoint in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            } else {
                std::string hex_digits;
                for (int i = 0; i < 4 && !at_end(); i++) {
                    if (is_hex_digit(current_char())) {
                        hex_digits += current_char();
                        advance();
                    } else {
                        add_error("Invalid unicode escape sequence in identifier");
                        return create_token(TokenType::INVALID, value, start);
                    }
                }

                unsigned long codepoint = std::strtoul(hex_digits.c_str(), nullptr, 16);
                if (is_invalid_id_continue_cp((uint32_t)codepoint)) {
                    add_error("Invalid unicode escape sequence in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
                if (codepoint <= 0x7F) {
                    value += static_cast<char>(codepoint);
                } else if (codepoint <= 0x7FF) {
                    value += static_cast<char>(0xC0 | (codepoint >> 6));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else if (codepoint <= 0xFFFF) {
                    value += static_cast<char>(0xE0 | (codepoint >> 12));
                    value += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                    value += static_cast<char>(0x80 | (codepoint & 0x3F));
                } else {
                    add_error("Invalid unicode codepoint in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            }
        } else {
            unsigned char uch = static_cast<unsigned char>(current_char());
            if (uch >= 0xC0) {
                uint32_t cp = decode_utf8_at(source(), position_);
                if (is_invalid_id_continue_cp(cp)) {
                    add_error("Invalid character in identifier");
                    return create_token(TokenType::INVALID, value, start);
                }
            }
            value += advance();
        }
    }

    TokenType type = keyword_type(value);

    if (contains_unicode_escapes) {
        if (type != TokenType::IDENTIFIER) {
            // Escaped reserved keyword (e.g. if = if) -> IDENTIFIER with escape flag
            Token tok = create_token(TokenType::IDENTIFIER, value, start);
            tok.set_escaped_keyword(true);
            return tok;
        }
        // Also flag contextual keywords (get, set, async, static, from, of, let, etc.)
        // when they contain unicode escapes -- needed for early error detection
        static const std::unordered_set<std::string> contextual = {
            "get", "set", "async", "static", "from", "of", "let", "target",
            "meta", "as", "new", "yield", "await"
        };
        if (contextual.count(value)) {
            Token tok = create_token(type, value, start);
            tok.set_escaped_keyword(true);
            return tok;
        }
    }

    // ES5 7.6.1.2's future reserved words are deliberately not refused here.
    // They are reserved where a name is bound or read, not where an identifier
    // merely spells something: `{ public: 1 }` and `x.private` are ordinary
    // strict code. Only the parser knows which position it is in, and it
    // refuses them at every one that binds -- see is_strict_reserved_name.

    return create_token(type, value, start);
}

Token Lexer::read_number() {
    Position start = current_position_;
    size_t start_pos = position_;
    double value = 0.0;
    
    if (current_char() == '0') {
        char next = peek_char();
        if (next == 'x' || next == 'X') {
            advance();
            advance();
            if (at_end() || !is_hex_digit(current_char())) {
                add_error("SyntaxError: Invalid hex literal - missing digits");
                return create_token(TokenType::INVALID, start);
            }
            value = parse_hex_literal();
        } else if (next == 'b' || next == 'B') {
            advance();
            advance();
            if (at_end() || !is_binary_digit(current_char())) {
                add_error("SyntaxError: Invalid binary literal - missing digits");
                return create_token(TokenType::INVALID, start);
            }
            size_t error_count_before = errors_.size();
            value = parse_binary_literal();
            if (errors_.size() > error_count_before) {
                return create_token(TokenType::INVALID, start);
            }
        } else if (next == 'o' || next == 'O') {
            advance();
            advance();
            if (at_end() || !is_octal_digit(current_char())) {
                add_error("SyntaxError: Invalid octal literal - missing digits");
                return create_token(TokenType::INVALID, start);
            }
            value = parse_octal_literal();
        } else if (std::isdigit(next)) {
            if (options_.strict_mode) {
                // Skip past the entire octal literal to avoid infinite loop
                advance(); // past '0'
                while (!at_end() && is_octal_digit(current_char())) {
                    advance();
                }
                add_error("SyntaxError: Octal literals are not allowed in strict mode");
                return create_token(TokenType::INVALID, start);
            }
            value = parse_legacy_octal_literal();
        } else if (next == '_') {
            advance();
            add_error("SyntaxError: Numeric separator cannot appear after leading zero");
            return create_token(TokenType::INVALID, start);
        } else {
            value = parse_decimal_literal();
        }
    } else {
        value = parse_decimal_literal();
    }
    
    if (!at_end() && current_char() == 'n') {
        advance();
        size_t length = position_ - start_pos - 1;
        std::string bigint_str = source().substr(start_pos, length);
        // BigInt cannot have exponent or decimal point (only for decimal BigInts; hex/bin/oct allow A-F)
        bool is_hex_bigint = bigint_str.size() >= 2 && bigint_str[0] == '0' &&
                             (bigint_str[1] == 'x' || bigint_str[1] == 'X');
        if (!is_hex_bigint && (bigint_str.find('e') != std::string::npos ||
                               bigint_str.find('E') != std::string::npos)) {
            add_error("SyntaxError: Invalid BigInt literal");
            return create_token(TokenType::INVALID, start);
        }
        if (bigint_str.find('.') != std::string::npos) {
            add_error("SyntaxError: Invalid BigInt literal");
            return create_token(TokenType::INVALID, start);
        }
        // BigInt cannot have legacy octal prefix (0<digit>)
        if (bigint_str.size() >= 2 && bigint_str[0] == '0' && std::isdigit((unsigned char)bigint_str[1])) {
            add_error("SyntaxError: Invalid BigInt literal");
            return create_token(TokenType::INVALID, start);
        }
        return create_token(TokenType::BIGINT_LITERAL, bigint_str, start);
    }

    // Numeric literal must not be immediately followed by an identifier start
    if (!at_end() && (std::isdigit((unsigned char)current_char()) || is_identifier_start(current_char()))) {
        add_error("SyntaxError: Numeric literal must not be immediately followed by a decimal digit or identifier start");
        return create_token(TokenType::INVALID, start);
    }

    return create_token(TokenType::NUMBER, value, start);
}

Token Lexer::read_string(char quote) {
    Position start = current_position_;
    advance();

    // Check if any backslash escape sequences appear in this string.
    // Needed to reject 'use strict' as a directive prologue.
    size_t scan_pos = position_;
    bool has_escapes = false;
    while (scan_pos < source().size() && source()[scan_pos] != quote) {
        if (source()[scan_pos] == '\n' || source()[scan_pos] == '\r') break;
        if (source()[scan_pos] == '\\') { has_escapes = true; break; }
        scan_pos++;
    }

    current_string_has_legacy_octal_ = false;
    std::string value;
    // The scan above already walked to the closing quote when there are no
    // escapes to handle, so parse_string_literal would just re-walk the same
    // span one character at a time to arrive at the identical bytes. This is
    // the common case -- most string literals have no escapes -- so take the
    // span it already found directly instead of re-deriving it.
    if (!has_escapes && scan_pos < source().size() && source()[scan_pos] == quote) {
        size_t len = scan_pos - position_;
        value = source().substr(position_, len);
        current_position_.column += static_cast<uint32_t>(len);
        position_ = scan_pos;
        current_position_.offset = static_cast<uint32_t>(position_);
    } else {
        value = parse_string_literal(quote);
    }

    if (at_end() || current_char() != quote) {
        add_error("Unterminated string literal");
        return create_token(TokenType::INVALID, start);
    }

    advance();
    Token tok = create_token(TokenType::STRING, value, start);
    tok.set_string_has_escapes(has_escapes);
    tok.set_string_has_legacy_octal(current_string_has_legacy_octal_);
    return tok;
}

// Index of the `}` that closes a substitution whose body starts at `i` (just
// after the `${`), or npos. Braces inside strings, nested templates, comments
// and regular expressions do not count.
size_t find_template_substitution_end(const std::string& s, size_t i) {
    int depth = 1;
    char prev = '{';  // last significant character, to tell a regex from a division
    while (i < s.length()) {
        char c = s[i];
        if (c == '\'' || c == '"') {
            size_t j = i + 1;
            while (j < s.length() && s[j] != c) { if (s[j] == '\\') j++; j++; }
            i = j + 1; prev = c; continue;
        }
        if (c == '`') {
            size_t j = i + 1;
            while (j < s.length() && s[j] != '`') {
                if (s[j] == '\\') { j += 2; continue; }
                if (s[j] == '$' && j + 1 < s.length() && s[j + 1] == '{') {
                    size_t e = find_template_substitution_end(s, j + 2);
                    if (e == std::string::npos) return e;
                    j = e + 1; continue;
                }
                j++;
            }
            i = j + 1; prev = '`'; continue;
        }
        if (c == '/' && i + 1 < s.length() && s[i + 1] == '/') {
            while (i < s.length() && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < s.length() && s[i + 1] == '*') {
            size_t e = s.find("*/", i + 2);
            if (e == std::string::npos) return e;
            i = e + 2; continue;
        }
        if (c == '/' && std::strchr("(,=:[!&|?{};+-*%<>~^", prev)) {
            size_t j = i + 1;
            bool in_class = false;
            while (j < s.length() && (in_class || s[j] != '/')) {
                if (s[j] == '\\') j++;
                else if (s[j] == '[') in_class = true;
                else if (s[j] == ']') in_class = false;
                j++;
            }
            i = j + 1; prev = ')'; continue;
        }
        if (c == '{') depth++;
        else if (c == '}' && --depth == 0) return i;
        if (!std::isspace((unsigned char)c)) prev = c;
        i++;
    }
    return std::string::npos;
}

// A `$` that came from `\$` and is followed by `{`. See read_template_literal.
static constexpr char kEscapedDollar = '\x02';

Token Lexer::read_template_literal() {
    Position start = current_position_;
    advance();

    // ES2018: track cooked validity per text segment, not globally.
    // Expression markers ${...} are preserved in full_cooked so the parser can
    // find them even when a prior text segment has invalid escapes.
    std::string full_cooked;  // final cooked output (with expression markers)
    std::string full_raw;     // final raw output (with expression markers)
    std::string seg_cooked;   // accumulated cooked chars for current text segment
    bool seg_valid = true;    // is current text segment's cooked value valid?

    while (!at_end() && current_char() != '`') {
        if (current_char() == '$' && peek_char() == '{') {
            // End of text segment: commit it, then pass expression through verbatim
            if (!seg_valid) full_cooked += "\x01";
            else full_cooked += seg_cooked;
            seg_cooked.clear();
            seg_valid = true;

            char c1 = advance(); // '$'
            char c2 = advance(); // '{'
            full_cooked += c1; full_raw += c1;
            full_cooked += c2; full_raw += c2;

            size_t close = find_template_substitution_end(source(), position_);
            while (!at_end() && (close == std::string::npos || position_ <= close)) {
                char ch = advance();
                full_cooked += ch; full_raw += ch;
            }
        } else if (current_char() == '\\') {
            size_t raw_start = position_;
            size_t error_count_before = errors_.size();
            std::string cooked_char = parse_escape_sequence(true);
            std::string raw_piece = source().substr(raw_start, position_ - raw_start);
            // TRV normalizes CR/CRLF to LF even inside a LineContinuation escape's raw text.
            std::string normalized_piece;
            for (size_t i = 0; i < raw_piece.size(); i++) {
                if (raw_piece[i] == '\r') {
                    normalized_piece += '\n';
                    if (i + 1 < raw_piece.size() && raw_piece[i + 1] == '\n') i++;
                } else {
                    normalized_piece += raw_piece[i];
                }
            }
            // `\${` is a literal dollar-brace, not a substitution. Both the
            // cooked and the raw strings carry text segments and expression
            // markers in one buffer, using a plain `${` as the marker, so an
            // escaped one cooked to `${` was indistinguishable from a real
            // substitution and got evaluated -- in the ENCLOSING scope, which
            // is why the name inside it read as undefined. Stand it aside as a
            // sentinel (the same trick the invalid-segment \x01 already uses)
            // and put the dollar back after the split.
            bool literal_dollar_brace = cooked_char == "$" && !at_end() && current_char() == '{';
            if (literal_dollar_brace) {
                normalized_piece.back() = kEscapedDollar;  // raw keeps its backslash
            }
            full_raw += normalized_piece;
            if (errors_.size() > error_count_before) {
                errors_.resize(error_count_before);
                seg_valid = false;
            } else if (seg_valid) {
                seg_cooked += literal_dollar_brace ? std::string(1, kEscapedDollar) : cooked_char;
            }
        } else if (current_char() == '\r') {
            // ES6: Normalize CR and CRLF to LF in template literals
            advance();
            if (!at_end() && current_char() == '\n') advance();
            if (seg_valid) seg_cooked += '\n';
            full_raw += '\n';
        } else {
            char ch = advance();
            if (seg_valid) seg_cooked += ch;
            full_raw += ch;
        }
    }

    if (at_end()) {
        add_error("Unterminated template literal");
        return create_token(TokenType::INVALID, start);
    }

    advance(); // skip closing backtick

    // Commit the final text segment
    if (!seg_valid) full_cooked += "\x01";
    else full_cooked += seg_cooked;

    // Encode: 4-byte big-endian cooked length, then cooked bytes, then raw bytes.
    // Using a length prefix avoids conflicts when cooked contains null chars (\0 escapes).
    uint32_t cooked_len = static_cast<uint32_t>(full_cooked.size());
    std::string token_value(4, '\0');
    token_value[0] = static_cast<char>((cooked_len >> 24) & 0xFF);
    token_value[1] = static_cast<char>((cooked_len >> 16) & 0xFF);
    token_value[2] = static_cast<char>((cooked_len >> 8) & 0xFF);
    token_value[3] = static_cast<char>(cooked_len & 0xFF);
    token_value += full_cooked;
    token_value += full_raw;
    return create_token(TokenType::TEMPLATE_LITERAL, token_value, start);
}

// Moves over a run of bytes that cannot change the line, the comment
// terminator, or the start of a multi-byte line separator, updating the column
// once. Returns how many bytes it moved, which is zero when the current byte
// is one of the stops.
size_t Lexer::skip_plain_run(bool stop_at_star) {
    const std::string& src = source();
    const size_t limit = std::min(stop_offset_, src.size());
    size_t end = position_;
    while (end < limit) {
        const unsigned char c = static_cast<unsigned char>(src[end]);
        if (c == '\n' || c == '\r' || c == 0xE2 || (stop_at_star && c == '*')) break;
        end++;
    }
    const size_t moved = end - position_;
    current_position_.column += static_cast<uint32_t>(moved);
    position_ = end;
    current_position_.offset = static_cast<uint32_t>(end);
    return moved;
}

Token Lexer::read_single_line_comment() {
    Position start = current_position_;
    advance();
    advance();

    // A comment the caller is going to drop has no use for its text, and
    // collecting it a byte at a time was a copy of every comment in the file.
    if (options_.skip_comments) {
        while (!at_end() && !is_line_terminator(current_char())) {
            if (skip_plain_run(false) == 0) advance();
        }
        return create_token(TokenType::COMMENT, start);
    }

    std::string value;
    while (!at_end() && !is_line_terminator(current_char())) {
        value += advance();
    }
    
    return create_token(TokenType::COMMENT, value, start);
}

Token Lexer::read_multi_line_comment() {
    Position start = current_position_;
    advance();
    advance();

    if (options_.skip_comments) {
        // A block comment with a line terminator inside it counts as one for
        // the rules that ask (ASI, `return /*\n*/ x`), and the parser learns
        // of a line break from a NEWLINE token, so that is what stands in for
        // the comment then.
        bool saw_terminator = false;
        while (!at_end()) {
            if (current_char() == '*' && peek_char() == '/') {
                advance();
                advance();
                return create_token(saw_terminator ? TokenType::NEWLINE : TokenType::COMMENT, start);
            }
            if ((unsigned char)current_char() == 0xE2 &&
                position_ + 2 < source().length() &&
                (unsigned char)source()[position_ + 1] == 0x80 &&
                ((unsigned char)source()[position_ + 2] == 0xA8 ||
                 (unsigned char)source()[position_ + 2] == 0xA9)) {
                advance(); advance(); advance();
                current_position_.line++;
                current_position_.column = 1;
                saw_terminator = true;
                continue;
            }
            if (skip_plain_run(true) == 0) {
                if (current_char() == '\n' || current_char() == '\r') saw_terminator = true;
                advance();
            }
        }
        add_error("SyntaxError: Unterminated block comment");
        return create_token(TokenType::INVALID, start);
    }

    std::string value;
    while (!at_end()) {
        if (current_char() == '*' && peek_char() == '/') {
            advance();
            advance();
            return create_token(TokenType::COMMENT, value, start);
        }
        // U+2028 LINE SEPARATOR (E2 80 A8) and U+2029 PARAGRAPH SEPARATOR (E2 80 A9)
        // must be treated as line terminators
        if ((unsigned char)current_char() == 0xE2 &&
            position_ + 2 < source().length() &&
            (unsigned char)source()[position_ + 1] == 0x80 &&
            ((unsigned char)source()[position_ + 2] == 0xA8 ||
             (unsigned char)source()[position_ + 2] == 0xA9)) {
            value += advance(); value += advance(); value += advance();
            current_position_.line++;
            current_position_.column = 1;
            continue;
        }
        value += advance();
    }

    add_error("SyntaxError: Unterminated block comment");
    return create_token(TokenType::INVALID, start);
}

Token Lexer::read_operator() {
    Position start = current_position_;
    char ch = current_char();
    
    switch (ch) {
        case '+':
            advance();
            if (current_char() == '+') {
                advance();
                return create_token(TokenType::INCREMENT, start);
            } else if (current_char() == '=') {
                advance();
                return create_token(TokenType::PLUS_ASSIGN, start);
            }
            return create_token(TokenType::PLUS, start);
            
        case '-':
            advance();
            if (current_char() == '-') {
                advance();
                return create_token(TokenType::DECREMENT, start);
            } else if (current_char() == '=') {
                advance();
                return create_token(TokenType::MINUS_ASSIGN, start);
            }
            return create_token(TokenType::MINUS, start);
            
        case '*':
            advance();
            if (current_char() == '*') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::EXPONENT_ASSIGN, start);
                }
                return create_token(TokenType::EXPONENT, start);
            } else if (current_char() == '=') {
                advance();
                return create_token(TokenType::MULTIPLY_ASSIGN, start);
            }
            return create_token(TokenType::MULTIPLY, start);
            
        case '/':
            if (is_regex_context()) {
                return read_regex();
            }

            advance();
            if (current_char() == '=') {
                advance();
                return create_token(TokenType::DIVIDE_ASSIGN, start);
            }
            return create_token(TokenType::DIVIDE, start);
            
        case '%':
            advance();
            if (current_char() == '=') {
                advance();
                return create_token(TokenType::MODULO_ASSIGN, start);
            }
            return create_token(TokenType::MODULO, start);
            
        case '=':
            advance();
            if (current_char() == '=') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::STRICT_EQUAL, start);
                }
                return create_token(TokenType::EQUAL, start);
            } else if (current_char() == '>') {
                advance();
                return create_token(TokenType::ARROW, start);
            }
            return create_token(TokenType::ASSIGN, start);
            
        case '!':
            advance();
            if (current_char() == '=') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::STRICT_NOT_EQUAL, start);
                }
                return create_token(TokenType::NOT_EQUAL, start);
            }
            return create_token(TokenType::LOGICAL_NOT, start);
            
        case '<':
            advance();
            if (current_char() == '=') {
                advance();
                return create_token(TokenType::LESS_EQUAL, start);
            } else if (current_char() == '<') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::LEFT_SHIFT_ASSIGN, start);
                }
                return create_token(TokenType::LEFT_SHIFT, start);
            }
            return create_token(TokenType::LESS_THAN, start);
            
        case '>':
            advance();
            if (current_char() == '=') {
                advance();
                return create_token(TokenType::GREATER_EQUAL, start);
            } else if (current_char() == '>') {
                advance();
                if (current_char() == '>') {
                    advance();
                    if (current_char() == '=') {
                        advance();
                        return create_token(TokenType::UNSIGNED_RIGHT_SHIFT_ASSIGN, start);
                    }
                    return create_token(TokenType::UNSIGNED_RIGHT_SHIFT, start);
                } else if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::RIGHT_SHIFT_ASSIGN, start);
                }
                return create_token(TokenType::RIGHT_SHIFT, start);
            }
            return create_token(TokenType::GREATER_THAN, start);
            
        case '&':
            advance();
            if (current_char() == '&') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::LOGICAL_AND_ASSIGN, start);
                }
                return create_token(TokenType::LOGICAL_AND, start);
            } else if (current_char() == '=') {
                advance();
                return create_token(TokenType::BITWISE_AND_ASSIGN, start);
            }
            return create_token(TokenType::BITWISE_AND, start);
            
        case '|':
            advance();
            if (current_char() == '|') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::LOGICAL_OR_ASSIGN, start);
                }
                return create_token(TokenType::LOGICAL_OR, start);
            } else if (current_char() == '=') {
                advance();
                return create_token(TokenType::BITWISE_OR_ASSIGN, start);
            }
            return create_token(TokenType::BITWISE_OR, start);
            
        case '^':
            advance();
            if (current_char() == '=') {
                advance();
                return create_token(TokenType::BITWISE_XOR_ASSIGN, start);
            }
            return create_token(TokenType::BITWISE_XOR, start);
            
        case '.':
            advance();
            if (current_char() == '.' && peek_char() == '.') {
                advance();
                advance();
                return create_token(TokenType::ELLIPSIS, start);
            }
            return create_token(TokenType::DOT, start);
            
        case '?':
            advance();
            if (current_char() == '.' && (position_ + 1 >= source().size() || !std::isdigit((unsigned char)source()[position_ + 1]))) {
                advance();
                return create_token(TokenType::OPTIONAL_CHAINING, start);
            } else if (current_char() == '?') {
                advance();
                if (current_char() == '=') {
                    advance();
                    return create_token(TokenType::NULLISH_ASSIGN, start);
                }
                return create_token(TokenType::NULLISH_COALESCING, start);
            }
            return create_token(TokenType::QUESTION, start);
            
        default:
            advance();
            add_error("Unexpected character: " + std::string(1, ch));
            return create_token(TokenType::INVALID, start);
    }
}

static uint32_t decode_utf8_at(const std::string& src, size_t pos) {
    unsigned char c0 = static_cast<unsigned char>(src[pos]);
    if (c0 < 0x80) return c0;
    if (c0 < 0xC2) return 0xFFFD;
    if (c0 < 0xE0) {
        if (pos + 1 >= src.size()) return 0xFFFD;
        return ((c0 & 0x1F) << 6) | (static_cast<unsigned char>(src[pos + 1]) & 0x3F);
    }
    if (c0 < 0xF0) {
        if (pos + 2 >= src.size()) return 0xFFFD;
        return ((c0 & 0x0F) << 12)
             | ((static_cast<unsigned char>(src[pos + 1]) & 0x3F) << 6)
             | (static_cast<unsigned char>(src[pos + 2]) & 0x3F);
    }
    if (c0 < 0xF8) {
        if (pos + 3 >= src.size()) return 0xFFFD;
        return ((c0 & 0x07) << 18)
             | ((static_cast<unsigned char>(src[pos + 1]) & 0x3F) << 12)
             | ((static_cast<unsigned char>(src[pos + 2]) & 0x3F) << 6)
             | (static_cast<unsigned char>(src[pos + 3]) & 0x3F);
    }
    return 0xFFFD;
}

static bool is_unicode_id_start(uint32_t cp) {
    if (cp > 0xFFFF) return true;
    if (cp == 0x180E) return false; // Mongolian Vowel Separator: Cf, not ID_Start
    // The Latin-1 letters: the feminine and masculine ordinal indicators and the micro sign are letters (Lo, Ll); the multiplication and
    // division signs, between the capitals and the small letters, are not.
    if (cp == 0x00AA || cp == 0x00B5 || cp == 0x00BA) return true;
    if (cp == 0x00D7 || cp == 0x00F7) return false;
    if (cp >= 0x00C0 && cp < 0x2000) return true;
    if (cp < 0x2070) return false;
    if (cp == 0x2071 || cp == 0x207F) return true;
    if (cp >= 0x2090 && cp <= 0x209C) return true;
    if (cp < 0x2100) return false;
    if (cp == 0x2102 || cp == 0x2107) return true;
    if (cp >= 0x210A && cp <= 0x2113) return true;
    if (cp == 0x2115) return true;
    if (cp == 0x2118) return true; 
    if (cp >= 0x2119 && cp <= 0x211D) return true;
    if (cp == 0x2124 || cp == 0x2126 || cp == 0x2128) return true;
    if (cp >= 0x212A && cp <= 0x2139) return true;
    if (cp >= 0x213C && cp <= 0x213F) return true;
    if (cp >= 0x2145 && cp <= 0x2149) return true;
    if (cp == 0x214E) return true;
    if (cp < 0x2160) return false;
    if (cp <= 0x2188) return true;
    if (cp < 0x2C00) return false;
    if (cp <= 0x2DFF) return true;
    if (cp < 0x2E80) return false;
    return true;
}

static bool is_invalid_id_start_cp(uint32_t cp) {
    if (cp == 0x0A || cp == 0x0D || cp == 0x2028 || cp == 0x2029) return true;
    if (cp == 0x200C || cp == 0x200D) return true;
    if (cp == 0x2E2F) return true;
    if (cp < 0x80) return !(std::isalpha((int)cp) || cp == '_' || cp == '$');
    return false;
}

static bool is_invalid_id_continue_cp(uint32_t cp) {
    if (cp == 0x0A || cp == 0x0D || cp == 0x2028 || cp == 0x2029) return true;
    if (cp == 0x180E) return true; // Mongolian Vowel Separator: Cf, not ID_Continue
    if (cp == 0x2E2F) return true; // Vertical Tilde: Lm + Pattern_Syntax, not ID_Continue
    if (cp == 0x00A0) return true; // NO-BREAK SPACE: WhiteSpace, not ID_Continue
    if (cp == 0x00D7 || cp == 0x00F7) return true; // multiplication and division signs: Sm, not ID_Continue
    if (cp < 0x80) return !(std::isalnum((int)cp) || cp == '_' || cp == '$');
    return false;
}

bool Lexer::is_identifier_start(char ch) const {
    unsigned char uch = static_cast<unsigned char>(ch);
    if (uch < 0x80) return (kIdentTable[uch] & kIdStart) || ch == '\\';
    {
        if (utf8_whitespace_bytes() > 0) return false;
        if (utf8_line_terminator_bytes() > 0) return false;
        uint32_t cp = decode_utf8_at(source(), position_);
        return is_unicode_id_start(cp);
    }
    return false;
}

bool Lexer::is_identifier_part(char ch) const {
    unsigned char uch = static_cast<unsigned char>(ch);
    if (uch < 0x80) return kIdentTable[uch] & kIdPart;
    if (utf8_whitespace_bytes() > 0) return false;
    if (utf8_line_terminator_bytes() > 0) return false;
    return true;
}

bool Lexer::is_digit(char ch) const {
    return ch >= '0' && ch <= '9';
}

bool Lexer::is_hex_digit(char ch) const {
    return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

bool Lexer::is_binary_digit(char ch) const {
    return ch == '0' || ch == '1';
}

bool Lexer::is_octal_digit(char ch) const {
    return ch >= '0' && ch <= '7';
}

bool Lexer::is_regex_context() const {
    switch (last_token_type_) {
        case TokenType::ASSIGN:
        case TokenType::PLUS_ASSIGN:
        case TokenType::MINUS_ASSIGN:
        case TokenType::MULTIPLY_ASSIGN:
        case TokenType::DIVIDE_ASSIGN:
        case TokenType::MODULO_ASSIGN:
        case TokenType::LEFT_PAREN:
        case TokenType::LEFT_BRACKET:
        case TokenType::LEFT_BRACE:
        case TokenType::COMMA:
        case TokenType::SEMICOLON:
        case TokenType::COLON:
        case TokenType::QUESTION:
        case TokenType::LOGICAL_NOT:
        case TokenType::BITWISE_AND:
        case TokenType::BITWISE_OR:
        case TokenType::BITWISE_XOR:
        case TokenType::PLUS:
        case TokenType::MINUS:
        case TokenType::MULTIPLY:
        case TokenType::DIVIDE:
        case TokenType::MODULO:
        case TokenType::LESS_THAN:
        case TokenType::GREATER_THAN:
        case TokenType::EQUAL:
        case TokenType::NOT_EQUAL:
        case TokenType::STRICT_EQUAL:
        case TokenType::STRICT_NOT_EQUAL:

        case TokenType::RETURN:
        case TokenType::THROW:
        case TokenType::NEW:
        case TokenType::TYPEOF:
        case TokenType::VOID:
        case TokenType::DELETE:
        case TokenType::IN:
        case TokenType::INSTANCEOF:
        case TokenType::YIELD:
        case TokenType::AWAIT:
        case TokenType::CASE:
        case TokenType::ELSE:
        // `do /re/.test(x);` -- a statement follows, not an operand.
        case TokenType::DO:
        // `[...a, .../re/.test(s)]`: an operand follows.
        case TokenType::ELLIPSIS:

        case TokenType::EOF_TOKEN:
            return true;

        case TokenType::OF: {
            // `for (x of /re/.test(y) ? a : b)`: the `of` of a for-of head; anywhere else it is a name being divided.
            if (tokens_so_far_ == nullptr) return false;
            const auto& toks = *tokens_so_far_;
            int seen = 0;
            for (int i = (int)toks.lexed_count() - 2; i >= 0 && seen < 12; i--) {
                TokenType tt = toks[i].get_type();
                if (tt == TokenType::NEWLINE || tt == TokenType::WHITESPACE || tt == TokenType::COMMENT) continue;
                seen++;
                if (tt == TokenType::FOR) return true;
                if (tt == TokenType::SEMICOLON || tt == TokenType::RIGHT_PAREN || tt == TokenType::LEFT_BRACE ||
                    tt == TokenType::RIGHT_BRACE) return false;
            }
            return false;
        }

        case TokenType::RIGHT_PAREN: {
            // A `)` usually ends an operand, so `/` after it divides. The
            // exception is the one closing an if/for/while/with header: a
            // statement follows there, and `for (x of y) /re/.test(x)` is a
            // regular expression rather than a division of `y`.
            if (tokens_so_far_ == nullptr) return false;
            const auto& toks = *tokens_so_far_;
            int depth = 0;
            int open_idx = -1;
            for (int i = (int)toks.lexed_count() - 1; i >= 0; i--) {
                TokenType tt = toks[i].get_type();
                if (tt == TokenType::NEWLINE) continue;
                if (tt == TokenType::RIGHT_PAREN) depth++;
                else if (tt == TokenType::LEFT_PAREN) {
                    if (--depth == 0) { open_idx = i; break; }
                }
            }
            if (open_idx <= 0) return false;
            int prev = open_idx - 1;
            while (prev >= 0 && toks[prev].get_type() == TokenType::NEWLINE) prev--;
            if (prev < 0) return false;
            switch (toks[prev].get_type()) {
                case TokenType::IF:
                case TokenType::FOR:
                case TokenType::WHILE:
                case TokenType::WITH:
                    return true;
                default:
                    return false;
            }
        }

        case TokenType::RIGHT_BRACE:
            // Scan backward to find the matching { and determine if it's a block body
            if (tokens_so_far_ == nullptr) return false;
            {
                const auto& toks = *tokens_so_far_;
                int depth = 0;
                int match_idx = -1;
                for (int i = (int)toks.lexed_count() - 1; i >= 0; i--) {
                    TokenType tt = toks[i].get_type();
                    if (tt == TokenType::NEWLINE) continue;
                    if (tt == TokenType::RIGHT_BRACE) { depth++; }
                    else if (tt == TokenType::LEFT_BRACE) {
                        if (--depth == 0) { match_idx = i; break; }
                    }
                }
                if (match_idx < 0) return true;

                // Find the first non-NEWLINE token before the matching {
                int prev_idx = match_idx - 1;
                while (prev_idx >= 0 && toks[prev_idx].get_type() == TokenType::NEWLINE) prev_idx--;
                if (prev_idx < 0) return true; // { at very start = standalone block

                TokenType prev = toks[prev_idx].get_type();
                switch (prev) {
                    case TokenType::SEMICOLON:
                    case TokenType::DO:
                    case TokenType::ELSE:
                    case TokenType::TRY:
                    case TokenType::FINALLY:
                    case TokenType::CATCH:       // `catch {}`: no binding
                    case TokenType::LEFT_BRACE:  // a block opening a block, or the first statement of a body
                    case TokenType::RIGHT_BRACE: // a block after a block
                    case TokenType::COLON: // labeled block
                        return true;
                    case TokenType::FUNCTION:
                    case TokenType::CLASS:
                        return true; // anonymous function/class body
                    case TokenType::ARROW:
                        return false; // arrow function body is expression context
                    case TokenType::RIGHT_PAREN: {
                        // Find matching ( and look at what precedes it
                        int d2 = 0;
                        int pi = -1;
                        for (int i = prev_idx; i >= 0; i--) {
                            TokenType tt = toks[i].get_type();
                            if (tt == TokenType::NEWLINE) continue;
                            if (tt == TokenType::RIGHT_PAREN) d2++;
                            else if (tt == TokenType::LEFT_PAREN) {
                                if (--d2 == 0) { pi = i; break; }
                            }
                        }
                        if (pi < 0) return true;
                        // Scan backward from pi, skipping identifiers/*/async to find keyword
                        for (int i = pi - 1; i >= 0; i--) {
                            TokenType tt = toks[i].get_type();
                            if (tt == TokenType::NEWLINE) continue;
                            if (tt == TokenType::FUNCTION || tt == TokenType::CLASS ||
                                tt == TokenType::IF || tt == TokenType::WHILE ||
                                tt == TokenType::FOR || tt == TokenType::WITH ||
                                tt == TokenType::CATCH || tt == TokenType::SWITCH)
                                return true;
                            if (tt == TokenType::IDENTIFIER || tt == TokenType::MULTIPLY ||
                                tt == TokenType::ASYNC)
                                continue;
                            break;
                        }
                        return false;
                    }
                    case TokenType::IDENTIFIER: {
                        // Could be class/function name: class Foo {}, function foo {}
                        if (prev_idx >= 1) {
                            int pp = prev_idx - 1;
                            while (pp >= 0 && toks[pp].get_type() == TokenType::NEWLINE) pp--;
                            if (pp >= 0) {
                                TokenType tt = toks[pp].get_type();
                                if (tt == TokenType::FUNCTION || tt == TokenType::CLASS ||
                                    tt == TokenType::EXTENDS)
                                    return true;
                            }
                        }
                        return false;
                    }
                    default:
                        return false;
                }
            }

        default:
            return false;
    }
}

int Lexer::utf8_whitespace_bytes() const {
    if (position_ >= source().length()) return 0;
    unsigned char b1 = static_cast<unsigned char>(source()[position_]);
    if (b1 == 0xC2 && position_ + 1 < source().length()) {
        unsigned char b2 = static_cast<unsigned char>(source()[position_ + 1]);
        if (b2 == 0xA0) return 2;
    }
    if (b1 == 0xE2 && position_ + 2 < source().length()) {
        unsigned char b2 = static_cast<unsigned char>(source()[position_ + 1]);
        unsigned char b3 = static_cast<unsigned char>(source()[position_ + 2]);
        if (b2 == 0x80 && b3 >= 0x80 && b3 <= 0x8B) return 3;
        if (b2 == 0x80 && b3 == 0xAF) return 3;
        if (b2 == 0x81 && b3 == 0x9F) return 3;
    }
    if (b1 == 0xE1 && position_ + 2 < source().length()) {
        unsigned char b2 = static_cast<unsigned char>(source()[position_ + 1]);
        unsigned char b3 = static_cast<unsigned char>(source()[position_ + 2]);
        if (b2 == 0x9A && b3 == 0x80) return 3; // U+1680 OGHAM SPACE MARK
    }
    if (b1 == 0xE3 && position_ + 2 < source().length()) {
        unsigned char b2 = static_cast<unsigned char>(source()[position_ + 1]);
        unsigned char b3 = static_cast<unsigned char>(source()[position_ + 2]);
        if (b2 == 0x80 && b3 == 0x80) return 3;
    }
    if (b1 == 0xEF && position_ + 2 < source().length()) {
        unsigned char b2 = static_cast<unsigned char>(source()[position_ + 1]);
        unsigned char b3 = static_cast<unsigned char>(source()[position_ + 2]);
        if (b2 == 0xBB && b3 == 0xBF) return 3;
    }
    return 0;
}

int Lexer::utf8_line_terminator_bytes() const {
    if (position_ >= source().length()) return 0;
    unsigned char b1 = static_cast<unsigned char>(source()[position_]);
    if (b1 == 0xE2 && position_ + 2 < source().length()) {
        unsigned char b2 = static_cast<unsigned char>(source()[position_ + 1]);
        unsigned char b3 = static_cast<unsigned char>(source()[position_ + 2]);
        if (b2 == 0x80 && (b3 == 0xA8 || b3 == 0xA9)) return 3;
    }
    return 0;
}

bool Lexer::is_whitespace(char ch) const {
    if (ch == ' ' || ch == '\t' || ch == '\v' || ch == '\f' || ch == '\r') {
        return true;
    }
    // The multi-byte forms all start with a byte >= 0x80, so an ASCII byte
    // is answered without the bounds-checked probe of the following bytes.
    if (static_cast<unsigned char>(ch) < 0x80) return false;
    return utf8_whitespace_bytes() > 0;
}

bool Lexer::is_line_terminator(char ch) const {
    if (ch == '\n' || ch == '\r') return true;
    if (static_cast<unsigned char>(ch) < 0x80) return false;
    return utf8_line_terminator_bytes() > 0;
}

double Lexer::parse_decimal_literal() {
    std::string number_str;

    while (!at_end() && (is_digit(current_char()) || current_char() == '_')) {
        if (current_char() == '_') {
            advance();
            if (at_end() || !is_digit(current_char())) {
                add_error("SyntaxError: Invalid numeric separator");
                return 0.0;
            }
        } else {
            number_str += advance();
        }
    }

    if (!at_end() && current_char() == '.') {
        number_str += advance();
        if (!at_end() && current_char() == '_') {
            add_error("SyntaxError: Invalid numeric separator");
            return 0.0;
        }
        while (!at_end() && (is_digit(current_char()) || current_char() == '_')) {
            if (current_char() == '_') {
                advance();
                if (at_end() || !is_digit(current_char())) {
                    add_error("SyntaxError: Invalid numeric separator");
                    return 0.0;
                }
            } else {
                number_str += advance();
            }
        }
    }

    if (!at_end() && (current_char() == 'e' || current_char() == 'E')) {
        number_str += advance();
        if (!at_end() && (current_char() == '+' || current_char() == '-')) {
            number_str += advance();
        }
        while (!at_end() && (is_digit(current_char()) || current_char() == '_')) {
            if (current_char() == '_') {
                advance();
                if (at_end() || !is_digit(current_char())) {
                    add_error("SyntaxError: Invalid numeric separator");
                    return 0.0;
                }
            } else {
                number_str += advance();
            }
        }
    }

    return std::strtod(number_str.c_str(), nullptr);
}

double Lexer::parse_hex_literal() {
    double value = 0.0;
    while (!at_end() && (is_hex_digit(current_char()) || current_char() == '_')) {
        if (current_char() == '_') {
            advance();
            if (at_end() || !is_hex_digit(current_char())) {
                add_error("SyntaxError: Invalid numeric separator");
                return 0.0;
            }
            continue;
        }
        char ch = advance();
        int digit_value;
        if (is_digit(ch)) {
            digit_value = ch - '0';
        } else if (ch >= 'a' && ch <= 'f') {
            digit_value = ch - 'a' + 10;
        } else {
            digit_value = ch - 'A' + 10;
        }
        value = value * 16 + digit_value;
    }
    return value;
}

double Lexer::parse_binary_literal() {
    double value = 0.0;
    while (!at_end()) {
        if (current_char() == '_') {
            advance();
            if (at_end() || !is_binary_digit(current_char())) {
                add_error("SyntaxError: Invalid numeric separator");
                return 0.0;
            }
            continue;
        } else if (is_binary_digit(current_char())) {
            char ch = advance();
            value = value * 2 + (ch - '0');
        } else if (std::isdigit(current_char())) {
            add_error("SyntaxError: Invalid digit in binary literal");
            return 0.0;
        } else {
            break;
        }
    }
    return value;
}

double Lexer::parse_octal_literal() {
    double value = 0.0;
    while (!at_end() && (is_octal_digit(current_char()) || current_char() == '_')) {
        if (current_char() == '_') {
            advance();
            if (at_end() || !is_octal_digit(current_char())) {
                add_error("SyntaxError: Invalid numeric separator");
                return 0.0;
            }
            continue;
        }
        char ch = advance();
        value = value * 8 + (ch - '0');
    }
    return value;
}

double Lexer::parse_legacy_octal_literal() {
    double value = 0.0;
    advance();

    bool has_non_octal = false;
    std::string digits;
    while (!at_end() && std::isdigit((unsigned char)current_char())) {
        char ch = current_char();
        if (ch == '8' || ch == '9') has_non_octal = true;
        digits += ch;
        advance();
    }

    if (has_non_octal) {
        // NonOctalDecimalIntegerLiteral: treat as decimal
        value = std::stod("0" + digits);
    } else {
        for (char c : digits) value = value * 8 + (c - '0');
    }
    return value;
}

std::string Lexer::parse_string_literal(char quote) {
    std::string value;
    const std::string& src = source();
    const size_t limit = std::min(stop_offset_, src.size());
    // One table load per character: the four that end a run.
    static const auto stops = [] {
        struct T { bool dq[256] = {}; bool sq[256] = {}; } t;
        for (bool* tab : {t.dq, t.sq}) { tab[(unsigned char)'\\'] = tab[(unsigned char)'\n'] = tab[(unsigned char)'\r'] = true; }
        t.dq[(unsigned char)'"'] = true;
        t.sq[(unsigned char)'\''] = true;
        return t;
    }();
    const bool* stop = quote == '"' ? stops.dq : stops.sq;

    while (!at_end() && current_char() != quote) {
        // A run of characters that are neither the quote, a backslash nor a
        // line break goes into the value as it stands, and none of them moves
        // the line, so the run is one append and one column update instead
        // of an append and a position update per character. A long string
        // full of escapes (a bundled script inside a string) is mostly runs.
        size_t end = position_;
        if (quote != '"' && quote != '\'') {
            while (end < limit) {
                char c = src[end];
                if (c == quote || c == '\\' || c == '\n' || c == '\r') break;
                end++;
            }
        } else {
            while (end < limit && !stop[static_cast<unsigned char>(src[end])]) end++;
        }
        if (end > position_) {
            value.append(src, position_, end - position_);
            current_position_.column += static_cast<uint32_t>(end - position_);
            position_ = end;
            current_position_.offset = static_cast<uint32_t>(end);
            continue;
        }
        char ch = current_char();
        if (ch == '\n' || ch == '\r') {
            add_error("SyntaxError: Unterminated string literal");
            return value;
        }
        if (ch == '\\') {
            value += parse_escape_sequence();
        } else {
            value += advance();
        }
    }

    return value;
}

std::string Lexer::parse_escape_sequence(bool in_template) {
    advance();

    if (at_end()) {
        add_error("Unexpected end of input in escape sequence");
        return "\\";
    }

    char ch = current_char();

    // LineContinuation: \ followed by LineTerminator → empty string (11.8.4 SV)
    if (ch == '\n') { advance(); current_position_.line++; return ""; }
    if (ch == '\r') {
        advance();
        if (!at_end() && current_char() == '\n') advance(); // CRLF
        current_position_.line++;
        return "";
    }
    // U+2028 LINE SEPARATOR (E2 80 A8) and U+2029 PARAGRAPH SEPARATOR (E2 80 A9)
    if ((unsigned char)ch == 0xE2 && remaining() >= 3) {
        unsigned char b2 = (unsigned char)source()[position_ + 1];
        unsigned char b3 = (unsigned char)source()[position_ + 2];
        if (b2 == 0x80 && (b3 == 0xA8 || b3 == 0xA9)) {
            advance(); advance(); advance();
            current_position_.line++;
            return "";
        }
    }

    // ES1: Octal escape sequences \0-\377 (up to 3 octal digits)
    if (ch >= '0' && ch <= '7') {
        // \0 not followed by a decimal digit is valid; all other octal forms are legacy
        char next = peek_char(1);
        bool next_is_digit = (next >= '0' && next <= '9');
        bool is_legacy_octal = (ch != '0' || next_is_digit);
        if (is_legacy_octal) {
            if (in_template) {
                add_error("SyntaxError: Octal escape sequences are not allowed in template literals");
            } else if (options_.strict_mode) {
                add_error("SyntaxError: Octal escape sequences are not allowed in strict mode");
            } else {
                current_string_has_legacy_octal_ = true;
            }
        }
        int octal_value = 0;
        int digit_count = 0;

        // Read up to 3 octal digits
        while (digit_count < 3 && !at_end() && current_char() >= '0' && current_char() <= '7') {
            octal_value = octal_value * 8 + (current_char() - '0');
            advance();
            digit_count++;

            // Stop if value would exceed 255 (max \377)
            if (octal_value > 255) {
                position_--;
                octal_value /= 8;
                break;
            }
        }

        if (octal_value <= 0x7F) {
            return std::string(1, static_cast<char>(octal_value));
        }
        // Encode as UTF-8 to match parse_hex_escape behavior (0x80-0xFF)
        std::string utf8;
        utf8 += static_cast<char>(0xC0 | (octal_value >> 6));
        utf8 += static_cast<char>(0x80 | (octal_value & 0x3F));
        return utf8;
    }

    advance();
    switch (ch) {
        case 'n': return "\n";
        case 't': return "\t";
        case 'r': return "\r";
        case 'b': return "\b";
        case 'f': return "\f";
        case 'v': return "\v";
        case '\\': return "\\";
        case '\'': return "'";
        case '"': return "\"";
        case 'x': {
            auto r = parse_hex_escape();
            if (r.empty() && in_template) return r; // error already added
            return r;
        }
        case 'u': return parse_unicode_escape();
        case '8':
        case '9':
            if (in_template || options_.strict_mode) {
                add_error("SyntaxError: Non-octal decimal escape sequence is not allowed");
            } else {
                current_string_has_legacy_octal_ = true;
            }
            return std::string(1, ch);
        default: return std::string(1, ch);
    }
}

std::string Lexer::parse_hex_escape() {
    if (remaining() < 2) {
        add_error("Invalid hex escape sequence");
        return "";
    }

    char high = current_char();
    if (!is_hex_digit(high)) {
        add_error("Invalid hex escape sequence");
        return "";
    }
    advance();

    char low = current_char();
    if (!is_hex_digit(low)) {
        add_error("Invalid hex escape sequence");
        return "";
    }
    advance();
    
    int value = 0;
    if (is_digit(high)) value += (high - '0') * 16;
    else if (high >= 'a' && high <= 'f') value += (high - 'a' + 10) * 16;
    else value += (high - 'A' + 10) * 16;
    
    if (is_digit(low)) value += low - '0';
    else if (low >= 'a' && low <= 'f') value += low - 'a' + 10;
    else value += low - 'A' + 10;
    
    if (value <= 0x7F) {
        return std::string(1, static_cast<char>(value));
    }
    // Encode as 2-byte UTF-8 (0x80-0xFF range)
    std::string utf8;
    utf8 += static_cast<char>(0xC0 | (value >> 6));
    utf8 += static_cast<char>(0x80 | (value & 0x3F));
    return utf8;
}

std::string Lexer::parse_unicode_escape() {
    // Check for \u{X...} format (ES6 extended unicode escapes)
    if (current_char() == '{') {
        advance(); // skip '{'
        std::string hex_digits;
        while (!at_end() && current_char() != '}') {
            char ch = current_char();
            if (!is_hex_digit(ch)) {
                add_error("Invalid unicode escape sequence");
                return "";
            }
            hex_digits += ch;
            advance();
        }

        if (current_char() != '}') {
            add_error("Invalid unicode escape sequence: missing '}'");
            return "";
        }
        advance(); // skip '}'

        if (hex_digits.empty() || hex_digits.length() > 6) {
            add_error("Invalid unicode escape sequence: invalid length");
            return "";
        }

        // Parse hex value
        uint32_t codepoint = 0;
        for (char c : hex_digits) {
            codepoint *= 16;
            if (c >= '0' && c <= '9') codepoint += c - '0';
            else if (c >= 'a' && c <= 'f') codepoint += c - 'a' + 10;
            else codepoint += c - 'A' + 10;
        }

        if (codepoint > 0x10FFFF) {
            add_error("Invalid unicode escape sequence: codepoint out of range");
            return "";
        }

        // Encode to UTF-8
        std::string result;
        if (codepoint < 0x80) {
            result += static_cast<char>(codepoint);
        } else if (codepoint < 0x800) {
            result += static_cast<char>(0xC0 | (codepoint >> 6));
            result += static_cast<char>(0x80 | (codepoint & 0x3F));
        } else if (codepoint < 0x10000) {
            result += static_cast<char>(0xE0 | (codepoint >> 12));
            result += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (codepoint & 0x3F));
        } else {
            result += static_cast<char>(0xF0 | (codepoint >> 18));
            result += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
            result += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (codepoint & 0x3F));
        }
        return result;
    }

    // Standard \uXXXX format (4 hex digits)
    if (remaining() < 4) {
        add_error("Invalid unicode escape sequence");
        return "";
    }

    char digits[4];
    for (int i = 0; i < 4; i++) {
        if (!is_hex_digit(current_char())) {
            add_error("Invalid unicode escape sequence");
            return "";
        }
        digits[i] = advance();
    }

    // Parse 4 hex digits to get code unit
    uint16_t code_unit = 0;
    for (int i = 0; i < 4; i++) {
        code_unit *= 16;
        char c = digits[i];
        if (c >= '0' && c <= '9') code_unit += c - '0';
        else if (c >= 'a' && c <= 'f') code_unit += c - 'a' + 10;
        else code_unit += c - 'A' + 10;
    }

    // Check for surrogate pair: high surrogate followed by \uXXXX low surrogate
    if (code_unit >= 0xD800 && code_unit <= 0xDBFF) {
        // High surrogate - look ahead for \uXXXX low surrogate
        if (!at_end() && current_char() == '\\' && peek_char() == 'u') {
            size_t saved_pos = position_;
            Position saved_current = current_position_;
            advance(); // skip '\'
            advance(); // skip 'u'
            if (remaining() >= 4 && current_char() != '{') {
                char ld[4];
                bool valid = true;
                for (int i = 0; i < 4; i++) {
                    ld[i] = current_char();
                    if (!is_hex_digit(ld[i])) { valid = false; break; }
                    advance();
                }
                if (valid) {
                    uint16_t low_unit = 0;
                    for (int i = 0; i < 4; i++) {
                        low_unit *= 16;
                        char lc = ld[i];
                        if (lc >= '0' && lc <= '9') low_unit += lc - '0';
                        else if (lc >= 'a' && lc <= 'f') low_unit += lc - 'a' + 10;
                        else low_unit += lc - 'A' + 10;
                    }
                    if (low_unit >= 0xDC00 && low_unit <= 0xDFFF) {
                        // Valid surrogate pair - combine to single codepoint
                        uint32_t codepoint = 0x10000 + ((static_cast<uint32_t>(code_unit) - 0xD800) << 10) + (low_unit - 0xDC00);
                        std::string result;
                        result += static_cast<char>(0xF0 | (codepoint >> 18));
                        result += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
                        result += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                        result += static_cast<char>(0x80 | (codepoint & 0x3F));
                        return result;
                    }
                }
                // Not a valid low surrogate, restore position
                position_ = saved_pos;
                current_position_ = saved_current;
            } else {
                position_ = saved_pos;
                current_position_ = saved_current;
            }
        }
    }

    // Convert UTF-16 code unit to UTF-8
    std::string result;
    if (code_unit < 0x80) {
        result += static_cast<char>(code_unit);
    } else if (code_unit < 0x800) {
        result += static_cast<char>(0xC0 | (code_unit >> 6));
        result += static_cast<char>(0x80 | (code_unit & 0x3F));
    } else {
        result += static_cast<char>(0xE0 | (code_unit >> 12));
        result += static_cast<char>(0x80 | ((code_unit >> 6) & 0x3F));
        result += static_cast<char>(0x80 | (code_unit & 0x3F));
    }

    return result;
}

void Lexer::add_error(const std::string& message) {
    // What V8 calls these; a message nobody has a better word for keeps its own.
    std::string m = message.find("SyntaxError:") == 0 ? message.substr(12) : message;
    while (!m.empty() && m[0] == ' ') m.erase(0, 1);
    if (m == "Unterminated string literal" || m.rfind("Numeric literal must not be immediately followed", 0) == 0 ||
        m.rfind("Unexpected character", 0) == 0 || m.rfind("Invalid character", 0) == 0)
        m = "Invalid or unexpected token";
    else if (m == "Unterminated regex literal") m = "Invalid regular expression: missing /";
    else if (m == "Invalid BigInt literal") m = "Invalid BigInt syntax";
    errors_.push_back(m);
}

bool Lexer::can_be_regex_literal() const {
    if (position_ == 0) return true;

    size_t pos = position_ - 1;
    while (pos > 0 && (is_whitespace(source()[pos]) || is_line_terminator(source()[pos]))) {
        pos--;
    }

    char prev_char = source()[pos];

    // All preceding characters were whitespace -- start of source, regex is valid
    if (is_whitespace(prev_char) || is_line_terminator(prev_char)) {
        return true;
    }

    // `a++ / b`: the operator after an operand is the postfix one, and what follows it is a division.
    if ((prev_char == '+' || prev_char == '-') && pos > 0 && source()[pos - 1] == prev_char) {
        size_t before = pos - 1;
        while (before > 0 && (is_whitespace(source()[before - 1]) || is_line_terminator(source()[before - 1]))) before--;
        if (before > 0) {
            const char operand_end = source()[before - 1];
            if (operand_end == ')' || operand_end == ']' || operand_end == '_' || operand_end == '$' ||
                (operand_end >= '0' && operand_end <= '9') || (operand_end >= 'a' && operand_end <= 'z') ||
                (operand_end >= 'A' && operand_end <= 'Z') || static_cast<unsigned char>(operand_end) >= 0x80) {
                return false;
            }
        }
    }

    return prev_char == '=' || prev_char == '(' || prev_char == '[' ||
           prev_char == '{' || prev_char == ',' || prev_char == ';' ||
           prev_char == ':' || prev_char == '!' || prev_char == '&' ||
           prev_char == '|' || prev_char == '?' || prev_char == '+' ||
           prev_char == '-' || prev_char == '*' || prev_char == '%' ||
           prev_char == '<' || prev_char == '>' || prev_char == '^' ||
           prev_char == '~';
}

Token Lexer::read_regex() {
    Position start = current_position_;
    advance();

    std::string pattern;
    bool first_char = true;
    bool in_class = false; // '/' inside [...] is a literal, not the closing delimiter

    while (!at_end() && (current_char() != '/' || in_class)) {
        char ch = current_char();
        if (ch == '[') in_class = true;
        else if (ch == ']') in_class = false;

        if (first_char && ch == '*') {
            add_error("SyntaxError: Invalid regular expression: first char may not be '*'");
            return create_token(TokenType::INVALID, start);
        }
        first_char = false;

        if (ch == '\\') {
            pattern += ch;
            advance();
            if (!at_end()) {
                char next = current_char();
                if (next == '\n' || next == '\r') {
                    add_error("SyntaxError: Invalid regular expression: line terminator in backslash sequence");
                    return create_token(TokenType::INVALID, start);
                }
                // Check for U+2028 LINE SEPARATOR and U+2029 PARAGRAPH SEPARATOR (UTF-8: E2 80 A8/A9)
                if ((unsigned char)next == 0xE2 && position_ + 2 < source().size()) {
                    unsigned char b1 = (unsigned char)source()[position_ + 1];
                    unsigned char b2 = (unsigned char)source()[position_ + 2];
                    if (b1 == 0x80 && (b2 == 0xA8 || b2 == 0xA9)) {
                        add_error("SyntaxError: Invalid regular expression: line terminator in backslash sequence");
                        return create_token(TokenType::INVALID, start);
                    }
                }
                pattern += next;
                advance();
            }
        } else if (ch == '\n' || ch == '\r') {
            add_error("Unterminated regex literal");
            return create_token(TokenType::INVALID, start);
        } else if ((unsigned char)ch == 0xE2 && position_ + 2 < source().size()) {
            unsigned char b1 = (unsigned char)source()[position_ + 1];
            unsigned char b2 = (unsigned char)source()[position_ + 2];
            if (b1 == 0x80 && (b2 == 0xA8 || b2 == 0xA9)) {
                add_error("SyntaxError: Invalid regular expression: line terminator in pattern");
                return create_token(TokenType::INVALID, start);
            }
            pattern += ch;
            advance();
        } else {
            pattern += ch;
            advance();
        }
    }
    
    if (at_end()) {
        add_error("Unterminated regex literal");
        return create_token(TokenType::INVALID, start);
    }
    
    advance();
    
    std::string flags;
    while (!at_end()) {
        char ch = current_char();
        // Unicode escape in flags is a SyntaxError
        if (ch == '\\') {
            add_error("SyntaxError: Invalid regular expression flags");
            return create_token(TokenType::INVALID, start);
        }
        if (!is_identifier_part(ch)) break;
        // Only valid regex flags are lowercase
        if (ch == 'd' || ch == 'g' || ch == 'i' || ch == 'm' ||
            ch == 's' || ch == 'u' || ch == 'v' || ch == 'y') {
            flags += ch;
            advance();
        } else {
            // Any other identifier char (including uppercase) = SyntaxError
            add_error("SyntaxError: Invalid regular expression flags");
            return create_token(TokenType::INVALID, start);
        }
    }
    
    std::string regex_value = "/" + pattern + "/" + flags;
    return create_token(TokenType::REGEX, regex_value, start);
}

bool Lexer::is_at_line_start() const {
    if (current_position_.column == 1) {
        return true;
    }

    size_t check_pos = position_;
    while (check_pos > 0) {
        check_pos--;
        char ch = source()[check_pos];
        if (ch == '\n' || ch == '\r') {
            return true;  
        }
        // A block comment before it: only whitespace and block comments may precede an HTML close comment on its
        // line, and a block comment holding a line break counts as the line's start itself.
        if (ch == '/' && check_pos > 0 && source()[check_pos - 1] == '*') {
            const size_t open = source().rfind("/*", check_pos - 1);
            if (open == std::string::npos) return false;
            for (size_t i = open; i < check_pos; i++) {
                const char c = source()[i];
                if (c == '\n' || c == '\r') return true;
            }
            check_pos = open;
            continue;
        }
        if (!is_whitespace(ch)) {
            return false;  
        }
    }

    return true;
}

}
