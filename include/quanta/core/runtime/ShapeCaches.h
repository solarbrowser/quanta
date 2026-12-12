/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#pragma once

#include <vector>

namespace Quanta {

// The caches in static storage that name a Shape. Each holds only what it can learn again, and says here how to forget it; a major collection
// makes them all do so, so that none of them has to be traced and none can name a shape that has gone.
class ShapeCaches {
public:
    using Forget = void (*)();
    // For a thread_local cache, once per thread: `static thread_local const bool registered = ShapeCaches::on_forget(...)`, after the cache's declaration.
    static bool on_forget(Forget forget) {
        list().push_back(forget);
        return true;
    }
    static void forget_all() {
        for (Forget forget : list()) forget();
    }

private:
    static std::vector<Forget>& list() {
        static thread_local std::vector<Forget> forgets;
        return forgets;
    }
};

}  // namespace Quanta
