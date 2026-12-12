/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

#include "quanta/core/runtime/String.h"

namespace Quanta {

// For a container keyed by atoms that is also asked about a text nobody has made an atom of: by cell, and by content.
struct AtomHash {
    using is_transparent = void;
    size_t operator()(const String* s) const noexcept { return s->hash(); }
    size_t operator()(std::string_view text) const noexcept { return std::hash<std::string_view>{}(text); }
};
struct AtomEqual {
    using is_transparent = void;
    bool operator()(const String* a, const String* b) const noexcept { return a == b; }
    bool operator()(const String* a, std::string_view b) const noexcept { return std::string_view(a->str()) == b; }
    bool operator()(std::string_view a, const String* b) const noexcept { return (*this)(b, a); }
};

// One String cell per text: two atoms are the same text exactly when they are the same cell. The table does not keep its atoms alive; whoever holds one
// traces it like any other string (and tells the collector of a new edge like any other), and the sweep takes the dead ones out. One table per heap.
class AtomTable {
public:
    // The atom of `text`, made if there is none.
    static String* intern(std::string_view text);
    // The atom of `text`, or null: asks whether anything can be keyed by it without making it.
    static String* find(std::string_view text);
    static size_t size();
    // Called by the sweep, with the marks of the collection that is about to free: forgets the atoms it will free.
    static void prune(bool minor);
};

}  // namespace Quanta
