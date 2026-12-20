/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_PARSER_SCRIPT_CACHE_H
#define QUANTA_PARSER_SCRIPT_CACHE_H

#include "quanta/parser/ScriptUnit.h"
#include <cstdint>
#include <string_view>
#include <vector>

namespace Quanta {

// What the parse of a script learned about each of its function bodies (where it closes, what it names and what
// it needs from outside, whether it is strict), which is what a later parse of the same text needs to step over
// the bodies instead of reading them. The bodies are read back out of the source when something first runs them,
// as the engine already does for those it lets go of after a parse.
//
// A cache says nothing about the text it came from but its hash and length, and a parse that uses one does not
// look inside the bodies it skips: it is for text that was parsed successfully once, by this version of the
// engine, and is meant to be kept by whoever kept the text.
class ScriptCache {
public:
    struct Entry {
        uint32_t open;          // where the body's `{` is
        BodyScopeInfo info;
    };
    std::vector<Entry> entries;

    // The cache for a unit that has just been parsed from `source`.
    static std::vector<uint8_t> serialize(const ScriptUnit& unit, std::string_view source);
    // False if `bytes` is not a cache this engine wrote for exactly this `source`.
    static bool deserialize(const uint8_t* bytes, size_t size, std::string_view source, ScriptCache& out);

    // A cache kept on disk between runs, for the scripts and `new Function` sources this process parses: in the user's
    // cache directory (~/.cache/quanta, or $XDG_CACHE_HOME/quanta; %LOCALAPPDATA%\quanta\cache on Windows), or in
    // QUANTA_PARSE_CACHE=dir, off with QUANTA_PARSE_CACHE=0. Only for a source of at least QUANTA_PARSE_CACHE_MIN bytes
    // (64 KiB by default), and at most 64 files are kept, the ones used last. A file is
    // named for the text's hash and length and for the engine binary it was made by, so a rebuilt engine never reads an
    // older one's. Whether this source is one to look for.
    static bool file_cache_wanted(size_t source_size);
    // The cache for `source` from the directory, when there is one this engine wrote for exactly this text.
    static bool load_file(std::string_view source, ScriptCache& out);
    // Writes the cache of a unit just parsed (successfully) from `source`, unless one is there already. Best effort:
    // a directory that cannot be written is left alone.
    static void save_file(const ScriptUnit& unit, std::string_view source);
};

}

#endif
