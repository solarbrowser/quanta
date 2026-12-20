/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_PARSER_NAME_POOL_H
#define QUANTA_PARSER_NAME_POOL_H

#include <cstdint>
#include <string>
#include <string_view>
#include <algorithm>
#include <memory>
#include <utility>

namespace Quanta {

// The names a parse mentions, kept once each. A real script says the same few
// thousand names hundreds of thousands of times -- a bundle measured at half a
// million identifier nodes against twenty-seven thousand distinct names, whose
// text together comes to well under a megabyte while the copies came to
// several. An identifier node holds the number instead of the text, which also
// takes it down a size class.
//
// Per thread, and never shrinks: names are bounded by the code that has been
// read, and an identifier may be read long after the parse that made it.
class NamePool {
public:
    static uint32_t intern(std::string_view text);
    // The id `text` was given, without giving it one: false when no parse has
    // named it yet (then no set of names can hold it either).
    static bool find(std::string_view text, uint32_t& id);
    // Stable for the life of the thread: the storage never moves an entry.
    static const std::string& text(uint32_t id);
};

// A set of names held as their pool ids, for the compiler's scans of which
// names a body or its closures mention: an identifier already carries its id,
// so adding it is a probe of a flat table, where a set of strings hashed the
// text and allocated a node with a copy of it for every name. Reads like a
// set of strings to the code that asks it by text and walks it as text.
class IdNameSet {
public:
    class const_iterator {
    public:
        const_iterator(const uint32_t* at, const uint32_t* end) : at_(at), end_(end) { skip(); }
        const std::string& operator*() const { return NamePool::text(*at_); }
        const std::string* operator->() const { return &NamePool::text(*at_); }
        uint32_t id() const { return *at_; }
        const_iterator& operator++() { ++at_; skip(); return *this; }
        bool operator!=(const const_iterator& o) const { return at_ != o.at_; }
        bool operator==(const const_iterator& o) const { return at_ == o.at_; }
    private:
        void skip() { while (at_ != end_ && *at_ == kEmpty) ++at_; }
        const uint32_t* at_;
        const uint32_t* end_;
    };
    using iterator = const_iterator;

    // True when the id was not there before.
    bool insert_id(uint32_t id) {
        if ((size_ + 1) * 2 > cap_) grow();
        size_t at = slot_of(id);
        while (slots_[at] != kEmpty) {
            if (slots_[at] == id) return false;
            at = (at + 1) & (cap_ - 1);
        }
        slots_[at] = id;
        ++size_;
        return true;
    }
    std::pair<const_iterator, bool> insert(std::string_view text) {
        const bool fresh = insert_id(NamePool::intern(text));
        return {end(), fresh};
    }
    std::pair<const_iterator, bool> insert(const std::string& text) { return insert(std::string_view(text)); }
    std::pair<const_iterator, bool> insert(const char* text) { return insert(std::string_view(text)); }
    template <class It>
    void insert(It first, It last) { for (; first != last; ++first) insert(*first); }
    void insert_all(const IdNameSet& o) { for (uint32_t i = 0; i < o.cap_; i++) if (o.slots_[i] != kEmpty) insert_id(o.slots_[i]); }

    size_t count_id(uint32_t id) const {
        if (!size_) return 0;
        size_t at = slot_of(id);
        while (slots_[at] != kEmpty) {
            if (slots_[at] == id) return 1;
            at = (at + 1) & (cap_ - 1);
        }
        return 0;
    }
    size_t count(std::string_view text) const {
        if (!size_) return 0;
        uint32_t id;
        return NamePool::find(text, id) ? count_id(id) : 0;
    }
    size_t count(const std::string& text) const { return count(std::string_view(text)); }
    size_t count(const char* text) const { return count(std::string_view(text)); }
    bool contains(std::string_view text) const { return count(text) != 0; }
    bool contains(const std::string& text) const { return count(std::string_view(text)) != 0; }

    size_t erase(std::string_view text) {
        uint32_t id;
        if (!size_ || !NamePool::find(text, id)) return 0;
        size_t at = slot_of(id);
        while (slots_[at] != kEmpty) {
            if (slots_[at] == id) break;
            at = (at + 1) & (cap_ - 1);
        }
        if (slots_[at] == kEmpty) return 0;
        // Backward-shift deletion keeps every probe run unbroken.
        slots_[at] = kEmpty;
        --size_;
        size_t hole = at;
        size_t j = (at + 1) & (cap_ - 1);
        while (slots_[j] != kEmpty) {
            const size_t home = slot_of(slots_[j]);
            // Moves j back into the hole unless its home lies cyclically in (hole, j].
            const bool between = hole <= j ? (home > hole && home <= j) : (home > hole || home <= j);
            if (!between) { slots_[hole] = slots_[j]; slots_[j] = kEmpty; hole = j; }
            j = (j + 1) & (cap_ - 1);
        }
        return 1;
    }
    size_t erase(const std::string& text) { return erase(std::string_view(text)); }

    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    void clear() { if (size_) { std::fill(slots_.get(), slots_.get() + cap_, kEmpty); size_ = 0; } }
    void reserve(size_t) {}
    const_iterator begin() const { return const_iterator(slots_.get(), slots_.get() + cap_); }
    const_iterator end() const { return const_iterator(slots_.get() + cap_, slots_.get() + cap_); }

    IdNameSet() = default;
    IdNameSet(const IdNameSet& o) : size_(o.size_), cap_(o.cap_) {
        if (cap_) { slots_.reset(new uint32_t[cap_]); std::copy(o.slots_.get(), o.slots_.get() + cap_, slots_.get()); }
    }
    IdNameSet& operator=(const IdNameSet& o) {
        if (this != &o) { IdNameSet t(o); swap(t); }
        return *this;
    }
    IdNameSet(IdNameSet&& o) noexcept : slots_(std::move(o.slots_)), size_(o.size_), cap_(o.cap_) { o.size_ = 0; o.cap_ = 0; }
    IdNameSet& operator=(IdNameSet&& o) noexcept {
        slots_ = std::move(o.slots_); size_ = o.size_; cap_ = o.cap_; o.size_ = 0; o.cap_ = 0;
        return *this;
    }
    void swap(IdNameSet& o) noexcept { std::swap(slots_, o.slots_); std::swap(size_, o.size_); std::swap(cap_, o.cap_); }

private:
    static constexpr uint32_t kEmpty = 0xFFFFFFFFu;
    size_t slot_of(uint32_t id) const { return static_cast<size_t>((id * 0x9E3779B1u) >> 7) & (cap_ - 1); }
    void grow() {
        const size_t ncap = cap_ ? cap_ * 2 : 16;
        std::unique_ptr<uint32_t[]> old = std::move(slots_);
        const size_t ocap = cap_;
        slots_.reset(new uint32_t[ncap]);
        std::fill(slots_.get(), slots_.get() + ncap, kEmpty);
        cap_ = ncap;
        size_ = 0;
        for (size_t i = 0; i < ocap; i++) if (old[i] != kEmpty) insert_id(old[i]);
    }
    std::unique_ptr<uint32_t[]> slots_;
    size_t size_ = 0;
    size_t cap_ = 0;
};

// The compiler gives a block's binding that shadows another of the same name
// a name of its own: the source name, this mark, and a number. Never part of
// an identifier the source can spell (and never shown: error text strips it).
inline constexpr const char kRenameMark[] = "\x01\x1f";

// `text` with every renamed binding's suffix taken off.
inline std::string strip_rename_marks(std::string text) {
    size_t at = text.find(kRenameMark);
    while (at != std::string::npos) {
        size_t end = at + 2;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9') end++;
        text.erase(at, end - at);
        at = text.find(kRenameMark, at);
    }
    return text;
}

}  // namespace Quanta

#endif
