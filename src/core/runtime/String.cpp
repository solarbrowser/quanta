/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/core/runtime/Object.h"
#include "quanta/core/engine/Context.h"
#include "quanta/core/runtime/String.h"

namespace Quanta {
// Defined in RegExp.cpp; declared here so a string can decode itself without
// pulling in the regex engine's headers.
std::u16string wtf8_to_utf16(const std::string& s);
size_t wtf8_decode_into(const std::string& s, std::u16string& buffer);
}
#include "quanta/core/gc/Visitor.h"
#include "quanta/core/gc/Heap.h"
#include <cstdlib>
#include <vector>
#include <cstring>
#include <bit>
#include <cstdio>
#include <new>

namespace Quanta {

namespace {

// WTF-8 keeps an unpaired surrogate as its own three-byte sequence: ED A0-AF xx
// for a high one, ED B0-BF xx for a low one. Concatenation can put a high one
// immediately before a low one, and that pair is a SINGLE code point, so it has
// to be stored as the one four-byte sequence it stands for. Left as two
// sequences it still reports the right length and the right code units, but
// string comparison is over the stored bytes -- so `hi + lo` did not equal the
// same character written any other way, and codePointAt and iteration both saw
// two characters where there is one.
bool high_surrogate_at(std::string_view s, size_t i) {
    unsigned char b0 = static_cast<unsigned char>(s[i]);
    unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    return b0 == 0xED && b1 >= 0xA0 && b1 <= 0xAF;
}

bool low_surrogate_at(std::string_view s, size_t i) {
    unsigned char b0 = static_cast<unsigned char>(s[i]);
    unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    return b0 == 0xED && b1 >= 0xB0 && b1 <= 0xBF;
}

uint32_t surrogate_at(const char* p) {
    return 0xD000u | ((static_cast<unsigned char>(p[1]) & 0x3F) << 6)
                   | (static_cast<unsigned char>(p[2]) & 0x3F);
}

void append_pair(std::string& out, uint32_t hi, uint32_t lo) {
    uint32_t cp = 0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u);
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
}

// Every String's bytes are canonical, enforced on construction rather than at
// each of the many places that build one by appending (a template literal,
// Array.join, String.prototype.concat, replace, repeat...). Fixing those one at
// a time would leave whichever one nobody thought of still storing a split
// pair. Costs a memchr, and 0xED occurs in no ASCII text at all.
void canonicalize_pairs(std::string& s) {
    if (s.size() < 6 || std::memchr(s.data(), 0xED, s.size()) == nullptr) return;
    std::string out;
    out.reserve(s.size());
    bool merged = false;
    size_t i = 0;
    while (i < s.size()) {
        if (i + 6 <= s.size() && high_surrogate_at(s, i) && low_surrogate_at(s, i + 3)) {
            append_pair(out, surrogate_at(s.data() + i), surrogate_at(s.data() + i + 3));
            i += 6;
            merged = true;
        } else {
            out += s[i++];
        }
    }
    if (merged) s = std::move(out);
}

// The rope's flatten builds its buffer directly rather than through a
// constructor, and its pieces meet at seams the pieces themselves cannot see,
// so it joins as it goes instead of rescanning the result.
void append_joined(std::string& out, std::string_view add) {
    if (out.size() >= 3 && add.size() >= 3 &&
        high_surrogate_at(out, out.size() - 3) && low_surrogate_at(add, 0)) {
        uint32_t hi = surrogate_at(out.data() + out.size() - 3);
        out.resize(out.size() - 3);
        append_pair(out, hi, surrogate_at(add.data()));
        out.append(add.substr(3));
        return;
    }
    out += add;
}

}  // namespace

void String::gc_trace(Visitor& v) const {
    if (!is_cons_) return;
    if (is_slice_) { v.visit_string(slice_.parent); return; }
    if (is_tail_) { v.visit_string(tail_.left); return; }
    v.visit_string(cons_.left);
    v.visit_string(cons_.right);
}


namespace {
// Owner is tracked so a cell is never handed to a heap that did not allocate
// it: HeapScope swaps the active heap for the duration of a realm's call, and
// a cell from the previous heap would be swept by a collector that never
// traced it.
struct SingleCharCache {
    Heap* owner = nullptr;
    String* cells[128] = {};
};
thread_local SingleCharCache g_single_char;
// The same for the code units past ASCII (an obfuscator's string decoder makes one character at a time from codes up to 0xFFFF): a table of all of them,
// made the first time one is asked for.
struct SingleUnitCache {
    Heap* owner = nullptr;
    std::unique_ptr<String*[]> cells;
    String** raw = nullptr;           // cells.get(), where generated code reads it
};
thread_local SingleUnitCache g_single_unit;
}  // namespace

void String::jit_single_cells(const void*& char_owner, const void*& char_cells, const void*& unit_owner, const void*& unit_cells) {
    char_owner = &g_single_char.owner;
    char_cells = &g_single_char.cells[0];
    unit_owner = &g_single_unit.owner;
    unit_cells = &g_single_unit.raw;
}

String* String::single_unit(uint32_t unit) {
    if (unit < 0x80) return single_char(static_cast<unsigned char>(unit));
    if (unit > 0xFFFF) return nullptr;
    Heap* active = Heap::active_or_null();
    if (!active) return nullptr;
    if (g_single_unit.owner != active || !g_single_unit.cells) {
        if (!g_single_unit.cells) { g_single_unit.cells.reset(new String*[0x10000]()); g_single_unit.raw = g_single_unit.cells.get(); }
        else std::fill(g_single_unit.cells.get(), g_single_unit.cells.get() + 0x10000, nullptr);
        g_single_unit.owner = active;
    }
    String*& slot = g_single_unit.cells[unit];
    if (!slot) {
        // As String.fromCharCode encodes one unit: two bytes below 0x800, three above (a lone surrogate too, as the native writes it).
        char b[3];
        size_t n;
        if (unit <= 0x7FF) {
            b[0] = static_cast<char>(0xC0 | (unit >> 6));
            b[1] = static_cast<char>(0x80 | (unit & 0x3F));
            n = 2;
        } else {
            b[0] = static_cast<char>(0xE0 | (unit >> 12));
            b[1] = static_cast<char>(0x80 | ((unit >> 6) & 0x3F));
            b[2] = static_cast<char>(0x80 | (unit & 0x3F));
            n = 3;
        }
        slot = new String(std::string(b, n));
    }
    return slot;
}

String* String::single_char(unsigned char c) {
    if (c >= 128) return nullptr;
    Heap* active = Heap::active_or_null();
    if (!active) return nullptr;
    if (g_single_char.owner != active) {
        // The old heap's cells are simply forgotten: they are ordinary cells
        // there and its own collector reclaims them.
        for (String*& cell : g_single_char.cells) cell = nullptr;
        g_single_char.owner = active;
    }
    String*& slot = g_single_char.cells[c];
    if (!slot) slot = new String(std::string(1, static_cast<char>(c)));
    return slot;
}

void String::gc_trace_roots(Visitor& v) {
    if (g_single_unit.owner == Heap::active_or_null() && g_single_unit.cells)
        for (uint32_t u = 0x80; u < 0x10000; u++)
            if (String* cell = g_single_unit.cells[u]) v.visit_string(cell);
    if (g_single_char.owner != Heap::active_or_null()) return;
    for (String* cell : g_single_char.cells)
        if (cell) v.visit_string(cell);
}

void* String::operator new(size_t size) {
    return Heap::active().allocate(size, CellKind::FlatString);
}

void* String::operator new(size_t size, LinkAlloc) {
    // A link owns nothing to destroy (its union holds pointers and a few bytes): it goes in a block the sweep frees by bitmap. Flattening one in place, or a side cache
    // naming it, gives it something to destroy, and those say so (note_impure).
    return Heap::active().allocate_pure(size, CellKind::String);
}

void* String::operator new(size_t size, PureTag) {
    return Heap::active().allocate_pure(size, CellKind::FlatString);
}

void String::operator delete(void* p, PureTag) noexcept {
    Heap::cell_free(p);
}

void String::operator delete(void* p, LinkAlloc) noexcept {
    Heap::cell_free(p);
}

void String::operator delete(void* p) noexcept {
    Heap::cell_free(p);
}


// A string's bytes live outside the cell heap, so the collector's pacing --
// which counts what it allocates -- saw a multi-megabyte string as the 48
// bytes of its cell. Three hundred of them in a row therefore asked for no
// collection at all and a gigabyte of dead text piled up. Charged only past a
// threshold: the cadence is tuned around cell sizes and charging every short
// string would collect far more often than the tuning expects, which is what
// full accounting did to array storage (see Heap::kMaxTier1Size there).
void String::note_payload_bytes() const {
    if (data_.size() > Heap::kMaxTier1Size) Heap::note_offheap_bytes(data_.size());
}

String::String(const std::string& str) : data_(str) {
    canonicalize_pairs(data_);
    note_payload_bytes();
}

String::String(std::string&& str) noexcept : data_(std::move(str)) {
    canonicalize_pairs(data_);
    note_payload_bytes();
}

String::String(std::string_view sv) : data_(sv) {
    canonicalize_pairs(data_);
    note_payload_bytes();
}

bool String::jit_flat_layout(uint32_t& flags_offset, uint8_t& cons_bit) noexcept {
    String s;
    for (const char* text : {"ab", "a key string longer than the inline buffer"}) {
        s.data_.assign(text);
        const auto* raw = reinterpret_cast<const unsigned char*>(&s);
        const char* ptr; size_t len;
        std::memcpy(&ptr, raw, sizeof ptr);
        std::memcpy(&len, raw + 8, sizeof len);
        if (ptr != s.data_.data() || len != s.data_.size()) return false;
    }
    unsigned char before[sizeof(String)], after[sizeof(String)];
    std::memcpy(before, reinterpret_cast<const unsigned char*>(&s), sizeof(String));
    s.is_cons_ = true;
    std::memcpy(after, reinterpret_cast<const unsigned char*>(&s), sizeof(String));
    s.is_cons_ = false;
    int found = -1;
    for (size_t i = 0; i < sizeof(String); i++) {
        if (before[i] == after[i]) continue;
        const unsigned diff = before[i] ^ after[i];
        if (found >= 0 || (diff & (diff - 1)) || !(after[i] & diff)) return false;
        found = static_cast<int>(i);
        cons_bit = static_cast<uint8_t>(diff);
    }
    if (found < 16) return false;
    flags_offset = static_cast<uint32_t>(found);
    return true;
}

String::String(const char* str) : data_(str ? str : "") {
    canonicalize_pairs(data_);
    note_payload_bytes();
}

bool String::operator==(const String& other) const noexcept {
    if (this == &other) return true;
    const std::string& a = str();
    const std::string& b = other.str();
    if (hash_ && other.hash_ && hash_ != other.hash_) return false;
    return a == b;
}

String String::concat(const String& other) const {
    return String(str() + other.str());
}

String String::substring(size_t start, size_t length) const {
    return String(str().substr(start, length));
}

void String::calculate_hash() const noexcept {
    hash_ = std::hash<std::string>{}(data_);
}

void String::collect_bytes(const String* node, std::string& out) {
    // Explicit stack, not recursion. `s += x` in a loop builds a cons chain
    // one node deep per append, with nothing balancing it, so recursing once
    // per link put the rope's depth directly on the C stack and a few hundred
    // thousand appends -- ordinary code, and exactly what a code generator
    // that accumulates its output does -- overflowed it.
    // A link's inline bytes have no node of their own, so the entry says which
    // of the two the node is being visited for -- its subtree, or the bytes it
    // carries. Order is left subtree first, then those bytes.
    struct Item { const String* node; bool tail_bytes; };
    std::vector<Item> pending;
    pending.push_back({node, false});
    while (!pending.empty()) {
        Item it = pending.back();
        pending.pop_back();
        if (it.tail_bytes) {
            append_joined(out, it.node->inline_tail());
        } else if (!it.node->is_cons_) {
            append_joined(out, it.node->data_);
        } else if (it.node->is_slice_) {
            // make_slice flattened the parent, so its bytes are there to read.
            const std::string& p = it.node->slice_.parent->str();
            append_joined(out, std::string_view(p).substr(it.node->slice_.offset,
                                                          it.node->slice_.length));
        } else if (it.node->is_tail_) {
            pending.push_back({it.node, true});
            pending.push_back({it.node->tail_.left, false});
        } else {
            // Right first: the stack pops left first, preserving order.
            pending.push_back({it.node->cons_.right, false});
            pending.push_back({it.node->cons_.left, false});
        }
    }
}

void String::ensure_flat() const {
    std::string result;
    result.reserve(byte_size());
    collect_bytes(this, result);
    // Hand the union over: the children are plain pointers with nothing to
    // destroy, and the bytes have to be constructed in their place before
    // anything reads data_.
    is_cons_ = false;
    is_tail_ = false;
    new (&data_) std::string(std::move(result));
    Heap::note_impure(this);     // (a link was made in a block freed by bitmap: these bytes need the destructor)
    // The node holds its own bytes now, so it is an ordinary flat string and
    // its children are nobody's business. Keeping is_cons_ set left gc_trace
    // visiting them, which pinned the whole tree behind a rope that had
    // already been collapsed -- for an append loop that is every node ever
    // built.
    // Flattening a rope materialises the bytes for the first time.
    note_payload_bytes();
}

// Joining two flat strings that fit in this many bytes copies them into one cell instead of
// building a rope. A rope is two or three cells where the copy is one, and the collector pays
// per cell, so a short concatenation that is kept for a while (a key, a message, a label) is
// cheaper to mark flat; past this the copy costs more than the cells it saves.
static constexpr size_t CONS_THRESHOLD = 128;

// The bytes an append would put in the rope's last link. Built on the stack:
// the limit is above the length a std::string keeps in its own storage, so
// going through one would put a heap allocation on the hottest append path.
struct TailBuf { char bytes[String::kInlineTail]; size_t len; };

static bool merged_tail(std::string_view head, const std::string& add, TailBuf& out) {
    const size_t n = head.size() + add.size();
    if (n > String::kInlineTail) return false;
    std::memcpy(out.bytes, head.data(), head.size());
    std::memcpy(out.bytes + head.size(), add.data(), add.size());
    out.len = n;
    // A surrogate pair split across the seam is one code point and has to be
    // stored as the one sequence it stands for. Nothing but a 0xED byte can
    // begin half of one, so the rewrite cannot be needed without one.
    if (std::memchr(out.bytes, 0xED, n) == nullptr) return true;
    std::string joined(out.bytes, n);
    canonicalize_pairs(joined);
    if (joined.size() > String::kInlineTail) return false;
    std::memcpy(out.bytes, joined.data(), joined.size());
    out.len = joined.size();
    return true;
}

String* String::make_slice(String* parent, size_t byte_offset, size_t byte_len) {
    // Folded, so a slice never points at another slice and collect_bytes never
    // has to walk a chain of them.
    while (parent && parent->is_cons_ && parent->is_slice_) {
        byte_offset += parent->slice_.offset;
        parent = parent->slice_.parent;
    }
    if (!parent) return new String(std::string());
    const std::string& src = parent->str();
    if (byte_offset > src.size()) byte_offset = src.size();
    if (byte_len > src.size() - byte_offset) byte_len = src.size() - byte_offset;
    // A view keeps the whole parent alive, so a small window on a large
    // string would retain far more than it saves -- `huge.slice(0, 200)` held
    // for the program's life is exactly the growth this is meant to prevent.
    // Copy unless the view is worth its parent: long enough to matter, and a
    // large enough share of what it pins.
    if (byte_len < kMinSliceBytes || byte_len * kMinSliceShare < src.size() ||
        byte_offset > UINT32_MAX || byte_len > UINT32_MAX) {
        if (String* flat = make_flat(src.data() + byte_offset, byte_len)) return flat;
        return new String(src.substr(byte_offset, byte_len));
    }
    return new (link) String(parent, static_cast<uint32_t>(byte_offset),
                             static_cast<uint32_t>(byte_len));
}

namespace {

// How this standard library lays out a std::string whose bytes are in a buffer of its own (the "long" form). The inline
// cell lays one over the bytes after the cell by hand, so the layout has to be known; it is not guessed. Every
// candidate below is built and then read back through the library's own member functions at start-up, and only one that
// answers exactly (size, data pointer, capacity, contents, a copy of it) is used. If none does, strings are made the
// ordinary way: a library or a build mode this does not know costs speed, never correctness.
enum class StrLayout : uint8_t { Gnu, Msvc, LibcxxNew, LibcxxOld, LibcxxAlt, kCount, None = 255 };

void fill_std_string(StrLayout layout, void* dst, char* bytes, size_t n) {
    uint64_t w[4] = {0, 0, 0, 0};
    const uint64_t p = reinterpret_cast<uint64_t>(bytes);
    switch (layout) {
        case StrLayout::Gnu:       w[0] = p; w[1] = n; w[2] = n; break;                       // _M_p, _M_string_length, _M_allocated_capacity
        case StrLayout::Msvc:      w[0] = p; w[2] = n; w[3] = n; break;                       // _Bx (pointer), _Mysize, _Myres
        case StrLayout::LibcxxNew: w[0] = ((n + 1) << 1) | 1; w[1] = n; w[2] = p; break;     // is_long in bit 0, capacity + 1 above it
        case StrLayout::LibcxxOld: w[0] = ((n + 2) & ~uint64_t(1)) | 1; w[1] = n; w[2] = p; break;
        case StrLayout::LibcxxAlt: w[0] = p; w[1] = n; w[2] = (n + 1) | (uint64_t(1) << 63); break;   // the alternate (Apple) layout: is_long in the top bit
        default: break;
    }
    std::memcpy(dst, w, sizeof(w));
}

// Out of line, and taking the string by reference: the compiler is not shown that the bytes it reads were written as raw words.
[[gnu::noinline]] bool probe_std_string(const std::string& s, const char* bytes, size_t n) noexcept {
    try {
        if (s.size() != n) return false;
        if (s.data() != bytes) return false;
        if (s.capacity() < n || s.capacity() > n + 1) return false;   // the capacity stated is the allocation made, no more
        if (s.c_str() != bytes || std::memcmp(s.data(), bytes, n + 1) != 0) return false;
        const std::string copy(s);
        return copy.size() == n && std::memcmp(copy.data(), bytes, n) == 0 && s == copy && s.substr(n - 3) == copy.substr(n - 3);
    } catch (...) {
        return false;
    }
}

bool std_string_layout_works(StrLayout layout, size_t n) {
    alignas(16) char bytes[160];
    for (size_t i = 0; i < n; i++) bytes[i] = static_cast<char>('a' + (i * 7) % 23);
    bytes[n] = '\0';
    alignas(std::string) unsigned char raw[sizeof(std::string)];
    fill_std_string(layout, raw, bytes, n);
    return probe_std_string(*std::launder(reinterpret_cast<const std::string*>(raw)), bytes, n);
}

StrLayout detect_std_string_layout() {
    static const StrLayout found = [] {
        if constexpr (sizeof(std::string) != 32 || sizeof(void*) != 8 || std::endian::native != std::endian::little) {
            return StrLayout::None;
        } else {
            const bool trace = std::getenv("QUANTA_STR_LAYOUT_TRACE") != nullptr;
            StrLayout winner = StrLayout::None;
            for (uint8_t i = 0; i < static_cast<uint8_t>(StrLayout::kCount); i++) {
                const StrLayout layout = static_cast<StrLayout>(i);
                // Only the layouts the library in use can have: a layout of another library is read through code that
                // was never meant to see it, which is not worth the risk of finding out.
#if defined(_LIBCPP_VERSION)
                if (layout != StrLayout::LibcxxNew && layout != StrLayout::LibcxxOld && layout != StrLayout::LibcxxAlt) continue;
#elif defined(_MSVC_STL_VERSION)
                if (layout != StrLayout::Msvc) continue;
#elif defined(__GLIBCXX__)
                if (layout != StrLayout::Gnu) continue;
#else
                continue;
#endif
                const bool ok = std_string_layout_works(layout, 16) && std_string_layout_works(layout, 40) && std_string_layout_works(layout, 150);
                if (trace) std::fprintf(stderr, "[string] layout %u: %s\n", static_cast<unsigned>(i), ok ? "works" : "no");
                if (ok && winner == StrLayout::None) winner = layout;
            }
            return winner;
        }
    }();
    return found;
}

}  // namespace

String* String::make_flat_parts(const char* a, size_t alen, const char* b, size_t blen, bool ascii) {
    const size_t n = alen + blen;
    if (n == 0) return nullptr;
    // Up to 15 bytes live in the std::string itself (its small-string buffer): the cell owns nothing to destroy, so it goes in a block the sweep frees by bitmap, and the
    // bytes are put through the ordinary constructor (which joins surrogate pairs).
    if (n <= 15) {
        char small[16];
        if (alen) std::memcpy(small, a, alen);
        if (blen) std::memcpy(small + alen, b, blen);
        void* mem = String::operator new(sizeof(String), PureTag{});
        if (ascii) return ::new (mem) String(AsciiTag{}, std::string_view(small, n));
        String* s = ::new (mem) String(std::string_view(small, n));
        return s;
    }
    if (sizeof(String) + n + 1 > Heap::kMaxTier1Size) return nullptr;
    // canonicalize_pairs joins a high surrogate to a low one into one 4-byte sequence, and a cut can fall inside either:
    // any text that could hold a surrogate (an 0xED lead byte) takes the ordinary constructor, which does that.
    // (ASCII text has no such byte: the scan is skipped when both sides are known to be ASCII.)
    if (!ascii && ((alen && std::memchr(a, 0xED, alen)) || (blen && std::memchr(b, 0xED, blen)))) return nullptr;
    const StrLayout layout = detect_std_string_layout();
    if (layout == StrLayout::None) return nullptr;
    void* mem = String::operator new(sizeof(String) + n + 1, PureTag{});
    String* s = ::new (mem) String(InlineTag{}, ascii ? 1 : 0);
    char* bytes = reinterpret_cast<char*>(mem) + sizeof(String);
    if (alen) std::memcpy(bytes, a, alen);
    if (blen) std::memcpy(bytes + alen, b, blen);
    bytes[n] = '\0';
    fill_std_string(layout, static_cast<void*>(&s->data_), bytes, n);
    // (The flags were given to the constructor: setting them here, or in the caller, read the flag word back while the store of it was still on its way,
    // and waited for every store before it to land, the new cell's bytes among them.)
    return s;
}

String* String::make_flat_ascii_reserved(size_t n, char*& bytes) {
    if (n <= 15 || n > CONS_THRESHOLD) return nullptr;
    const StrLayout layout = detect_std_string_layout();
    if (layout == StrLayout::None) return nullptr;
    void* mem = String::operator new(sizeof(String) + n + 1, PureTag{});
    String* s = ::new (mem) String(InlineTag{}, 1);
    bytes = reinterpret_cast<char*>(mem) + sizeof(String);
    bytes[n] = '\0';
    fill_std_string(layout, static_cast<void*>(&s->data_), bytes, n);
    return s;
}

String* String::make_flat_concat(const std::string& a, const std::string& b) {
    return make_flat_parts(a.data(), a.size(), b.data(), b.size());
}

String* String::make_flat(const char* bytes, size_t len) {
    return make_flat_parts(bytes, len, nullptr, 0);
}

String* String::make_flat_string(std::string&& s) {
    if (String* flat = make_flat_parts(s.data(), s.size(), nullptr, 0)) return flat;
    return new String(std::move(s));
}

String* String::make_flat_known(std::string&& s, size_t units, bool ascii) {
    String* r = make_flat_parts(s.data(), s.size(), nullptr, 0, ascii);
    if (!r) r = new String(std::move(s));
    if (ascii) r->ascii_ = 1;
    // (Joining the halves of a surrogate pair, which the constructor may do, leaves the count of UTF-16 units as it was.)
    if (units < UINT32_MAX) r->utf16_len_ = static_cast<uint32_t>(units);
    return r;
}

bool String::jit_layout(JitLayout& out) {
    // Each field is set alone in a zeroed cell and the one byte that changed is the answer; anything else (a field across two bytes, no change) says no.
    auto probe = [](auto set, uint32_t& off, uint8_t& mask) {
        alignas(String) unsigned char buf[sizeof(String)] = {};
        String* s = reinterpret_cast<String*>(buf);
        set(s);
        int found = -1;
        for (size_t i = 0; i < sizeof(String); i++)
            if (buf[i]) { if (found >= 0) return false; found = static_cast<int>(i); }
        if (found < 0) return false;
        off = static_cast<uint32_t>(found);
        mask = buf[found];
        return true;
    };
    uint8_t one_mask = 0;
    uint32_t one_off = 0;
    if (!probe([](String* s) { s->is_cons_ = true; }, out.cons_off, out.cons_mask)) return false;
    if (!probe([](String* s) { s->ascii_ = 3; }, out.ascii_off, out.ascii_mask)) return false;
    if (!probe([](String* s) { s->ascii_ = 1; }, one_off, one_mask) || one_off != out.ascii_off) return false;
    out.ascii_one = one_mask;
    // The std::string: its pointer first and its size next (libstdc++), checked on a short string and a long one.
    alignas(String) unsigned char buf[sizeof(String)] = {};
    String* s = reinterpret_cast<String*>(buf);
    const size_t data_off = static_cast<size_t>(reinterpret_cast<unsigned char*>(&s->data_) - buf);
    for (const char* text : {"ab", "a string long enough to live outside the small buffer"}) {
        const std::string str(text);
        const unsigned char* raw = reinterpret_cast<const unsigned char*>(&str);
        const char* ptr;
        size_t size;
        std::memcpy(&ptr, raw, sizeof(ptr));
        std::memcpy(&size, raw + sizeof(ptr), sizeof(size));
        if (ptr != str.data() || size != str.size()) return false;
    }
    out.data_ptr_off = static_cast<uint32_t>(data_off);
    static_assert(sizeof(s->utf16_len_) == 4);
    out.u16len_off = static_cast<uint32_t>(reinterpret_cast<unsigned char*>(&s->utf16_len_) - buf);
    out.data_size_off = static_cast<uint32_t>(data_off + sizeof(char*));
    // The slice's flags, which share the cons flag's byte (else the slice form is not offered), and its fields.
    uint32_t slice_off = 0, tail_off = 0;
    out.slices = probe([](String* s) { s->is_slice_ = true; }, slice_off, out.slice_mask) && probe([](String* s) { s->is_tail_ = true; }, tail_off, out.tail_mask) &&
                 slice_off == out.cons_off && tail_off == out.cons_off;
    if (out.slices) {
        const size_t sl = static_cast<size_t>(reinterpret_cast<unsigned char*>(&s->slice_) - buf);
        out.slice_parent_off = static_cast<uint32_t>(sl + offsetof(decltype(s->slice_), parent));
        out.slice_offset_off = static_cast<uint32_t>(sl + offsetof(decltype(s->slice_), offset));
        out.slice_length_off = static_cast<uint32_t>(sl + offsetof(decltype(s->slice_), length));
    }
    return true;
}

namespace {
// A rope of at least this many bytes that is being appended to piece by piece (a link of the small-append form whose left side is one
// too) has its bytes moved into an append buffer, after which the appends go to the buffer.
constexpr size_t kBuilderMinBytes = 1024;

uint8_t joined_ascii(const String* a, const String* b, uint8_t aa, uint8_t ba) {
    (void)a; (void)b;
    return aa == 2 || ba == 2 ? 2 : (aa == 1 && ba == 1 ? 1 : 0);
}
}

// `a` ends where its buffer ends: `b` goes on the end of the buffer, and the result is the slice over all of it. Null when it cannot
// (a surrogate pair would form across the seam, which rewrites bytes `a` already shows; past the length a slice can say).
String* String::builder_append(String* a, String* b) {
    String* p = a->slice_.parent;
    std::string& buf = p->data_;
    const std::string& add = b->data_;
    if (buf.size() + add.size() >= UINT32_MAX) return nullptr;
    if (buf.size() >= 3 && add.size() >= 3 && high_surrogate_at(buf, buf.size() - 3) && low_surrogate_at(add, 0)) return nullptr;
    const size_t cap = buf.capacity();
    buf.append(add);
    if (buf.capacity() > cap && buf.capacity() > Heap::kMaxTier1Size) Heap::note_offheap_bytes(buf.capacity() - cap);
    // What the buffer knew about its bytes is about fewer of them now (a slice asks its parent whether it is single-byte).
    if (p->ascii_ == 1 && b->ascii_ != 1) p->ascii_ = 0;
    p->well_formed_ = 0;
    p->utf16_len_ = UINT32_MAX;
    p->hash_ = 0;
    String* s = new (link) String(p, 0u, static_cast<uint32_t>(buf.size()));
    s->ascii_ = joined_ascii(a, b, a->ascii_, b->ascii_);
    return s;
}

String* String::concat_number(String* s, double number, bool number_first) {
    char buf[Value::kNumberCharsMax];
    const size_t n = Value::number_to_chars(number, buf);
    if (!s->is_cons_ && s->data_.size() + n <= CONS_THRESHOLD) {
        const bool ascii = s->ascii_ == 1;
        String* flat = number_first ? make_flat_parts(buf, n, s->data_.data(), s->data_.size(), ascii)
                                    : make_flat_parts(s->data_.data(), s->data_.size(), buf, n, ascii);
        if (flat) {
            if (!ascii && s->ascii_ == 2) flat->ascii_ = 2;
            return flat;
        }
    }
    String* num = make_flat_parts(buf, n, nullptr, 0, true);
    if (!num) num = new String(std::string(buf, n));
    num->ascii_ = 1;
    return number_first ? make_concat(num, s) : make_concat(s, num);
}

String* String::make_flat_parts_n(String* const* parts, size_t n, size_t total, bool ascii) {
    if (total == 0) return nullptr;
    if (total <= 15) {
        char small[16];
        size_t at = 0;
        for (size_t i = 0; i < n; i++) { const std::string& d = parts[i]->data_; if (!d.empty()) std::memcpy(small + at, d.data(), d.size()); at += d.size(); }
        void* mem = String::operator new(sizeof(String), PureTag{});
        String* s = ::new (mem) String(std::string_view(small, total));
        if (ascii) s->ascii_ = 1;
        return s;
    }
    if (sizeof(String) + total + 1 > Heap::kMaxTier1Size) return nullptr;
    // (any text that could hold a surrogate half takes make_concat, which joins pairs across the cuts)
    if (!ascii)
        for (size_t i = 0; i < n; i++) { const std::string& d = parts[i]->data_; if (!d.empty() && std::memchr(d.data(), 0xED, d.size())) return nullptr; }
    const StrLayout layout = detect_std_string_layout();
    if (layout == StrLayout::None) return nullptr;
    void* mem = String::operator new(sizeof(String) + total + 1, PureTag{});
    String* s = ::new (mem) String(InlineTag{}, ascii ? 1 : 0);
    char* bytes = reinterpret_cast<char*>(mem) + sizeof(String);
    size_t at = 0;
    for (size_t i = 0; i < n; i++) { const std::string& d = parts[i]->data_; if (!d.empty()) std::memcpy(bytes + at, d.data(), d.size()); at += d.size(); }
    bytes[total] = '\0';
    fill_std_string(layout, static_cast<void*>(&s->data_), bytes, total);
    return s;
}

String* String::make_concat_n(String* const* parts, size_t n) {
    size_t total = 0;
    bool flat = true;
    for (size_t i = 0; i < n && flat; i++) {
        if (parts[i]->is_cons_ || parts[i]->empty()) flat = false;
        else total += parts[i]->data_.size();
    }
    if (flat && total <= CONS_THRESHOLD) {
        bool all_ascii = true, some_not = false;
        for (size_t i = 0; i < n; i++) {
            if (!parts[i]->ascii_) (void)parts[i]->is_ascii();
            if (parts[i]->ascii_ != 1) all_ascii = false;
            if (parts[i]->ascii_ == 2) some_not = true;
        }
        if (String* s = make_flat_parts_n(parts, n, total, all_ascii)) {
            if (!all_ascii && some_not) s->ascii_ = 2;
            return s;
        }
    }
    String* acc = parts[0];
    for (size_t i = 1; i < n; i++) acc = make_concat(acc, parts[i]);
    return acc;
}

String* String::make_concat(String* a, String* b) {
    // An append to the newest slice of an append buffer (`s += c` in a loop), in place: asked first, in a front that saves nothing for the other cases.
    if (a && b && a->is_cons_ && a->is_slice_ && !b->is_cons_ && a->slice_.offset == 0 && a->slice_.parent->builder_ &&
        a->slice_.length == a->slice_.parent->data_.size() && !b->data_.empty() && a->slice_.length != 0 &&
        static_cast<size_t>(a->slice_.length) + b->data_.size() <= kMaxBytes)
        if (String* s = builder_append(a, b)) return s;
    return make_concat_general(a, b);
}

String* String::make_concat_general(String* a, String* b) {
    if (!a || a->empty()) return b;
    if (!b || b->empty()) return a;
    if (__builtin_expect(a->byte_size() + b->byte_size() > kMaxBytes, 0) && Object::current_context_) {
        Object::current_context_->throw_range_error("Invalid string length");
        return a;
    }
    // An append to the newest slice of an append buffer: in place.
    if (a->is_cons_ && a->is_slice_ && !b->is_cons_ && a->slice_.offset == 0 && a->slice_.parent->builder_ &&
        a->slice_.length == a->slice_.parent->data_.size()) {
        if (String* s = builder_append(a, b)) return s;
    }
    // A rope that a loop keeps appending small pieces to (`out += token`): its bytes go into an append buffer once, and the appends after
    // this one go there instead of adding a link each. The rope would otherwise be a chain of one link per few bytes, walked link by link
    // when it is finally read. (Only a link of the small-append form over another one: a string that is joined once or twice stays a rope.)
    if (a->is_cons_ && a->is_tail_ && !b->is_cons_ && b->data_.size() <= kInlineTail && a->tail_.left->is_cons_ && a->tail_.left->is_tail_ &&
        a->byte_size() >= kBuilderMinBytes && a->byte_size() + b->byte_size() < UINT32_MAX / 2) {
        const uint8_t aa = a->ascii_, ba = b->ascii_;
        std::string buf;
        buf.reserve(std::max<size_t>((a->byte_size() + b->byte_size()) * 2, 4096));
        collect_bytes(a, buf);
        append_joined(buf, b->data_);
        String* p = new String(std::move(buf));
        p->builder_ = true;
        p->ascii_ = (aa == 1 && ba == 1) ? 1 : 0;
        String* s = new (link) String(p, 0u, static_cast<uint32_t>(p->data_.size()));
        s->ascii_ = joined_ascii(a, b, aa, ba);
        return s;
    }
    // Flatten immediately only when BOTH sides are already flat and combined size is small.
    // Don't call str() on a cons node here — that would defeat the whole purpose.
    if (!a->is_cons_ && !b->is_cons_ && a->data_.size() + b->data_.size() <= CONS_THRESHOLD) {
        // (A side not yet asked whether it is ASCII is asked now, once: it is small, the answer stays on it -- a literal or a key joined again and again is
        // scanned the first time only -- and with both answers the copy looks for no surrogate halves and the join is known ASCII, so its length is its size.)
        if (!a->ascii_) (void)a->is_ascii();
        if (!b->ascii_) (void)b->is_ascii();
        // Both sides known to be ASCII: the copy needs no look for surrogate halves, and the join is ASCII too (a later charCodeAt or key
        // comparison does not rescan it). A side known not to be ASCII makes the join not ASCII; otherwise it is left unknown.
        const bool both_ascii = a->ascii_ == 1 && b->ascii_ == 1;
        String* flat = make_flat_parts(a->data_.data(), a->data_.size(), b->data_.data(), b->data_.size(), both_ascii);
        if (!flat) {
            flat = new String(a->data_ + b->data_);
            if (both_ascii) flat->ascii_ = 1;
        }
        if (!both_ascii && (a->ascii_ == 2 || b->ascii_ == 2)) flat->ascii_ = 2;
        return flat;
    }
    // Whether the joined text is ASCII follows from the two sides, and carrying it keeps `s += c; s.charCodeAt(i)` from
    // rescanning all of s each turn. A side that is itself a link is not flattened to find out.
    auto ascii_of = [](const String* side) -> uint8_t {
        if (!side->ascii_ && !side->is_cons_) (void)side->is_ascii();
        return side->ascii_;
    };
    const uint8_t left = ascii_of(a), right = ascii_of(b);
    const uint8_t joined = left == 2 || right == 2 ? 2 : (left == 1 && right == 1 ? 1 : 0);
    auto marked = [joined](String* s) { s->ascii_ = joined; return s; };
    // Put a small append in the last link rather than growing the rope by one.
    // `a` is untouched -- it is immutable and may be shared, so this builds a
    // second rope over the same left subtree, spelling the same bytes.
    // A slice is a cons-flagged node too, but its union holds a parent and a
    // range, not two children -- reading cons_.right off one dereferences its
    // offset/length as a pointer.
    if (a->is_cons_ && !a->is_slice_ && !b->is_cons_) {
        TailBuf merged;
        if (a->is_tail_) {
            if (merged_tail(a->inline_tail(), b->data_, merged))
                return marked(new (link) String(a->tail_.left, merged.bytes, merged.len));
        } else if (!a->cons_.right->is_cons_) {
            if (merged_tail(a->cons_.right->data_, b->data_, merged))
                return marked(new (link) String(a->cons_.left, merged.bytes, merged.len));
        }
    }
    return marked(new (link) String(a, b));
}

namespace {
uint32_t decode_utf8_at(const std::string& s, size_t byte_pos, size_t* out_len) {
    unsigned char c = static_cast<unsigned char>(s[byte_pos]);
    if (c < 0x80) { *out_len = 1; return c; }
    if ((c & 0xE0) == 0xC0 && byte_pos + 1 < s.size()) {
        *out_len = 2;
        return ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[byte_pos + 1]) & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && byte_pos + 2 < s.size()) {
        *out_len = 3;
        return ((c & 0x0F) << 12) |
               ((static_cast<unsigned char>(s[byte_pos + 1]) & 0x3F) << 6) |
               (static_cast<unsigned char>(s[byte_pos + 2]) & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && byte_pos + 3 < s.size()) {
        *out_len = 4;
        return ((c & 0x07) << 18) |
               ((static_cast<unsigned char>(s[byte_pos + 1]) & 0x3F) << 12) |
               ((static_cast<unsigned char>(s[byte_pos + 2]) & 0x3F) << 6) |
               (static_cast<unsigned char>(s[byte_pos + 3]) & 0x3F);
    }
    *out_len = 1;
    return c;
}
}

bool String::is_ascii() const {
    if (ascii_) return ascii_ == 1;
    // A range of a single-byte string is single-byte, and answering from the
    // parent is what keeps a slice from materialising just to be asked.
    if (is_cons_ && is_slice_ && slice_.parent->is_ascii()) {
        ascii_ = 1;
        if (slice_.length < UINT32_MAX) utf16_len_ = slice_.length;
        return true;
    }
    const std::string& s = str();
    // Eight bytes at a time: a byte at or above 0x80 sets its top bit.
    bool plain = true;
    const char* p = s.data();
    size_t n = s.size(), i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ull) { plain = false; break; }
    }
    if (plain) {
        for (; i < n; i++) {
            if (static_cast<unsigned char>(p[i]) >= 0x80) { plain = false; break; }
        }
    }
    ascii_ = plain ? 1 : 2;
    if (plain && s.size() < UINT32_MAX) utf16_len_ = static_cast<uint32_t>(s.size());
    return plain;
}

size_t String::utf16_length() const {
    if (utf16_len_ != UINT32_MAX) return utf16_len_;
    if (is_ascii()) {   // one unit per byte; a link that knew it was ASCII has not stored the count (and its size is known without flattening it)
        const size_t n = byte_size();
        if (n < UINT32_MAX) utf16_len_ = static_cast<uint32_t>(n);
        return n;
    }
    size_t n = Quanta::utf16_length(str());
    if (n < UINT32_MAX) utf16_len_ = static_cast<uint32_t>(n);
    return n;
}

// Cursors live per thread, not per cell: a per-String field would cost every
// string cell 16 bytes (48 is a heap size class, 56 rounds up to 64), and the
// scans that matter walk only a handful of strings. A few ways rather than one,
// because a lexer alternates between its source and the tokens it cuts out of
// it, and with a single way each token read evicted the source's position --
// putting the next read back at byte 0. Dropped by ~String, so a way can never
// name a freed cell.
namespace {
constexpr size_t kCursorWays = 4;
struct Cursor {
    const String* owner = nullptr;
    size_t units = 0;
    size_t bytes = 0;
    uint64_t used = 0;
    size_t hits = 0;     // reads answered near this cursor since it was taken (code_unit_at counts them)
};
thread_local Cursor g_cursors[kCursorWays];
thread_local uint64_t g_cursor_tick = 0;

Cursor* find_cursor(const String* s) {
    for (Cursor& c : g_cursors) if (c.owner == s) return &c;
    return nullptr;
}
}

// Decoded subjects, kept for the cell they came from and on the same terms as
// the cursors above. A few ways because a program can drive more than one
// subject at a time, bounded because the units cost twice the bytes they
// decode.
namespace {
constexpr size_t kUnitWays = 4;
// Below this a subject is decoded again on every use. It used to be 1024, which put the
// few-hundred-byte strings a pattern is run over many times (each one a different cell,
// handed to several patterns in turn) outside the cache entirely; measured on the V8 RegExp
// benchmark, 256 with four ways recovers nearly all of what eight ways at 128 does.
constexpr size_t kUnitsMinBytes = 256;
// Source bytes the ways may hold between them (the units cost twice that again). More ways
// would hold more, so the sum is capped and the least recently used way is dropped to meet it.
constexpr size_t kUnitsBudget = 48u << 20;
constexpr size_t kUnitsMaxBytes = 24u << 20;
struct UnitWay {
    const String* owner = nullptr;
    std::u16string units;
    uint64_t id = 0;
    uint64_t used = 0;
};
thread_local UnitWay g_units[kUnitWays];
thread_local uint64_t g_units_tick = 0;
thread_local uint64_t g_units_next_id = 0;
}

void String::drop_cursor() const noexcept {
    for (Cursor& c : g_cursors) if (c.owner == this) { c.owner = nullptr; c.used = 0; }
    for (UnitWay& w : g_units) {
        if (w.owner != this) continue;
        w.owner = nullptr;
        w.used = 0;
        w.id = 0;
        w.units.clear();
        w.units.shrink_to_fit();
    }
    in_side_cache_ = false;
}

bool String::has_no_lone_surrogate() const {
    if (well_formed_) return well_formed_ == 1;
    // A single-byte string has no surrogate halves to be missing a partner,
    // and the cell already knows whether it is one.
    bool clean = is_ascii() || utf16_is_well_formed(str());
    well_formed_ = clean ? 1 : 2;
    return clean;
}

std::u16string_view String::utf16_units(uint64_t* id) const {
    // A slice shares its parent's units instead of materialising its own: the
    // window IS the answer, so a regex over a slice never copies the slice out
    // of its parent and never decodes it. Single-byte parents only (see
    // make_slice), which is what makes the byte window a unit window.
    if (is_cons_ && is_slice_ && slice_.parent->is_ascii()) {
        std::u16string_view pv = slice_.parent->utf16_units(nullptr);
        if (static_cast<size_t>(slice_.offset) + slice_.length <= pv.size()) {
            // No id: it names the whole parent, and two windows of one parent
            // are not the same subject -- anything keyed on it would collide.
            if (id) *id = 0;
            return pv.substr(slice_.offset, slice_.length);
        }
    }
    const std::string& s = str();
    for (UnitWay& w : g_units) {
        if (w.owner != this) continue;
        w.used = ++g_units_tick;
        if (id) *id = w.id;
        return w.units;
    }
    // Short subjects are not worth a way: decoding one is cheap and the
    // programs that match against many different short strings would evict a
    // long subject that is being walked.
    static thread_local std::u16string scratch;
    if (s.size() < kUnitsMinBytes || s.size() > kUnitsMaxBytes) {
        const size_t n = wtf8_decode_into(s, scratch);
        if (id) *id = 0;
        return std::u16string_view(scratch.data(), n);
    }
    UnitWay* victim = &g_units[0];
    for (UnitWay& w : g_units) if (w.used < victim->used) victim = &w;
    // Cleared before asking, so the way being taken does not answer for itself.
    const String* evicted = victim->owner;
    victim->owner = nullptr;
    if (evicted) evicted->in_side_cache_ = evicted->still_cached_elsewhere();
    victim->owner = this;
    // Decoded into the way's own buffer: a new one is zero-filled first, all of it, and the way's last subject is usually about this one's size.
    // (Let go of first when it is far larger than this subject needs.)
    if (victim->units.capacity() > 2 * s.size() + 4096) std::u16string().swap(victim->units);
    victim->units.resize(wtf8_decode_into(s, victim->units));
    victim->id = ++g_units_next_id;
    victim->used = ++g_units_tick;
    in_side_cache_ = true;
    Heap::note_impure(this);  // a cache names this cell now: it has to be seen by the sweep
    if (id) *id = victim->id;
    for (;;) {
        size_t held = 0;
        for (const UnitWay& w : g_units) held += w.units.size();
        if (held * 2 <= kUnitsBudget) break;
        UnitWay* coldest = nullptr;
        for (UnitWay& w : g_units) {
            if (&w == victim || !w.owner) continue;
            if (!coldest || w.used < coldest->used) coldest = &w;
        }
        if (!coldest) break;
        const String* evicted_owner = coldest->owner;
        coldest->owner = nullptr;
        coldest->used = 0;
        coldest->id = 0;
        coldest->units.clear();
        coldest->units.shrink_to_fit();
        evicted_owner->in_side_cache_ = evicted_owner->still_cached_elsewhere();
    }
    return victim->units;
}

bool String::still_cached_elsewhere() const noexcept {
    for (const Cursor& c : g_cursors) if (c.owner == this) return true;
    for (const UnitWay& w : g_units) if (w.owner == this) return true;
    return false;
}

void String::seek_utf16(const std::string& s, size_t index, size_t& pos, size_t& units) const {
    units = 0;
    pos = 0;
    Cursor* cur = find_cursor(this);
    if (!cur) return;
    if (cur->units <= index) {
        units = cur->units;
        pos = cur->bytes;
        return;
    }
    // Backwards too, because the two readers of a source string disagree about
    // direction: a lexer walks forward with charCodeAt and then slices the token
    // it just read, which starts behind where the walk stopped. Forward-only
    // left every one of those slices decoding from byte 0.
    size_t back = cur->units - index;
    if (back > index) return;  // rewinding would cost more than starting over
    size_t p = cur->bytes, u = cur->units;
    while (u > index && p > 0) {
        // A continuation byte is 10xxxxxx; the character starts at the first
        // byte that is not one.
        do { --p; } while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80);
        size_t len;
        uint32_t cp = decode_utf8_at(s, p, &len);
        u -= (cp > 0xFFFF) ? 2 : 1;
    }
    units = u;
    pos = p;
}

// The same rewind, but aimed at a byte offset instead of a unit index.
void String::seek_utf16_byte(const std::string& s, size_t byte, size_t& pos, size_t& units) const {
    units = 0;
    pos = 0;
    Cursor* cur = find_cursor(this);
    if (!cur) return;
    if (cur->bytes <= byte) {
        units = cur->units;
        pos = cur->bytes;
        return;
    }
    if (cur->bytes - byte > byte) return;
    size_t p = cur->bytes, u = cur->units;
    while (p > byte && p > 0) {
        do { --p; } while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80);
        size_t len;
        uint32_t cp = decode_utf8_at(s, p, &len);
        u -= (cp > 0xFFFF) ? 2 : 1;
    }
    units = u;
    pos = p;
}

size_t String::index_of_byte(size_t byte) const {
    const std::string& s = str();
    if (is_ascii()) return byte < s.size() ? byte : s.size();
    if (byte >= s.size()) return utf16_length();
    size_t pos, units;
    seek_utf16_byte(s, byte, pos, units);
    while (pos < byte && pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        units += (cp > 0xFFFF) ? 2 : 1;
        pos += len;
    }
    park_utf16(pos, units);
    return units;
}

void String::park_utf16(size_t pos, size_t units) const {
    Cursor* cur = find_cursor(this);
    if (!cur) {
        cur = &g_cursors[0];
        for (Cursor& c : g_cursors) if (c.used < cur->used) cur = &c;
        const String* evicted = cur->owner;
        cur->owner = nullptr;
        if (evicted) evicted->in_side_cache_ = evicted->still_cached_elsewhere();
        cur->owner = this;
        cur->hits = 0;
        in_side_cache_ = true;
        Heap::note_impure(this);
    }
    cur->bytes = pos;
    cur->units = units;
    cur->used = ++g_cursor_tick;
}

int32_t String::code_unit_at(size_t index) const {
    const std::string& s = str();
    if (is_ascii()) {
        if (index >= s.size()) return -1;
        return static_cast<int32_t>(static_cast<unsigned char>(s[index]));
    }
    // A text read unit by unit many times over (a decoder walking binary data with charCodeAt): once the reads near its cursor have cost about what decoding all of
    // it would, it is decoded once into the side cache of units the regex engine keeps, and read from there. (The units of a builder's buffer are a prefix of what it
    // holds later: an index past them takes the walk below.)
    static const bool units_at = [] { const char* e = std::getenv("QUANTA_STR_UNITS_AT"); return !e || e[0] != '0'; }();
    if (units_at && in_side_cache_ && s.size() >= kUnitsMinBytes && s.size() <= kUnitsMaxBytes) {
        bool have = false;
        for (UnitWay& w : g_units) {
            if (w.owner != this) continue;
            have = true;
            w.used = ++g_units_tick;
            if (index < w.units.size()) return static_cast<int32_t>(w.units[index]);
            break;
        }
        if (!have)
            if (Cursor* c = find_cursor(this); c && ++c->hits * 64 >= s.size()) {
                const std::u16string_view u = utf16_units(nullptr);
                if (index < u.size()) return static_cast<int32_t>(u[index]);
            }
    }
    size_t pos, units;
    seek_utf16(s, index, pos, units);
    while (pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        if (cp <= 0xFFFF) {
            if (units == index) { park_utf16(pos, units); return static_cast<int32_t>(cp); }
            units += 1;
        } else {
            uint32_t v = cp - 0x10000;
            // Parked at the pair's own start, which is the position both of
            // its units answer from.
            if (units == index) { park_utf16(pos, units); return static_cast<int32_t>(0xD800 + (v >> 10)); }
            if (units + 1 == index) { park_utf16(pos, units); return static_cast<int32_t>(0xDC00 + (v & 0x3FF)); }
            units += 2;
        }
        pos += len;
    }
    return -1;
}

size_t String::byte_pos(size_t index) const {
    const std::string& s = str();
    if (is_ascii()) return index < s.size() ? index : s.size();
    size_t pos, units;
    seek_utf16(s, index, pos, units);
    while (pos < s.size()) {
        if (units == index) { park_utf16(pos, units); return pos; }
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        units += (cp > 0xFFFF) ? 2 : 1;
        pos += len;
    }
    return s.size();
}

std::string String::substring_utf16(size_t start, size_t end) const {
    const std::string& s = str();
    if (end <= start) return std::string();
    // Single-byte text has no pairs to split and no multi-byte sequences, so a
    // UTF-16 range is a byte range. Cached here; the free function below has to
    // discover it.
    if (is_ascii()) {
        size_t b = std::min(start, s.size());
        size_t e = std::min(end, s.size());
        return e > b ? s.substr(b, e - b) : std::string();
    }
    size_t pos, units;
    seek_utf16(s, start, pos, units);
    std::string out = utf16_substring_from(s, start, end, pos, units);
    if (pos <= s.size()) park_utf16(pos, units);
    return out;
}

std::string utf16_substring(const std::string& s, size_t start, size_t end) {
    size_t pos = 0, units = 0;
    return utf16_substring_from(s, start, end, pos, units);
}

// `pos`/`units` come in naming any character boundary at or before `start` and
// go out naming the boundary the walk stopped on, so a caller holding a cursor
// can hand its position in and get the advanced one back.
std::string utf16_substring_from(const std::string& s, size_t start, size_t end,
                                 size_t& pos, size_t& units) {
    if (end <= start) return std::string();
    auto append_lone = [](std::string& out, uint32_t unit) {
        out += static_cast<char>(0xE0 | (unit >> 12));
        out += static_cast<char>(0x80 | ((unit >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (unit & 0x3F));
    };
    // Find the byte range first and copy it in one piece. Appending character
    // by character costs an append per character of the RESULT, which for the
    // `s.slice(i)` that hands back most of a source file is the whole file --
    // and the two forms differ only when an endpoint falls between the halves
    // of a surrogate pair, which no byte range can express.
    size_t byte_start = std::string::npos;
    size_t split_start = std::string::npos, split_end = std::string::npos;
    while (pos < s.size() && units < end) {  // stops at `end`, not at the end of s
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        size_t width = (cp > 0xFFFF) ? 2u : 1u;
        if (byte_start == std::string::npos) {
            if (units == start) byte_start = pos;
            // `start` names the low half of this pair: the leading half is not
            // part of the answer, so the copy cannot begin at this character.
            else if (width == 2 && units + 1 == start) { split_start = pos; byte_start = pos + len; }
        }
        if (width == 2 && units + 1 == end) split_end = pos;  // `end` splits this pair
        units += width;
        pos += len;
    }
    if (byte_start == std::string::npos) byte_start = pos;
    size_t byte_end = (split_end == std::string::npos) ? pos : split_end;
    std::string out;
    if (split_start != std::string::npos) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, split_start, &len);
        append_lone(out, 0xDC00 + ((cp - 0x10000) & 0x3FF));
    }
    if (byte_end > byte_start) out.append(s, byte_start, byte_end - byte_start);
    if (split_end != std::string::npos) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, split_end, &len);
        append_lone(out, 0xD800 + ((cp - 0x10000) >> 10));
    }
    return out;
}

size_t utf16_length(const std::string& s) {
    size_t pos = 0, units = 0;
    while (pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        units += (cp > 0xFFFF) ? 2 : 1;
        pos += len;
    }
    return units;
}

int32_t utf16_code_unit_at(const std::string& s, size_t index) {
    size_t pos = 0, units = 0;
    while (pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        if (cp <= 0xFFFF) {
            if (units == index) return static_cast<int32_t>(cp);
            units += 1;
        } else {
            uint32_t v = cp - 0x10000;
            uint32_t hi = 0xD800 + (v >> 10);
            uint32_t lo = 0xDC00 + (v & 0x3FF);
            if (units == index) return static_cast<int32_t>(hi);
            if (units + 1 == index) return static_cast<int32_t>(lo);
            units += 2;
        }
        pos += len;
    }
    return -1;
}

std::u16string utf16_units_of(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    for (size_t pos = 0; pos < s.size();) {
        size_t len;
        const uint32_t cp = decode_utf8_at(s, pos, &len);
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            const uint32_t v = cp - 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (v >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (v & 0x3FF)));
        }
        pos += len;
    }
    return out;
}

int32_t utf16_code_point_at(const std::string& s, size_t index) {
    size_t pos = 0, units = 0;
    while (pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        if (cp <= 0xFFFF) {
            if (units == index) return static_cast<int32_t>(cp);
            units += 1;
        } else {
            uint32_t v = cp - 0x10000;
            uint32_t lo = 0xDC00 + (v & 0x3FF);
            if (units == index) return static_cast<int32_t>(cp);
            if (units + 1 == index) return static_cast<int32_t>(lo);
            units += 2;
        }
        pos += len;
    }
    return -1;
}

// Returns the byte offset in s corresponding to the start of UTF-16 code unit `index`.
// If index >= utf16_length(s), returns s.size() (end of string).
size_t utf16_index_to_byte_pos(const std::string& s, size_t index) {
    size_t pos = 0, units = 0;
    while (pos < s.size()) {
        if (units == index) return pos;
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        units += (cp > 0xFFFF) ? 2 : 1;
        pos += len;
    }
    return s.size();
}

size_t utf16_index_from_byte_pos(const std::string& s, size_t byte_pos) {
    size_t pos = 0, units = 0;
    while (pos < s.size() && pos < byte_pos) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        units += (cp > 0xFFFF) ? 2 : 1;
        pos += len;
    }
    return units;
}

bool utf8_is_ascii(const std::string& s) {
    for (unsigned char c : s) {
        if (c >= 0x80) return false;
    }
    return true;
}

bool utf16_is_well_formed(const std::string& s) {
    size_t pos = 0;
    bool pending_high = false;
    while (pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        bool is_high = cp >= 0xD800 && cp <= 0xDBFF;
        bool is_low = cp >= 0xDC00 && cp <= 0xDFFF;
        if (pending_high) {
            if (!is_low) return false;
            pending_high = false;
        } else if (is_low) {
            return false;
        } else if (is_high) {
            pending_high = true;
        }
        pos += len;
    }
    return !pending_high;
}

std::string utf16_to_well_formed(const std::string& s) {
    std::string result;
    size_t pos = 0;
    bool pending_high = false;
    size_t pending_start = 0, pending_len = 0;
    auto emit_replacement = [&]() { result += "\xEF\xBF\xBD"; };
    while (pos < s.size()) {
        size_t len;
        uint32_t cp = decode_utf8_at(s, pos, &len);
        bool is_high = cp >= 0xD800 && cp <= 0xDBFF;
        bool is_low = cp >= 0xDC00 && cp <= 0xDFFF;

        if (pending_high) {
            if (is_low) {
                result.append(s, pending_start, pending_len);
                result.append(s, pos, len);
                pending_high = false;
                pos += len;
                continue;
            }
            emit_replacement();
            pending_high = false;
        }

        if (is_high) {
            pending_high = true;
            pending_start = pos;
            pending_len = len;
        } else if (is_low) {
            emit_replacement();
        } else {
            result.append(s, pos, len);
        }
        pos += len;
    }
    if (pending_high) emit_replacement();
    return result;
}

std::string encode_utf16_unit(uint32_t unit) {
    std::string r;
    if (unit <= 0x7F) {
        r += static_cast<char>(unit);
    } else if (unit <= 0x7FF) {
        r += static_cast<char>(0xC0 | (unit >> 6));
        r += static_cast<char>(0x80 | (unit & 0x3F));
    } else {
        r += static_cast<char>(0xE0 | (unit >> 12));
        r += static_cast<char>(0x80 | ((unit >> 6) & 0x3F));
        r += static_cast<char>(0x80 | (unit & 0x3F));
    }
    return r;
}


void String::jit_interned_bit(size_t& byte, uint8_t& mask) {
    // A bit-field has no offset to take: the flag is set on a zeroed copy of the layout, and the byte that changed is it.
    alignas(String) unsigned char a[sizeof(String)] = {}, b[sizeof(String)] = {};
    reinterpret_cast<String*>(b)->interned_ = true;
    byte = 0; mask = 0;
    for (size_t k = 0; k < sizeof(String); k++) if (a[k] != b[k]) { byte = k; mask = static_cast<uint8_t>(a[k] ^ b[k]); break; }
}
}
