/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_STRING_H
#define QUANTA_STRING_H

#include <new>
#include <utility>
#include <cmath>
#include <string>
#include <string_view>
#include <cstdint>

namespace Quanta {

class String {
    // Flat bytes and cons children are mutually exclusive -- a node is one or
    // the other, never both -- so they share storage. That is the difference
    // between a 64-byte cell and a 48-byte one, and a rope's nodes are cells
    // too, so an append loop pays it once per link. is_cons_ is the only
    // discriminant: every transition destroys one member and constructs the
    // other, which is why the copy/move/destroy below are all hand-written.
    union {
        mutable std::string data_;
        struct { String* left; String* right; size_t bytes; } cons_;
        // A link that carries the rope's last few bytes itself instead of
        // pointing at a cell for them. `s += piece` in a loop appends a
        // handful of bytes at a time and a plain link costs a whole cell no
        // matter how little text it adds, so a rope built that way is mostly
        // pointers describing very little text. This form spends the same one
        // cell per append but only starts a new link once the bytes fill up,
        // so the live link count follows the TEXT rather than the number of
        // appends. Sized to fill the union the flat form already needs.
        struct { String* left; uint32_t left_bytes; uint8_t len; char bytes[19]; } tail_;
        // A view of a byte range of another (flat) string. Cutting a token out
        // of a source, or handing back most of a file with `s.slice(i)`, used
        // to copy the range: for a parser that does it once per function body
        // that is the whole file copied once per function. This spends one
        // cell and no bytes. The parent is kept alive by it, which is why only
        // ranges long enough to be worth that become one.
        struct { String* parent; uint32_t offset; uint32_t length; } slice_;
    };
    mutable size_t hash_ = 0;
    // Bit-fields, not plain bools: ascii_ below was added after the comment
    // promising 64 bytes was written and pushed sizeof(String) to 72, which
    // rounds up to the 80-byte heap class. Packed into one byte together they
    // fit in the padding utf16_len_'s alignment leaves, so a string cell is
    // 64 again -- and a rope's cons nodes are strings too.
    bool interned_       : 1 = false;      // an AtomTable atom
    friend class AtomTable;
    // "not flat": the bytes have to be collected from below. is_tail_ then
    // says which of the two link layouts this is.
    mutable bool is_cons_ : 1 = false;
    mutable bool is_tail_ : 1 = false;
    // Which of the three non-flat layouts this is: is_cons_ says the bytes
    // have to be collected, is_tail_ and is_slice_ say from where.
    mutable bool is_slice_ : 1 = false;
    mutable uint8_t ascii_ : 2 = 0;
    // Whether the cell's UTF-16 form contains a surrogate that is not part of
    // a pair. A /u match has to know, and asking it by scanning the subject
    // cost the subject's length on EVERY match -- for a pattern run over a
    // large source that is the whole source, over and over. 0 unknown, 1 no
    // lone half, 2 has one.
    mutable uint8_t well_formed_ : 2 = 0;
    // True while a thread-local side cache (the scan cursor, the decoded
    // units) names this cell. Not copied: a copy is a different cell and is in
    // no cache. Lets the destructor skip the cache scan for the strings that
    // were never in one, which is nearly all of them.
    mutable bool in_side_cache_ : 1 = false;
    // The bytes of this flat cell sit in the same allocation, right after the 64 bytes of the cell, and data_ is a
    // std::string laid over them by hand (libstdc++ only; see make_flat_concat). There is no buffer of its own to free,
    // so nothing may destroy, move from or write through data_: the destructor and the moves look at this bit.
    bool inline_flat_ : 1 = false;
    // An append buffer: a flat cell no script ever holds, only slices of it that start at 0. Its bytes only grow at the end, so every slice
    // keeps reading what it was made with, and `s += piece` on the slice that reaches the end (the newest) appends in place instead of
    // adding a link to a rope (see make_concat). Not copied.
    bool builder_ : 1 = false;
    // The rest of the flag word, never used: given a value so that a new cell's flags are one plain store. With bits left unset the constructor
    // cleared the ones it owns by reading the word first, and on a cell fresh from the allocator that read waits for the line to come in.
    uint8_t spare_bits_ : 5 = 0;
    // UTF-16 length, computed once. `.length` is a scan of the whole UTF-8
    // buffer, so reading it in a loop over a growing string is quadratic;
    // strings are immutable, so the answer never changes once known. Fits the
    // padding these three bools already left behind, so String stays 64 bytes.
    // UINT32_MAX means "not computed"; a string long enough to collide with
    // the sentinel simply recomputes.
    mutable uint32_t utf16_len_ = UINT32_MAX;
    // Whether every byte is < 0x80, computed once. When it is, a UTF-16 index
    // IS a byte index and the length IS the byte count, so every indexed read
    // becomes O(1) instead of a decode from the start of the string. 0 unknown,
    // 1 single-byte, 2 has multi-byte sequences.

    void ensure_flat() const;
    void destroy_payload() noexcept { forget_cursor(); if (!is_cons_ && !inline_flat_) data_.~basic_string(); inline_flat_ = false; }
    // Where the last indexed read of THIS string stopped. See String.cpp: a
    // scan that walks a non-ASCII string in order would otherwise decode from
    // byte 0 on every read, and one such character anywhere in a file is
    // enough to put the whole file on that path.
    void seek_utf16(const std::string& s, size_t index, size_t& pos, size_t& units) const;
    void seek_utf16_byte(const std::string& s, size_t byte, size_t& pos, size_t& units) const;
    void park_utf16(size_t pos, size_t units) const;
    // Cheap for the overwhelming majority: an ASCII string is never on the
    // cursor, and ascii_ is already in this cell.
    void forget_cursor() const noexcept { if (in_side_cache_) drop_cursor(); }
    void drop_cursor() const noexcept;
    [[nodiscard]] bool still_cached_elsewhere() const noexcept;
    void copy_bits(const String& o) noexcept {
        hash_ = o.hash_; interned_ = o.interned_; is_cons_ = o.is_cons_;
        is_tail_ = o.is_tail_; is_slice_ = o.is_slice_;
        ascii_ = o.ascii_; well_formed_ = o.well_formed_; utf16_len_ = o.utf16_len_;
    }
    void copy_link(const String& o) noexcept {
        if (is_slice_) slice_ = o.slice_;
        else if (is_tail_) tail_ = o.tail_;
        else cons_ = o.cons_;
    }
    void copy_from(const String& o) {
        copy_bits(o);
        if (is_cons_) copy_link(o); else new (&data_) std::string(o.data_);
    }
    void move_from(String&& o) noexcept {
        copy_bits(o);
        // Moving would take a pointer into the other cell's own allocation.
        if (is_cons_) copy_link(o); else if (o.inline_flat_) new (&data_) std::string(o.data_); else new (&data_) std::string(std::move(o.data_));
    }
    static String* make_flat_parts(const char* a, size_t alen, const char* b, size_t blen, bool ascii = false);
    // The same for n parts (a + b + c ... joined at once, with no cell for a + b).
    static String* make_flat_parts_n(String* const* parts, size_t n, size_t total, bool ascii);
    static String* builder_append(String* a, String* b);
    void calculate_hash() const noexcept;
    // Charges the bytes this cell holds outside the cell heap to the
    // collector's pacing -- see the definition.
    void note_payload_bytes() const;
    static void collect_bytes(const String* node, std::string& out);
    // Bytes of a link's inline tail, empty for every other form.
    std::string_view inline_tail() const noexcept {
        return is_tail_ ? std::string_view(tail_.bytes, tail_.len) : std::string_view();
    }

public:
    // Bytes a link can carry inline; see the tail_ member above.
    static constexpr size_t kInlineTail = 19;
    // The longest string there is, in bytes: a longer one is refused with a RangeError where it would be made, instead of taking the machine's memory.
    static constexpr size_t kMaxBytes = size_t{1} << 29;
    // The bytes the text has, without flattening a link to count them (a seam that joins two surrogates into one sequence makes the flat text two bytes shorter).
    [[nodiscard]] size_t byte_size() const noexcept {
        if (!is_cons_) return data_.size();
        if (is_slice_) return slice_.length;
        return is_tail_ ? size_t{tail_.left_bytes} + tail_.len : cons_.bytes;
    }

    // GC cell protocol (see Object.h): heap strings are String-kind cells;
    // stack/value instances never touch these. Rope cons nodes are cells too.
    // `new String(...)` allocates a leaf cell: the collector will not trace it. The three link
    // forms (rope, slice, inline tail) point at other strings and must be allocated with
    // `new (String::link) String(...)`, which makes them traced cells.
    struct LinkAlloc {};
    static constexpr LinkAlloc link{};
    static void* operator new(size_t size);
    static void* operator new(size_t size, LinkAlloc);
    // A flat string that holds its own bytes (inline_flat_): nothing to destroy unless it comes to be named by a side cache (note_impure then), so its cell goes in a block that
    // the sweep frees by bitmap (see HeapBlock::set_pure_origin).
    struct PureTag {};
    static void* operator new(size_t size, PureTag);
    static void  operator delete(void* p, PureTag) noexcept;
    static void  operator delete(void* p) noexcept;
    static void  operator delete(void* p, LinkAlloc) noexcept;
    static void* operator new[](size_t) = delete;
    static void  operator delete[](void*) = delete;

    String() { new (&data_) std::string(); }
    struct InlineTag {};
    explicit String(InlineTag) noexcept {}   // data_ is laid over the cell's own bytes by make_flat_concat
    // The same with its flags given at once (one store of the flag word, no read of the new cell): `ascii` is 1 for text known to be ASCII.
    String(InlineTag, uint8_t ascii) noexcept : ascii_(ascii), inline_flat_(true) {}
    // Short ASCII text held in the std::string's own buffer: no surrogate to join, nothing off the heap to count.
    struct AsciiTag {};
    String(AsciiTag, std::string_view sv) : data_(sv), ascii_(1) {}
    explicit String(const std::string& str);
    void gc_trace(class Visitor& v) const;
    explicit String(std::string&& str) noexcept;
    explicit String(std::string_view sv);
    explicit String(const char* str);
    // For generated code that compares a key string's bytes: where the byte holding is_cons_ (set for every non-flat form) sits and which
    // bit it is, after checking that a flat cell starts with its bytes' pointer and their count. False: the layout is not the expected one.
    static bool jit_flat_layout(uint32_t& flags_offset, uint8_t& cons_bit) noexcept;
    // Link nodes — created only via make_concat
    String(String* left, String* right) noexcept : cons_{left, right, left->byte_size() + right->byte_size()} { is_cons_ = true; }
    // Slice node -- created only via make_slice, which guarantees a flat
    // parent and a range inside it.
    String(String* parent, uint32_t offset, uint32_t length) noexcept {
        slice_.parent = parent;
        slice_.offset = offset;
        slice_.length = length;
        is_cons_ = true;
        is_slice_ = true;
    }
    String(String* left, const char* bytes, size_t len) noexcept {
        tail_.left = left;
        tail_.left_bytes = static_cast<uint32_t>(left->byte_size());
        tail_.len = static_cast<uint8_t>(len);
        for (size_t i = 0; i < len; ++i) tail_.bytes[i] = bytes[i];
        is_cons_ = true;
        is_tail_ = true;
    }

    ~String() { forget_cursor(); if (!is_cons_ && !inline_flat_) data_.~basic_string(); }

    String(const String& o) { copy_from(o); }
    String(String&& o) noexcept { move_from(std::move(o)); }
    String& operator=(const String& o) {
        if (this != &o) { destroy_payload(); copy_from(o); }
        return *this;
    }
    String& operator=(String&& o) noexcept {
        if (this != &o) { destroy_payload(); move_from(std::move(o)); }
        return *this;
    }

    // Whether this string points at other strings (rope, slice or inline-tail link).
    bool is_link() const noexcept { return is_cons_; }
    [[nodiscard]] const std::string& str()   const noexcept { if (is_cons_) ensure_flat(); return data_; }
    // The bytes when the cell holds them flat already (null for a rope, a tail or a slice): str() without the copy it would make of those.
    [[nodiscard]] const std::string* flat_bytes() const noexcept { return is_cons_ ? nullptr : &data_; }
    [[nodiscard]] const char*        c_str() const noexcept { return str().c_str(); }
    // A slice knows its byte count without materialising anything.
    [[nodiscard]] size_t             size()  const noexcept {
        if (!is_cons_) return data_.size();
        if (is_slice_) return slice_.length;
        return str().size();
    }
    [[nodiscard]] size_t             length()const noexcept { return size(); }
    [[nodiscard]] bool               empty() const noexcept {
        if (!is_cons_) return data_.empty();
        return is_slice_ && slice_.length == 0;
    }
    // Lazily computed. Hashing is a full pass over the bytes and most strings
    // are never used as a key, so the constructors no longer pay it up front --
    // a regex handing back its subject on every match was hashing the whole
    // subject each time. Zero doubles as "not computed yet"; a string that
    // genuinely hashes to zero simply recomputes, which costs nothing else.
    [[nodiscard]] size_t hash() const noexcept {
        if (!hash_) { if (is_cons_) ensure_flat(); calculate_hash(); }
        return hash_;
    }
    [[nodiscard]] bool               interned() const noexcept { return interned_; }
    // Where interned_ lives, for the optimizing tier's inline string equality (two atoms are equal only as the same cell): its byte and bit.
    static void jit_interned_bit(size_t& byte, uint8_t& mask);

    // One shared cell per single-byte character, instead of a fresh 64-byte
    // cell every time one is produced. Splitting, scanning or indexing a
    // string yields these by the million and they are all equal to one of 128
    // values; strings are immutable, so sharing one is not observable.
    //
    // Cells belong to the heap they were allocated from, so the table is
    // dropped whenever the active heap changes (a realm switch) rather than
    // handing one heap's cell to another. Traced as a root: nothing else
    // refers to an entry that is currently unused.
    static String* single_char(unsigned char c);
    // The string of one UTF-16 code unit (String.fromCharCode(unit) for an integer unit below 0x10000), a cell shared the same way as single_char's: made
    // the first time a unit is asked for. Null when there is no active heap.
    static String* single_unit(uint32_t unit);
    // Where this thread's one-unit cells are, for generated code that reads them: the heap the ASCII table is for and its 128 cells, and the heap the
    // table of the units past ASCII is for and the pointer to its 65536 cells (null until one is asked for).
    static void jit_single_cells(const void*& char_owner, const void*& char_cells, const void*& unit_owner, const void*& unit_cells);
    static void gc_trace_roots(class Visitor& v);
    // What JS calls .length: UTF-16 code units, not bytes. Cached -- see
    // utf16_len_. Prefer this over the free utf16_length(std::string) below
    // whenever a String* is at hand; the free function has nowhere to cache
    // and its callers usually had to copy the buffer to call it.
    [[nodiscard]] size_t utf16_length() const;
    // True when a UTF-16 index and a byte index are the same thing here.
    [[nodiscard]] bool is_ascii() const;
    // The UTF-16 code unit at `index`, or -1 past the end. O(1) for a
    // single-byte string, where the free utf16_code_unit_at below has to
    // decode from the start every time -- which turns the ordinary
    // `for (i...) s.charCodeAt(i)` scan of a source file into quadratic work.
    [[nodiscard]] int32_t code_unit_at(size_t index) const;
    // charCodeAt's whole answer for a number index: the code unit, or NaN past either end (NaN index reads as 0).
    [[nodiscard]] double char_code_at_number(double index) const {
        const double i = index != index ? 0.0 : std::trunc(index);
        if (!(i >= 0)) return std::nan("");
        const int32_t unit = i < 4294967295.0 ? code_unit_at(static_cast<size_t>(i)) : -1;
        return unit >= 0 ? static_cast<double>(unit) : std::nan("");
    }
    // Byte offset of UTF-16 index `index`, clamped to the end.
    [[nodiscard]] size_t byte_pos(size_t index) const;
    // The inverse. What a builtin that searched in BYTES has to hand back,
    // since JS answers in units -- and, like byte_pos, resumed from the cursor
    // rather than counted from the start of the buffer.
    [[nodiscard]] size_t index_of_byte(size_t byte) const;
    // The bytes for UTF-16 code units [start, end). A boundary may fall
    // BETWEEN the halves of a surrogate pair -- `"\u{1F4A9}".slice(0, 1)` is
    // the leading surrogate alone -- which no byte offset can express, so this
    // emits the lone half rather than mapping to a position and cutting there.
    [[nodiscard]] std::string substring_utf16(size_t start, size_t end) const;
    // The whole cell decoded to UTF-16, remembered for this cell rather than
    // recomputed or re-recognised: a regex driven one exec per match hands the
    // same subject in over and over, and comparing the bytes to notice that is
    // itself a walk of the subject. `id` (never 0, never reused for different
    // text) lets a caller key its own derived tables on the same answer.
    [[nodiscard]] std::u16string_view utf16_units(uint64_t* id = nullptr) const;
    // True when nothing in this cell is half of a surrogate pair. Computed
    // once; a single-byte string answers without looking at all.
    [[nodiscard]] bool has_no_lone_surrogate() const;

    bool operator==(const String& other) const noexcept;
    bool operator!=(const String& other) const noexcept { return !(*this == other); }
    bool operator< (const String& other) const noexcept { return str() < other.str(); }

    // O(1) when both sides are large; flattens lazily on first read
    static String* make_concat(String* a, String* b);
    [[gnu::noinline]] static String* make_concat_general(String* a, String* b);
    // a + b + c ...: small flat strings joined into one flat cell, with no cell made for a + b; otherwise make_concat from the left. The caller has checked the length.
    static String* make_concat_n(String* const* parts, size_t n);
    // `s + number` (number_first: `number + s`): the join, with the number's text made in place (Value::number_to_chars) and no cell of its own when the
    // join is small enough to be flat.
    static String* concat_number(String* s, double number, bool number_first);
    // Where generated code finds what an indexed read of a flat single-byte string needs: the byte and bit of is_cons_, the byte, bits and
    // "single-byte" value of ascii_, and the std::string's pointer and size. False when the layout could not be told (the code then calls).
    // Whether the bytes are this cell's own (not a rope link or a slice of another's).
    [[nodiscard]] bool is_flat_cell() const noexcept { return !is_cons_; }
    struct JitLayout {
        uint32_t cons_off, ascii_off, data_ptr_off, data_size_off;
        uint8_t cons_mask, ascii_mask, ascii_one;
        // A slice (is_cons_ and is_slice_, not is_tail_, all three in the cons byte): its parent, and the byte range of it.
        uint8_t slice_mask = 0, tail_mask = 0;
        uint32_t slice_parent_off = 0, slice_offset_off = 0, slice_length_off = 0;
        bool slices = false;
        uint32_t u16len_off = 0;          // the cached UTF-16 length (UINT32_MAX: not counted yet)
    };
    static bool jit_layout(JitLayout& out);
    // A flat cell holding the bytes of a then b, with the bytes in the cell's own allocation. A std::string that does
    // not fit its 15 bytes of local storage costs a second allocation, a second cache line to visit when the string is
    // read, marked-through or swept, and a free; this costs none of them. Null when it does not apply (too short to
    // need it, too long for a size class, the two halves could join into a surrogate pair, another standard library):
    // the caller builds the string the ordinary way.
    static String* make_flat_concat(const std::string& a, const std::string& b);
    // The same for one piece of text (a copy of the bytes), or for a string the caller has built and does not need again
    // (kept as it is when it cannot go inline).
    static String* make_flat(const char* bytes, size_t len);
    // The same of bytes the caller knows to be ASCII: the cell starts out knowing it (its length in UTF-16 units is its size, with no scan).
    static String* make_flat_ascii(const char* bytes, size_t len) { return make_flat_parts(bytes, len, nullptr, 0, true); }
    // A flat ASCII string of `len` (16 to CONS_THRESHOLD) bytes in its own cell, whose bytes the caller writes at `bytes` before anything else is
    // made; null when no such cell can be made.
    static String* make_flat_ascii_reserved(size_t len, char*& bytes);
    // The bytes of a flat string already known to be ASCII; null for a rope or a string not (yet) known to be.
    [[nodiscard]] const std::string* flat_ascii_bytes() const noexcept { return (!is_cons_ && ascii_ == 1) ? &data_ : nullptr; }
    static String* make_flat_string(std::string&& s);
    // The same for text whose length in UTF-16 units the caller already counted (a replace that cut it out of a subject it had decoded): the cell starts
    // out knowing it, so the first `.length` read does not walk the bytes. `ascii` when the caller knows every byte is below 0x80.
    static String* make_flat_known(std::string&& s, size_t units, bool ascii);
    // A view of `parent`'s bytes [byte_offset, byte_offset + byte_len), or a
    // plain flat copy when the range is too short to be worth pinning the
    // parent. `parent` is flattened first, so the view always names real
    // bytes; a slice of a slice folds into the grandparent.
    static String* make_slice(String* parent, size_t byte_offset, size_t byte_len);
    // Shortest range worth a view. Below this the cell plus the parent it
    // pins costs more than the bytes it avoids copying.
    static constexpr size_t kMinSliceBytes = 128;
    // A view must be at least this share (1/N) of the parent it pins, so the
    // memory a slice holds onto is bounded by a multiple of the memory it
    // actually represents.
    static constexpr size_t kMinSliceShare = 16;

    // Value-returning helpers kept for backwards compat with non-pointer callers
    [[nodiscard]] String concat(const String& other) const;
    [[nodiscard]] String substring(size_t start, size_t length = std::string::npos) const;

};

size_t utf16_length(const std::string& utf8);
int32_t utf16_code_unit_at(const std::string& utf8, size_t utf16_index);
std::u16string utf16_units_of(const std::string& utf8);
int32_t utf16_code_point_at(const std::string& utf8, size_t utf16_index);
std::string encode_utf16_unit(uint32_t unit);
size_t utf16_index_to_byte_pos(const std::string& utf8, size_t index);
// The bytes for UTF-16 code units [start, end) of an unowned buffer. Unlike a
// pair of utf16_index_to_byte_pos calls this can express a boundary that falls
// between the halves of a surrogate pair, which has no byte offset at all --
// see String::substring_utf16.
std::string utf16_substring(const std::string& utf8, size_t start, size_t end);
// The same walk, resumed from a boundary the caller already knows and leaving
// the boundary it stopped on behind -- see String::substring_utf16.
std::string utf16_substring_from(const std::string& utf8, size_t start, size_t end,
                                 size_t& pos, size_t& units);
// The inverse: how many UTF-16 units precede a byte position. What a builtin
// that searched in bytes has to hand back, since JS indices are units.
size_t utf16_index_from_byte_pos(const std::string& utf8, size_t byte_pos);
// True when every byte is below 0x80, in which case byte offsets and UTF-16
// indices coincide and neither conversion above has to run.
bool utf8_is_ascii(const std::string& utf8);
bool utf16_is_well_formed(const std::string& utf8);
std::string utf16_to_well_formed(const std::string& utf8);

}

#endif
