/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
// AtomTable against the real collector: one cell per text, nothing kept alive by the table, nothing freed that is held. Run with freed cells poisoned.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "quanta/Embed.h"
#include "quanta/core/gc/Collector.h"
#include "quanta/core/runtime/AtomTable.h"
#include "quanta/core/runtime/String.h"
#include "quanta/core/runtime/Value.h"

using namespace Quanta;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); g_failures++; } } while (0)

__attribute__((noinline)) static void make_garbage(const char* prefix, int n) {
    for (int i = 0; i < n; i++) AtomTable::intern(prefix + std::to_string(i));
}
__attribute__((noinline)) static void scrub_stack() {
    volatile char junk[64 * 1024];
    for (size_t i = 0; i < sizeof(junk); i++) junk[i] = 0;
}

int main() {
    setenv("QUANTA_GC_POISON", "1", 1);
    std::unique_ptr<Embed::Runtime> rt = Embed::Runtime::Create();
    if (!rt) return 1;

    // The engine's own objects are keyed by atoms too: counts are taken against what a new Runtime holds.
    rt->CollectGarbage();
    const size_t engine = AtomTable::size();

    CHECK(AtomTable::intern("length") == AtomTable::intern("length"));
    CHECK(AtomTable::find("length") != nullptr);
    CHECK(AtomTable::find("never made") == nullptr);
    CHECK(AtomTable::intern("") == AtomTable::intern(""));
    const std::string longer(300, 'x');
    CHECK(AtomTable::intern(longer) == AtomTable::intern(longer));
    CHECK(AtomTable::intern(longer)->str() == longer);
    // Two surrogates written apart are one character in the cell, and one atom however they are spelled.
    CHECK(AtomTable::intern("\xED\xA0\xBD\xED\xB8\x80") == AtomTable::intern("\xF0\x9F\x98\x80"));

    // Held atoms live, through minors and a major; the rest leave the table.
    std::vector<Value> held;
    ValueVectorRoot root(&held);
    for (int i = 0; i < 1000; i++) held.push_back(Value(AtomTable::intern("held" + std::to_string(i))));
    const size_t before = AtomTable::size();
    for (int round = 0; round < 3; round++) {
        make_garbage("young", 20000);
        scrub_stack();
        Collector::collect_minor();
    }
    CHECK(AtomTable::size() < before + 100);
    make_garbage("old", 20000);
    scrub_stack();
    rt->CollectGarbage();
    rt->CollectGarbage();
    CHECK(AtomTable::size() < before + 100);
    for (int i = 0; i < 1000; i++) {
        const std::string text = "held" + std::to_string(i);
        CHECK(AtomTable::find(text) == held[i].as_string());
        CHECK(held[i].as_string()->str() == text);
    }
    // Let go, they leave too.
    held.clear();
    scrub_stack();
    rt->CollectGarbage();
    rt->CollectGarbage();
    CHECK(AtomTable::size() < engine + 100);

    std::printf("atom-test: %d failure(s), %zu atoms left\n", g_failures, AtomTable::size());
    return g_failures ? 1 : 0;
}
