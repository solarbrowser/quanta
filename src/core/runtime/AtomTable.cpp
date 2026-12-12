/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "quanta/core/runtime/AtomTable.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "quanta/core/gc/Collector.h"
#include "quanta/core/gc/Heap.h"
#include "quanta/core/runtime/String.h"

namespace Quanta {
namespace {

struct Table {
    std::unordered_set<String*, AtomHash, AtomEqual> all;
    // Made since the last collection: the only ones a minor can free.
    std::vector<String*> young;
};

// A table per heap: a thread can have several (one per Isolate), and an atom of one must not come to key an object of another, which would
// outlive it. A retired heap's table empties itself, its last collection finding nothing marked.
std::unordered_map<const Heap*, Table>& tables() {
    static thread_local std::unordered_map<const Heap*, Table> t;
    return t;
}
Table& table() { return tables()[Heap::active_or_null()]; }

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
    for (auto& [heap, t] : tables()) {
        if (minor) {
            for (String* atom : t.young)
                if (!Heap::survives_sweep(atom)) t.all.erase(atom);
        } else {
            for (auto it = t.all.begin(); it != t.all.end();)
                it = Heap::survives_sweep(*it) ? std::next(it) : t.all.erase(it);
        }
        t.young.clear();
    }
}

}  // namespace Quanta
