/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#pragma once

#include <cstddef>
#include <string_view>

namespace Quanta {

class String;

// One String cell per text: two atoms are the same text exactly when they are the same cell. The table does not keep its atoms alive; whoever holds one
// traces it like any other string (and tells the collector of a new edge like any other), and the sweep takes the dead ones out. One table per thread, as
// cells belong to the heaps of their thread.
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
