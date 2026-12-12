/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "quanta/core/runtime/AtomTable.h"

#include <string>
#include <unordered_set>
#include <vector>

#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Heap.h"
#include "quanta/core/runtime/String.h"

namespace Quanta {
namespace {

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

struct Table {
    std::unordered_set<String*, AtomHash, AtomEqual> all;
    // Made since the last collection: the only ones a minor can free.
    std::vector<String*> young;
};

Table& table() {
    static thread_local Table t;
    return t;
}

}  // namespace

String* AtomTable::find(std::string_view text) {
    Table& t = table();
    const auto it = t.all.find(text);
    if (it == t.all.end()) return nullptr;
    // The table is weak: during an incremental mark an atom found here may not have been reached yet, and the caller is about to use it.
    if (Collector::major_in_progress()) Collector::shade_string(*it);
    return *it;
}

String* AtomTable::intern(std::string_view text) {
    if (String* found = find(text)) return found;
    Table& t = table();
    String* atom = String::make_flat(text.data(), text.size());
    if (!atom) atom = new String(std::string(text));
    // (Making a string joins surrogate pairs, so the cell's text may be that of an atom there already is.)
    if (std::string_view(atom->str()) != text) {
        if (String* found = find(atom->str())) return found;
    }
    atom->interned_ = true;
    t.all.insert(atom);
    t.young.push_back(atom);
    if (Collector::major_in_progress()) Collector::shade_string(atom);
    return atom;
}

size_t AtomTable::size() { return table().all.size(); }

void AtomTable::prune(bool minor) {
    Table& t = table();
    if (minor) {
        for (String* atom : t.young)
            if (!Heap::survives_sweep(atom)) t.all.erase(atom);
    } else {
        for (auto it = t.all.begin(); it != t.all.end();)
            it = Heap::survives_sweep(*it) ? std::next(it) : t.all.erase(it);
    }
    t.young.clear();
}

}  // namespace Quanta
